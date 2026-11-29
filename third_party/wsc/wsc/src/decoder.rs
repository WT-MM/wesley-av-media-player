//! WSC decoder for bitstream v1 and v2. All input is hostile: every length/index/vector is
//! validated, failures are returned as `Err` (never a panic), and a failed frame invalidates the
//! references (decoding resumes at the next keyframe).

use crate::common::*;

/// Per-slice decoder scratch, reused across frames.
#[derive(Default)]
struct DecSlice {
    hist: Vec<u32>,
    cp: Vec<u8>,
    rp: Vec<u8>,
    zp: Vec<u8>,
    err: Vec<u8>,
    idx: Vec<u8>,
    alpha: Vec<u8>,
    pxbuf: Vec<u8>,
    vlist: Vec<(Mv, u8)>,
    cc: Option<ColourCache>,
}

pub struct Decoder {
    info: StreamInfo,
    g: Option<Geo>,
    have_prev: bool,
    ltr_valid: bool,
    prev: Vec<u8>,
    cur: Vec<u8>,
    ltr: Vec<u8>,
    luts: Vec<Vec<u32>>,
    acc: Vec<u32>,
    lut_adaptive: [bool; NCTX_MAX],
    slices: Vec<DecSlice>,
    /// Reference path (single thread) for differential testing against the threaded path.
    pub reference: bool,
}

impl Default for Decoder {
    fn default() -> Self {
        Self::new()
    }
}

/// Parsed frame record header.
#[derive(Debug, Clone, Copy)]
pub struct FrameHeader {
    pub payload: u32,
    pub key: bool,
}

/// Inspect a frame record header (first `FRAME_HEADER_SIZE` bytes). None if not a frame record.
pub fn frame_header(d: &[u8]) -> Option<FrameHeader> {
    if d.len() < FRAME_HEADER_SIZE || &d[..4] != FRAME_MAGIC || d[12] > 1 {
        return None;
    }
    Some(FrameHeader { payload: rd32(&d[4..]), key: d[12] == 0 })
}

/// Read-only per-frame decode inputs shared by the slice jobs.
struct Shared<'a> {
    g: Geo,
    v2: bool,
    key: bool,
    near: i32,
    vecs_v1: &'a [Mv],
    luts: &'a [Vec<u32>],
    prev: &'a [u8],
    ltr: Option<&'a [u8]>,
}

impl Decoder {
    pub fn new() -> Self {
        Decoder {
            info: StreamInfo::default(),
            g: None,
            have_prev: false,
            ltr_valid: false,
            prev: Vec::new(),
            cur: Vec::new(),
            ltr: Vec::new(),
            luts: vec![Vec::new(); NCTX_MAX],
            acc: vec![0; NCTX_MAX * 256],
            lut_adaptive: [false; NCTX_MAX],
            slices: Vec::new(),
            reference: false,
        }
    }

    /// Parse the 32-byte file header (v1 or v2).
    pub fn open(&mut self, d: &[u8]) -> Result<()> {
        self.g = None;
        self.have_prev = false;
        self.ltr_valid = false;
        if d.len() < HEADER_SIZE || &d[..4] != FILE_MAGIC {
            return Err(Error("not a WSC stream"));
        }
        let version = rd16(&d[4..]);
        if version != 1 && version != 2 {
            return Err(Error("unsupported WSC version"));
        }
        if usize::from(rd16(&d[6..])) != HEADER_SIZE {
            return Err(Error("bad header size"));
        }
        let flags = rd16(&d[18..]);
        let near = if version == 2 { u32::from(flags >> 8) } else { 0 };
        if (version == 1 && flags != 0) || (version == 2 && (flags & 0xff != 0 || near > MAX_NEAR)) {
            return Err(Error("unknown header flags"));
        }
        let s = StreamInfo {
            width: rd32(&d[8..]),
            height: rd32(&d[12..]),
            channels: u32::from(d[16]),
            tile_log2: u32::from(d[17]),
            fps_num: rd32(&d[20..]),
            fps_den: rd32(&d[24..]),
            keyint: rd32(&d[28..]),
            version,
            near_delta: near,
        };
        if !s.valid() {
            return Err(Error("invalid stream parameters"));
        }
        self.info = s;
        self.g = Some(Geo::new(&s));
        self.prev = vec![0; s.frame_bytes()];
        self.cur = vec![0; s.frame_bytes()];
        self.ltr.clear();
        Ok(())
    }

