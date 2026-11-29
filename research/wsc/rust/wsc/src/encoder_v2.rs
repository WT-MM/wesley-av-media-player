//! WSC bitstream v2 encoder. Differences from v1 (see DESIGN.md §7):
//! * per-slice vector lists with a reference id (previous frame, long-term reference, current
//!   frame = intra block copy), so all per-tile analysis runs inside the parallel slice jobs;
//! * long-term reference frame (window switches back), signalled by a frame flag;
//! * BLEND tiles (two colours + alpha + residual) for anti-aliased text, and a per-slice colour
//!   cache for palette/BLEND colours;
//! * NEAR tiles (optional, lossy, error bound delta) for natural-image regions;
//! * an encoder fast path for natural tiles; persistent per-slice state (no per-frame allocation).

use std::sync::Arc;
use std::time::Instant;

use crate::common::*;
use crate::encoder::{EncoderConfig, FrameStats};
use crate::region::{RegionAu, RegionEncoder, RegionRect};

const L: usize = 32; // anchor window (pixels)
const S: usize = 8; // anchor rows: every 8th row
const HB: u64 = 0x100_0000_01B3;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct V3 {
    pub dx: i32,
    pub dy: i32,
    pub r: u8,
}
const ZERO_PREV: V3 = V3 { dx: 0, dy: 0, r: REF_PREV };
/// Up to two previous-frame hash hits per tile.
type Hits = [Option<V3>; 2];

