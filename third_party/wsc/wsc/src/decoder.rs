//! WSC decoder. All input is hostile: every length/index/vector is validated, failures are
//! returned as `Err` (never a panic), and a failed frame invalidates the reference.

use crate::common::*;

pub struct Decoder {
    info: StreamInfo,
    g: Option<Geo>,
    have_prev: bool,
    prev: Vec<u8>,
    cur: Vec<u8>,
    luts: Vec<Vec<u32>>,
    acc: Vec<u32>,
    lut_adaptive: [bool; NCTX],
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

impl Decoder {
    pub fn new() -> Self {
        Decoder {
            info: StreamInfo::default(),
            g: None,
            have_prev: false,
            prev: Vec::new(),
            cur: Vec::new(),
            luts: vec![Vec::new(); NCTX],
            acc: vec![0; NCTX * 256],
            lut_adaptive: [false; NCTX],
        }
    }

    /// Parse the 32-byte file header.
    pub fn open(&mut self, d: &[u8]) -> Result<()> {
        self.g = None;
        self.have_prev = false;
        if d.len() < HEADER_SIZE || &d[..4] != FILE_MAGIC {
            return Err(Error("not a WSC stream"));
        }
        if rd16(&d[4..]) != VERSION {
            return Err(Error("unsupported WSC version"));
        }
        if usize::from(rd16(&d[6..])) != HEADER_SIZE {
            return Err(Error("bad header size"));
        }
        if rd16(&d[18..]) != 0 {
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
        };
        if !s.valid() {
            return Err(Error("invalid stream parameters"));
        }
        self.info = s;
        self.g = Some(Geo::new(&s));
        self.prev = vec![0; s.frame_bytes()];
        self.cur = vec![0; s.frame_bytes()];
        Ok(())
    }

    pub fn info(&self) -> &StreamInfo {
        &self.info
    }

    /// Forget the reference frame (after seeking); the next frame must be a keyframe.
    pub fn reset(&mut self) {
        self.have_prev = false;
    }

    /// Decode one complete frame record into `out` (`width*height*channels` bytes).
    pub fn decode(&mut self, rec: &[u8], out: &mut [u8], threads: usize) -> Result<()> {
        if out.len() != self.info.frame_bytes() || self.g.is_none() {
            return Err(Error("output buffer has the wrong size"));
        }
        let r = self.decode_inner(rec, threads);
        if r.is_err() {
            self.have_prev = false; // resume only at the next keyframe
            return r;
        }
        std::mem::swap(&mut self.prev, &mut self.cur);
        self.have_prev = true;
        out.copy_from_slice(&self.prev);
        Ok(())
    }

