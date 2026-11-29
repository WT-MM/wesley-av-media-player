//! WSC encoder (bit-exact with the C++ reference encoder).

use std::collections::BTreeMap;
use std::time::Instant;

use crate::common::*;

/// Encoder options. `threads` never changes the output. The v2-only switches exist so each
/// technique can be measured on its own; they are ignored for version 1 streams.
#[derive(Debug, Clone, Copy)]
pub struct EncoderConfig {
    pub slices: u32,
    pub threads: u32,
    pub palette_max: u32,
    pub motion_search: bool,
    /// v2: intra block copy (vectors into the already-decoded part of the current frame).
    pub ibc: bool,
    /// v2: long-term reference frame (scene change keeps the outgoing frame).
    pub ltr: bool,
    /// v2: BLEND tiles (two colours + alpha) for anti-aliased text.
    pub blend: bool,
    /// v2: per-slice colour cache hits for palette/BLEND colours.
    pub ccache: bool,
    /// v2: skip palette/BLEND/most MIX trials on natural (high-colour) tiles.
    pub fast_natural: bool,
    /// v2: use the vectorisable encoder kernels (output identical; off = generic scalar kernels).
    pub fast_kernels: bool,
    /// v2: MIX vectors tried per tile (2 = zero vector and best motion guess; 1 = one of them).
    pub mix_candidates: u32,
    /// v3: emit each frame's record one frame late, so the platform region encode overlaps the
    /// next frame instead of the frame's own deadline. Same bytes as synchronous mode (except
    /// after a codec failure); `finish` emits the last frame. Off by default.
    pub async_regions: bool,
}
impl EncoderConfig {
    /// Low-power profile: fewer mode trials (no intra block copy, long-term reference or BLEND,
    /// one MIX candidate). Pair with 32 px tiles (`StreamInfo::tile_log2 = 5`).
    pub fn low_power(self) -> Self {
        EncoderConfig { ibc: false, ltr: false, blend: false, mix_candidates: 1, ..self }
    }
}

impl Default for EncoderConfig {
    fn default() -> Self {
        EncoderConfig {
            slices: 16,
            threads: 1,
            palette_max: 254,
            motion_search: true,
            ibc: true,
            ltr: true,
            blend: true,
            ccache: true,
            fast_natural: true,
            fast_kernels: true,
            async_regions: false,
            mix_candidates: 2,
        }
    }
}

/// Per-frame statistics (diagnostics only).
#[derive(Debug, Clone, Copy, Default)]
pub struct FrameStats {
    /// Tiles per mode: skip, move, solid, palette, intra, mix.
    pub tiles: [u32; 6],
    pub bytes: u32,
    /// Entropy-coded bytes by group: side, solid, palette, intra, mix.
    pub coded: [f64; 5],
    pub table_bytes: u32,
    /// change detection, motion search, tile modelling, tables, rANS+assembly.
    pub seconds: [f64; 5],
    pub key: bool,
    /// v2 diagnostics: tiles per v2 mode (skip, move, solid, pal, intra, mix, blend, near) and
    /// MOVE/MIX vector uses per reference (previous frame, long-term reference, current frame).
    pub modes_v2: [u32; 8],
    pub ref_uses: [u32; 3],
    pub ltr_saved: bool,
    /// v3: number of regions and bytes of the region record (HEVC sub-stream) in this frame.
    pub regions: u32,
    pub region_bytes: u32,
}

struct SliceOut {
    syms: Vec<u16>,
    hist: Vec<u32>,
    modes: [u32; NMODES],
}

/// Public encoder: dispatches to the frozen v1 encoder or the v2 encoder by `StreamInfo::version`.
pub struct Encoder {
    info: StreamInfo,
    inner: Inner,
}
enum Inner {
    V1(Box<EncV1>),
    V2(Box<crate::encoder_v2::EncV2>),
}

