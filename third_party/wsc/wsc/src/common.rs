//! Shared primitives: errors, byte I/O, CRC, entropy tables, rANS, tile kernels.
//! Everything here must stay bit-exact with the C++ reference (`research/wsc/src/wsc.cpp`).

use std::fmt;

/// Newest bitstream version written by default. The decoder reads 1 and 2.
pub const VERSION: u16 = 2;
/// Largest near-lossless error bound a v2 stream may declare.
pub const MAX_NEAR: u32 = 31;
pub const MAX_DIM: u32 = 16384;
pub const MAX_PIXELS: u64 = 1 << 26;
pub const HEADER_SIZE: usize = 32;
pub const FRAME_HEADER_SIZE: usize = 20;

pub(crate) const FILE_MAGIC: &[u8; 4] = b"WSCS";
pub(crate) const FRAME_MAGIC: &[u8; 4] = b"WSCF";
pub(crate) const INDEX_MAGIC: &[u8; 4] = b"WSCI";
pub(crate) const END_MAGIC: &[u8; 4] = b"WSCE";

/// A decode/encode failure. Messages are static; the decoder never panics on hostile input.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Error(pub &'static str);
impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.0)
    }
}
impl std::error::Error for Error {}
pub type Result<T> = std::result::Result<T, Error>;

/// Stream parameters (file header).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct StreamInfo {
    pub width: u32,
    pub height: u32,
    /// 3 = RGB-like, 4 = RGBA-like; any channel order with "green" second.
    pub channels: u32,
    pub fps_num: u32,
    pub fps_den: u32,
    /// Max frames between keyframes (0 = only the first frame).
    pub keyint: u32,
    /// 4 = 16x16 tiles (default), 5 = 32x32, 6 = 64x64.
    pub tile_log2: u32,
    /// Bitstream version: 1 (frozen, matches the C++ reference) or 2 (default).
    pub version: u16,
    /// v2 only: 0 = lossless stream; d > 0 allows NEAR tiles with per-channel error <= d.
    pub near_delta: u32,
}

impl Default for StreamInfo {
    fn default() -> Self {
        StreamInfo {
            width: 0,
            height: 0,
            channels: 3,
            fps_num: 30,
            fps_den: 1,
            keyint: 120,
            tile_log2: 4,
            version: VERSION,
            near_delta: 0,
        }
    }
}

impl StreamInfo {
    pub fn frame_bytes(&self) -> usize {
        self.width as usize * self.height as usize * self.channels as usize
    }
    pub(crate) fn valid(&self) -> bool {
        self.width >= 1
            && self.height >= 1
            && self.width <= MAX_DIM
            && self.height <= MAX_DIM
            && u64::from(self.width) * u64::from(self.height) <= MAX_PIXELS
            && (self.channels == 3 || self.channels == 4)
            && (4..=6).contains(&self.tile_log2)
            && self.fps_num != 0
            && self.fps_den != 0
            && (1..=3).contains(&self.version)
            && (self.version >= 2 || self.near_delta == 0)
            && self.near_delta <= MAX_NEAR
    }
}

// ------------------------------------------------------------------ byte helpers
pub(crate) fn put16(o: &mut Vec<u8>, v: u16) {
    o.extend_from_slice(&v.to_le_bytes());
}
pub(crate) fn put32(o: &mut Vec<u8>, v: u32) {
    o.extend_from_slice(&v.to_le_bytes());
}
pub(crate) fn put64(o: &mut Vec<u8>, v: u64) {
    o.extend_from_slice(&v.to_le_bytes());
}
pub(crate) fn putv(o: &mut Vec<u8>, mut v: u32) {
    while v >= 128 {
        o.push((v as u8) | 128);
        v >>= 7;
    }
    o.push(v as u8);
}
pub(crate) fn rd16(d: &[u8]) -> u16 {
    u16::from_le_bytes([d[0], d[1]])
}
pub(crate) fn rd32(d: &[u8]) -> u32 {
    u32::from_le_bytes([d[0], d[1], d[2], d[3]])
}
pub(crate) fn rd64(d: &[u8]) -> u64 {
    u64::from_le_bytes([d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]])
}

/// Bounds-checked forward reader.
pub(crate) struct Reader<'a> {
    d: &'a [u8],
    p: usize,
}
impl<'a> Reader<'a> {
    pub fn new(d: &'a [u8]) -> Self {
        Reader { d, p: 0 }
    }
    pub fn left(&self) -> usize {
        self.d.len() - self.p
    }
    pub fn pos(&self) -> usize {
        self.p
    }
    pub fn take(&mut self, n: usize) -> Result<&'a [u8]> {
        if self.left() < n {
            return Err(Error("truncated payload"));
        }
        let r = &self.d[self.p..self.p + n];
        self.p += n;
        Ok(r)
    }
    pub fn u8(&mut self) -> Result<u8> {
        Ok(self.take(1)?[0])
    }
    pub fn u16(&mut self) -> Result<u16> {
        Ok(rd16(self.take(2)?))
    }
    pub fn u32(&mut self) -> Result<u32> {
        Ok(rd32(self.take(4)?))
    }
    pub fn var(&mut self) -> Result<u32> {
        let mut v = 0u32;
        let mut s = 0;
        while s <= 28 {
            let b = self.u8()?;
            v |= u32::from(b & 127) << s;
            if b & 128 == 0 {
                return Ok(v);
            }
            s += 7;
        }
        Err(Error("bad varint"))
    }
}

const fn crc_table() -> [u32; 256] {
    let mut t = [0u32; 256];
    let mut i = 0;
    while i < 256 {
        let mut c = i as u32;
        let mut k = 0;
        while k < 8 {
            c = if c & 1 != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 };
            k += 1;
        }
        t[i] = c;
        i += 1;
    }
    t
}
static CRC_TABLE: [u32; 256] = crc_table();