    pub fn info(&self) -> &StreamInfo {
        &self.info
    }

    /// Forget the references (after seeking); the next frame must be a keyframe.
    pub fn reset(&mut self) {
        self.have_prev = false;
        self.ltr_valid = false;
    }

    /// Decode one complete frame record into `out` (`width*height*channels` bytes).
    pub fn decode(&mut self, rec: &[u8], out: &mut [u8], threads: usize) -> Result<()> {
        if out.len() != self.info.frame_bytes() || self.g.is_none() {
            return Err(Error("output buffer has the wrong size"));
        }
        let r = self.decode_inner(rec, if self.reference { 1 } else { threads });
        match r {
            Err(e) => {
                self.have_prev = false;
                self.ltr_valid = false;
                Err(e)
            }
            Ok(ltr_save) => {
                if ltr_save {
                    // LTR := the frame this one referenced (prev before the swap)
                    std::mem::swap(&mut self.ltr, &mut self.prev);
                    if self.prev.len() != self.cur.len() {
                        self.prev = vec![0; self.cur.len()];
                    }
                    self.ltr_valid = true;
                }
                std::mem::swap(&mut self.prev, &mut self.cur);
                self.have_prev = true;
                out.copy_from_slice(&self.prev);
                Ok(())
            }
        }
    }