impl Encoder {
    pub fn new(info: StreamInfo, cfg: EncoderConfig) -> Result<Self> {
        if !info.valid() {
            return Err(Error("invalid stream parameters"));
        }
        let cfg = EncoderConfig {
            slices: cfg.slices.clamp(1, 255),
            threads: cfg.threads.clamp(1, 256),
            palette_max: cfg.palette_max.clamp(2, MAX_PALETTE as u32),
            ..cfg
        };
        let inner = if info.version == 1 {
            Inner::V1(Box::new(EncV1::new(info, cfg)))
        } else {
            Inner::V2(Box::new(crate::encoder_v2::EncV2::new(info, cfg)))
        };
        Ok(Encoder { info, inner })
    }

    pub fn info(&self) -> &StreamInfo {
        &self.info
    }

    /// The 32-byte file header (write it before the first frame).
    pub fn header(&self) -> Vec<u8> {
        let s = &self.info;
        let mut o = FILE_MAGIC.to_vec();
        put16(&mut o, s.version);
        put16(&mut o, HEADER_SIZE as u16);
        put32(&mut o, s.width);
        put32(&mut o, s.height);
        o.push(s.channels as u8);
        o.push(s.tile_log2 as u8);
        // flags: v2/v3 near-lossless delta in the high byte; v3 bit 0 = "exact outside video
        // regions" (set when regions may occur), else the stream is exact everywhere it is lossless
        put16(&mut o, if s.version >= 2 { (s.near_delta as u16) << 8 | u16::from(s.version == 3) } else { 0 });
        put32(&mut o, s.fps_num);
        put32(&mut o, s.fps_den);
        put32(&mut o, s.keyint);
        o
    }

    /// Encode one frame (`width*height*channels` bytes) and append its record to `out`.
    pub fn encode(&mut self, pixels: &[u8], out: &mut Vec<u8>, force_key: bool) -> Result<FrameStats> {
        if pixels.len() != self.info.frame_bytes() {
            return Err(Error("frame has the wrong size"));
        }
        match &mut self.inner {
            Inner::V1(e) => e.encode(pixels, out, force_key),
            Inner::V2(e) => e.encode(pixels, out, force_key),
        }
    }

    /// Streaming, zero-copy form of [`Encoder::encode`]: the frame is moved in and (for v2)
    /// becomes the next reference without a copy. Returns a retired buffer of the same size, when
    /// one is free, so the caller can capture the next frame into it.
    pub fn encode_owned(
        &mut self,
        frame: Vec<u8>,
        out: &mut Vec<u8>,
        force_key: bool,
    ) -> Result<(FrameStats, Option<Vec<u8>>)> {
        if frame.len() != self.info.frame_bytes() {
            return Err(Error("frame has the wrong size"));
        }
        match &mut self.inner {
            Inner::V1(e) => {
                let st = e.encode(&frame, out, force_key)?;
                Ok((st, Some(frame)))
            }
            Inner::V2(e) => e.encode_owned(frame, out, force_key),
        }
    }

    /// v3 only: install the platform codec for natural-content regions. Without one, a v3
    /// stream simply carries no regions (pure WSC).
    pub fn set_region_encoder(&mut self, codec: Box<dyn crate::region::RegionEncoder>) -> Result<()> {
        if self.info.version < 3 || !self.info.width.is_multiple_of(2) || !self.info.height.is_multiple_of(2) {
            return Err(Error("region codecs need a v3 stream with even width and height"));
        }
        match &mut self.inner {
            Inner::V2(e) => {
                e.set_region_encoder(codec);
                Ok(())
            }
            Inner::V1(_) => Err(Error("v1 has no regions")),
        }
    }

    /// Seek index + trailer; append after the last frame.
    pub fn finish(&mut self) -> Vec<u8> {
        match &mut self.inner {
            Inner::V1(e) => e.finish(),
            Inner::V2(e) => e.finish(),
        }
    }
}