/// CRC-32 (IEEE 802.3).
pub fn crc32(d: &[u8]) -> u32 {
    let mut c = 0xffff_ffffu32;
    for &b in d {
        c = CRC_TABLE[((c ^ u32::from(b)) & 255) as usize] ^ (c >> 8);
    }
    c ^ 0xffff_ffff
}

// ------------------------------------------------------------------ contexts and modes
pub(crate) const C_MODE: usize = 0; // 6
pub(crate) const C_MV: usize = 6; // 1
pub(crate) const C_SOLID: usize = 7; // 4
pub(crate) const C_PALN: usize = 11; // 1
pub(crate) const C_PALC: usize = 12; // 4
pub(crate) const C_PIDX: usize = 16; // 4
pub(crate) const C_INTRA: usize = 20; // 48
pub(crate) const C_INTER: usize = 68; // 48 (MIX residuals)
pub(crate) const NCTX: usize = 116; // v1 context count
                                    // v2 appends contexts after the v1 ones, so every v1 offset (and kernel) is unchanged.
pub(crate) const C_MODE67: usize = 116; // 2: previous mode 6/7 (BLEND/NEAR)
pub(crate) const C_VEC: usize = 118; // 6: per-slice vector list (count, dx lo/hi, dy lo/hi, ref)
pub(crate) const C_CC: usize = 124; // 1: colour cache symbol (0 = explicit, k = MRU slot k-1)
pub(crate) const C_BALPHA: usize = 125; // 8: BLEND alpha residual by activity
pub(crate) const C_BRES: usize = 133; // 12: BLEND colour residual by (channel, alpha class)
pub(crate) const C_NEAR: usize = 145; // 48: NEAR quantised residuals (plane bases as INTRA)
pub(crate) const NCTX2: usize = 193; // v2 context count
pub(crate) const NCTX_MAX: usize = NCTX2;
pub(crate) const CC_SIZE: usize = 63;
pub(crate) const PLANE_BASE: [usize; 4] = [0, 8, 24, 40];
pub(crate) const MAX_PALETTE: usize = 254;

pub(crate) const SKIP: usize = 0;
pub(crate) const MOVE: usize = 1;
pub(crate) const SOLID: usize = 2;
pub(crate) const PAL: usize = 3;
pub(crate) const INTRA: usize = 4;
pub(crate) const MIX: usize = 5;
pub(crate) const NMODES: usize = 6; // v1
pub(crate) const BLEND: usize = 6;
pub(crate) const NEAR: usize = 7;
pub(crate) const NMODES2: usize = 8;

/// Context for the tile-mode symbol given the previous tile's mode (v1 offsets kept for 0..5).
#[inline]
pub(crate) fn mode_ctx(prev: usize) -> usize {
    if prev < 6 {
        C_MODE + prev
    } else {
        C_MODE67 + prev - 6
    }
}

/// Vector reference frames (v2).
pub(crate) const REF_PREV: u8 = 0;
pub(crate) const REF_LTR: u8 = 1;
pub(crate) const REF_CUR: u8 = 2;

#[inline(always)]
pub(crate) fn bucket(g: i32) -> usize {
    match g {
        0 => 0,
        1..=2 => 1,
        3..=5 => 2,
        6..=11 => 3,
        12..=23 => 4,
        24..=47 => 5,
        48..=95 => 6,
        _ => 7,
    }
}
/// Difference mod 256 -> zigzag of its int8 value.
#[inline(always)]
pub(crate) fn zz(diff: i32) -> u32 {
    let s = i32::from(diff as u8 as i8);
    if s >= 0 {
        (2 * s) as u32
    } else {
        (-2 * s - 1) as u32
    }
}
#[inline(always)]
pub(crate) fn unzz(z: u32) -> i32 {
    let z = z as i32;
    if z & 1 != 0 {
        -((z + 1) >> 1)
    } else {
        z >> 1
    }
}

// ------------------------------------------------------------------ tables
pub(crate) const PROB_BITS: u32 = 12;
pub(crate) const PROB_SCALE: u32 = 1 << PROB_BITS;
pub(crate) const RANS_L: u32 = 1 << 23;

#[derive(Clone, Copy)]
pub(crate) struct Table {
    pub freq: [u16; 256],
    pub cum: [u16; 256],
    pub present: bool,
}
impl Default for Table {
    fn default() -> Self {
        Table { freq: [0; 256], cum: [0; 256], present: false }
    }
}

/// Normalize counts to 12-bit frequencies. Must match the C++ `build_table` exactly.
pub(crate) fn build_table(cnt: &[u32]) -> Table {
    let mut t = Table::default();
    let mut total = 0u64;
    let mut best: Option<usize> = None;
    for (i, &c) in cnt.iter().enumerate().take(256) {
        total += u64::from(c);
        if c != 0 && best.is_none_or(|b| c > cnt[b]) {
            best = Some(i);
        }
    }
    let Some(best) = best else { return t };
    t.present = true;
    let mut f = [0i32; 256];
    let mut sum = 0i32;
    for i in 0..256 {
        f[i] = if cnt[i] != 0 { (u64::from(cnt[i]) * u64::from(PROB_SCALE) / total).max(1) as i32 } else { 0 };
        sum += f[i];
    }
    let scale = PROB_SCALE as i32;
    if sum < scale {
        f[best] += scale - sum;
    }
    if sum > scale {
        let mut order: [usize; 256] = std::array::from_fn(|i| i);
        order.sort_by(|&a, &b| f[b].cmp(&f[a]).then(a.cmp(&b)));
        let mut excess = sum - scale;
        while excess > 0 {
            for &o in order.iter() {
                if excess <= 0 || f[o] <= 1 {
                    break;
                }
                let take = excess.min(((f[o] - 1) / 8).max(1));
                f[o] -= take;
                excess -= take;
            }
        }
    }
    let mut c = 0u32;
    for i in 0..256 {
        t.freq[i] = f[i] as u16;
        t.cum[i] = c as u16;
        c += f[i] as u32;
    }
    t
}