    fn decode_inner(&mut self, rec: &[u8], threads: usize) -> Result<bool> {
        let g = self.g.ok_or(Error("decoder not opened"))?;
        let v2 = self.info.version == 2;
        let nctx = if v2 { NCTX2 } else { NCTX };
        let fh = frame_header(rec).ok_or(Error("bad frame record header"))?;
        if fh.payload as usize != rec.len() - FRAME_HEADER_SIZE {
            return Err(Error("frame record length mismatch"));
        }
        let key = fh.key;
        let ns = usize::from(rec[13]);
        if ns < 1 || ns > g.th {
            return Err(Error("bad slice count"));
        }
        let fflags = rd16(&rec[14..]);
        let ltr_save = v2 && fflags & 1 != 0;
        if (!v2 && fflags != 0) || (v2 && fflags & !1 != 0) || (key && ltr_save) {
            return Err(Error("reserved frame bits set"));
        }
        let pay = &rec[FRAME_HEADER_SIZE..];
        if crc32(pay) != rd32(&rec[16..]) {
            return Err(Error("frame CRC mismatch"));
        }
        if !key && !self.have_prev {
            return Err(Error("inter frame without reference"));
        }
        self.have_prev = false;
        if key {
            self.ltr_valid = false;
        }
        let mut r = Reader::new(pay);
        let mut vecs = Vec::new();
        if !v2 {
            let nvec = usize::from(r.u8()?);
            if key && nvec != 0 {
                return Err(Error("keyframe carries vectors"));
            }
            for _ in 0..nvec {
                let dx = i32::from(r.u16()? as i16);
                let dy = i32::from(r.u16()? as i16);
                vecs.push(Mv { dx, dy });
            }
        }
        let bm = r.take(nctx.div_ceil(8))?;
        if key {
            self.acc.fill(0);
            self.lut_adaptive = [false; NCTX_MAX];
        }
        for c in 0..nctx {
            if (bm[c >> 3] >> (c & 7)) & 1 != 0 {
                read_table(&mut r, &mut self.luts[c])?;
                self.lut_adaptive[c] = false;
            } else if !self.lut_adaptive[c] {
                let t = build_adaptive(&self.acc[c * 256..c * 256 + 256]);
                if t.present {
                    table_to_lut(&t, &mut self.luts[c]);
                } else {
                    self.luts[c].clear();
                }
                self.lut_adaptive[c] = true;
            }
        }
        if nctx % 8 != 0 && bm[(nctx - 1) >> 3] >> ((nctx - 1) % 8 + 1) != 0 {
            return Err(Error("unused table bits set"));
        }
        let mut ssz = Vec::with_capacity(ns);
        let mut total = 0u64;
        for _ in 0..ns {
            let z = r.var()?;
            total += u64::from(z);
            ssz.push(z as usize);
        }
        if total != r.left() as u64 {
            return Err(Error("slice sizes do not match payload"));
        }
        let mut streams = Vec::with_capacity(ns);
        for &z in &ssz {
            streams.push(r.take(z)?);
        }

        if self.slices.len() < ns {
            self.slices.resize_with(ns, DecSlice::default);
        }
        let row_bytes = g.w * g.c;
        let mut items = Vec::with_capacity(ns);
        let mut rest: &mut [u8] = &mut self.cur;
        for (s, st) in self.slices.iter_mut().take(ns).enumerate() {
            let ya = slice_row(s, ns, g.th) * g.t;
            let yb = (slice_row(s + 1, ns, g.th) * g.t).min(g.h);
            let (a, b) = rest.split_at_mut((yb - ya) * row_bytes);
            items.push((st, a, ya, streams[s]));
            rest = b;
        }
        let sh = Shared {
            g,
            v2,
            key,
            near: self.info.near_delta as i32,
            vecs_v1: &vecs,
            luts: &self.luts,
            prev: &self.prev,
            ltr: if self.ltr_valid && !key { Some(&self.ltr) } else { None },
        };
        let shr = &sh;
        let results = par_map(items, threads, |s, (st, dst, ya, data)| decode_slice(shr, st, dst, ya, data, s, ns));
        for res in results {
            res?;
        }
        for c in 0..nctx {
            let mut any = false;
            for st in self.slices.iter().take(ns) {
                any |= st.hist[c * 256..c * 256 + 256].iter().any(|&v| v != 0);
            }
            if any {
                let mut h = [0u32; 256];
                for st in self.slices.iter().take(ns) {
                    for (a, &b) in h.iter_mut().zip(&st.hist[c * 256..c * 256 + 256]) {
                        *a += b;
                    }
                }
                history_add(&mut self.acc[c * 256..c * 256 + 256], &h);
                self.lut_adaptive[c] = false;
            }
        }
        Ok(ltr_save)
    }
}

/// Copy `tw x th` pixels into `dst` (band starting at row `ya`) from `src` (rows offset `soff`).
#[allow(clippy::too_many_arguments)]
fn copy_from(
    g: &Geo,
    dst: &mut [u8],
    ya: usize,
    src: &[u8],
    soff: usize,
    x0: usize,
    y0: usize,
    tw: usize,
    th: usize,
    v: Mv,
) {
    let c = g.c;
    let sx = (x0 as i64 + i64::from(v.dx)) as usize;
    for y in 0..th {
        let sy = ((y0 + y) as i64 + i64::from(v.dy)) as usize - soff;
        let d = ((y0 + y - ya) * g.w + x0) * c;
        let s = (sy * g.w + sx) * c;
        dst[d..d + tw * c].copy_from_slice(&src[s..s + tw * c]);
    }
}