/// Open-addressing table of window hashes -> position (first insertion wins).
#[derive(Default)]
pub(crate) struct AnchorTable {
    keys: Vec<u64>,
    wh: Vec<u32>,
    used: usize,
}
impl AnchorTable {
    fn reset(&mut self, entries: usize) {
        let mut cap = 64usize;
        while cap < entries * 2 {
            cap <<= 1;
        }
        if self.keys.len() != cap {
            self.keys = vec![0; cap];
            self.wh = vec![0; cap];
        } else {
            self.keys.fill(0);
        }
        self.used = 0;
    }
    fn slot(&self, h: u64) -> usize {
        (h.wrapping_mul(0x9E37_79B9_7F4A_7C15) >> 20) as usize & (self.keys.len() - 1)
    }
    fn insert(&mut self, key: u64, at: u32) {
        if self.keys.is_empty() || self.used * 2 >= self.keys.len() {
            return;
        }
        let mut k = self.slot(key);
        loop {
            if self.keys[k] == key {
                return;
            }
            if self.keys[k] == 0 {
                self.keys[k] = key;
                self.wh[k] = at;
                self.used += 1;
                return;
            }
            k = (k + 1) & (self.keys.len() - 1);
        }
    }
    fn get(&self, key: u64) -> Option<u32> {
        if self.keys.is_empty() {
            return None;
        }
        let mut k = self.slot(key);
        while self.keys[k] != 0 {
            if self.keys[k] == key {
                return Some(self.wh[k]);
            }
            k = (k + 1) & (self.keys.len() - 1);
        }
        None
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
#[inline(always)]
fn anchor(h: u64) -> bool {
    h.wrapping_mul(0xD6E8_FEB8_6659_FD93) >> 61 == 0
}
fn bl() -> u64 {
    (0..L - 1).fold(1u64, |a, _| a.wrapping_mul(HB))
}

/// Per-slice persistent state: buffers are reused across frames (no per-frame allocation).
#[derive(Default)]
pub(crate) struct SliceState {
    syms: Vec<u16>,
    tsyms: Vec<u16>,
    hist: Vec<u32>,
    out: Vec<u8>,
    modes: [u32; NMODES2],
    cp: Vec<u8>,
    rp: Vec<u8>,
    zp: Vec<u8>,
    err: Vec<u8>,
    idx: Vec<u8>,
    alpha: Vec<u8>,
    pxbuf: Vec<u8>,
    b_intra: Vec<u16>,
    b_mix: Vec<u16>,
    b_mix2: Vec<u16>,
    b_pal: Vec<u16>,
    b_blend: Vec<u16>,
    b_near: Vec<u16>,
    hkey: Vec<u32>,
    hcnt: Vec<u32>,
    hpos: Vec<usize>,
    hused: Vec<bool>,
    used_slots: Vec<usize>,
    pal: Vec<(u32, u32)>,
    cc: Option<ColourCache>,
    anchors: Vec<(u64, u32)>,
    ibc: AnchorTable,
    vlist: Vec<V3>,
    mru: Vec<V3>,
    vuse: Vec<(V3, u32)>,
    refs: [u32; 3],
    tilevec: Vec<Option<V3>>,
    upvec: Vec<Option<V3>>,
    fast: crate::fastenc::Scratch,
}

pub(crate) struct EncV2 {
    info: StreamInfo,
    cfg: EncoderConfig,
    g: Geo,
    prev: Arc<Vec<u8>>,
    prev_src: Arc<Vec<u8>>,
    ltr: Arc<Vec<u8>>,
    have_prev: bool,
    ltr_valid: bool,
    frame_no: u32,
    since_key: u32,
    pos: u64,
    index: Vec<u64>,
    acc: Vec<u32>,
    prev_table: Arc<AnchorTable>,
    /// Anchor table of the long-term reference (kept when it is saved), so a window that has
    /// scrolled a little since it was last in front is still found by motion search.
    ltr_table: Arc<AnchorTable>,
    slices: Vec<SliceState>,
    pool: Option<Pool>,
    spare: Vec<u8>,
    hy: Option<Hybrid>,
}

type Coded = std::result::Result<Vec<(RegionRect, RegionAu)>, ()>;
enum Msg {
    End(usize),
    Encode(Vec<Plan>, usize, u32),
}

/// The platform region codec on its own persistent thread. Jobs run in submission order. The
/// coded AUs are collected after this frame's WSC slices (synchronous mode) or while coding the
/// next frame (asynchronous mode), so HEVC latency leaves the frame's critical path.
pub(crate) struct RegionWorker {
    tx: Option<std::sync::mpsc::Sender<Msg>>,
    rx: std::sync::mpsc::Receiver<Coded>,
    handle: Option<std::thread::JoinHandle<()>>,
    inflight: usize,
}
impl RegionWorker {
    fn new(mut codec: Box<dyn RegionEncoder>) -> Self {
        let (tx, wrx) = std::sync::mpsc::channel::<Msg>();
        let (wtx, rx) = std::sync::mpsc::channel::<Coded>();
        let handle = std::thread::spawn(move || {
            for m in wrx {
                match m {
                    Msg::End(slot) => codec.end(slot),
                    Msg::Encode(plan, ch, f) => {
                        if wtx.send(encode_plan(&mut *codec, &plan, ch, f)).is_err() {
                            return;
                        }
                    }
                }
            }
        });
        RegionWorker { tx: Some(tx), rx, handle: Some(handle), inflight: 0 }
    }
    fn end(&self, slot: usize) {
        if let Some(tx) = &self.tx {
            let _ = tx.send(Msg::End(slot));
        }
    }
    fn submit(&mut self, plan: Vec<Plan>, ch: usize, frame_no: u32) {
        if self.tx.as_ref().is_some_and(|tx| tx.send(Msg::Encode(plan, ch, frame_no)).is_ok()) {
            self.inflight += 1;
        }
    }
    /// Result of the oldest job in flight (None if nothing is in flight). A dead worker
    /// (the codec panicked) reads as a codec failure.
    fn wait(&mut self) -> Option<Coded> {
        if self.inflight == 0 {
            return None;
        }
        self.inflight -= 1;
        Some(self.rx.recv().unwrap_or(Err(())))
    }
}
impl Drop for RegionWorker {
    fn drop(&mut self) {
        self.tx = None; // closes the channel; the worker drains and exits
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

/// A frame whose WSC part is coded but whose region AUs are still in flight (async mode).
struct Pending {
    frame_no: u32,
    key: bool,
    ns: usize,
    ltr_save: bool,
    rects: Vec<RegionRect>,
    wsc_part: Vec<u8>,
}

/// v3 hybrid state: a platform region codec plus the region tracker.
pub(crate) struct Hybrid {
    worker: RegionWorker,
    pending: Option<Pending>,
    /// per-tile "natural content" heat with hysteresis (on >= 100, off < 32)
    heat: Vec<u8>,
    active: Vec<u8>,
    /// current regions and, per slot, frames for which a smaller box would have sufficed
    rects: Vec<(RegionRect, u32)>,
    prev_mask: Vec<u8>,
    ltr_mask: Vec<u8>,
    failed: bool,
}

impl Hybrid {
    /// The platform codec failed: pure WSC from the next plan on (masks still protect references).
    fn fail(&mut self) {
        self.failed = true;
        for (r, _) in self.rects.drain(..) {
            self.worker.end(usize::from(r.slot));
        }
    }
}

/// Per-frame data shared by the pool jobs.
#[derive(Clone)]
struct Shared {
    g: Geo,
    cfg: EncoderConfig,
    key: bool,
    near: i32,
    cur: Arc<Vec<u8>>,
    prev: Arc<Vec<u8>>,
    ltr: Option<Arc<Vec<u8>>>,
    changed: Arc<Vec<u8>>,
    ltr_eq: Vec<u8>,
    hits_prev: Vec<Hits>,
    popular: Vec<V3>,
    cur_mask: Vec<u8>,
    prev_mask: Vec<u8>,
    ltr_mask: Vec<u8>,
}

/// Read-only per-frame data shared by the slice jobs.
struct FrameV2<'a> {
    g: Geo,
    cfg: EncoderConfig,
    key: bool,
    prev: &'a [u8],
    ltr: Option<&'a [u8]>,
    changed: &'a [u8],
    ltr_eq: &'a [u8],
    hits_prev: &'a [[Option<V3>; 2]],
    near: i32,
    popular: &'a [V3],
    /// v3: tiles carried by the region sub-stream this frame / in the references (never read).
    cur_mask: &'a [u8],
    prev_mask: &'a [u8],
    ltr_mask: &'a [u8],
}

impl EncV2 {
    pub fn new(info: StreamInfo, cfg: EncoderConfig) -> Self {
        EncV2 {
            info,
            cfg,
            g: Geo::new(&info),
            prev: Arc::new(Vec::new()),
            prev_src: Arc::new(Vec::new()),
            ltr: Arc::new(Vec::new()),
            have_prev: false,
            ltr_valid: false,
            frame_no: 0,
            since_key: 0,
            pos: HEADER_SIZE as u64,
            index: Vec::new(),
            acc: vec![0; NCTX2 * 256],
            prev_table: Arc::new(AnchorTable::default()),
            ltr_table: Arc::new(AnchorTable::default()),
            slices: Vec::new(),
            pool: if cfg.threads > 1 { Some(Pool::new(cfg.threads as usize)) } else { None },
            spare: Vec::new(),
            hy: None,
        }
    }

    /// Enable hybrid (v3) regions with a platform region codec.
    pub fn set_region_encoder(&mut self, codec: Box<dyn RegionEncoder>) {
        let n = self.g.tw * self.g.th;
        self.hy = Some(Hybrid {
            worker: RegionWorker::new(codec),
            pending: None,
            heat: vec![0; n],
            active: vec![0; n],
            rects: Vec::new(),
            prev_mask: Vec::new(),
            ltr_mask: Vec::new(),
            failed: false,
        });
    }

    /// Copying convenience wrapper around [`EncV2::encode_owned`].
    pub fn encode(&mut self, pixels: &[u8], out: &mut Vec<u8>, force_key: bool) -> Result<FrameStats> {
        let mut buf = std::mem::take(&mut self.spare);
        buf.clear();
        buf.extend_from_slice(pixels);
        let (st, recycled) = self.encode_owned(buf, out, force_key)?;
        if let Some(r) = recycled {
            self.spare = r;
        }
        Ok(st)
    }

    /// Encode a frame that is moved in (no copy: it becomes the next reference). Returns the
    /// retired reference buffer, if any, so the caller can reuse it for the next frame.
    pub fn encode_owned(
        &mut self,
        frame: Vec<u8>,
        out: &mut Vec<u8>,
        force_key: bool,
    ) -> Result<(FrameStats, Option<Vec<u8>>)> {
        let g = self.g;
        let key = force_key || !self.have_prev || (self.info.keyint != 0 && self.since_key >= self.info.keyint);
        let ns = (self.cfg.slices as usize).min(g.th);
        let near = self.info.near_delta as i32;
        let cfg = self.cfg;
        let pool = self.pool.as_ref();
        let mut tsec = [0f64; 5];
        let mut t0 = Instant::now();
        let mut lap = |k: usize, t0: &mut Instant| {
            let t = Instant::now();
            tsec[k] += (t - *t0).as_secs_f64();
            *t0 = t;
        };
        let cur = Arc::new(frame);
        if key {
            self.ltr_valid = false;
            self.ltr_table = Arc::new(AnchorTable::default());
        }
        let ltr_a = if self.ltr_valid && cfg.ltr && !key { Some(self.ltr.clone()) } else { None };
        // Phase A (parallel per tile row): change detection, long-term-reference equality and the
        // previous-frame hash lookups (with propagation along the row). Votes give this frame's
        // popular vectors, which every changed tile then tries (a scroll moves everything alike).
        let ntiles = g.tw * g.th;
        let mut dominant: Option<V3> = None; // a vector that explains >= 1/4 of the changed tiles
        let (changed, ltr_eq, hits_prev, popular, scene) = if key {
            (vec![1u8; ntiles], vec![0u8; ntiles], vec![[None; 2]; ntiles], Vec::new(), false)
        } else {
            let refp = if near > 0 { self.prev_src.clone() } else { self.prev.clone() };
            let (c2, l2) = (cur.clone(), ltr_a.clone());
            let rows = pmap(pool, (0..g.th).collect(), move |_, ty| {
                let z = Mv { dx: 0, dy: 0 };
                let mut v = Vec::with_capacity(g.tw);
                for tx in 0..g.tw {
                    let (tw, th) = g.tile_dims(tx, ty);
                    let ch = !block_eq(&g, &c2, &refp, tx * g.t, ty * g.t, tw, th, z);
                    let le = ch && l2.as_ref().is_some_and(|lt| block_eq(&g, &c2, lt, tx * g.t, ty * g.t, tw, th, z));
                    v.push((u8::from(ch), u8::from(le)));
                }
                v
            });
            let flags: Vec<(u8, u8)> = rows.concat();
            let changed: Vec<u8> = flags.iter().map(|f| f.0).collect();
            let ltr_eq: Vec<u8> = flags.iter().map(|f| f.1).collect();
            let nch = changed.iter().filter(|&&c| c != 0).count();
            let mut hits = vec![[None; 2]; ntiles];
            let mut popular = Vec::new();
            let mut scene = false;
            if cfg.motion_search && nch >= 4 && g.w >= L {
                // Lazy, row-parallel anchor table of the previous frame (only when needed).
                let p2 = self.prev.clone();
                let pm = self.hy.as_ref().map(|h| h.prev_mask.clone()).unwrap_or_default();
                let rows = pmap(pool, (0..g.h.div_ceil(S)).collect(), move |_, ri| anchors_row(&g, &p2, ri * S, &pm));
                if Arc::get_mut(&mut self.prev_table).is_none() {
                    self.prev_table = Arc::new(AnchorTable::default());
                }
                if let Some(t) = Arc::get_mut(&mut self.prev_table) {
                    t.reset(rows.iter().map(Vec::len).sum());
                    for row in &rows {
                        for &(k, at) in row {
                            t.insert(k, at);
                        }
                    }
                }
                let chg = Arc::new(changed);
                let (c2, p2, t2, ch2) = (cur.clone(), self.prev.clone(), self.prev_table.clone(), chg.clone());
                let lt = ltr_a.clone().map(|l| (l, self.ltr_table.clone()));
                let pm2 = self.hy.as_ref().map(|h| h.prev_mask.clone()).unwrap_or_default();
                let rows = pmap(pool, (0..g.th).collect(), move |_, ty| {
                    let lt = lt.as_ref().map(|(a, b)| (&a[..], &**b));
                    lookup_row(&g, &c2, &p2, &t2, lt, &ch2, &pm2, ty)
                });
                let changed = Arc::try_unwrap(chg).unwrap_or_else(|a| (*a).clone());
                let mut votes: Vec<(V3, u32)> = Vec::new();
                for (ty, (rh, rv)) in rows.into_iter().enumerate() {
                    hits[ty * g.tw..(ty + 1) * g.tw].copy_from_slice(&rh);
                    for (v, n) in rv {
                        match votes.iter_mut().find(|e| e.0 == v) {
                            Some(e) => e.1 += n,
                            None => votes.push((v, n)),
                        }
                    }
                }
                votes.sort_by(|a, b| b.1.cmp(&a.1).then((a.0.dy, a.0.dx).cmp(&(b.0.dy, b.0.dx))));
                popular = votes.iter().take(4).map(|e| e.0).collect();
                if let Some(&(v, n)) = votes.first() {
                    if (n as usize) * 4 >= nch {
                        dominant = Some(v);
                    }
                }
                // Scene change = most tiles changed and few are explained by motion (a scroll is not).
                let moved = hits.iter().filter(|h| h[0].is_some_and(|v| v.r == REF_PREV)).count();
                scene = nch * 2 > ntiles && moved * 4 < nch;
                (changed, ltr_eq, hits, popular, scene)
            } else {
                scene = scene || nch * 2 > ntiles;
                (changed, ltr_eq, hits, popular, scene)
            }
        };
        // Long-term reference: on a scene change (window/app switch), keep the outgoing frame.
        let ltr_save = cfg.ltr && !key && scene;
        // v3 hybrid: natural-content regions go to the platform codec (§9 of DESIGN.md).
        let mut hy = self.hy.take();
        let (plan, cur_mask, prev_mask, ltr_mask) =
            hybrid_regions(hy.as_mut(), pool, g, &cur, &changed, &hits_prev, key, self.frame_no, dominant);
        lap(0, &mut t0);

        // Phase B (parallel): everything per slice, on the slice's own band of the frame.
        let mut slices = std::mem::take(&mut self.slices);
        if slices.len() < ns {
            slices.resize_with(ns, SliceState::default);
        }
        let rest = slices.split_off(ns);
        let sh = Arc::new(Shared {
            g,
            cfg,
            key,
            near,
            cur: cur.clone(),
            prev: self.prev.clone(),
            ltr: ltr_a,
            changed: Arc::new(changed),
            ltr_eq,
            hits_prev,
            popular,
            cur_mask,
            prev_mask,
            ltr_mask,
        });
        // Phase B on the pool while the platform codec encodes the regions on its own thread.
        let frame_no = self.frame_no;
        let async_mode = cfg.async_regions;
        let plan_rects: Vec<RegionRect> = plan.iter().map(|p| p.rect).collect();
        let submitted = match hy.as_mut() {
            Some(h) if !plan.is_empty() => {
                h.worker.submit(plan, g.c, frame_no);
                true
            }
            _ => false,
        };
        let mut done = phase_b(pool, &sh, slices, ns);
        // sync: this frame's AUs now. async: the previous frame's job is collected below instead.
        let coded = if submitted && !async_mode { hy.as_mut().and_then(|h| h.worker.wait()) } else { None };
        let mut regions = Vec::new();
        let mut sh = sh;
        match coded {
            Some(Ok(r)) => regions = r,
            Some(Err(())) => {
                // the platform codec failed: redo the slices without regions, pure WSC from now on
                if let Some(hy) = hy.as_mut() {
                    hy.fail();
                }
                let states: Vec<SliceState> = done.into_iter().map(|(st, _)| st).collect();
                let mut s2 = Arc::try_unwrap(sh).unwrap_or_else(|a| (*a).clone());
                s2.cur_mask = Vec::new();
                sh = Arc::new(s2);
                done = phase_b(pool, &sh, states, ns);
            }
            None => {}
        }
        self.hy = hy;
        let cur_mask_kept = Arc::try_unwrap(sh).map(|s| s.cur_mask).unwrap_or_default();
        let mut recon: Option<Vec<u8>> = None;
        let mut slices = Vec::with_capacity(ns + rest.len());
        for (st, band) in done {
            slices.push(st);
            if let Some(b) = band {
                recon.get_or_insert_with(|| Vec::with_capacity(cur.len())).extend_from_slice(&b);
            }
        }
        slices.extend(rest);
        self.slices = slices;
        lap(2, &mut t0);

        // Tables (serial, cheap): backward-adaptive defaults unless an explicit table pays off.
        let mut hist = vec![0u32; NCTX2 * 256];
        for st in self.slices.iter().take(ns) {
            for (a, &b) in hist.iter_mut().zip(&st.hist) {
                *a += b;
            }
        }
        if key {
            self.acc.fill(0);
        }
        let mut tabs = vec![Table::default(); NCTX2];
        let mut newtab = [false; NCTX2];
        let mut fresh_bytes = Vec::new();
        let bits = |h: &[u32], t: &Table| -> i64 {
            (0..256)
                .filter(|&v| h[v] != 0)
                .map(|v| i64::from(h[v]) * (i64::from(PROB_BITS) * 256 - lg256(u32::from(t.freq[v]))))
                .sum()
        };
        for c in 0..NCTX2 {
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
        for c in 0..NCTX2 {
            history_add(&mut self.acc[c * 256..c * 256 + 256], &hist[c * 256..c * 256 + 256]);
        }
        lap(3, &mut t0);

        // Phase C (parallel): rANS per slice.
        let tabs = Arc::new(tabs);
        let t2 = tabs.clone();
        let mut slices = std::mem::take(&mut self.slices);
        let rest = slices.split_off(ns);
        let mut slices = pmap(pool, slices, move |_, mut st: SliceState| {
            rans_encode2(&st.syms, &st.tsyms, &t2, &mut st.out);
            st
        });
        slices.extend(rest);
        self.slices = slices;

        let mut pay = Vec::new();
        let mut bm = [0u8; NCTX2.div_ceil(8)];
        for c in 0..NCTX2 {
            if newtab[c] {
                bm[c >> 3] |= 1 << (c & 7);
            }
        }
        pay.extend_from_slice(&bm);
        let tab0 = pay.len();
        for c in 0..NCTX2 {
            if newtab[c] {
                write_table(&mut pay, &tabs[c]);
            }
        }
        let table_bytes = (pay.len() - tab0) as u32;
        for st in self.slices.iter().take(ns) {
            putv(&mut pay, st.out.len() as u32);
        }
        for st in self.slices.iter().take(ns) {
            pay.extend_from_slice(&st.out);
        }
        let start = out.len();
        // async: complete and emit the previous frame's record first (stream order = frame order)
        let (mut region_bytes, mut nregions) = (0u32, 0u32);
        if let Some(p) = self.hy.as_mut().and_then(|h| h.pending.take()) {
            let (rb, nr) = self.emit_pending(out, p);
            (region_bytes, nregions) = (rb, nr);
        }
        if submitted && async_mode {
            if let Some(h) = self.hy.as_mut() {
                h.pending =
                    Some(Pending { frame_no: self.frame_no, key, ns, ltr_save, rects: plan_rects, wsc_part: pay });
            }
        } else {
            let (rb, nr) = self.emit_record(out, self.frame_no, key, ns, ltr_save, &regions, &pay);
            region_bytes += rb;
            nregions += nr;
        }

        let mut st = FrameStats { key, table_bytes, ..Default::default() };
        for c in 0..NCTX2 {
            let grp = if c < C_SOLID || (C_MODE67..C_CC).contains(&c) {
                0
            } else if c < C_PALN {
                1
            } else if c < C_INTRA || c == C_CC || (C_BALPHA..C_NEAR).contains(&c) {
                2
            } else if !(C_INTER..C_NEAR).contains(&c) {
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
        st.ltr_saved = ltr_save;
        // async mode: bytes and region stats are of the record(s) emitted by this call
        st.region_bytes = region_bytes;
        st.regions = nregions;
        for sl in self.slices.iter().take(ns) {
            for k in 0..3 {
                st.ref_uses[k] += sl.refs[k];
            }
            for m in 0..NMODES2 {
                st.modes_v2[m] += sl.modes[m];
                // stats: modes 0..5 as v1; BLEND counted as palette, NEAR as intra
                let k = match m {
                    BLEND => PAL,
                    NEAR => INTRA,
                    m => m,
                };
                st.tiles[k] += sl.modes[m];
            }
        }
        lap(4, &mut t0);
        st.seconds = tsec;
        // References: the coded frame (or its near-lossless reconstruction) becomes `prev`.
        let new_prev = match recon {
            Some(r) => {
                self.prev_src = cur.clone();
                Arc::new(r)
            }
            None => cur,
        };
        let old_prev = std::mem::replace(&mut self.prev, new_prev);
        let retired = if ltr_save {
            self.ltr_valid = true;
            std::mem::swap(&mut self.ltr_table, &mut self.prev_table); // and its anchors
            std::mem::replace(&mut self.ltr, old_prev) // LTR := the frame this one referenced
        } else {
            old_prev
        };
        let recycled = Arc::try_unwrap(retired).ok().filter(|v| v.capacity() > 0);
        if let Some(hy) = self.hy.as_mut() {
            let old = std::mem::replace(&mut hy.prev_mask, cur_mask_kept);
            if ltr_save {
                hy.ltr_mask = old;
            }
            if key {
                hy.ltr_mask.clear();
            }
        }
        self.have_prev = true;
        self.since_key = if key { 1 } else { self.since_key + 1 };
        self.frame_no += 1;
        Ok((st, recycled))
    }

    /// Write one frame record (region record, then the WSC part) and index it.
    /// Returns (region bytes excluding the count byte, region count).
    #[allow(clippy::too_many_arguments)]
    fn emit_record(
        &mut self,
        out: &mut Vec<u8>,
        frame_no: u32,
        key: bool,
        ns: usize,
        ltr_save: bool,
        regions: &[(RegionRect, RegionAu)],
        wsc_part: &[u8],
    ) -> (u32, u32) {
        let mut pay = Vec::with_capacity(wsc_part.len() + 64 + regions.iter().map(|r| r.1.data.len()).sum::<usize>());
        if self.info.version >= 3 {
            pay.push(regions.len() as u8);
            for (r, au) in regions {
                pay.push(r.slot);
                for v in [r.x, r.y, r.w, r.h] {
                    put16(&mut pay, v);
                }
                pay.push(u8::from(au.idr));
                if au.idr {
                    pay.push(au.params.len() as u8);
                    for p in &au.params {
                        put16(&mut pay, p.len() as u16);
                        pay.extend_from_slice(p);
                    }
                }
                put32(&mut pay, au.data.len() as u32);
                pay.extend_from_slice(&au.data);
            }
        }
        let region_bytes = pay.len().saturating_sub(usize::from(self.info.version >= 3)) as u32;
        pay.extend_from_slice(wsc_part);
        let start = out.len();
        out.extend_from_slice(FRAME_MAGIC);
        put32(out, pay.len() as u32);
        put32(out, frame_no);
        out.push(if key { 0 } else { 1 });
        out.push(ns as u8);
        put16(out, u16::from(ltr_save));
        put32(out, crc32(&pay));
        out.extend_from_slice(&pay);
        self.index.push(self.pos | if key { 1 << 63 } else { 0 });
        self.pos += (out.len() - start) as u64;
        (region_bytes, regions.len() as u32)
    }

    /// Collect a pending frame's region AUs and emit its record. If the platform codec failed,
    /// its regions carry an empty IDR (the decoder shows them blank; the WSC part is unaffected,
    /// it never coded or referenced region pixels) and hybrid mode is off from the next plan on.
    fn emit_pending(&mut self, out: &mut Vec<u8>, p: Pending) -> (u32, u32) {
        let coded = self.hy.as_mut().and_then(|h| h.worker.wait()).unwrap_or(Err(()));
        let regions = coded.unwrap_or_else(|()| {
            if let Some(h) = self.hy.as_mut() {
                h.fail();
            }
            let blank = RegionAu { idr: true, params: vec![Vec::new()], data: Vec::new() };
            p.rects.iter().map(|&r| (r, blank.clone())).collect()
        });
        self.emit_record(out, p.frame_no, p.key, p.ns, p.ltr_save, &regions, &p.wsc_part)
    }

    /// End of stream: emits a pending (async) frame, then the seek index.
    pub fn finish(&mut self) -> Vec<u8> {
        let mut o = Vec::new();
        if let Some(p) = self.hy.as_mut().and_then(|h| h.pending.take()) {
            self.emit_pending(&mut o, p);
        }
        o.extend_from_slice(INDEX_MAGIC);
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

fn color(f: &[u8], o: usize, c: usize) -> u32 {
    let v = u32::from(f[o]) | u32::from(f[o + 1]) << 8 | u32::from(f[o + 2]) << 16;
    if c == 4 {
        v | u32::from(f[o + 3]) << 24
    } else {
        v
    }
}

/// Source frame/rows for a reference id: (buffer, y offset subtracted from absolute rows).
fn ref_buf<'a>(fr: &'a FrameV2<'a>, band: &'a [u8], ya: usize, r: u8) -> (&'a [u8], usize) {
    match r {
        REF_PREV => (fr.prev, 0),
        REF_LTR => (fr.ltr.unwrap_or(&[]), 0),
        _ => (band, ya),
    }
}

#[allow(clippy::too_many_arguments)]
fn vec_ok(fr: &FrameV2<'_>, ya: usize, x0: usize, y0: usize, tw: usize, th: usize, v: V3) -> bool {
    let g = &fr.g;
    let m = Mv { dx: v.dx, dy: v.dy };
    let (rx, ry) = (x0 as i64 + i64::from(v.dx), y0 as i64 + i64::from(v.dy));
    // v3: never reference pixels that came from a region sub-stream
    match v.r {
        REF_PREV => !fr.key && ref_in_bounds(g, x0, y0, tw, th, m) && !mask_overlaps(g, fr.prev_mask, rx, ry, tw, th),
        REF_LTR => {
            fr.ltr.is_some() && ref_in_bounds(g, x0, y0, tw, th, m) && !mask_overlaps(g, fr.ltr_mask, rx, ry, tw, th)
        }
        _ => fr.cfg.ibc && ibc_valid(g, ya, x0, y0, tw, th, m) && !mask_overlaps(g, fr.cur_mask, rx, ry, tw, th),
    }
}

/// Exact match of the current tile (in `band`) with reference `v`.
#[allow(clippy::too_many_arguments)]
fn exact(fr: &FrameV2<'_>, band: &[u8], ya: usize, x0: usize, y0: usize, tw: usize, th: usize, v: V3) -> bool {
    let g = &fr.g;
    let c = g.c;
    let (src, off) = ref_buf(fr, band, ya, v.r);
    let sx = (x0 as i64 + i64::from(v.dx)) as usize;
    (0..th).all(|y| {
        let sy = ((y0 + y) as i64 + i64::from(v.dy)) as usize - off;
        let ao = ((y0 + y - ya) * g.w + x0) * c;
        let bo = (sy * g.w + sx) * c;
        band[ao..ao + tw * c] == src[bo..bo + tw * c]
    })
}

/// A slice's rows of the frame being coded: read-only (lossless: the caller's frame, no copy) or
/// writable (near-lossless: the closed-loop reconstruction replaces lossy tiles).
pub(crate) trait BandBuf {
    fn r(&self) -> &[u8];
    fn w(&mut self) -> Option<&mut [u8]>;
}
impl BandBuf for &[u8] {
    fn r(&self) -> &[u8] {
        self
    }
    fn w(&mut self) -> Option<&mut [u8]> {
        None
    }
}
impl BandBuf for &mut [u8] {
    fn r(&self) -> &[u8] {
        self
    }
    fn w(&mut self) -> Option<&mut [u8]> {
        Some(self)
    }
}

fn model_slice<B: BandBuf>(fr: &FrameV2<'_>, st: &mut SliceState, bandv: &mut B, ya: usize, s: usize, ns: usize) {
    let g = fr.g;
    let (ch, t) = (g.c, g.t);
    let tt = t * t;
    let cfg = fr.cfg;
    let pmax = cfg.palette_max as usize;
    // reset per-frame state, keep capacity
    st.syms.clear();
    st.tsyms.clear();
    st.hist.clear();
    st.hist.resize(NCTX2 * 256, 0);
    st.modes = [0; NMODES2];
    for b in [&mut st.cp, &mut st.rp, &mut st.zp] {
        b.resize(4 * tt, 0);
    }
    st.err.resize(12 * tt, 0);
    st.idx.resize(tt, 0);
    st.alpha.resize(tt, 0);
    st.pxbuf.resize(tt * 4, 0);
    const HS: usize = 1024;
    st.hkey.resize(HS, 0);
    st.hcnt.resize(HS, 0);
    st.hpos.resize(HS, 0);
    st.hused.resize(HS, false);
    if cfg.ccache {
        st.cc.get_or_insert_with(ColourCache::new).clear();
    } else {
        st.cc = None;
    }
    st.vlist.clear();
    st.mru.clear();
    st.vuse.clear();
    st.refs = [0; 3];
    let (r0, r1) = (slice_row(s, ns, g.th), slice_row(s + 1, ns, g.th));
    st.tilevec.clear();
    st.tilevec.resize((r1 - r0) * g.tw, None);

    let bl = bl();
    {
        let band = bandv.r();
        // Anchors of this band for intra block copy (only if something in the band changed).
        st.anchors.clear();
        let band_changed = fr.key || fr.changed[r0 * g.tw..r1 * g.tw].iter().any(|&c| c != 0);
        if cfg.ibc && band_changed && g.w >= L {
            let mut y = ya.div_ceil(S) * S;
            while y < ya + band.len() / (g.w * ch) {
                let mut h = 0u64;
                let (mut run, mut last) = (0usize, u32::MAX);
                for x in 0..g.w {
                    let pv = pix(&g, band, x, y - ya);
                    run = if x > 0 && pv == last { run + 1 } else { 1 }; // O(1) flatness
                    last = pv;
                    let p = u64::from(pv);
                    h = if x >= L {
                        h.wrapping_sub(u64::from(pix(&g, band, x - L, y - ya)).wrapping_mul(bl))
                            .wrapping_mul(HB)
                            .wrapping_add(p)
                    } else {
                        h.wrapping_mul(HB).wrapping_add(p)
                    };
                    if x + 1 >= L && run < L && anchor(h) {
                        st.anchors.push((h | 1, ((y as u32) << 16) | (x + 1 - L) as u32));
                    }
                }
                y += S;
            }
        }
        if cfg.ibc {
            st.ibc.reset(st.anchors.len());
            for &(k, at) in &st.anchors {
                st.ibc.insert(k, at);
            }
        }
    }
    let mut prevmode = SKIP;
    let hslot = |col: u32| (col.wrapping_mul(0x9E37_79B1) >> 22) as usize & (HS - 1);
    let mut upvec = std::mem::take(&mut st.upvec);
    upvec.clear();
    upvec.resize(g.tw, None);
    for ty in r0..r1 {
        let mut leftvec: Option<V3> = None;
        for tx in 0..g.tw {
            let ti = ty * g.tw + tx;
            let (x0, y0) = (tx * t, ty * t);
            let (tw, th) = g.tile_dims(tx, ty);
            if mask_at(fr.cur_mask, ti) {
                // carried by the region sub-stream: no WSC symbols for this tile
                leftvec = None;
                upvec[tx] = None;
                continue;
            }
            let in_prev_region = mask_at(fr.prev_mask, ti);
            let changed = fr.changed[ti] != 0 || in_prev_region;
            let mut mode = usize::MAX;
            let mut vsel: Option<V3> = None;
            if !fr.key && !changed {
                mode = SKIP;
                if fr.near > 0 {
                    // unchanged source, but the reference may be a lossy reconstruction: the
                    // decoder copies it, so the encoder's reconstruction must too
                    for y in 0..th {
                        let o = ((y0 + y) * g.w + x0) * ch;
                        let d = ((y0 + y - ya) * g.w + x0) * ch;
                        if let Some(bw) = bandv.w() {
                            bw[d..d + tw * ch].copy_from_slice(&fr.prev[o..o + tw * ch]);
                        }
                    }
                }
            }
            let band = bandv.r();
            // --- candidate vectors: LTR, neighbours, slice MRU, motion-search and IBC hits
            let mut hits: [Option<V3>; 4] = [None; 4];
            if mode == usize::MAX {
                let mut nh = 0;
                if fr.ltr_eq[ti] != 0 {
                    hits[nh] = Some(V3 { dx: 0, dy: 0, r: REF_LTR });
                    nh += 1;
                }
                // propagation inside the slice: try the left/up tile's vector first
                let mut prop = None;
                for v in [leftvec, upvec[tx]].into_iter().flatten() {
                    if prop.is_none() && vec_ok(fr, ya, x0, y0, tw, th, v) && exact(fr, band, ya, x0, y0, tw, th, v) {
                        prop = Some(v);
                    }
                }
                if let Some(v) = prop {
                    hits[nh] = Some(v);
                    nh += 1;
                }
                for v in fr.hits_prev[ti].iter().flatten() {
                    if nh < 4 && !hits[..nh].contains(&Some(*v)) {
                        hits[nh] = Some(*v);
                        nh += 1;
                    }
                }
                if prop.is_none() && cfg.ibc && cfg.motion_search && g.w >= L && x0 + L <= g.w && nh < 4 {
                    // intra block copy: hash lookups in this slice's own (already coded) rows
                    let xend = (x0 + t).min(g.w - L + 1);
                    'rows: for r in 0..S.min(th) {
                        let y = y0 + r;
                        let yl = y - ya;
                        let mut h = 0u64;
                        let (mut run, mut last) = (0usize, u32::MAX);
                        for i in 0..L {
                            let pv = pix(&g, band, x0 + i, yl);
                            run = if i > 0 && pv == last { run + 1 } else { 1 };
                            last = pv;
                            h = h.wrapping_mul(HB).wrapping_add(u64::from(pv));
                        }
                        for x in x0..xend {
                            if x > x0 {
                                let pv = pix(&g, band, x - 1 + L, yl);
                                run = if pv == last { run + 1 } else { 1 };
                                last = pv;
                                h = h
                                    .wrapping_sub(u64::from(pix(&g, band, x - 1, yl)).wrapping_mul(bl))
                                    .wrapping_mul(HB)
                                    .wrapping_add(u64::from(pv));
                            }
                            if !anchor(h) || run >= L {
                                continue;
                            }
                            if let Some(at) = st.ibc.get(h | 1) {
                                let v = V3 {
                                    dx: (at & 0xffff) as i32 - x as i32,
                                    dy: (at >> 16) as i32 - y as i32,
                                    r: REF_CUR,
                                };
                                if (v.dx != 0 || v.dy != 0)
                                    && !hits[..nh].contains(&Some(v))
                                    && vec_ok(fr, ya, x0, y0, tw, th, v)
                                {
                                    hits[nh] = Some(v);
                                    break 'rows;
                                }
                            }
                        }
                    }
                }
                // exact copy?
                // at most 4 hits + 2 neighbours + 4 MRU + 4 popular: fixed array, no allocation
                let mut cands = [ZERO_PREV; 14];
                let mut ncand = 0;
                for v in hits
                    .iter()
                    .flatten()
                    .copied()
                    .chain([leftvec, upvec[tx]].into_iter().flatten())
                    .chain(st.mru.iter().copied())
                    .chain(fr.popular.iter().copied())
                {
                    if ncand < cands.len() && !cands[..ncand].contains(&v) {
                        cands[ncand] = v;
                        ncand += 1;
                    }
                }
                for &v in &cands[..ncand] {
                    if vec_ok(fr, ya, x0, y0, tw, th, v) && exact(fr, band, ya, x0, y0, tw, th, v) {
                        mode = MOVE;
                        vsel = Some(v);
                        break;
                    }
                }
                st.tilevec[(ty - r0) * g.tw + tx] = vsel.or(hits[0]);
            }
            // --- colours
            let mut ncol = 0usize;
            st.used_slots.clear();
            if mode == usize::MAX {
                st.pal.clear();
                let mut lastc = 0u32;
                let mut lastslot: Option<usize> = None;
                let mut y = 0;
                while y < th && ncol <= pmax {
                    let ro = ((y0 + y - ya) * g.w + x0) * ch;
                    for x in 0..tw {
                        let col = color(band, ro + x * ch, ch);
                        if let Some(ls) = lastslot {
                            if col == lastc {
                                st.hcnt[ls] += 1;
                                continue;
                            }
                        }
                        let mut k = hslot(col);
                        while st.hused[k] && st.hkey[k] != col {
                            k = (k + 1) & (HS - 1);
                        }
                        if !st.hused[k] {
                            st.hused[k] = true;
                            st.hkey[k] = col;
                            st.hcnt[k] = 0;
                            st.used_slots.push(k);
                            ncol += 1;
                        }
                        st.hcnt[k] += 1;
                        lastc = col;
                        lastslot = Some(k);
                    }
                    y += 1;
                }
                if ncol == 1 {
                    mode = SOLID;
                }
            }
            let natural = cfg.fast_natural && ncol > ((tw * th * 3) / 4).min(pmax);
            let mut best = i64::MAX;
            if mode == usize::MAX && natural && fr.near > 0 {
                // natural content in a stream that allows it: near-lossless, no trials
                mode = NEAR;
            } else if mode == usize::MAX {
                load_planes(&g, band, x0, y0 - ya, tw, th, &mut st.cp, tt);
                st.b_intra.clear();
                if cfg.fast_kernels {
                    crate::fastenc::intra_enc(&st.cp, tt, tw, th, ch, &mut st.b_intra, &mut st.fast);
                } else {
                    let _ = intra_tile(&mut EncIo(&mut st.b_intra), &mut st.cp, tt, tw, th, ch);
                }
                best = est_cost(&st.b_intra, ch);
                mode = INTRA;
                if !natural && ncol <= pmax {
                    for &k in &st.used_slots {
                        st.pal.push((st.hcnt[k], st.hkey[k]));
                    }
                    st.pal.sort_by(|a, b| b.0.cmp(&a.0).then(a.1.cmp(&b.1)));
                    for (i, &(_, col)) in st.pal.iter().enumerate() {
                        let mut k = hslot(col);
                        while st.hkey[k] != col {
                            k = (k + 1) & (HS - 1);
                        }
                        st.hpos[k] = i;
                    }
                    for y in 0..th {
                        let ro = ((y0 + y - ya) * g.w + x0) * ch;
                        for x in 0..tw {
                            let col = color(band, ro + x * ch, ch);
                            let mut k = hslot(col);
                            while st.hkey[k] != col {
                                k = (k + 1) & (HS - 1);
                            }
                            st.idx[y * tw + x] = st.hpos[k] as u8;
                        }
                    }
                    st.b_pal.clear();
                    let _ = pal_tile(&mut EncIo(&mut st.b_pal), &mut st.idx, tw, th, ncol);
                    let ccost: i64 = st
                        .pal
                        .iter()
                        .map(|&(_, col)| match &st.cc {
                            Some(cc) if cc.find(col).is_some() => 6 * 256,
                            _ => (ch as i64 * 6 + 1) * 256,
                        })
                        .sum();
                    let c = est_cost(&st.b_pal, 1) + ccost + 8 * 256;
                    if c < best {
                        best = c;
                        mode = PAL;
                    }
                    // BLEND: bg = most frequent colour, fg = most distant frequent colour
                    if cfg.blend && ncol >= 3 {
                        let bg = st.pal[0].1;
                        let dist = |a: u32, b: u32| -> i64 {
                            (0..ch)
                                .map(|c| (((a >> (8 * c)) & 255) as i64 - ((b >> (8 * c)) & 255) as i64).pow(2))
                                .sum()
                        };
                        let fg = st.pal[1..]
                            .iter()
                            .filter(|p| p.0 >= 2)
                            .max_by(|a, b| dist(a.1, bg).cmp(&dist(b.1, bg)).then(b.1.cmp(&a.1)))
                            .map_or(st.pal[1].1, |p| p.1);
                        let d2 = dist(fg, bg).max(1);
                        for y in 0..th {
                            let ro = ((y0 + y - ya) * g.w + x0) * ch;
                            for x in 0..tw {
                                let i = y * tw + x;
                                let mut dot = 0i64;
                                for c in 0..ch {
                                    let v = i64::from(band[ro + x * ch + c]);
                                    let b = ((bg >> (8 * c)) & 255) as i64;
                                    let f = ((fg >> (8 * c)) & 255) as i64;
                                    dot += (v - b) * (f - b);
                                    st.pxbuf[i * ch + c] = v as u8;
                                }
                                st.alpha[i] = ((dot * 255 + d2 / 2) / d2).clamp(0, 255) as u8;
                            }
                        }
                        st.b_blend.clear();
                        let _ =
                            blend_tile(&mut EncIo(&mut st.b_blend), &mut st.pxbuf, &mut st.alpha, bg, fg, tw, th, ch);
                        let ccost: i64 = [bg, fg]
                            .iter()
                            .map(|&col| match &st.cc {
                                Some(cc) if cc.find(col).is_some() => 6 * 256,
                                _ => (ch as i64 * 6 + 1) * 256,
                            })
                            .sum();
                        let c = est_cost(&st.b_blend, 1 + ch) + ccost;
                        if c < best {
                            best = c;
                            mode = BLEND;
                            st.pal.truncate(0);
                            st.pal.push((0, bg));
                            st.pal.push((0, fg));
                        }
                    }
                }
                // MIX candidates
                let have_prev = !fr.key && !in_prev_region;
                let mut mixc = [ZERO_PREV; 2];
                let mut nmix = 0;
                if have_prev {
                    let cheap_zero = !natural || {
                        // natural tiles: only try the zero vector if it is already close
                        let mut sad = 0u64;
                        let mut n = 0u64;
                        for y in (0..th).step_by(4) {
                            let ao = ((y0 + y - ya) * g.w + x0) * ch;
                            let bo = ((y0 + y) * g.w + x0) * ch;
                            for k in (0..tw * ch).step_by(3) {
                                sad += u64::from(band[ao + k].abs_diff(fr.prev[bo + k]));
                                n += 1;
                            }
                        }
                        sad < 3 * n
                    };
                    if cheap_zero {
                        nmix = 1; // mixc[0] = ZERO_PREV
                    }
                }
                let second =
                    hits[0].or(leftvec).or(upvec[tx]).or(st.mru.first().copied()).or(fr.popular.first().copied());
                if let Some(v) = second {
                    if v != ZERO_PREV && vec_ok(fr, ya, x0, y0, tw, th, v) {
                        mixc[nmix] = v;
                        nmix += 1;
                    }
                }
                if nmix > cfg.mix_candidates.max(1) as usize && hits[0].is_some() {
                    mixc[0] = mixc[1]; // one candidate: a motion hit beats the zero vector
                }
                let nmix = nmix.min(cfg.mix_candidates.max(1) as usize);
                if have_prev {
                    load_planes(&g, fr.prev, x0, y0, tw, th, &mut st.zp, tt);
                }
                for (k, &v) in mixc[..nmix].iter().enumerate() {
                    let with_zero = have_prev && v != ZERO_PREV;
                    let (src, off) = ref_buf(fr, band, ya, v.r);
                    let rx = (x0 as i64 + i64::from(v.dx)) as usize;
                    let ry = (y0 as i64 + i64::from(v.dy)) as usize - off;
                    if v == ZERO_PREV {
                        st.rp.copy_from_slice(&st.zp);
                    } else {
                        load_planes(&g, src, rx, ry, tw, th, &mut st.rp, tt);
                    }
                    st.b_mix2.clear();
                    let r0p = if with_zero { Some(&st.zp[..]) } else { None };
                    if cfg.fast_kernels {
                        crate::fastenc::mix_enc(&st.cp, &st.rp, r0p, tt, tw, th, ch, &mut st.b_mix2, &mut st.fast);
                    } else {
                        let _ =
                            mix_tile(&mut EncIo(&mut st.b_mix2), &mut st.cp, &st.rp, r0p, tt, &mut st.err, tw, th, ch);
                    }
                    let cost = est_cost(&st.b_mix2, ch) + if k > 0 { 8 * 256 } else { 0 };
                    if cost < best {
                        best = cost;
                        mode = MIX;
                        vsel = Some(v);
                        std::mem::swap(&mut st.b_mix, &mut st.b_mix2);
                    }
                }
            }
            let _ = best;
            for &k in &st.used_slots {
                st.hused[k] = false;
            }
            // --- emit
            let vid = |st: &mut SliceState, v: V3| -> u32 {
                let k = match st.vlist.iter().position(|&x| x == v) {
                    Some(k) => k,
                    None => {
                        st.vlist.push(v);
                        st.vlist.len() - 1
                    }
                };
                st.refs[usize::from(v.r)] += 1;
                match st.vuse.iter_mut().find(|e| e.0 == v) {
                    Some(e) => e.1 += 1,
                    None => st.vuse.push((v, 1)),
                }
                if let Some(p) = st.mru.iter().position(|&x| x == v) {
                    st.mru.remove(p);
                }
                st.mru.insert(0, v);
                st.mru.truncate(4);
                k as u32
            };
            // the vector list is limited to 255 entries per slice; fall back to INTRA beyond that
            if (mode == MOVE || mode == MIX) && st.vlist.len() >= 255 && !st.vlist.contains(&vsel.unwrap_or(ZERO_PREV))
            {
                mode = INTRA;
                load_planes(&g, band, x0, y0 - ya, tw, th, &mut st.cp, tt);
                st.b_intra.clear();
                let _ = intra_tile(&mut EncIo(&mut st.b_intra), &mut st.cp, tt, tw, th, ch);
            }
            let push = |st: &mut SliceState, ctx: usize, sym: u32| st.tsyms.push((ctx << 8 | sym as usize) as u16);
            push(st, mode_ctx(prevmode), mode as u32);
            prevmode = mode;
            match mode {
                MOVE => {
                    let k = vid(st, vsel.unwrap_or(ZERO_PREV));
                    push(st, C_MV, k);
                }
                MIX => {
                    let k = vid(st, vsel.unwrap_or(ZERO_PREV));
                    push(st, C_MV, k);
                    let b = std::mem::take(&mut st.b_mix);
                    st.tsyms.extend_from_slice(&b);
                    st.b_mix = b;
                }
                SOLID => {
                    let o = ((y0 - ya) * g.w + x0) * ch;
                    for c in 0..ch {
                        push(st, C_SOLID + c, u32::from(band[o + c]));
                    }
                }
                PAL | BLEND => {
                    if mode == PAL {
                        push(st, C_PALN, (ncol - 2) as u32);
                    }
                    let mut cc = st.cc.take();
                    let pal = std::mem::take(&mut st.pal);
                    for &(_, col) in &pal {
                        match cc.as_mut() {
                            Some(cc) => {
                                let _ = code_colour(&mut EncIo(&mut st.tsyms), cc, col, ch);
                            }
                            None => {
                                // cache disabled (ablation): always "explicit"
                                push(st, C_CC, 0);
                                for c in 0..ch {
                                    push(st, C_PALC + c, (col >> (8 * c)) & 255);
                                }
                            }
                        }
                    }
                    st.cc = cc;
                    st.pal = pal;
                    let b = std::mem::take(if mode == PAL { &mut st.b_pal } else { &mut st.b_blend });
                    st.tsyms.extend_from_slice(&b);
                    if mode == PAL {
                        st.b_pal = b;
                    } else {
                        st.b_blend = b;
                    }
                }
                NEAR => {
                    for y in 0..th {
                        let ro = ((y0 + y - ya) * g.w + x0) * ch;
                        st.pxbuf[y * tw * ch..(y + 1) * tw * ch].copy_from_slice(&band[ro..ro + tw * ch]);
                    }
                    st.b_near.clear();
                    let _ = near_tile(&mut EncIo(&mut st.b_near), &mut st.pxbuf, fr.near, tw, th, ch);
                    // closed loop: the reconstruction replaces the source in this frame
                    if let Some(bw) = bandv.w() {
                        for y in 0..th {
                            let ro = ((y0 + y - ya) * g.w + x0) * ch;
                            bw[ro..ro + tw * ch].copy_from_slice(&st.pxbuf[y * tw * ch..(y + 1) * tw * ch]);
                        }
                    }
                    let b = std::mem::take(&mut st.b_near);
                    st.tsyms.extend_from_slice(&b);
                    st.b_near = b;
                }
                INTRA => {
                    let b = std::mem::take(&mut st.b_intra);
                    st.tsyms.extend_from_slice(&b);
                    st.b_intra = b;
                }
                _ => {}
            }
            st.modes[mode] += 1;
            let mine = if mode == MOVE || mode == MIX { vsel } else { st.tilevec[(ty - r0) * g.tw + tx] };
            leftvec = mine.filter(|v| *v != ZERO_PREV);
            upvec[tx] = leftvec;
        }
    }
    // slice stream = vector list, then tiles
    let mut syms = std::mem::take(&mut st.syms);
    let mut push = |ctx: usize, sym: u32| syms.push((ctx << 8 | sym as usize) as u16);
    push(C_VEC, st.vlist.len() as u32);
    for v in &st.vlist {
        let dx = v.dx as i16 as u16;
        let dy = v.dy as i16 as u16;
        push(C_VEC + 1, u32::from(dx & 255));
        push(C_VEC + 2, u32::from(dx >> 8));
        push(C_VEC + 3, u32::from(dy & 255));
        push(C_VEC + 4, u32::from(dy >> 8));
        push(C_VEC + 5, u32::from(v.r));
    }
    st.upvec = upvec;
    // `syms` holds only the short vector-list prefix; the tile symbols stay in `tsyms` and the
    // rANS coder walks both (no concatenated copy of a slice's symbols).
    for &v in syms.iter().chain(&st.tsyms) {
        st.hist[usize::from(v)] += 1;
    }
    st.syms = syms;
}

/// Previous-frame hash lookups for one tile row (same scheme as v1's search, run per row in
/// parallel; propagation follows the row from the left).
#[allow(clippy::too_many_arguments)]
fn lookup_row(
    g: &Geo,
    cur: &[u8],
    prev: &[u8],
    table: &AnchorTable,
    ltr: Option<(&[u8], &AnchorTable)>,
    changed: &[u8],
    prev_region: &[u8],
    ty: usize,
) -> (Vec<Hits>, Vec<(V3, u32)>) {
    let bl = bl();
    let mut out: Vec<Hits> = vec![[None; 2]; g.tw];
    let mut votes: Vec<(V3, u32)> = Vec::new();
    let mut vote = |v: V3| match votes.iter_mut().find(|e| e.0 == v) {
        Some(e) => e.1 += 1,
        None => votes.push((v, 1)),
    };
    for tx in 0..g.tw {
        let t = ty * g.tw + tx;
        let (x0, y0) = (tx * g.t, ty * g.t);
        if changed[t] == 0 || x0 + L > g.w || mask_at(prev_region, t) {
            continue;
        }
        let (tw, th) = g.tile_dims(tx, ty);
        if tx > 0 {
            if let Some(v) = out[tx - 1][0] {
                let m = Mv { dx: v.dx, dy: v.dy };
                let src = if v.r == REF_LTR { ltr.map_or(prev, |l| l.0) } else { prev };
                if ref_in_bounds(g, x0, y0, tw, th, m) && block_eq(g, cur, src, x0, y0, tw, th, m) {
                    out[tx][0] = Some(v);
                    vote(v);
                    continue;
                }
            }
        }
        let xend = (x0 + g.t).min(g.w - L + 1);
        let mut n = 0;
        'rows: for r in 0..S {
            let y = y0 + r;
            if y >= g.h {
                break;
            }
            let mut h = 0u64;
            let (mut run, mut last) = (0usize, u32::MAX);
            for i in 0..L {
                let pv = pix(g, cur, x0 + i, y);
                run = if i > 0 && pv == last { run + 1 } else { 1 };
                last = pv;
                h = h.wrapping_mul(HB).wrapping_add(u64::from(pv));
            }
            for x in x0..xend {
                if x > x0 {
                    let pv = pix(g, cur, x - 1 + L, y);
                    run = if pv == last { run + 1 } else { 1 };
                    last = pv;
                    h = h
                        .wrapping_sub(u64::from(pix(g, cur, x - 1, y)).wrapping_mul(bl))
                        .wrapping_mul(HB)
                        .wrapping_add(u64::from(pv));
                }
                if !anchor(h) || run >= L {
                    continue;
                }
                let found = [
                    table.get(h | 1).map(|at| (at, REF_PREV)),
                    ltr.and_then(|l| l.1.get(h | 1)).map(|at| (at, REF_LTR)),
                ];
                for (at, r) in found.into_iter().flatten() {
                    let v = V3 { dx: (at & 0xffff) as i32 - x as i32, dy: (at >> 16) as i32 - y as i32, r };
                    if v != ZERO_PREV && out[tx][0] != Some(v) && n < 2 {
                        out[tx][n] = Some(v);
                        vote(v);
                        n += 1;
                    }
                }
                if n == 2 {
                    break 'rows;
                }
            }
        }
    }
    (out, votes)
}

/// Anchors of one frame row (every S-th row), for the lazily built motion-search tables.
fn anchors_row(g: &Geo, f: &[u8], y: usize, region: &[u8]) -> Vec<(u64, u32)> {
    let mut out = Vec::new();
    if y >= g.h || g.w < L {
        return out;
    }
    let bl = bl();
    let mut h = 0u64;
    let (mut run, mut last) = (0usize, u32::MAX);
    let ty = y / g.t;
    for x in 0..g.w {
        let pv = pix(g, f, x, y);
        run = if x > 0 && pv == last { run + 1 } else { 1 }; // O(1) flatness (was a 32-px scan)
        last = pv;
        let p = u64::from(pv);
        h = if x >= L {
            h.wrapping_sub(u64::from(pix(g, f, x - L, y)).wrapping_mul(bl)).wrapping_mul(HB).wrapping_add(p)
        } else {
            h.wrapping_mul(HB).wrapping_add(p)
        };
        // windows touching a video region of this (reference) frame can never be referenced
        let in_region = !region.is_empty()
            && x + 1 >= L
            && (region[ty * g.tw + (x + 1 - L) / g.t] != 0 || region[ty * g.tw + x / g.t] != 0);
        if x + 1 >= L && run < L && !in_region && anchor(h) {
            out.push((h | 1, ((y as u32) << 16) | (x + 1 - L) as u32));
        }
    }
    out
}

/// Distinct-colour test for one tile: more than 1/4 of its pixels have distinct colours. Lower
/// than the encoder fast path's 3/4 because video shown upscaled (Retina) repeats pixels; only
/// changed tiles that motion search could not explain are tested, and a region needs 4x4 tiles
/// that stay natural for 2+ frames, so anti-aliased text and moved images do not qualify.
fn tile_natural(g: &Geo, f: &[u8], tx: usize, ty: usize) -> bool {
    let (tw, th) = g.tile_dims(tx, ty);
    let need = tw * th / 4;
    // 8192 slots: at least 2x the largest tile (64x64), so probing always terminates
    let mut keys = [0u32; 8192];
    let mut used = [false; 8192];
    let mut n = 0;
    for y in 0..th {
        let o = ((ty * g.t + y) * g.w + tx * g.t) * g.c;
        for x in 0..tw {
            let q = &f[o + x * g.c..o + x * g.c + g.c];
            let col = u32::from(q[0])
                | u32::from(q[1]) << 8
                | u32::from(q[2]) << 16
                | if g.c == 4 { u32::from(q[3]) << 24 } else { 0 };
            let mut k = (col.wrapping_mul(0x9E37_79B1) >> 19) as usize & 8191;
            while used[k] && keys[k] != col {
                k = (k + 1) & 8191;
            }
            if !used[k] {
                used[k] = true;
                keys[k] = col;
                n += 1;
                if n > need {
                    return true;
                }
            }
        }
    }
    false
}

/// Bounding boxes (tile units, inclusive-exclusive) of 4-connected components of `active`.
fn components(g: &Geo, active: &[u8]) -> Vec<(usize, usize, usize, usize, usize)> {
    let mut seen = vec![false; active.len()];
    let mut out = Vec::new();
    let mut stack = Vec::new();
    for t0 in 0..active.len() {
        if active[t0] == 0 || seen[t0] {
            continue;
        }
        let (mut x0, mut y0, mut x1, mut y1, mut n) = (usize::MAX, usize::MAX, 0, 0, 0);
        stack.push(t0);
        seen[t0] = true;
        while let Some(t) = stack.pop() {
            let (x, y) = (t % g.tw, t / g.tw);
            (x0, y0, x1, y1, n) = (x0.min(x), y0.min(y), x1.max(x + 1), y1.max(y + 1), n + 1);
            let mut nb = |xx: usize, yy: usize| {
                let u = yy * g.tw + xx;
                if active[u] != 0 && !seen[u] {
                    seen[u] = true;
                    stack.push(u);
                }
            };
            if x > 0 {
                nb(x - 1, y);
            }
            if x + 1 < g.tw {
                nb(x + 1, y);
            }
            if y > 0 {
                nb(x, y - 1);
            }
            if y + 1 < g.th {
                nb(x, y + 1);
            }
        }
        out.push((x0, y0, x1, y1, n));
    }
    out
}

const MAX_REGIONS: usize = 4;
const MIN_REGION_TILES: usize = 4; // per side: 64x64 px with 16 px tiles
const SHRINK_AFTER: u32 = 60; // frames a region must be oversized before it shrinks

/// Track natural-content regions and code them with the platform codec. Returns the coded
/// regions and the (current, previous, long-term) tile masks for this frame. Any codec failure
/// disables hybrid mode for the rest of the stream; those tiles are then plain WSC.
#[allow(clippy::type_complexity, clippy::too_many_arguments)]
fn hybrid_regions(
    hy: Option<&mut Hybrid>,
    pool: Option<&Pool>,
    g: Geo,
    cur: &Arc<Vec<u8>>,
    changed: &[u8],
    hits: &[Hits],
    key: bool,
    frame_no: u32,
    scroll: Option<V3>,
) -> (Vec<Plan>, Vec<u8>, Vec<u8>, Vec<u8>) {
    {
        let Some(hy) = hy else { return (Vec::new(), Vec::new(), Vec::new(), Vec::new()) };
        let prev_mask = if key { Vec::new() } else { hy.prev_mask.clone() };
        let ltr_mask = if key { Vec::new() } else { hy.ltr_mask.clone() };
        if hy.failed {
            for (r, _) in hy.rects.drain(..) {
                hy.worker.end(usize::from(r.slot));
            }
            return (Vec::new(), Vec::new(), prev_mask, ltr_mask);
        }
        // content that scrolls carries its heat along: shift the heat map by the frame's dominant
        // vector (rounded to tiles), so a video inside a scrolling page is still detected
        if let Some(v) = scroll.filter(|v| v.r == REF_PREV) {
            let (sx, sy) = ((-v.dx as f64 / g.t as f64).round() as i64, (-v.dy as f64 / g.t as f64).round() as i64);
            if sx != 0 || sy != 0 {
                let (tw, th) = (g.tw as i64, g.th as i64);
                let (old_h, old_a) = (hy.heat.clone(), hy.active.clone());
                for ty in 0..th {
                    for tx in 0..tw {
                        let (ox, oy) = (tx - sx, ty - sy);
                        let t = (ty * tw + tx) as usize;
                        if ox >= 0 && oy >= 0 && ox < tw && oy < th {
                            let o = (oy * tw + ox) as usize;
                            hy.heat[t] = old_h[o];
                            hy.active[t] = old_a[o];
                        } else {
                            hy.heat[t] = 0;
                            hy.active[t] = 0;
                        }
                    }
                }
            }
        }
        // natural-content heat with hysteresis, only changed tiles can be natural
        let c2 = cur.clone();
        // candidates: changed tiles that motion search could not explain (scrolled photos and
        // emoji are moved content, not video)
        let chg: Vec<u8> = changed.iter().zip(hits).map(|(&c, h)| u8::from(c != 0 && h[0].is_none())).collect();
        let nat = pmap(pool, (0..g.th).collect(), move |_, ty| {
            (0..g.tw).map(|tx| u8::from(chg[ty * g.tw + tx] != 0 && tile_natural(&g, &c2, tx, ty))).collect::<Vec<u8>>()
        })
        .concat();
        for t in 0..hy.heat.len() {
            let h = hy.heat[t];
            hy.heat[t] = (h - h / 4).saturating_add(if nat[t] != 0 { 64 } else { 0 });
            hy.active[t] = if hy.heat[t] >= 100 {
                1
            } else if hy.heat[t] < 32 {
                0
            } else {
                hy.active[t]
            };
        }
        // candidate boxes: big enough, at least 30% filled, padded by one tile, merged if they touch
        let mut boxes: Vec<(usize, usize, usize, usize)> = components(&g, &hy.active)
            .into_iter()
            .filter(|&(x0, y0, x1, y1, n)| {
                x1 - x0 >= MIN_REGION_TILES && y1 - y0 >= MIN_REGION_TILES && n * 10 >= (x1 - x0) * (y1 - y0) * 3
            })
            .map(|(x0, y0, x1, y1, _)| {
                (x0.saturating_sub(1), y0.saturating_sub(1), (x1 + 1).min(g.tw), (y1 + 1).min(g.th))
            })
            .collect();
        let touch = |a: &(usize, usize, usize, usize), b: &(usize, usize, usize, usize)| {
            a.0 <= b.2 && b.0 <= a.2 && a.1 <= b.3 && b.1 <= a.3
        };
        let union = |a: (usize, usize, usize, usize), b: (usize, usize, usize, usize)| {
            (a.0.min(b.0), a.1.min(b.1), a.2.max(b.2), a.3.max(b.3))
        };
        loop {
            let mut merged = false;
            'outer: for i in 0..boxes.len() {
                for j in i + 1..boxes.len() {
                    if touch(&boxes[i], &boxes[j]) {
                        let b = boxes.remove(j);
                        boxes[i] = union(boxes[i], b);
                        merged = true;
                        break 'outer;
                    }
                }
            }
            if !merged {
                break;
            }
        }
        // stability: keep each slot's rect while the content fits; grow at once; shrink late
        let mut next: Vec<(RegionRect, u32, bool)> = Vec::new(); // (rect, oversize frames, needs IDR)
        let as_box =
            |r: &RegionRect| (usize::from(r.x), usize::from(r.y), usize::from(r.x + r.w), usize::from(r.y + r.h));
        let mk = |slot: u8, b: (usize, usize, usize, usize)| RegionRect {
            slot,
            x: b.0 as u16,
            y: b.1 as u16,
            w: (b.2 - b.0) as u16,
            h: (b.3 - b.1) as u16,
        };
        let area = |b: &(usize, usize, usize, usize)| (b.2 - b.0) * (b.3 - b.1);
        for (r, over) in &hy.rects {
            let rb = as_box(r);
            let mine: Vec<usize> = (0..boxes.len()).filter(|&i| touch(&boxes[i], &rb)).collect();
            if mine.is_empty() {
                hy.worker.end(usize::from(r.slot));
                continue;
            }
            let mut b = boxes[mine[0]];
            for &i in &mine[1..] {
                b = union(b, boxes[i]);
            }
            for &i in mine.iter().rev() {
                boxes.remove(i);
            }
            let inside = b.0 >= rb.0 && b.1 >= rb.1 && b.2 <= rb.2 && b.3 <= rb.3;
            if !inside {
                next.push((mk(r.slot, union(rb, b)), 0, true));
            } else if area(&rb) * 2 > area(&b) * 3 {
                let o = over + 1;
                if o >= SHRINK_AFTER {
                    next.push((mk(r.slot, b), 0, true));
                } else {
                    next.push((*r, o, false));
                }
            } else {
                next.push((*r, 0, false));
            }
        }
        boxes.sort_by_key(|b| std::cmp::Reverse(area(b)));
        for b in boxes {
            if next.len() >= MAX_REGIONS {
                break;
            }
            let slot = (0..8u8).find(|s| !next.iter().any(|n| n.0.slot == *s)).unwrap_or(0);
            next.push((mk(slot, b), 0, true));
        }
        // grown regions may now overlap: merge into the first, end the other
        loop {
            let mut merged = false;
            'o2: for i in 0..next.len() {
                for j in i + 1..next.len() {
                    let (a, b) = (as_box(&next[i].0), as_box(&next[j].0));
                    if a.0 < b.2 && b.0 < a.2 && a.1 < b.3 && b.1 < a.3 {
                        let gone = next.remove(j);
                        hy.worker.end(usize::from(gone.0.slot));
                        let slot = next[i].0.slot;
                        next[i] = (mk(slot, union(a, b)), 0, true);
                        merged = true;
                        break 'o2;
                    }
                }
            }
            if !merged {
                break;
            }
        }
        // plan: every keyframe and every region change is an IDR; pixels are copied out here so
        // the platform encoder can run concurrently with the WSC slices
        let mut plan = Vec::with_capacity(next.len());
        for (r, _, idr) in &next {
            let (x0, y0, w, h) = rect_pixels(&g, r);
            let mut buf = Vec::with_capacity(w * h * g.c);
            for y in y0..y0 + h {
                let o = (y * g.w + x0) * g.c;
                buf.extend_from_slice(&cur[o..o + w * g.c]);
            }
            plan.push(Plan { rect: *r, idr: key || *idr, w, h, pixels: buf });
        }
        hy.rects = next.into_iter().map(|(r, o, _)| (r, o)).collect();
        let rects: Vec<RegionRect> = plan.iter().map(|p| p.rect).collect();
        let cur_mask = rects_mask(&g, &rects);
        let _ = frame_no;
        (plan, cur_mask, prev_mask, ltr_mask)
    }
}

/// A region to be coded this frame.
pub(crate) struct Plan {
    rect: RegionRect,
    idr: bool,
    w: usize,
    h: usize,
    pixels: Vec<u8>,
}

/// Run the platform encoder over the planned regions. Err = the codec failed (caller falls back).
fn encode_plan(codec: &mut dyn RegionEncoder, plan: &[Plan], channels: usize, frame_no: u32) -> Coded {
    let mut out = Vec::with_capacity(plan.len());
    for p in plan {
        match codec.encode(usize::from(p.rect.slot), p.w, p.h, channels, &p.pixels, p.idr, u64::from(frame_no)) {
            Ok(au) => out.push((p.rect, au)),
            Err(_) => return Err(()),
        }
    }
    Ok(out)
}

/// Phase B: model every slice on its own band (parallel). Returns the slice states and, in
/// near-lossless mode, the reconstructed bands.
fn phase_b(
    pool: Option<&Pool>,
    sh: &Arc<Shared>,
    slices: Vec<SliceState>,
    ns: usize,
) -> Vec<(SliceState, Option<Vec<u8>>)> {
    let g = sh.g;
    let rb = g.w * g.c;
    let items: Vec<(SliceState, usize, usize, Option<Vec<u8>>)> = slices
        .into_iter()
        .enumerate()
        .map(|(s, st)| {
            let ya = slice_row(s, ns, g.th) * g.t;
            let yb = (slice_row(s + 1, ns, g.th) * g.t).min(g.h);
            let band = if sh.near > 0 { Some(sh.cur[ya * rb..yb * rb].to_vec()) } else { None };
            (st, ya, yb, band)
        })
        .collect();
    let sh2 = sh.clone();
    pmap(pool, items, move |s, (mut st, ya, yb, band)| {
        let fr = FrameV2 {
            g: sh2.g,
            cfg: sh2.cfg,
            key: sh2.key,
            prev: &sh2.prev,
            ltr: sh2.ltr.as_deref().map(|v| &v[..]),
            changed: &sh2.changed,
            ltr_eq: &sh2.ltr_eq,
            hits_prev: &sh2.hits_prev,
            near: sh2.near,
            popular: &sh2.popular,
            cur_mask: &sh2.cur_mask,
            prev_mask: &sh2.prev_mask,
            ltr_mask: &sh2.ltr_mask,
        };
        match band {
            Some(mut b) => {
                let mut bm: &mut [u8] = &mut b;
                model_slice(&fr, &mut st, &mut bm, ya, s, ns);
                (st, Some(b))
            }
            None => {
                let mut br: &[u8] = &sh2.cur[ya * rb..yb * rb];
                model_slice(&fr, &mut st, &mut br, ya, s, ns);
                (st, None)
            }
        }
    })
}