pub(crate) fn write_table(o: &mut Vec<u8>, t: &Table) {
    let syms: Vec<usize> = (0..256).filter(|&i| t.freq[i] != 0).collect();
    let n = syms.len();
    o.push((n - 1) as u8);
    if n == 1 {
        o.push(syms[0] as u8);
        return;
    }
    if n <= 32 {
        o.extend(syms.iter().map(|&s| s as u8));
    } else {
        let mut bm = [0u8; 32];
        for &s in &syms {
            bm[s >> 3] |= 1 << (s & 7);
        }
        o.extend_from_slice(&bm);
    }
    for &s in &syms[..n - 1] {
        putv(o, u32::from(t.freq[s]));
    }
}

/// Decoder LUT entry: sym | (freq-1) << 8 | cum << 20.
pub(crate) fn read_table(r: &mut Reader<'_>, lut: &mut Vec<u32>) -> Result<()> {
    let n = usize::from(r.u8()?) + 1;
    let mut syms = [0usize; 256];
    if n == 1 {
        syms[0] = usize::from(r.u8()?);
    } else if n <= 32 {
        for k in 0..n {
            syms[k] = usize::from(r.u8()?);
            if k > 0 && syms[k] <= syms[k - 1] {
                return Err(Error("table symbols not ascending"));
            }
        }
    } else {
        let bm = r.take(32)?;
        let mut k = 0;
        for i in 0..256 {
            if (bm[i >> 3] >> (i & 7)) & 1 != 0 {
                if k == n {
                    return Err(Error("table bitmap count mismatch"));
                }
                syms[k] = i;
                k += 1;
            }
        }
        if k != n {
            return Err(Error("table bitmap count mismatch"));
        }
    }
    let mut freq = [0u32; 256];
    let mut sum = 0u32;
    for f in freq.iter_mut().take(n - 1) {
        let v = r.var()?;
        if v == 0 || v >= PROB_SCALE {
            return Err(Error("bad table frequency"));
        }
        sum += v;
        if sum >= PROB_SCALE {
            return Err(Error("table frequencies overflow"));
        }
        *f = v;
    }
    freq[n - 1] = PROB_SCALE - sum;
    lut.clear();
    lut.resize(PROB_SCALE as usize, 0);
    let mut c = 0u32;
    for k in 0..n {
        let e = syms[k] as u32 | (freq[k] - 1) << 8 | c << 20;
        lut[c as usize..(c + freq[k]) as usize].fill(e);
        c += freq[k];
    }
    Ok(())
}

pub(crate) fn table_to_lut(t: &Table, lut: &mut Vec<u32>) {
    lut.clear();
    lut.resize(PROB_SCALE as usize, 0);
    for v in 0..256usize {
        let f = u32::from(t.freq[v]);
        if f == 0 {
            continue;
        }
        let c = u32::from(t.cum[v]);
        lut[c as usize..(c + f) as usize].fill(v as u32 | (f - 1) << 8 | c << 20);
    }
}

/// Backward-adaptive default table: history counts * 4 + 1 once the context has any history.
pub(crate) fn build_adaptive(acc: &[u32]) -> Table {
    let any = acc[..256].iter().any(|&v| v != 0);
    let mut c = [0u32; 256];
    if any {
        for (d, &a) in c.iter_mut().zip(acc) {
            *d = a.wrapping_mul(4).wrapping_add(1);
        }
    }
    build_table(&c)
}

/// Decay by 1/4 and add this frame's counts, only for contexts used in the frame.
pub(crate) fn history_add(acc: &mut [u32], h: &[u32]) {
    if !h[..256].iter().any(|&v| v != 0) {
        return;
    }
    for (a, &v) in acc[..256].iter_mut().zip(h) {
        *a = (*a - (*a >> 2)).wrapping_add(v);
    }
}

// ------------------------------------------------------------------ rANS
/// rANS-encode the concatenation `a ++ b` without materialising it.
pub(crate) fn rans_encode2(a: &[u16], b: &[u16], tabs: &[Table], out: &mut Vec<u8>) {
    let mut buf: Vec<u8> = Vec::with_capacity((a.len() + b.len()) / 4 + 16);
    let mut x = RANS_L;
    for &v in a.iter().chain(b).rev() {
        let t = &tabs[usize::from(v >> 8)];
        let s = usize::from(v & 255);
        let f = u32::from(t.freq[s]);
        let xmax = ((RANS_L >> PROB_BITS) << 8) * f;
        while x >= xmax {
            buf.push(x as u8);
            x >>= 8;
        }
        x = ((x / f) << PROB_BITS) + (x % f) + u32::from(t.cum[s]);
    }
    out.clear();
    if buf.is_empty() && x == RANS_L {
        return;
    }
    buf.extend_from_slice(&[(x >> 24) as u8, (x >> 16) as u8, (x >> 8) as u8, x as u8]);
    out.extend(buf.iter().rev());
}

pub(crate) fn rans_encode(syms: &[u16], tabs: &[Table], out: &mut Vec<u8>) {
    let mut buf: Vec<u8> = Vec::with_capacity(syms.len() / 4 + 16);
    let mut x = RANS_L;
    for &v in syms.iter().rev() {
        let t = &tabs[usize::from(v >> 8)];
        let s = usize::from(v & 255);
        let f = u32::from(t.freq[s]);
        let xmax = ((RANS_L >> PROB_BITS) << 8) * f;
        while x >= xmax {
            buf.push(x as u8);
            x >>= 8;
        }
        x = ((x / f) << PROB_BITS) + (x % f) + u32::from(t.cum[s]);
    }
    out.clear();
    if buf.is_empty() && x == RANS_L {
        return; // zero-entropy stream: no bytes at all
    }
    buf.extend_from_slice(&[(x >> 24) as u8, (x >> 16) as u8, (x >> 8) as u8, x as u8]);
    out.extend(buf.iter().rev());
}