/// Copy within the band (intra block copy). Source rows were validated as already decoded.
#[allow(clippy::too_many_arguments)]
fn copy_within_band(g: &Geo, dst: &mut [u8], ya: usize, x0: usize, y0: usize, tw: usize, th: usize, v: Mv) {
    let c = g.c;
    let sx = (x0 as i64 + i64::from(v.dx)) as usize;
    for y in 0..th {
        let sy = ((y0 + y) as i64 + i64::from(v.dy)) as usize - ya;
        let d = ((y0 + y - ya) * g.w + x0) * c;
        let s = (sy * g.w + sx) * c;
        dst.copy_within(s..s + tw * c, d);
    }
}

fn decode_slice(
    sh: &Shared<'_>,
    st: &mut DecSlice,
    dst: &mut [u8],
    ya: usize,
    data: &[u8],
    s: usize,
    ns: usize,
) -> Result<()> {
    let t = sh.g.t;
    let tt = t * t;
    st.hist.clear();
    st.hist.resize(NCTX_MAX * 256, 0);
    for b in [&mut st.cp, &mut st.rp, &mut st.zp] {
        b.resize(4 * tt, 0);
    }
    st.err.resize(12 * tt, 0);
    st.idx.resize(tt, 0);
    st.alpha.resize(tt, 0);
    st.pxbuf.resize(4 * tt, 0);
    let mut cc = st.cc.take().unwrap_or_else(ColourCache::new);
    cc.clear();
    let mut hist = std::mem::take(&mut st.hist);
    let res = decode_tiles(sh, st, &mut cc, &mut hist, dst, ya, data, s, ns);
    st.hist = hist;
    st.cc = Some(cc);
    res
}