/// Frozen v1 encoder: byte-identical to the C++ reference (tests/cross_cpp.rs).
pub(crate) struct EncV1 {
    info: StreamInfo,
    cfg: EncoderConfig,
    g: Geo,
    prev: Vec<u8>,
    have_prev: bool,
    frame_no: u32,
    since_key: u32,
    pos: u64,
    index: Vec<u64>,
    acc: Vec<u32>,
}

/// Per-frame analysis shared (read-only) by all slices.
struct Frame<'a> {
    g: Geo,
    cfg: EncoderConfig,
    cur: &'a [u8],
    prev: &'a [u8],
    key: bool,
    changed: Vec<u8>,
    hits: Vec<[i16; 2]>,
    vecs: Vec<Mv>,
}

impl EncV1 {
    fn new(info: StreamInfo, cfg: EncoderConfig) -> Self {
        EncV1 {
            info,
            cfg,
            g: Geo::new(&info),
            prev: Vec::new(),
            have_prev: false,
            frame_no: 0,
            since_key: 0,
            pos: HEADER_SIZE as u64,
            index: Vec::new(),
            acc: vec![0; NCTX * 256],
        }
    }

    fn encode(&mut self, pixels: &[u8], out: &mut Vec<u8>, force_key: bool) -> Result<FrameStats> {
        let g = self.g;
        let key = force_key || !self.have_prev || (self.info.keyint != 0 && self.since_key >= self.info.keyint);
        let ns = (self.cfg.slices as usize).min(g.th);
        let threads = self.cfg.threads as usize;
        let ntiles = g.tw * g.th;
        let mut tsec = [0f64; 5];
        let mut t0 = Instant::now();
        let mut lap = |k: usize, t0: &mut Instant| {
            let t = Instant::now();
            tsec[k] += (t - *t0).as_secs_f64();
            *t0 = t;
        };
        let mut fr = Frame {
            g,
            cfg: self.cfg,
            cur: pixels,
            prev: &self.prev,
            key,
            changed: vec![1; ntiles],
            hits: vec![[-1, -1]; ntiles],
            vecs: Vec::new(),
        };
        if !key {
            let prev = fr.prev;
            let rows = par_map((0..g.th).collect(), threads, |_, ty| {
                (0..g.tw)
                    .map(|tx| {
                        let (tw, th) = g.tile_dims(tx, ty);
                        u8::from(!block_eq(&g, pixels, prev, tx * g.t, ty * g.t, tw, th, Mv { dx: 0, dy: 0 }))
                    })
                    .collect::<Vec<u8>>()
            });
            fr.changed = rows.concat();
            lap(0, &mut t0);
            search(&mut fr, threads);
            lap(1, &mut t0);
        }
        let fref = &fr;
        let slices: Vec<SliceOut> = par_map((0..ns).collect(), threads, |_, s| model_slice(fref, s, ns));
        lap(2, &mut t0);

        let mut hist = vec![0u32; NCTX * 256];
        for s in &slices {
            for (a, &b) in hist.iter_mut().zip(&s.hist) {
                *a += b;
            }
        }
        if key {
            self.acc.fill(0);
        }
        let mut tabs = vec![Table::default(); NCTX];
        let mut newtab = [false; NCTX];
        let mut fresh_bytes = Vec::new();
        let bits = |h: &[u32], t: &Table| -> i64 {
            (0..256)
                .filter(|&v| h[v] != 0)
                .map(|v| i64::from(h[v]) * (i64::from(PROB_BITS) * 256 - lg256(u32::from(t.freq[v]))))
                .sum()
        };
        for c in 0..NCTX {
            let h = &hist[c * 256..c * 256 + 256];
            let fresh = build_table(h);
            if !fresh.present {
                continue;
            }
            let adapt = build_adaptive(&self.acc[c * 256..c * 256 + 256]);
            let usable = adapt.present && (0..256).all(|v| h[v] == 0 || adapt.freq[v] != 0);
            fresh_bytes.clear();
            write_table(&mut fresh_bytes, &fresh);
            if !usable || bits(h, &adapt) > bits(h, &fresh) + fresh_bytes.len() as i64 * 8 * 256 {
                tabs[c] = fresh;
                newtab[c] = true;
            } else {
                tabs[c] = adapt;
            }
        }
        for c in 0..NCTX {
            history_add(&mut self.acc[c * 256..c * 256 + 256], &hist[c * 256..c * 256 + 256]);
        }
        lap(3, &mut t0);
        let tref = &tabs;
        let streams: Vec<Vec<u8>> = par_map(slices.iter().collect(), threads, |_, s| {
            let mut o = Vec::new();
            rans_encode(&s.syms, tref, &mut o);
            o
        });

        let mut pay = Vec::new();
        pay.push(fr.vecs.len() as u8);
        for v in &fr.vecs {
            put16(&mut pay, v.dx as i16 as u16);
            put16(&mut pay, v.dy as i16 as u16);
        }
        let mut bm = [0u8; NCTX.div_ceil(8)];
        for c in 0..NCTX {
            if newtab[c] {
                bm[c >> 3] |= 1 << (c & 7);
            }
        }
        pay.extend_from_slice(&bm);
        let tab0 = pay.len();
        for c in 0..NCTX {
            if newtab[c] {
                write_table(&mut pay, &tabs[c]);
            }
        }
        let table_bytes = (pay.len() - tab0) as u32;
        for s in &streams {
            putv(&mut pay, s.len() as u32);
        }
        for s in &streams {
            pay.extend_from_slice(s);
        }

        let start = out.len();
        out.extend_from_slice(FRAME_MAGIC);
        put32(out, pay.len() as u32);
        put32(out, self.frame_no);
        out.push(if key { 0 } else { 1 });
        out.push(ns as u8);
        put16(out, 0);
        put32(out, crc32(&pay));
        out.extend_from_slice(&pay);

        let mut st = FrameStats { key, table_bytes, ..Default::default() };
        for c in 0..NCTX {
            let grp = if c < C_SOLID {
                0
            } else if c < C_PALN {
                1
            } else if c < C_INTRA {
                2
            } else if c < C_INTER {
                3
            } else {
                4
            };
            for v in 0..256 {
                let h = hist[c * 256 + v];
                if h != 0 {
                    st.coded[grp] += f64::from(h) * (f64::from(PROB_SCALE) / f64::from(tabs[c].freq[v])).log2() / 8.0;
                }
            }
        }
        st.bytes = (out.len() - start) as u32;
        for s in &slices {
            for m in 0..NMODES {
                st.tiles[m] += s.modes[m];
            }
        }
        lap(4, &mut t0);
        st.seconds = tsec;
        self.index.push(self.pos | if key { 1 << 63 } else { 0 });
        self.pos += u64::from(st.bytes);
        self.prev.clear();
        self.prev.extend_from_slice(pixels);
        self.have_prev = true;
        self.since_key = if key { 1 } else { self.since_key + 1 };
        self.frame_no += 1;
        Ok(st)
    }

