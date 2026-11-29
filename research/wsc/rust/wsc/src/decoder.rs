//! WSC decoder for bitstream v1 and v2. All input is hostile: every length/index/vector is
//! validated, failures are returned as `Err` (never a panic), and a failed frame invalidates the
//! references (decoding resumes at the next keyframe).

use std::sync::Arc;

use crate::common::*;
use crate::region::{RegionAu, RegionDecoder, RegionRect};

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
    /// reference frames as banded storage shared with the pool jobs; the current frame is built
    /// from the bands the jobs return and becomes `prev` without a copy
    prev: Arc<Bands>,
    cur: Bands,
    ltr: Arc<Bands>,
    spare: Vec<Vec<u8>>,
    luts: Arc<Vec<Vec<u32>>>,
    pool: Option<(usize, Pool)>,
    acc: Vec<u32>,
    lut_adaptive: [bool; NCTX_MAX],
    slices: Vec<DecSlice>,
    /// Reference path (single thread) for differential testing against the threaded path.
    pub reference: bool,
    /// v3: platform decoder for region sub-streams (None: regions are filled with grey).
    region_dec: Option<Box<dyn RegionDecoder>>,
    prev_mask: Vec<u8>,
    ltr_mask: Vec<u8>,
    prev_regions: Vec<RegionRect>,
    last_regions: Vec<(RegionRect, RegionAu)>,
    region_errors: u32,
    /// per slot: an AU failed; the slot is frozen (not decoded) until its next IDR
    region_broken: [bool; 8],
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

/// Per-frame decode inputs shared (read-only) by the slice jobs on the pool.
struct Shared {
    g: Geo,
    v2: bool,
    key: bool,
    near: i32,
    vecs_v1: Vec<Mv>,
    luts: Arc<Vec<Vec<u32>>>,
    prev: Arc<Bands>,
    ltr: Option<Arc<Bands>>,
    cur_mask: Vec<u8>,
    prev_mask: Vec<u8>,
    ltr_mask: Vec<u8>,
    rec: Arc<Vec<u8>>,
}

impl Decoder {
    pub fn new() -> Self {
        Decoder {
            info: StreamInfo::default(),
            g: None,
            have_prev: false,
            ltr_valid: false,
            prev: Arc::new(Bands::default()),
            cur: Bands::default(),
            ltr: Arc::new(Bands::default()),
            spare: Vec::new(),
            luts: Arc::new(vec![Vec::new(); NCTX_MAX]),
            pool: None,
            acc: vec![0; NCTX_MAX * 256],
            lut_adaptive: [false; NCTX_MAX],
            slices: Vec::new(),
            reference: false,
            region_dec: None,
            prev_mask: Vec::new(),
            ltr_mask: Vec::new(),
            prev_regions: Vec::new(),
            last_regions: Vec::new(),
            region_errors: 0,
            region_broken: [false; 8],
        }
    }

    /// v3: decode region sub-streams with this platform decoder and composite them.
    pub fn set_region_decoder(&mut self, d: Box<dyn RegionDecoder>) {
        self.region_dec = Some(d);
    }

    /// v3: the regions of the last decoded frame (rect + access unit), e.g. for an application
    /// that decodes them through its own video pipeline and composites them itself.
    pub fn last_regions(&self) -> &[(RegionRect, RegionAu)] {
        &self.last_regions
    }