#[allow(clippy::too_many_arguments)]
fn decode_tiles(
    sh: &Shared<'_>,
    st: &mut DecSlice,
    cc: &mut ColourCache,
    hist: &mut [u32],
    dst: &mut [u8],
    ya: usize,
    data: &[u8],
    s: usize,
    ns: usize,
) -> Result<()> {
    let g = &sh.g;
    let (ch, t) = (g.c, g.t);
    let tt = t * t;
    let key = sh.key;
    let mut io = DecIo::new(data, sh.luts, hist)?;
    st.vlist.clear();
    if sh.v2 {
        let n = io.code(C_VEC, 0)? as usize;
        for _ in 0..n {
            let dx = io.code(C_VEC + 1, 0)? | io.code(C_VEC + 2, 0)? << 8;
            let dy = io.code(C_VEC + 3, 0)? | io.code(C_VEC + 4, 0)? << 8;
            let r = io.code(C_VEC + 5, 0)? as u8;
            if r > REF_CUR || (r != REF_CUR && key) || (r == REF_LTR && sh.ltr.is_none()) {
                return Err(Error("bad vector reference"));
            }
            st.vlist.push((Mv { dx: i32::from(dx as u16 as i16), dy: i32::from(dy as u16 as i16) }, r));
        }
    } else {
        st.vlist.extend(sh.vecs_v1.iter().map(|&v| (v, REF_PREV)));
    }
    let nmodes = if sh.v2 { NMODES2 } else { NMODES };
    let mut palc = [[0u8; 4]; MAX_PALETTE];
    let mut prevmode = SKIP;
    for ty in slice_row(s, ns, g.th)..slice_row(s + 1, ns, g.th) {
        for tx in 0..g.tw {
            let (x0, y0) = (tx * t, ty * t);
            let (tw, th) = g.tile_dims(tx, ty);
            let mode = io.code(mode_ctx(prevmode), 0)? as usize;
            if mode >= nmodes {
                return Err(Error("bad tile mode"));
            }
            if key && mode == SKIP {
                return Err(Error("inter tile in keyframe"));
            }
            prevmode = mode;
            let mut v = (Mv { dx: 0, dy: 0 }, REF_PREV);
            if mode == MOVE || mode == MIX {
                let vi = io.code(C_MV, 0)? as usize;
                v = *st.vlist.get(vi).ok_or(Error("vector index out of range"))?;
                let ok = match v.1 {
                    REF_CUR => ibc_valid(g, ya, x0, y0, tw, th, v.0),
                    _ => !key && ref_in_bounds(g, x0, y0, tw, th, v.0),
                };
                if !ok {
                    return Err(Error("vector points outside the allowed area"));
                }
            }
            let (refbuf, roff): (&[u8], usize) = match v.1 {
                REF_PREV => (sh.prev, 0),
                REF_LTR => (sh.ltr.unwrap_or(&[]), 0),
                _ => (&[], ya), // REF_CUR reads dst itself
            };
            match mode {
                SKIP => copy_from(g, dst, ya, sh.prev, 0, x0, y0, tw, th, Mv { dx: 0, dy: 0 }),
                MOVE => {
                    if v.1 == REF_CUR {
                        copy_within_band(g, dst, ya, x0, y0, tw, th, v.0);
                    } else {
                        copy_from(g, dst, ya, refbuf, roff, x0, y0, tw, th, v.0);
                    }
                }
                SOLID => {
                    let mut col = [0u8; 4];
                    for (c, b) in col.iter_mut().enumerate().take(ch) {
                        *b = io.code(C_SOLID + c, 0)? as u8;
                    }
                    for y in 0..th {
                        let o = ((y0 + y - ya) * g.w + x0) * ch;
                        for q in dst[o..o + tw * ch].chunks_exact_mut(ch) {
                            q.copy_from_slice(&col[..ch]);
                        }
                    }
                }
                PAL => {
                    let np = io.code(C_PALN, 0)? as usize + 2;
                    if np > MAX_PALETTE {
                        return Err(Error("palette too large"));
                    }
                    for e in palc.iter_mut().take(np) {
                        if sh.v2 {
                            let col = code_colour(&mut io, cc, 0, ch)?;
                            for (c, b) in e.iter_mut().enumerate().take(ch) {
                                *b = (col >> (8 * c)) as u8;
                            }
                        } else {
                            for (c, b) in e.iter_mut().enumerate().take(ch) {
                                *b = io.code(C_PALC + c, 0)? as u8;
                            }
                        }
                    }
                    pal_tile(&mut io, &mut st.idx, tw, th, np)?;
                    for y in 0..th {
                        let o = ((y0 + y - ya) * g.w + x0) * ch;
                        for (x, q) in dst[o..o + tw * ch].chunks_exact_mut(ch).enumerate() {
                            q.copy_from_slice(&palc[usize::from(st.idx[y * tw + x])][..ch]);
                        }
                    }
                }
                INTRA => {
                    intra_tile(&mut io, &mut st.cp, tt, tw, th, ch)?;
                    store_planes(g, dst, ya, x0, y0, tw, th, &st.cp, tt);
                }
                MIX => {
                    let rx = (x0 as i64 + i64::from(v.0.dx)) as usize;
                    let ry = (y0 as i64 + i64::from(v.0.dy)) as usize;
                    if v.1 == REF_CUR {
                        load_planes(g, dst, rx, ry - ya, tw, th, &mut st.rp, tt);
                    } else {
                        load_planes(g, refbuf, rx, ry, tw, th, &mut st.rp, tt);
                    }
                    let with_zero = !key && (v.0.dx != 0 || v.0.dy != 0 || v.1 != REF_PREV);
                    if with_zero {
                        load_planes(g, sh.prev, x0, y0, tw, th, &mut st.zp, tt);
                    }
                    let r0 = if with_zero { Some(&st.zp[..]) } else { None };
                    mix_tile(&mut io, &mut st.cp, &st.rp, r0, tt, &mut st.err, tw, th, ch)?;
                    store_planes(g, dst, ya, x0, y0, tw, th, &st.cp, tt);
                }
                BLEND | NEAR => {
                    if mode == BLEND {
                        let bg = code_colour(&mut io, cc, 0, ch)?;
                        let fg = code_colour(&mut io, cc, 0, ch)?;
                        blend_tile(&mut io, &mut st.pxbuf, &mut st.alpha, bg, fg, tw, th, ch)?;
                    } else {
                        if sh.near == 0 {
                            return Err(Error("NEAR tile in a lossless stream"));
                        }
                        near_tile(&mut io, &mut st.pxbuf, sh.near, tw, th, ch)?;
                    }
                    for y in 0..th {
                        let o = ((y0 + y - ya) * g.w + x0) * ch;
                        dst[o..o + tw * ch].copy_from_slice(&st.pxbuf[y * tw * ch..(y + 1) * tw * ch]);
                    }
                }
                _ => unreachable!(),
            }
        }
    }
    io.finish()
}