/// Symbol coder used by the shared kernels: the encoder records symbols, the decoder decodes them.
pub(crate) trait Coder {
    const DEC: bool;
    fn code(&mut self, ctx: usize, sym: u32) -> Result<u32>;
}

pub(crate) struct EncIo<'a>(pub &'a mut Vec<u16>);
impl Coder for EncIo<'_> {
    const DEC: bool = false;
    #[inline(always)]
    fn code(&mut self, ctx: usize, sym: u32) -> Result<u32> {
        self.0.push((ctx << 8 | sym as usize) as u16);
        Ok(sym)
    }
}

pub(crate) struct DecIo<'a> {
    x: u32,
    d: &'a [u8],
    p: usize,
    luts: &'a [Vec<u32>],
    /// Decoded symbol counts (ctx*256+sym), feeding the table history. Caller zeroes it.
    pub hist: &'a mut [u32],
}
impl<'a> DecIo<'a> {
    pub fn new(d: &'a [u8], luts: &'a [Vec<u32>], hist: &'a mut [u32]) -> Result<Self> {
        if d.is_empty() {
            return Ok(DecIo { x: RANS_L, d, p: 0, luts, hist });
        }
        if d.len() < 4 {
            return Err(Error("rANS stream too short"));
        }
        let x = rd32(d);
        if !(RANS_L..(1 << 31)).contains(&x) {
            return Err(Error("bad rANS initial state"));
        }
        Ok(DecIo { x, d, p: 4, luts, hist })
    }
    pub fn finish(&self) -> Result<()> {
        if self.x != RANS_L || self.p != self.d.len() {
            return Err(Error("rANS stream did not end cleanly"));
        }
        Ok(())
    }
}
impl Coder for DecIo<'_> {
    const DEC: bool = true;
    #[inline(always)]
    fn code(&mut self, ctx: usize, _sym: u32) -> Result<u32> {
        let lut = &self.luts[ctx];
        if lut.is_empty() {
            return Err(Error("symbol in context without table"));
        }
        let v = lut[(self.x & (PROB_SCALE - 1)) as usize];
        let f = ((v >> 8) & 4095) + 1;
        let c = v >> 20;
        self.x = f * (self.x >> PROB_BITS) + (self.x & (PROB_SCALE - 1)) - c;
        while self.x < RANS_L {
            let Some(&b) = self.d.get(self.p) else {
                return Err(Error("rANS stream exhausted"));
            };
            self.x = (self.x << 8) | u32::from(b);
            self.p += 1;
        }
        let s = v & 255;
        self.hist[ctx * 256 + s as usize] += 1;
        Ok(s)
    }
}