    /// v3: region AUs not shown so far: failed, or skipped because their slot is latched after a
    /// failure until its next IDR (shown frozen or grey; the WSC part is unaffected).
    pub fn region_errors(&self) -> u32 {
        self.region_errors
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
        if !(1..=3).contains(&version) {
            return Err(Error("unsupported WSC version"));
        }
        if usize::from(rd16(&d[6..])) != HEADER_SIZE {
            return Err(Error("bad header size"));
        }
        let flags = rd16(&d[18..]);
        let near = if version >= 2 { u32::from(flags >> 8) } else { 0 };
        let low_ok = match version {
            1 => flags == 0,
            2 => flags & 0xff == 0,
            _ => flags & 0xfe == 0, // v3: bit 0 = exact only outside video regions
        };
        if !low_ok || near > MAX_NEAR {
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
        self.prev = Arc::new(Bands::blank(&Geo::new(&s)));
        self.cur = Bands::default();
        self.ltr = Arc::new(Bands::default());
        Ok(())
    }

    pub fn info(&self) -> &StreamInfo {
        &self.info
    }

    /// Forget the references (after seeking); the next frame must be a keyframe.
    pub fn reset(&mut self) {
        self.have_prev = false;
        self.ltr_valid = false;
        self.prev_regions.clear();
        self.region_broken = [false; 8];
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
                self.prev_regions.clear();
                Err(e)
            }
            Ok((ltr_save, cur_mask)) => {
                self.composite_regions();
                let old = std::mem::replace(&mut self.prev_mask, cur_mask);
                if ltr_save {
                    self.ltr_mask = old;
                }
                self.prev_regions = self.last_regions.iter().map(|(r, _)| *r).collect();
                let cur = Arc::new(std::mem::take(&mut self.cur));
                cur.copy_to(out);
                let old = std::mem::replace(&mut self.prev, cur);
                let retired = if ltr_save {
                    self.ltr_valid = true; // LTR := the frame this one referenced
                    std::mem::replace(&mut self.ltr, old)
                } else {
                    old
                };
                if let Ok(b) = Arc::try_unwrap(retired) {
                    self.spare.extend(b.bands); // reuse band buffers next frame
                }
                self.have_prev = true;
                Ok(())
            }
        }
    }

    fn decode_inner(&mut self, rec: &[u8], threads: usize) -> Result<(bool, Vec<u8>)> {
        let g = self.g.ok_or(Error("decoder not opened"))?;
        let v2 = self.info.version >= 2;
        let v3 = self.info.version >= 3;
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
            self.ltr_mask.clear();
        }
        let mut r = Reader::new(pay);
        // v3: region record (rects + platform-codec access units) before everything else
        self.last_regions.clear();
        if v3 {
            let n = usize::from(r.u8()?);
            if n > 8 {
                return Err(Error("too many regions"));
            }
            for _ in 0..n {
                let slot = r.u8()?;
                let rr = RegionRect { slot, x: r.u16()?, y: r.u16()?, w: r.u16()?, h: r.u16()? };
                let flags = r.u8()?;
                if slot >= 8 || flags > 1 || rr.w == 0 || rr.h == 0 {
                    return Err(Error("bad region"));
                }
                if usize::from(rr.x) + usize::from(rr.w) > g.tw || usize::from(rr.y) + usize::from(rr.h) > g.th {
                    return Err(Error("region outside the frame"));
                }
                let (_, _, pw, ph) = rect_pixels(&g, &rr);
                if pw % 2 != 0 || ph % 2 != 0 {
                    return Err(Error("region pixel size must be even"));
                }
                let idr = flags & 1 != 0;
                // a region must start with a random access point: on keyframes, when new, or resized
                let continues = self.prev_regions.contains(&rr);
                if !idr && (key || !continues) {
                    return Err(Error("region without IDR where one is required"));
                }
                let mut params = Vec::new();
                if idr {
                    let np = usize::from(r.u8()?);
                    if np == 0 || np > 8 {
                        return Err(Error("bad region parameter sets"));
                    }
                    for _ in 0..np {
                        let l = usize::from(r.u16()?);
                        params.push(r.take(l)?.to_vec());
                    }
                }
                let l = r.u32()? as usize;
                let data = r.take(l)?.to_vec();
                for (o, _) in &self.last_regions {
                    let ov = rr.x < o.x + o.w && o.x < rr.x + rr.w && rr.y < o.y + o.h && o.y < rr.y + rr.h;
                    if ov || o.slot == rr.slot {
                        return Err(Error("overlapping or duplicate regions"));
                    }
                }
                self.last_regions.push((rr, RegionAu { idr, params, data }));
            }
        }
        let rects: Vec<RegionRect> = self.last_regions.iter().map(|(r, _)| *r).collect();
        let cur_mask = rects_mask(&g, &rects);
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
        let luts = Arc::make_mut(&mut self.luts); // unique: last frame's jobs are done
        for c in 0..nctx {
            if (bm[c >> 3] >> (c & 7)) & 1 != 0 {
                read_table(&mut r, &mut luts[c])?;
                self.lut_adaptive[c] = false;
            } else if !self.lut_adaptive[c] {
                let t = build_adaptive(&self.acc[c * 256..c * 256 + 256]);
                if t.present {
                    table_to_lut(&t, &mut luts[c]);
                } else {
                    luts[c].clear();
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
        let mut ranges = Vec::with_capacity(ns);
        for &z in &ssz {
            let at = FRAME_HEADER_SIZE + r.pos();
            r.take(z)?;
            ranges.push(at..at + z);
        }

        // Slices decode on the pool: each job owns its slice state and the band it writes, and
        // shares the references (Arc). One copy of the (compressed) record is made for them.
        if self.slices.len() < ns {
            self.slices.resize_with(ns, DecSlice::default);
        }
        if threads > 1 && self.pool.as_ref().is_none_or(|p| p.0 != threads) {
            self.pool = Some((threads, Pool::new(threads)));
        }
        let row_bytes = g.w * g.c;
        let mut starts = Vec::with_capacity(ns);
        let mut items = Vec::with_capacity(ns);
        let states: Vec<DecSlice> = self.slices.drain(..ns).collect();
        for (s, (st, range)) in states.into_iter().zip(ranges).enumerate() {
            let ya = slice_row(s, ns, g.th) * g.t;
            let yb = (slice_row(s + 1, ns, g.th) * g.t).min(g.h);
            let mut band = self.spare.pop().unwrap_or_default();
            band.resize((yb - ya) * row_bytes, 0);
            starts.push(ya);
            items.push((st, band, ya, range));
        }
        let sh = Arc::new(Shared {
            g,
            v2,
            key,
            near: self.info.near_delta as i32,
            vecs_v1: vecs,
            luts: self.luts.clone(),
            prev: self.prev.clone(),
            ltr: if self.ltr_valid && !key { Some(self.ltr.clone()) } else { None },
            cur_mask: cur_mask.clone(),
            prev_mask: if key { Vec::new() } else { self.prev_mask.clone() },
            ltr_mask: if key { Vec::new() } else { self.ltr_mask.clone() },
            rec: Arc::new(rec.to_vec()),
        });
        let pool = if threads > 1 { self.pool.as_ref().map(|p| &p.1) } else { None };
        let results = pmap(pool, items, move |s, (mut st, mut band, ya, range)| {
            let r = decode_slice(&sh, &mut st, &mut band, ya, &sh.rec[range], s, ns);
            (st, band, r)
        });
        let mut first_err = None;
        let mut bands = Vec::with_capacity(ns);
        let mut back = Vec::with_capacity(ns);
        for (st, band, r) in results {
            back.push(st);
            bands.push(band);
            if let (Err(e), None) = (r, &first_err) {
                first_err = Some(e);
            }
        }
        back.append(&mut self.slices);
        self.slices = back;
        if let Some(e) = first_err {
            self.spare.extend(bands);
            return Err(e);
        }
        self.cur = Bands::from_bands(bands, &starts, row_bytes);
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
        Ok((ltr_save, cur_mask))
    }

    /// Fill region pixels from the platform decoder (or grey). Region pixels are never used as
    /// a WSC reference, so the WSC part is exact whatever happens here.
    /// Decode and composite the regions. Error containment: a failed AU latches its slot; until
    /// the slot's next IDR it is not decoded (a P-frame chain after a bad AU would only spread the
    /// damage) and shows its last good pixels (grey if the region is new). WSC pixels never depend
    /// on region pixels, so text stays exact either way.
    fn composite_regions(&mut self) {
        let Some(g) = self.g else { return };
        let mut buf = Vec::new();
        for (r, au) in &self.last_regions {
            let (x0, y0, w, h) = rect_pixels(&g, r);
            let slot = usize::from(r.slot);
            buf.clear();
            buf.resize(w * h * g.c, 128);
            if au.idr {
                self.region_broken[slot] = false;
            }
            let ok = !self.region_broken[slot]
                && match self.region_dec.as_mut() {
                    Some(d) => d.decode(slot, w, h, g.c, au, &mut buf).is_ok(),
                    None => false,
                };
            if !ok && self.region_dec.is_some() {
                self.region_errors += 1;
                self.region_broken[slot] = true;
                // continuing region (same rect, no IDR): freeze on the previous frame's pixels
                if !au.idr && self.prev_regions.contains(r) && self.prev.bands.iter().map(Vec::len).sum::<usize>() > 0 {
                    for y in 0..h {
                        buf[y * w * g.c..(y + 1) * w * g.c]
                            .copy_from_slice(&self.prev.row(y0 + y)[x0 * g.c..(x0 + w) * g.c]);
                    }
                } else {
                    buf.fill(128);
                }
            } else if !ok {
                buf.fill(128);
            }
            for y in 0..h {
                self.cur.row_mut(y0 + y)[x0 * g.c..(x0 + w) * g.c]
                    .copy_from_slice(&buf[y * w * g.c..(y + 1) * w * g.c]);
            }
        }
    }
}

/// Copy `tw x th` pixels into `dst` (band starting at row `ya`) from a banded reference frame.
#[allow(clippy::too_many_arguments)]
fn copy_from(g: &Geo, dst: &mut [u8], ya: usize, src: &Bands, x0: usize, y0: usize, tw: usize, th: usize, v: Mv) {
    let c = g.c;
    let sx = (x0 as i64 + i64::from(v.dx)) as usize;
    for y in 0..th {
        let sy = ((y0 + y) as i64 + i64::from(v.dy)) as usize;
        let d = ((y0 + y - ya) * g.w + x0) * c;
        dst[d..d + tw * c].copy_from_slice(&src.row(sy)[sx * c..(sx + tw) * c]);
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
    sh: &Shared,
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
    sh: &Shared,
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
    let mut io = DecIo::new(data, &sh.luts, hist)?;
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
            let ti = ty * g.tw + tx;
            if mask_at(&sh.cur_mask, ti) {
                continue; // region tile: filled by the region sub-stream after the slices
            }
            let in_prev_region = mask_at(&sh.prev_mask, ti);
            let (x0, y0) = (tx * t, ty * t);
            let (tw, th) = g.tile_dims(tx, ty);
            let mode = io.code(mode_ctx(prevmode), 0)? as usize;
            if mode >= nmodes {
                return Err(Error("bad tile mode"));
            }
            if key && mode == SKIP {
                return Err(Error("inter tile in keyframe"));
            }
            if mode == SKIP && in_prev_region {
                return Err(Error("skip of a region tile"));
            }
            prevmode = mode;
            let mut v = (Mv { dx: 0, dy: 0 }, REF_PREV);
            if mode == MOVE || mode == MIX {
                let vi = io.code(C_MV, 0)? as usize;
                v = *st.vlist.get(vi).ok_or(Error("vector index out of range"))?;
                let (rx, ry) = (x0 as i64 + i64::from(v.0.dx), y0 as i64 + i64::from(v.0.dy));
                let ok = match v.1 {
                    REF_CUR => ibc_valid(g, ya, x0, y0, tw, th, v.0) && !mask_overlaps(g, &sh.cur_mask, rx, ry, tw, th),
                    REF_LTR => {
                        !key && ref_in_bounds(g, x0, y0, tw, th, v.0) && !mask_overlaps(g, &sh.ltr_mask, rx, ry, tw, th)
                    }
                    _ => {
                        !key && ref_in_bounds(g, x0, y0, tw, th, v.0)
                            && !mask_overlaps(g, &sh.prev_mask, rx, ry, tw, th)
                    }
                };
                if !ok {
                    return Err(Error("vector points outside the allowed area"));
                }
            }
            let empty = Bands::default();
            let refbuf: &Bands = match v.1 {
                REF_LTR => sh.ltr.as_deref().unwrap_or(&empty),
                _ => &sh.prev, // (REF_CUR reads dst itself)
            };
            match mode {
                SKIP => copy_from(g, dst, ya, &sh.prev, x0, y0, tw, th, Mv { dx: 0, dy: 0 }),
                MOVE => {
                    if v.1 == REF_CUR {
                        copy_within_band(g, dst, ya, x0, y0, tw, th, v.0);
                    } else {
                        copy_from(g, dst, ya, refbuf, x0, y0, tw, th, v.0);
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
                        load_planes_rows(g, refbuf, rx, ry, tw, th, &mut st.rp, tt);
                    }
                    let with_zero = !key && !in_prev_region && (v.0.dx != 0 || v.0.dy != 0 || v.1 != REF_PREV);
                    if with_zero {
                        load_planes_rows(g, &sh.prev, x0, y0, tw, th, &mut st.zp, tt);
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