    fn finish(&self) -> Vec<u8> {
        let mut o = INDEX_MAGIC.to_vec();
        put32(&mut o, self.index.len() as u32);
        let mut ent = Vec::with_capacity(self.index.len() * 8);
        for &e in &self.index {
            put64(&mut ent, e);
        }
        o.extend_from_slice(&ent);
        put32(&mut o, crc32(&ent));
        o.extend_from_slice(END_MAGIC);
        put32(&mut o, 0);
        put64(&mut o, self.pos);
        o
    }
}

#[inline(always)]
fn pix(g: &Geo, f: &[u8], x: usize, y: usize) -> u32 {
    let o = (y * g.w + x) * g.c;
    let v = u32::from(f[o]) | u32::from(f[o + 1]) << 8 | u32::from(f[o + 2]) << 16;
    if g.c == 4 {
        v | u32::from(f[o + 3]) << 24
    } else {
        v
    }
}

/// Hash-anchor block matching (see DESIGN.md §3.2). Fills `vecs` and per-tile `hits`.
fn search(fr: &mut Frame<'_>, threads: usize) {
    const L: usize = 32;
    const S: usize = 8;
    const B: u64 = 0x100_0000_01B3; // FNV-64 prime (same as C++ 0x100000001B3)
    let g = fr.g;
    fr.vecs = vec![Mv { dx: 0, dy: 0 }];
    let nchanged: u32 = fr.changed.iter().map(|&c| u32::from(c)).sum();
    if !fr.cfg.motion_search || nchanged < 4 || g.w < L {
        return;
    }
    let anchor = |h: u64| h.wrapping_mul(0xD6E8_FEB8_6659_FD93) >> 61 == 0;
    let flat = |f: &[u8], x: usize, y: usize| {
        let p0 = pix(&g, f, x, y);
        (1..L).all(|i| pix(&g, f, x + i, y) == p0)
    };
    let mut bl = 1u64;
    for _ in 0..L - 1 {
        bl = bl.wrapping_mul(B);
    }
    let entries = g.h.div_ceil(S) * (g.w - L + 1) / 6 + 64;
    let mut cap = 1usize;
    while cap < entries * 2 {
        cap <<= 1;
    }
    let mut keys = vec![0u64; cap];
    let mut wh = vec![0u32; cap];
    let mut used = 0usize;
    let slot = |h: u64| (h.wrapping_mul(0x9E37_79B9_7F4A_7C15) >> 20) as usize & (cap - 1);
    let prev = fr.prev;
    let cur = fr.cur;
    let nrows = g.h.div_ceil(S);
    let rows = par_map((0..nrows).collect(), threads, |_, ri| {
        let y = ri * S;
        let mut h = 0u64;
        let mut out = Vec::new();
        for x in 0..g.w {
            let p = u64::from(pix(&g, prev, x, y));
            h = if x >= L {
                h.wrapping_sub(u64::from(pix(&g, prev, x - L, y)).wrapping_mul(bl)).wrapping_mul(B).wrapping_add(p)
            } else {
                h.wrapping_mul(B).wrapping_add(p)
            };
            if x + 1 < L || !anchor(h) || flat(prev, x + 1 - L, y) {
                continue;
            }
            out.push((h | 1, ((y as u32) << 16) | (x + 1 - L) as u32));
        }
        out
    });
    'rows: for row in &rows {
        for &(key, at) in row {
            if used * 2 >= cap {
                continue 'rows;
            }
            let mut k = slot(key);
            loop {
                if keys[k] == key {
                    break;
                }
                if keys[k] == 0 {
                    keys[k] = key;
                    wh[k] = at;
                    used += 1;
                    break;
                }
                k = (k + 1) & (cap - 1);
            }
        }
    }
    let mut votes: BTreeMap<(i32, i32), u32> = BTreeMap::new();
    let mut raw = vec![[Mv { dx: 0, dy: 0 }; 2]; fr.changed.len()];
    let mut nraw = vec![0usize; fr.changed.len()];
    for ty in 0..g.th {
        for tx in 0..g.tw {
            let t = ty * g.tw + tx;
            let (x0, y0) = (tx * g.t, ty * g.t);
            if fr.changed[t] == 0 || x0 + L > g.w {
                continue;
            }
            let (tw, th) = g.tile_dims(tx, ty);
            let mut propagated = false;
            for nb in [if tx > 0 { t - 1 } else { t }, if ty > 0 { t - g.tw } else { t }] {
                if nb == t || nraw[nb] == 0 || propagated {
                    continue;
                }
                let v = raw[nb][0];
                if ref_in_bounds(&g, x0, y0, tw, th, v) && block_eq(&g, cur, prev, x0, y0, tw, th, v) {
                    raw[t][nraw[t]] = v;
                    nraw[t] += 1;
                    *votes.entry((v.dy, v.dx)).or_insert(0) += 1;
                    propagated = true;
                }
            }
            if propagated {
                continue;
            }
            let xend = (x0 + g.t).min(g.w - L + 1);
            let mut r = 0;
            while r < S && y0 + r < g.h && nraw[t] < 2 {
                let y = y0 + r;
                let mut h = 0u64;
                for i in 0..L {
                    h = h.wrapping_mul(B).wrapping_add(u64::from(pix(&g, cur, x0 + i, y)));
                }
                let mut x = x0;
                while x < xend && nraw[t] < 2 {
                    if x > x0 {
                        h = h
                            .wrapping_sub(u64::from(pix(&g, cur, x - 1, y)).wrapping_mul(bl))
                            .wrapping_mul(B)
                            .wrapping_add(u64::from(pix(&g, cur, x - 1 + L, y)));
                    }
                    if anchor(h) && !flat(cur, x, y) {
                        let key = h | 1;
                        let mut k = slot(key);
                        while keys[k] != 0 {
                            if keys[k] == key {
                                let v =
                                    Mv { dx: (wh[k] & 0xffff) as i32 - x as i32, dy: (wh[k] >> 16) as i32 - y as i32 };
                                let dup = nraw[t] > 0 && raw[t][0] == v;
                                if (v.dx != 0 || v.dy != 0) && !dup {
                                    raw[t][nraw[t]] = v;
                                    nraw[t] += 1;
                                    *votes.entry((v.dy, v.dx)).or_insert(0) += 1;
                                }
                                break;
                            }
                            k = (k + 1) & (cap - 1);
                        }
                    }
                    x += 1;
                }
                r += 1;
            }
        }
    }
    let mut order: Vec<(u32, (i32, i32))> = votes.into_iter().map(|(k, v)| (v, k)).collect();
    order.sort_by_key(|o| std::cmp::Reverse(o.0)); // stable: ties keep (dy, dx) order
    for &(_, (dy, dx)) in order.iter().take(254) {
        fr.vecs.push(Mv { dx, dy });
    }
    for t in 0..fr.changed.len() {
        for k in 0..nraw[t] {
            if let Some(j) = (1..fr.vecs.len()).find(|&j| fr.vecs[j] == raw[t][k]) {
                fr.hits[t][k] = j as i16;
            }
        }
    }
}