// ------------------------------------------------------------------ geometry
#[derive(Clone, Copy)]
pub(crate) struct Geo {
    pub w: usize,
    pub h: usize,
    pub c: usize,
    pub t: usize,
    pub tw: usize,
    pub th: usize,
}
impl Geo {
    pub fn new(s: &StreamInfo) -> Self {
        let t = 1usize << s.tile_log2;
        let (w, h) = (s.width as usize, s.height as usize);
        Geo { w, h, c: s.channels as usize, t, tw: w.div_ceil(t), th: h.div_ceil(t) }
    }
    /// Tile size at tile coordinates (clipped at the right/bottom edge).
    pub fn tile_dims(&self, tx: usize, ty: usize) -> (usize, usize) {
        ((self.w - tx * self.t).min(self.t), (self.h - ty * self.t).min(self.t))
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct Mv {
    pub dx: i32,
    pub dy: i32,
}

pub(crate) fn ref_in_bounds(g: &Geo, x0: usize, y0: usize, tw: usize, th: usize, v: Mv) -> bool {
    let rx = x0 as i64 + i64::from(v.dx);
    let ry = y0 as i64 + i64::from(v.dy);
    rx >= 0 && ry >= 0 && rx + tw as i64 <= g.w as i64 && ry + th as i64 <= g.h as i64
}

/// Reversible colour transform: Y=G, U=R-G+128, V=B-G+128, A=A. Plane p at pl[p*ps..].
#[allow(clippy::too_many_arguments)]
pub(crate) fn load_planes(g: &Geo, f: &[u8], x0: usize, y0: usize, tw: usize, th: usize, pl: &mut [u8], ps: usize) {
    let c = g.c;
    for y in 0..th {
        let row = &f[((y0 + y) * g.w + x0) * c..((y0 + y) * g.w + x0 + tw) * c];
        for (x, q) in row.chunks_exact(c).enumerate() {
            let i = y * tw + x;
            let gr = q[1];
            pl[i] = gr;
            pl[ps + i] = q[0].wrapping_sub(gr).wrapping_add(128);
            pl[2 * ps + i] = q[2].wrapping_sub(gr).wrapping_add(128);
            if c == 4 {
                pl[3 * ps + i] = q[3];
            }
        }
    }
}

/// Inverse colour transform into `dst`, whose first row is frame row `ybase`.
#[allow(clippy::too_many_arguments)]
pub(crate) fn store_planes(
    g: &Geo,
    dst: &mut [u8],
    ybase: usize,
    x0: usize,
    y0: usize,
    tw: usize,
    th: usize,
    pl: &[u8],
    ps: usize,
) {
    let c = g.c;
    for y in 0..th {
        let o = ((y0 + y - ybase) * g.w + x0) * c;
        for (x, q) in dst[o..o + tw * c].chunks_exact_mut(c).enumerate() {
            let i = y * tw + x;
            let gr = pl[i];
            q[0] = pl[ps + i].wrapping_add(gr).wrapping_sub(128);
            q[1] = gr;
            q[2] = pl[2 * ps + i].wrapping_add(gr).wrapping_sub(128);
            if c == 4 {
                q[3] = pl[3 * ps + i];
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn block_eq(g: &Geo, a: &[u8], b: &[u8], x0: usize, y0: usize, tw: usize, th: usize, v: Mv) -> bool {
    let c = g.c;
    let sx = (x0 as i64 + i64::from(v.dx)) as usize;
    (0..th).all(|y| {
        let sy = ((y0 + y) as i64 + i64::from(v.dy)) as usize;
        let ao = ((y0 + y) * g.w + x0) * c;
        let bo = (sy * g.w + sx) * c;
        a[ao..ao + tw * c] == b[bo..bo + tw * c]
    })
}

// ------------------------------------------------------------------ tile kernels (shared enc/dec)
const DFLT: [i32; 4] = [0, 128, 128, 255];

#[inline(always)]
fn neighbours(pp: &[u8], i: usize, x: usize, y: usize, tw: usize, p: usize) -> (i32, i32, i32) {
    if x > 0 && y > 0 {
        (i32::from(pp[i - 1]), i32::from(pp[i - tw]), i32::from(pp[i - tw - 1]))
    } else if x > 0 {
        let a = i32::from(pp[i - 1]);
        (a, a, a)
    } else if y > 0 {
        let b = i32::from(pp[i - tw]);
        (b, b, b)
    } else {
        (DFLT[p], DFLT[p], DFLT[p])
    }
}

#[inline(always)]
fn med(a: i32, b: i32, c: i32) -> i32 {
    let (mx, mn) = (a.max(b), a.min(b));
    if c >= mx {
        mn
    } else if c <= mn {
        mx
    } else {
        a + b - c
    }
}

/// INTRA: MED prediction inside the tile, contexts from local activity and earlier-plane residuals.
pub(crate) fn intra_tile<IO: Coder>(
    io: &mut IO,
    pl: &mut [u8],
    ps: usize,
    tw: usize,
    th: usize,
    ch: usize,
) -> Result<()> {
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let mut flag = 0u32;
            for p in 0..ch {
                let pp = &mut pl[p * ps..(p + 1) * ps];
                let (a, b, c) = neighbours(pp, i, x, y, tw, p);
                let pred = med(a, b, c);
                let d = if y > 0 && x + 1 < tw { i32::from(pp[i - tw + 1]) } else { b };
                let ctx = C_INTRA
                    + PLANE_BASE[p]
                    + bucket((a - c).abs() + (b - c).abs() + (d - b).abs())
                    + if (p == 1 || p == 2) && flag != 0 { 8 } else { 0 };
                let sym = if IO::DEC {
                    let s = io.code(ctx, 0)?;
                    pp[i] = (pred + unzz(s)) as u8;
                    s
                } else {
                    io.code(ctx, zz(i32::from(pp[i]) - pred))?
                };
                flag |= sym;
            }
        }
    }
    Ok(())
}

/// MIX: per-pixel causal switching among ref(v), ref(0) (when `r0` is given) and MED.
/// `err` holds |residual| per candidate/plane (layout (k*4+p)*n), n = tw*th.
#[allow(clippy::too_many_arguments)]
pub(crate) fn mix_tile<IO: Coder>(
    io: &mut IO,
    pl: &mut [u8],
    rv: &[u8],
    r0: Option<&[u8]>,
    ps: usize,
    err: &mut [u8],
    tw: usize,
    th: usize,
    ch: usize,
) -> Result<()> {
    let kn = if r0.is_some() { 3 } else { 2 };
    let n = tw * th;
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let mut best = 0usize;
            let mut bs = i32::MAX;
            for k in 0..kn {
                let mut sc = 0i32;
                for p in 0..ch {
                    let e = &err[(k * 4 + p) * n..];
                    if x > 0 {
                        sc += i32::from(e[i - 1]);
                    }
                    if y > 0 {
                        sc += i32::from(e[i - tw]);
                    }
                }
                if sc < bs {
                    bs = sc;
                    best = k;
                }
            }
            let mut flag = 0u32;
            for p in 0..ch {
                let pp = &mut pl[p * ps..(p + 1) * ps];
                let (a, b, c) = neighbours(pp, i, x, y, tw, p);
                let m = med(a, b, c);
                let pr = [
                    i32::from(rv[p * ps + i]),
                    match r0 {
                        Some(z) => i32::from(z[p * ps + i]),
                        None => m,
                    },
                    m,
                ];
                let eb = &err[(best * 4 + p) * n..];
                let mut ce = 0i32;
                if x > 0 {
                    ce += i32::from(eb[i - 1]);
                }
                if y > 0 {
                    ce += i32::from(eb[i - tw]);
                }
                let ctx = C_INTER + PLANE_BASE[p] + bucket(ce) + if (p == 1 || p == 2) && flag != 0 { 8 } else { 0 };
                let sym = if IO::DEC {
                    let s = io.code(ctx, 0)?;
                    pp[i] = (pr[best] + unzz(s)) as u8;
                    s
                } else {
                    io.code(ctx, zz(i32::from(pp[i]) - pr[best]))?
                };
                let v = i32::from(pp[i]);
                for (k, &prk) in pr.iter().enumerate().take(kn) {
                    err[(k * 4 + p) * n + i] = zz(v - prk) as u8;
                }
                flag |= sym;
            }
        }
    }
    Ok(())
}

/// PAL index map: 0 = copy left, 1 = copy up, 2+i = explicit index.
pub(crate) fn pal_tile<IO: Coder>(io: &mut IO, idx: &mut [u8], tw: usize, th: usize, np: usize) -> Result<()> {
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let l = if x > 0 { i32::from(idx[i - 1]) } else { -1 };
            let u = if y > 0 { i32::from(idx[i - tw]) } else { -1 };
            let ctx = if x == 0 || y == 0 {
                3
            } else if l != u {
                0
            } else if x + 1 < tw && i32::from(idx[i - tw + 1]) == u {
                1
            } else {
                2
            };
            if IO::DEC {
                let s = io.code(C_PIDX + ctx, 0)?;
                let v = match s {
                    0 if l < 0 => return Err(Error("palette: copy-left at column 0")),
                    0 => l,
                    1 if u < 0 => return Err(Error("palette: copy-up at row 0")),
                    1 => u,
                    _ => {
                        let v = s as i32 - 2;
                        if v as usize >= np {
                            return Err(Error("palette index out of range"));
                        }
                        v
                    }
                };
                idx[i] = v as u8;
            } else {
                let v = i32::from(idx[i]);
                let s = if v == l {
                    0
                } else if v == u {
                    1
                } else {
                    2 + v as u32
                };
                io.code(C_PIDX + ctx, s)?;
            }
        }
    }
    Ok(())
}