    fn decode_inner(&mut self, rec: &[u8], threads: usize) -> Result<()> {
        let g = self.g.ok_or(Error("decoder not opened"))?;
        let fh = frame_header(rec).ok_or(Error("bad frame record header"))?;
        if fh.payload as usize != rec.len() - FRAME_HEADER_SIZE {
            return Err(Error("frame record length mismatch"));
        }
        let key = fh.key;
        let ns = usize::from(rec[13]);
        if ns < 1 || ns > g.th {
            return Err(Error("bad slice count"));
        }
        if rd16(&rec[14..]) != 0 {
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
        let mut r = Reader::new(pay);
        let nvec = usize::from(r.u8()?);
        if key && nvec != 0 {
            return Err(Error("keyframe carries vectors"));
        }
        let mut vecs = Vec::with_capacity(nvec);
        for _ in 0..nvec {
            let dx = i32::from(r.u16()? as i16);
            let dy = i32::from(r.u16()? as i16);
            vecs.push(Mv { dx, dy });
        }
        let bm = r.take(NCTX.div_ceil(8))?;
        if key {
            self.acc.fill(0);
            self.lut_adaptive = [false; NCTX];
        }
        for c in 0..NCTX {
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
        if bm[(NCTX - 1) >> 3] >> ((NCTX - 1) % 8 + 1) != 0 {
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

        // Each slice owns a contiguous band of rows of the output frame.
        let row_bytes = g.w * g.c;
        let mut chunks = Vec::with_capacity(ns);
        let mut rest: &mut [u8] = &mut self.cur;
        for s in 0..ns {
            let ya = slice_row(s, ns, g.th) * g.t;
            let yb = (slice_row(s + 1, ns, g.th) * g.t).min(g.h);
            let (a, b) = rest.split_at_mut((yb - ya) * row_bytes);
            chunks.push((ya, a, streams[s]));
            rest = b;
        }
        let prev: &[u8] = &self.prev;
        let luts: &[Vec<u32>] = &self.luts;
        let results = par_map(chunks, threads, |s, (ybase, dst, data)| {
            decode_slice(&g, key, &vecs, luts, prev, dst, ybase, data, s, ns)
        });
        let mut hist = vec![0u32; NCTX * 256];
        for res in results {
            for (a, b) in hist.iter_mut().zip(res?) {
                *a += b;
            }
        }
        for c in 0..NCTX {
            let h = &hist[c * 256..c * 256 + 256];
            if h.iter().any(|&v| v != 0) {
                history_add(&mut self.acc[c * 256..c * 256 + 256], h);
                self.lut_adaptive[c] = false;
            }
        }
        Ok(())
    }
}

#[allow(clippy::too_many_arguments)]
fn decode_slice(
    g: &Geo,
    key: bool,
    vecs: &[Mv],
    luts: &[Vec<u32>],
    prev: &[u8],
    dst: &mut [u8],
    ybase: usize,
    data: &[u8],
    s: usize,
    ns: usize,
) -> Result<Vec<u32>> {
    let (ch, t) = (g.c, g.t);
    let tt = t * t;
    let mut io = DecIo::new(data, luts)?;
    let mut cp = vec![0u8; 4 * tt];
    let mut rp = vec![0u8; 4 * tt];
    let mut zp = vec![0u8; 4 * tt];
    let mut err = vec![0u8; 12 * tt];
    let mut idx = vec![0u8; tt];
    let mut palc = [[0u8; 4]; MAX_PALETTE];
    let mut prevmode = SKIP;
    for ty in slice_row(s, ns, g.th)..slice_row(s + 1, ns, g.th) {
        for tx in 0..g.tw {
            let (x0, y0) = (tx * t, ty * t);
            let (tw, th) = g.tile_dims(tx, ty);
            let mode = io.code(C_MODE + prevmode, 0)? as usize;
            if mode >= NMODES {
                return Err(Error("bad tile mode"));
            }
            if key && (mode == SKIP || mode == MOVE || mode == MIX) {
                return Err(Error("inter tile in keyframe"));
            }
            prevmode = mode;
            let mut v = Mv { dx: 0, dy: 0 };
            if mode == MOVE || mode == MIX {
                let vi = io.code(C_MV, 0)? as usize;
                v = *vecs.get(vi).ok_or(Error("vector index out of range"))?;
                if !ref_in_bounds(g, x0, y0, tw, th, v) {
                    return Err(Error("vector points outside frame"));
                }
            }
            match mode {
                SKIP | MOVE => copy_block(g, dst, ybase, prev, x0, y0, tw, th, v),
                SOLID => {
                    let mut col = [0u8; 4];
                    for (c, b) in col.iter_mut().enumerate().take(ch) {
                        *b = io.code(C_SOLID + c, 0)? as u8;
                    }
                    for y in 0..th {
                        let o = ((y0 + y - ybase) * g.w + x0) * ch;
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
                        for (c, b) in e.iter_mut().enumerate().take(ch) {
                            *b = io.code(C_PALC + c, 0)? as u8;
                        }
                    }
                    pal_tile(&mut io, &mut idx, tw, th, np)?;
                    for y in 0..th {
                        let o = ((y0 + y - ybase) * g.w + x0) * ch;
                        for (x, q) in dst[o..o + tw * ch].chunks_exact_mut(ch).enumerate() {
                            q.copy_from_slice(&palc[usize::from(idx[y * tw + x])][..ch]);
                        }
                    }
                }
                INTRA => {
                    intra_tile(&mut io, &mut cp, tt, tw, th, ch)?;
                    store_planes(g, dst, ybase, x0, y0, tw, th, &cp, tt);
                }
                _ => {
                    // MIX
                    let rx = (x0 as i64 + i64::from(v.dx)) as usize;
                    let ry = (y0 as i64 + i64::from(v.dy)) as usize;
                    load_planes(g, prev, rx, ry, tw, th, &mut rp, tt);
                    let nz = v.dx != 0 || v.dy != 0;
                    if nz {
                        load_planes(g, prev, x0, y0, tw, th, &mut zp, tt);
                    }
                    mix_tile(&mut io, &mut cp, &rp, if nz { Some(&zp) } else { None }, tt, &mut err, tw, th, ch)?;
                    store_planes(g, dst, ybase, x0, y0, tw, th, &cp, tt);
                }
            }
        }
    }
    io.finish()?;
    Ok(io.hist)
}

/// Decode a whole in-memory stream. On error, `frames` holds the frames decoded before it.
pub fn decode_all(d: &[u8], threads: usize, frames: &mut Vec<Vec<u8>>) -> Result<()> {
    frames.clear();
    let mut dec = Decoder::new();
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