fn color(f: &[u8], o: usize, c: usize) -> u32 {
    let v = u32::from(f[o]) | u32::from(f[o + 1]) << 8 | u32::from(f[o + 2]) << 16;
    if c == 4 {
        v | u32::from(f[o + 3]) << 24
    } else {
        v
    }
}

fn model_slice(fr: &Frame<'_>, s: usize, ns: usize) -> SliceOut {
    let g = fr.g;
    let (ch, t) = (g.c, g.t);
    let tt = t * t;
    let mut out = SliceOut { syms: Vec::new(), hist: vec![0; NCTX * 256], modes: [0; NMODES] };
    let (r0, r1) = (slice_row(s, ns, g.th), slice_row(s + 1, ns, g.th));
    let mut cp = vec![0u8; 4 * tt];
    let mut rp = vec![0u8; 4 * tt];
    let mut zp = vec![0u8; 4 * tt];
    let mut err = vec![0u8; 12 * tt];
    let mut idx = vec![0u8; tt];
    let (mut b_intra, mut b_mix, mut b_mix2, mut b_pal) = (Vec::new(), Vec::new(), Vec::new(), Vec::new());
    let mut upvec = vec![-1i32; g.tw];
    const HS: usize = 1024;
    let mut hkey = vec![0u32; HS];
    let mut hcnt = vec![0u32; HS];
    let mut hpos = vec![0usize; HS];
    let mut hused = vec![false; HS];
    let mut used_slots: Vec<usize> = Vec::new();
    let mut pal: Vec<(u32, u32)> = Vec::new();
    let mut prevmode = SKIP;
    let hslot = |col: u32| (col.wrapping_mul(0x9E37_79B1) >> 22) as usize & (HS - 1);
    let (cur, prev) = (fr.cur, fr.prev);
    let pmax = fr.cfg.palette_max as usize;
    for ty in r0..r1 {
        let mut leftvec = -1i32;
        for tx in 0..g.tw {
            let ti = ty * g.tw + tx;
            let (x0, y0) = (tx * t, ty * t);
            let (tw, th) = g.tile_dims(tx, ty);
            let mut mode = usize::MAX;
            let mut vi: i32 = -1;
            if !fr.key && fr.changed[ti] == 0 {
                mode = SKIP;
            }
            if mode == usize::MAX && !fr.key {
                let mut cand = [0i32; 8];
                let mut nc = 0;
                for k in 0..2 {
                    if fr.hits[ti][k] > 0 {
                        cand[nc] = i32::from(fr.hits[ti][k]);
                        nc += 1;
                    }
                }
                if leftvec > 0 {
                    cand[nc] = leftvec;
                    nc += 1;
                }
                if upvec[tx] > 0 {
                    cand[nc] = upvec[tx];
                    nc += 1;
                }
                let mut j = 1;
                while j < fr.vecs.len() && j <= 4 && nc < 8 {
                    cand[nc] = j as i32;
                    nc += 1;
                    j += 1;
                }
                for k in 0..nc {
                    if mode != usize::MAX {
                        break;
                    }
                    let seen = cand[..k].contains(&cand[k]);
                    let v = fr.vecs[cand[k] as usize];
                    if !seen && ref_in_bounds(&g, x0, y0, tw, th, v) && block_eq(&g, cur, prev, x0, y0, tw, th, v) {
                        mode = MOVE;
                        vi = cand[k];
                    }
                }
            }
            let mut ncol = 0usize;
            if mode == usize::MAX {
                used_slots.clear();
                pal.clear();
                let mut lastc = 0u32;
                let mut lastslot: Option<usize> = None;
                let mut y = 0;
                while y < th && ncol <= pmax {
                    let ro = ((y0 + y) * g.w + x0) * ch;
                    for x in 0..tw {
                        let col = color(cur, ro + x * ch, ch);
                        if let Some(ls) = lastslot {
                            if col == lastc {
                                hcnt[ls] += 1;
                                continue;
                            }
                        }
                        let mut k = hslot(col);
                        while hused[k] && hkey[k] != col {
                            k = (k + 1) & (HS - 1);
                        }
                        if !hused[k] {
                            hused[k] = true;
                            hkey[k] = col;
                            hcnt[k] = 0;
                            used_slots.push(k);
                            ncol += 1;
                        }
                        hcnt[k] += 1;
                        lastc = col;
                        lastslot = Some(k);
                    }
                    y += 1;
                }
                if ncol == 1 {
                    mode = SOLID;
                }
            }
            if mode == usize::MAX {
                load_planes(&g, cur, x0, y0, tw, th, &mut cp, tt);
                b_intra.clear();
                let _ = intra_tile(&mut EncIo(&mut b_intra), &mut cp, tt, tw, th, ch);
                let mut best = est_cost(&b_intra, ch);
                mode = INTRA;
                if ncol <= pmax {
                    for &k in &used_slots {
                        pal.push((hcnt[k], hkey[k]));
                    }
                    pal.sort_by(|a, b| b.0.cmp(&a.0).then(a.1.cmp(&b.1)));
                    for (i, &(_, col)) in pal.iter().enumerate() {
                        let mut k = hslot(col);
                        while hkey[k] != col {
                            k = (k + 1) & (HS - 1);
                        }
                        hpos[k] = i;
                    }
                    for y in 0..th {
                        let ro = ((y0 + y) * g.w + x0) * ch;
                        for x in 0..tw {
                            let col = color(cur, ro + x * ch, ch);
                            let mut k = hslot(col);
                            while hkey[k] != col {
                                k = (k + 1) & (HS - 1);
                            }
                            idx[y * tw + x] = hpos[k] as u8;
                        }
                    }
                    b_pal.clear();
                    let _ = pal_tile(&mut EncIo(&mut b_pal), &mut idx, tw, th, ncol);
                    let c = est_cost(&b_pal, 1) + (ncol * ch * 6 * 256) as i64 + 8 * 256;
                    if c < best {
                        best = c;
                        mode = PAL;
                    }
                }
                if !fr.key {
                    let c1 = if fr.hits[ti][0] > 0 {
                        i32::from(fr.hits[ti][0])
                    } else if leftvec > 0 {
                        leftvec
                    } else if fr.vecs.len() > 1 {
                        1
                    } else {
                        -1
                    };
                    load_planes(&g, prev, x0, y0, tw, th, &mut zp, tt);
                    for (k, &c) in [0, c1].iter().enumerate() {
                        if c < 0 || (k == 1 && c == 0) {
                            continue;
                        }
                        let v = fr.vecs[c as usize];
                        if !ref_in_bounds(&g, x0, y0, tw, th, v) {
                            continue;
                        }
                        let nz = v.dx != 0 || v.dy != 0;
                        if nz {
                            let rx = (x0 as i64 + i64::from(v.dx)) as usize;
                            let ry = (y0 as i64 + i64::from(v.dy)) as usize;
                            load_planes(&g, prev, rx, ry, tw, th, &mut rp, tt);
                        }
                        b_mix2.clear();
                        let (rv, r0p): (&[u8], Option<&[u8]>) = if nz { (&rp, Some(&zp)) } else { (&zp, None) };
                        let _ = mix_tile(&mut EncIo(&mut b_mix2), &mut cp, rv, r0p, tt, &mut err, tw, th, ch);
                        let cost = est_cost(&b_mix2, ch) + if k > 0 { 8 * 256 } else { 0 };
                        if cost < best {
                            best = cost;
                            mode = MIX;
                            vi = c;
                            std::mem::swap(&mut b_mix, &mut b_mix2);
                        }
                    }
                }
            }
            for &k in &used_slots {
                hused[k] = false;
            }
            used_slots.clear();
            let mut emit = |ctx: usize, sym: usize| {
                out.syms.push((ctx << 8 | sym) as u16);
                out.hist[ctx * 256 + sym] += 1;
            };
            emit(C_MODE + prevmode, mode);
            prevmode = mode;
            match mode {
                MOVE => emit(C_MV, vi as usize),
                MIX => {
                    emit(C_MV, vi as usize);
                    for &v in &b_mix {
                        emit(usize::from(v >> 8), usize::from(v & 255));
                    }
                }
                SOLID => {
                    let o = (y0 * g.w + x0) * ch;
                    for c in 0..ch {
                        emit(C_SOLID + c, usize::from(cur[o + c]));
                    }
                }
                PAL => {
                    emit(C_PALN, ncol - 2);
                    for &(_, col) in &pal {
                        for c in 0..ch {
                            emit(C_PALC + c, (col >> (8 * c) & 255) as usize);
                        }
                    }
                    for &v in &b_pal {
                        emit(usize::from(v >> 8), usize::from(v & 255));
                    }
                }
                INTRA => {
                    for &v in &b_intra {
                        emit(usize::from(v >> 8), usize::from(v & 255));
                    }
                }
                _ => {}
            }
            out.modes[mode] += 1;
            let myvec = if (mode == MOVE || mode == MIX) && vi > 0 { vi } else { -1 };
            leftvec = myvec;
            upvec[tx] = myvec;
        }
    }
    out
}