// ------------------------------------------------------------------ misc
pub(crate) fn slice_row(s: usize, ns: usize, th: usize) -> usize {
    s * th / ns
}

/// Integer log2 in 1/256 bit (linear mantissa interpolation; same as C++).
#[inline]
pub(crate) fn lg256(n: u32) -> i64 {
    if n <= 1 {
        return 0;
    }
    let msb = 31 - n.leading_zeros() as i32;
    let frac = if msb >= 8 { (n >> (msb - 8)) - 256 } else { (n << (8 - msb)) - 256 };
    i64::from(msb) * 256 + i64::from(frac)
}

fn hist_cost(h: &[u32; 256], n: u32) -> i64 {
    let mut c = i64::from(n) * lg256(n);
    for &v in h.iter() {
        if v != 0 {
            c -= i64::from(v) * lg256(v);
        }
    }
    c
}

/// Order-0 cost estimate (1/256 bit) of a candidate buffer, histogram per plane.
pub(crate) fn est_cost(v: &[u16], nplanes: usize) -> i64 {
    let np = nplanes.max(1);
    let mut h = [[0u32; 256]; 5]; // up to 5 interleaved planes (BLEND: alpha + RGBA)
    let mut n = [0u32; 5];
    for (i, &s) in v.iter().enumerate() {
        let p = if nplanes > 1 { i % nplanes } else { 0 };
        h[p][usize::from(s & 255)] += 1;
        n[p] += 1;
    }
    (0..np).map(|p| hist_cost(&h[p], n[p])).sum()
}

/// Run `f` over `items` on up to `threads` scoped threads with dynamic scheduling; results are
/// returned in item order. Output never depends on the thread count.
pub(crate) fn par_map<T: Send, R: Send>(items: Vec<T>, threads: usize, f: impl Fn(usize, T) -> R + Sync) -> Vec<R> {
    let n = items.len();
    let threads = threads.clamp(1, n.max(1));
    if threads <= 1 {
        return items.into_iter().enumerate().map(|(i, t)| f(i, t)).collect();
    }
    let queue = std::sync::Mutex::new(items.into_iter().enumerate());
    let work = || {
        let mut out = Vec::new();
        loop {
            let next = queue.lock().unwrap_or_else(|e| e.into_inner()).next();
            match next {
                Some((i, t)) => out.push((i, f(i, t))),
                None => return out,
            }
        }
    };
    let mut all: Vec<(usize, R)> = std::thread::scope(|s| {
        let hs: Vec<_> = (1..threads).map(|_| s.spawn(work)).collect();
        let mut mine = work();
        for h in hs {
            match h.join() {
                Ok(v) => mine.extend(v),
                Err(p) => std::panic::resume_unwind(p),
            }
        }
        mine
    });
    all.sort_by_key(|(i, _)| *i);
    all.into_iter().map(|(_, r)| r).collect()
}

// ------------------------------------------------------------------ v2 kernels and helpers

/// IBC (REF_CUR) source validity: the block must lie entirely in tiles already decoded in this
/// slice — rows above the current tile row, or the current tile row strictly left of the tile.
#[allow(clippy::too_many_arguments)]
pub(crate) fn ibc_valid(g: &Geo, band_y0: usize, x0: usize, y0: usize, tw: usize, th: usize, v: Mv) -> bool {
    let rx = x0 as i64 + i64::from(v.dx);
    let ry = y0 as i64 + i64::from(v.dy);
    if rx < 0 || rx + tw as i64 > g.w as i64 || ry < band_y0 as i64 {
        return false;
    }
    let row_h = (g.h - y0).min(g.t) as i64;
    ry + th as i64 <= y0 as i64 || (rx + tw as i64 <= x0 as i64 && ry + th as i64 <= y0 as i64 + row_h)
}

/// Per-slice move-to-front colour cache for palette/BLEND colours (v2).
pub(crate) struct ColourCache {
    pub c: Vec<u32>,
}
impl ColourCache {
    pub fn new() -> Self {
        ColourCache { c: Vec::with_capacity(CC_SIZE) }
    }
    pub fn clear(&mut self) {
        self.c.clear();
    }
    pub fn find(&self, col: u32) -> Option<usize> {
        self.c.iter().position(|&x| x == col)
    }
    pub fn touch(&mut self, k: Option<usize>, col: u32) {
        if let Some(k) = k {
            self.c.remove(k);
        } else if self.c.len() == CC_SIZE {
            self.c.pop();
        }
        self.c.insert(0, col);
    }
}

/// Code one colour (C channels, packed little-endian) through the colour cache.
pub(crate) fn code_colour<IO: Coder>(io: &mut IO, cc: &mut ColourCache, col: u32, ch: usize) -> Result<u32> {
    let hit = if IO::DEC { None } else { cc.find(col) };
    let s = io.code(C_CC, hit.map_or(0, |k| k as u32 + 1))?;
    let (k, col) = if s == 0 {
        let mut v = 0u32;
        for c in 0..ch {
            v |= io.code(C_PALC + c, (col >> (8 * c)) & 255)? << (8 * c);
        }
        (None, v)
    } else {
        let k = s as usize - 1;
        let Some(&v) = cc.c.get(k) else { return Err(Error("colour cache index out of range")) };
        (Some(k), v)
    };
    cc.touch(k, col);
    Ok(col)
}

#[inline(always)]
fn blend_pred(bg: i32, fg: i32, a: i32) -> i32 {
    (bg * (255 - a) + fg * a + 127) / 255
}