/// Decode a whole in-memory stream. On error, `frames` holds the frames decoded before it.
pub fn decode_all(d: &[u8], threads: usize, frames: &mut Vec<Vec<u8>>) -> Result<()> {
    decode_all_with(d, threads, false, frames)
}

/// `reference = true` forces the single-threaded reference path (differential tests).
pub fn decode_all_with(d: &[u8], threads: usize, reference: bool, frames: &mut Vec<Vec<u8>>) -> Result<()> {
    frames.clear();
    let mut dec = Decoder::new();
    dec.reference = reference;
    dec.open(d)?;
    let fb = dec.info().frame_bytes();
    let mut pos = HEADER_SIZE;
    while pos < d.len() {
        if d.len() - pos >= 4 && &d[pos..pos + 4] == INDEX_MAGIC {
            let (off, _) = read_index(d)?;
            if off.len() != frames.len() {
                return Err(Error("index frame count mismatch"));
            }
            return Ok(());
        }
        let fh = frame_header(&d[pos..]).ok_or(Error("bad frame record"))?;
        let len = FRAME_HEADER_SIZE + fh.payload as usize;
        if fh.payload as usize > d.len() - pos - FRAME_HEADER_SIZE {
            return Err(Error("truncated frame"));
        }
        let mut f = vec![0u8; fb];
        dec.decode(&d[pos..pos + len], &mut f, threads)?;
        frames.push(f);
        pos += len;
    }
    Err(Error("stream has no index (truncated at a frame boundary)"))
}

/// Read the trailer index: (frame record offsets, keyframe flags).
pub fn read_index(d: &[u8]) -> Result<(Vec<u64>, Vec<bool>)> {
    let n = d.len();
    if n < HEADER_SIZE + 16 || &d[n - 16..n - 12] != END_MAGIC {
        return Err(Error("no trailer"));
    }
    let io = rd64(&d[n - 8..]);
    if io < HEADER_SIZE as u64 || io > (n - 16) as u64 || (n - 16) as u64 - io < 12 {
        return Err(Error("bad index offset"));
    }
    let io = io as usize;
    if &d[io..io + 4] != INDEX_MAGIC {
        return Err(Error("bad index offset"));
    }
    let cnt = rd32(&d[io + 4..]) as usize;
    if (n - 16 - io - 12) as u64 != cnt as u64 * 8 {
        return Err(Error("bad index size"));
    }
    let e = &d[io + 8..io + 8 + cnt * 8];
    if crc32(e) != rd32(&d[io + 8 + cnt * 8..]) {
        return Err(Error("index CRC mismatch"));
    }
    let mut off = Vec::with_capacity(cnt);
    let mut key = Vec::with_capacity(cnt);
    let mut last = 0u64;
    for i in 0..cnt {
        let v = rd64(&e[i * 8..]);
        let o = v & !(1 << 63);
        if o < HEADER_SIZE as u64
            || o + FRAME_HEADER_SIZE as u64 > io as u64
            || (i > 0 && o <= last)
            || &d[o as usize..o as usize + 4] != FRAME_MAGIC
        {
            return Err(Error("bad index entry"));
        }
        last = o;
        off.push(o);
        key.push(v >> 63 != 0);
    }
    Ok((off, key))
}