/// BLEND: anti-aliased two-colour content. Each pixel = bg + alpha*(fg-bg) (+ small residual).
/// `px` holds interleaved pixels of the tile (tw*th*ch), `alpha` the alpha plane (tw*th).
/// Encoder: `alpha` must be filled (any values; residuals make it lossless).
#[allow(clippy::too_many_arguments)]
pub(crate) fn blend_tile<IO: Coder>(
    io: &mut IO,
    px: &mut [u8],
    alpha: &mut [u8],
    bg: u32,
    fg: u32,
    tw: usize,
    th: usize,
    ch: usize,
) -> Result<()> {
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let (a, b, c) = neighbours(alpha, i, x, y, tw, 0);
            let pred = med(a, b, c);
            let act = bucket((a - c).abs() + (b - c).abs());
            let al = if IO::DEC {
                let s = io.code(C_BALPHA + act, 0)?;
                let v = (pred + unzz(s)) as u8;
                alpha[i] = v;
                i32::from(v)
            } else {
                io.code(C_BALPHA + act, zz(i32::from(alpha[i]) - pred))?;
                i32::from(alpha[i])
            };
            let cls = if al == 0 {
                0
            } else if al == 255 {
                1
            } else {
                2
            };
            for c in 0..ch {
                let p = blend_pred(((bg >> (8 * c)) & 255) as i32, ((fg >> (8 * c)) & 255) as i32, al);
                let ctx = C_BRES + c * 3 + cls;
                let o = i * ch + c;
                if IO::DEC {
                    let s = io.code(ctx, 0)?;
                    px[o] = (p + unzz(s)) as u8;
                } else {
                    io.code(ctx, zz(i32::from(px[o]) - p))?;
                }
            }
        }
    }
    Ok(())
}

/// NEAR: near-lossless MED per RGB(A) channel with error bound `delta` (closed loop: predictions
/// use reconstructed values, written back into `px`). Lossy; only used when the stream allows it.
pub(crate) fn near_tile<IO: Coder>(
    io: &mut IO,
    px: &mut [u8],
    delta: i32,
    tw: usize,
    th: usize,
    ch: usize,
) -> Result<()> {
    let step = 2 * delta + 1;
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let mut flag = 0u32;
            for p in 0..ch {
                let at = |j: usize| i32::from(px[j * ch + p]);
                let (a, b, c) = if x > 0 && y > 0 {
                    (at(i - 1), at(i - tw), at(i - tw - 1))
                } else if x > 0 {
                    let a = at(i - 1);
                    (a, a, a)
                } else if y > 0 {
                    let b = at(i - tw);
                    (b, b, b)
                } else {
                    (128, 128, 128)
                };
                let pred = med(a, b, c);
                let ctx = C_NEAR
                    + PLANE_BASE[p]
                    + bucket((a - c).abs() + (b - c).abs())
                    + if (p == 1 || p == 2) && flag != 0 { 8 } else { 0 };
                let q = if IO::DEC {
                    unzz(io.code(ctx, 0)?)
                } else {
                    let r = i32::from(px[i * ch + p]) - pred;
                    let q = if r >= 0 { (r + delta) / step } else { -((-r + delta) / step) };
                    io.code(ctx, zz(q))?;
                    q
                };
                if q.unsigned_abs() > 255 / step as u32 + 1 {
                    return Err(Error("NEAR residual out of range"));
                }
                px[i * ch + p] = (pred + q * step).clamp(0, 255) as u8;
                flag |= u32::from(q != 0);
            }
        }
    }
    Ok(())
}

// ------------------------------------------------------------------ persistent worker pool
/// A persistent pool of worker threads (safe Rust: jobs are `'static`, data is shared through
/// `Arc`). Spawning scoped threads per parallel section cost ~0.13 ms per section with 8
/// threads on the test machine, i.e. ~17% of a 1080p screen-content frame with 5 sections.
pub(crate) struct Pool {
    tx: Option<std::sync::mpsc::Sender<Job>>,
    workers: Vec<std::thread::JoinHandle<()>>,
}
type Job = Box<dyn FnOnce() + Send + 'static>;

impl Pool {
    pub fn new(threads: usize) -> Self {
        let (tx, rx) = std::sync::mpsc::channel::<Job>();
        let rx = std::sync::Arc::new(std::sync::Mutex::new(rx));
        let workers = (0..threads)
            .map(|_| {
                let rx = rx.clone();
                std::thread::spawn(move || loop {
                    let job = rx.lock().unwrap_or_else(|e| e.into_inner()).recv();
                    match job {
                        Ok(job) => job(),
                        Err(_) => return,
                    }
                })
            })
            .collect();
        Pool { tx: Some(tx), workers }
    }

    /// Map `f` over `items` on the pool; results in item order. A panic in a job is re-raised
    /// on the caller's thread (never a hang).
    pub fn map<T, R, F>(&self, items: Vec<T>, f: std::sync::Arc<F>) -> Vec<R>
    where
        T: Send + 'static,
        R: Send + 'static,
        F: Fn(usize, T) -> R + Send + Sync + 'static,
    {
        let n = items.len();
        let (rtx, rrx) = std::sync::mpsc::channel();
        let Some(tx) = &self.tx else { return Vec::new() };
        for (i, it) in items.into_iter().enumerate() {
            let (f, rtx) = (f.clone(), rtx.clone());
            let job: Job = Box::new(move || {
                let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(i, it)));
                drop(f); // release shared frame data before reporting, so the caller can reuse it
                let _ = rtx.send((i, r));
            });
            if tx.send(job).is_err() {
                panic!("worker pool is gone");
            }
        }
        drop(rtx);
        let mut out: Vec<Option<R>> = (0..n).map(|_| None).collect();
        for _ in 0..n {
            match rrx.recv() {
                Ok((i, Ok(r))) => out[i] = Some(r),
                Ok((_, Err(p))) => std::panic::resume_unwind(p),
                Err(_) => panic!("worker pool lost a job"),
            }
        }
        out.into_iter().map(|r| r.expect("every job reported")).collect()
    }
}

impl Drop for Pool {
    fn drop(&mut self) {
        self.tx = None; // workers see a closed channel and exit
        for w in self.workers.drain(..) {
            let _ = w.join();
        }
    }
}

/// Run on the pool if there is one, else inline (single-threaded encoders spawn nothing).
pub(crate) fn pmap<T, R, F>(pool: Option<&Pool>, items: Vec<T>, f: F) -> Vec<R>
where
    T: Send + 'static,
    R: Send + 'static,
    F: Fn(usize, T) -> R + Send + Sync + 'static,
{
    match pool {
        Some(p) if items.len() > 1 => p.map(items, std::sync::Arc::new(f)),
        _ => items.into_iter().enumerate().map(|(i, t)| f(i, t)).collect(),
    }
}

// ------------------------------------------------------------------ v3 region masks
/// Tile mask (1 = tile belongs to a video region). Empty = no regions.
#[inline]
pub(crate) fn mask_at(m: &[u8], t: usize) -> bool {
    !m.is_empty() && m[t] != 0
}

/// Does the pixel rectangle (x, y, w, h) touch any masked tile? Used so WSC data never depends on
/// region (lossy, platform-decoded) pixels.
pub(crate) fn mask_overlaps(g: &Geo, m: &[u8], x: i64, y: i64, w: usize, h: usize) -> bool {
    if m.is_empty() || w == 0 || h == 0 {
        return false;
    }
    let t = g.t as i64;
    let (tx0, ty0) = ((x.max(0) / t) as usize, (y.max(0) / t) as usize);
    let tx1 = (((x + w as i64 - 1).max(0) / t) as usize).min(g.tw - 1);
    let ty1 = (((y + h as i64 - 1).max(0) / t) as usize).min(g.th - 1);
    (ty0..=ty1).any(|ty| (tx0..=tx1).any(|tx| m[ty * g.tw + tx] != 0))
}

/// Build a tile mask from region rectangles (tile units).
pub(crate) fn rects_mask(g: &Geo, rects: &[crate::region::RegionRect]) -> Vec<u8> {
    if rects.is_empty() {
        return Vec::new();
    }
    let mut m = vec![0u8; g.tw * g.th];
    for r in rects {
        for ty in usize::from(r.y)..usize::from(r.y + r.h) {
            for tx in usize::from(r.x)..usize::from(r.x + r.w) {
                m[ty * g.tw + tx] = 1;
            }
        }
    }
    m
}

/// Pixel extent of a region rectangle (clipped at the right/bottom frame edge).
pub(crate) fn rect_pixels(g: &Geo, r: &crate::region::RegionRect) -> (usize, usize, usize, usize) {
    let (x0, y0) = (usize::from(r.x) * g.t, usize::from(r.y) * g.t);
    let w = (usize::from(r.w) * g.t).min(g.w - x0);
    let h = (usize::from(r.h) * g.t).min(g.h - y0);
    (x0, y0, w, h)
}

// ------------------------------------------------------------------ banded frames (decoder)
/// A frame stored as one buffer per slice band, so pool jobs can own the band they write while
/// sharing the reference frames (`Arc<Bands>`) read-only; a decoded frame becomes the next
/// reference without a copy.
#[derive(Default)]
pub(crate) struct Bands {
    pub bands: Vec<Vec<u8>>,
    /// per frame row: (band index, byte offset of the row in that band)
    rows: Vec<(u32, u32)>,
    row_bytes: usize,
}
impl Bands {
    /// Build from band buffers whose first rows are `starts` (frame rows) — consecutive bands.
    pub fn from_bands(bands: Vec<Vec<u8>>, starts: &[usize], row_bytes: usize) -> Self {
        let mut rows = Vec::new();
        for (b, buf) in bands.iter().enumerate() {
            let n = buf.len() / row_bytes.max(1);
            for r in 0..n {
                rows.push((b as u32, (r * row_bytes) as u32));
            }
            debug_assert_eq!(starts[b], rows.len() - n);
        }
        Bands { bands, rows, row_bytes }
    }
    pub fn blank(g: &Geo) -> Self {
        let rb = g.w * g.c;
        Self::from_bands(vec![vec![0u8; rb * g.h]], &[0], rb)
    }
    #[inline]
    pub fn row_mut(&mut self, y: usize) -> &mut [u8] {
        let (b, o) = self.rows[y];
        &mut self.bands[b as usize][o as usize..o as usize + self.row_bytes]
    }
    #[inline]
    pub fn row(&self, y: usize) -> &[u8] {
        let (b, o) = self.rows[y];
        &self.bands[b as usize][o as usize..o as usize + self.row_bytes]
    }
    pub fn copy_to(&self, out: &mut [u8]) {
        let mut o = 0;
        for b in &self.bands {
            out[o..o + b.len()].copy_from_slice(b);
            o += b.len();
        }
    }
}

/// `load_planes` reading rows of a banded frame.
#[allow(clippy::too_many_arguments)]
pub(crate) fn load_planes_rows(
    g: &Geo,
    f: &Bands,
    x0: usize,
    y0: usize,
    tw: usize,
    th: usize,
    pl: &mut [u8],
    ps: usize,
) {
    let c = g.c;
    for y in 0..th {
        let row = &f.row(y0 + y)[x0 * c..(x0 + tw) * c];
        for (x, q) in row.chunks_exact(c).enumerate() {
            let i = y * tw + x;
            let gr = q[1];
            pl[i] = gr;
            pl[ps + i] = q[0].wrapping_sub(gr).wrapping_add(128);
            pl[2 * ps + i] = q[2].wrapping_sub(gr).wrapping_add(128);
            if c == 4 {
                pl[3 * ps + i] = q[3];
            }
        }
    }
}
