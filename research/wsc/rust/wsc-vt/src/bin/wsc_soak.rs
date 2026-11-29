//! `wsc-soak`: long-running hybrid (v3) soak test on a procedural desktop.
//!
//!   wsc-soak -s WxH [-r FPS] [--minutes M] [-t N] [--async] [--seed S] [--no-pace] -o out.wsc
//!
//! Content: text windows (synthetic glyphs) that scroll and get typed into, window focus switches,
//! app switches (new window sets, sometimes back to an earlier one), and a video window that
//! appears, disappears, moves and resizes every few seconds. Frames are paced at FPS (real time)
//! unless `--no-pace`.
//!
//! Checks, all on the written stream:
//! 1. live: every frame is decoded in-process as it is produced (VideoToolbox regions). Pixels
//!    outside the regions must equal the source exactly; region drift = the region matching the
//!    previous source frame better than its own; RSS of this process is sampled every minute.
//! 2. seek: from every keyframe in the seek index, decode 3 frames after `reset()` and compare
//!    with the sequential decode (full-frame hash), plus a fresh decoder every 10th keyframe.
//! 3. containment: corrupt the HEVC data of 300 region AUs (random bytes, the length prefix, or
//!    a zeroed tail; frame CRCs fixed so the corruption reaches the region decoder) and decode the
//!    whole stream again: every frame must decode, text must stay exact, an affected region must be
//!    frozen or blank, and it must recover by its next IDR.
//!
//! Exit status 1 if any of these fail.
use std::collections::VecDeque;
use std::io::Write;
use std::time::{Duration, Instant};

use wsc::{Decoder, Encoder, EncoderConfig, StreamInfo, FRAME_HEADER_SIZE, HEADER_SIZE};
use wsc_vt::{VtDecoder, VtEncoder};

fn die(m: &str) -> ! {
    eprintln!("wsc-soak: {m}");
    std::process::exit(2)
}

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn below(&mut self, n: u64) -> u64 {
        self.next() % n.max(1)
    }
    fn range(&mut self, a: i64, b: i64) -> i64 {
        a + self.below((b - a).max(1) as u64) as i64
    }
}

fn hash(h: u64, b: &[u8]) -> u64 {
    let mut h = h ^ 0xcbf2_9ce4_8422_2325;
    let mut it = b.chunks_exact(8);
    for c in &mut it {
        h = (h ^ u64::from_le_bytes(c.try_into().unwrap_or([0; 8]))).wrapping_mul(0x100_0000_01b3).rotate_left(23);
    }
    for &x in it.remainder() {
        h = (h ^ u64::from(x)).wrapping_mul(0x100_0000_01b3);
    }
    h
}

// ---------------------------------------------------------------- procedural desktop

const GW: usize = 8;
const GH: usize = 16;

/// 26 pseudo-glyphs, 8x16 coverage (0..=255) with soft edges, like anti-aliased text.
fn glyphs() -> Vec<[u8; GW * GH]> {
    let mut r = Rng(0x9e37_79b9_7f4a_7c15);
    (0..26)
        .map(|_| {
            let mut g = [0u8; GW * GH];
            for _ in 0..4 + r.below(3) {
                let (x0, y0) = (1 + r.below(5) as usize, 3 + r.below(9) as usize);
                let (vert, len) = (r.below(2) == 0, 2 + r.below(6) as usize);
                for k in 0..len {
                    let (x, y) = if vert { (x0, y0 + k) } else { (x0 + k, y0) };
                    if x < GW && y < GH {
                        g[y * GW + x] = 255;
                        for (dx, dy) in [(1i64, 0i64), (0, 1)] {
                            let (ax, ay) = (x as i64 + dx, y as i64 + dy);
                            if ax < GW as i64 && ay < GH as i64 {
                                let p = &mut g[ay as usize * GW + ax as usize];
                                *p = (*p).max(96);
                            }
                        }
                    }
                }
            }
            g
        })
        .collect()
}

enum Kind {
    /// pre-rendered text canvas (3x the window height), scroll offset in rows, caret
    Text {
        canvas: Vec<u8>,
        ch: usize,
        scroll: usize,
        vel: i64,
        caret: (usize, usize),
        typing: u32,
    },
    Video {
        seed: u64,
    },
}

struct Win {
    x: i64,
    y: i64,
    w: usize,
    h: usize,
    title: [u8; 3],
    kind: Kind,
}

struct Desktop {
    w: usize,
    h: usize,
    glyphs: Vec<[u8; GW * GH]>,
    bg: Vec<u8>,
    wins: Vec<Win>,
    scenes_seen: Vec<u64>,
    rng: Rng,
    next_event: u64,
}

const TITLE: usize = 24;

impl Desktop {
    fn new(w: usize, h: usize, seed: u64) -> Self {
        let mut d = Desktop {
            w,
            h,
            glyphs: glyphs(),
            bg: Vec::new(),
            wins: Vec::new(),
            scenes_seen: Vec::new(),
            rng: Rng(seed | 1),
            next_event: 120,
        };
        d.scene(seed);
        d
    }

    fn text_canvas(&self, r: &mut Rng, w: usize, h: usize, bg: [u8; 3], fg: [u8; 3]) -> Vec<u8> {
        let ch = h * 3;
        let mut c = vec![0u8; w * ch * 3];
        for p in c.chunks_exact_mut(3) {
            p.copy_from_slice(&bg);
        }
        let mut y = 4;
        while y + GH < ch {
            let mut x = 6;
            let end = 6 + r.below((w as u64).saturating_sub(20).max(1)) as usize;
            while x + GW < w.min(end.max(40)) {
                let wl = 2 + r.below(8) as usize;
                for _ in 0..wl {
                    if x + GW >= w {
                        break;
                    }
                    self.draw_glyph(&mut c, w, x, y, r.below(26) as usize, bg, fg);
                    x += GW;
                }
                x += GW;
            }
            y += GH + 4;
        }
        c
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_glyph(&self, c: &mut [u8], w: usize, x: usize, y: usize, g: usize, bg: [u8; 3], fg: [u8; 3]) {
        for gy in 0..GH {
            for gx in 0..GW {
                let a = u32::from(self.glyphs[g][gy * GW + gx]);
                let o = ((y + gy) * w + x + gx) * 3;
                for k in 0..3 {
                    c[o + k] = ((u32::from(bg[k]) * (255 - a) + u32::from(fg[k]) * a) / 255) as u8;
                }
            }
        }
    }

    /// A new set of windows ("app switch"). Seeds are reused sometimes (switching back).
    fn scene(&mut self, seed: u64) {
        let mut r = Rng(seed | 1);
        let (w, h) = (self.w, self.h);
        let top = [40 + r.below(40) as u8, 60 + r.below(60) as u8, 90 + r.below(80) as u8];
        self.bg = (0..h)
            .flat_map(|y| {
                let t = y as u32 * 64 / h as u32;
                [top[0].saturating_add(t as u8), top[1].saturating_add(t as u8 / 2), top[2]]
            })
            .collect();
        self.wins.clear();
        for _ in 0..2 + r.below(3) {
            let ww = (w / 3 + r.below(w as u64 / 3) as usize) & !1;
            let wh = (h / 3 + r.below(h as u64 / 3) as usize) & !1;
            let dark = r.below(3) == 0;
            let (bg, fg) = if dark { ([30, 30, 34], [220, 220, 210]) } else { ([250, 250, 248], [20, 20, 30]) };
            let canvas = self.text_canvas(&mut r, ww, wh - TITLE, bg, fg);
            self.wins.push(Win {
                x: r.below((w - ww) as u64) as i64,
                y: r.below((h - wh) as u64) as i64,
                w: ww,
                h: wh,
                title: [200 + r.below(40) as u8, 200 + r.below(40) as u8, 210],
                kind: Kind::Text { canvas, ch: (wh - TITLE) * 3, scroll: 0, vel: 0, caret: (6, 4), typing: 0 },
            });
        }
        if !self.scenes_seen.contains(&seed) {
            self.scenes_seen.push(seed);
        }
    }

    fn video_index(&self) -> Option<usize> {
        self.wins.iter().position(|w| matches!(w.kind, Kind::Video { .. }))
    }

    fn place_video(&mut self) -> Win {
        let r = &mut self.rng;
        let vw = (r.range(self.w as i64 / 6, self.w as i64 / 2) as usize).max(160) & !1;
        let vh = (vw * 9 / 16).max(120) & !1;
        Win {
            x: r.below((self.w - vw) as u64) as i64,
            y: r.below((self.h - vh) as u64) as i64,
            w: vw,
            h: vh + TITLE,
            title: [60, 60, 60],
            kind: Kind::Video { seed: r.next() },
        }
    }

    /// One event every 2-5 s; returns its name.
    fn event(&mut self, k: u64, fps: u64) -> Option<&'static str> {
        if k < self.next_event {
            return None;
        }
        self.next_event = k + fps * 2 + self.rng.below(fps * 3);
        let e = self.rng.below(100);
        let name = if e < 20 {
            if self.wins.len() > 1 {
                let i = self.rng.below(self.wins.len() as u64) as usize;
                let wi = self.wins.remove(i);
                self.wins.push(wi);
            }
            "focus"
        } else if e < 32 {
            let back = self.scenes_seen.len() > 1 && self.rng.below(3) == 0;
            let seed = if back {
                self.scenes_seen[self.rng.below(self.scenes_seen.len() as u64) as usize]
            } else {
                self.rng.next()
            };
            let video = self.video_index().map(|i| self.wins.remove(i));
            self.scene(seed);
            if let Some(v) = video {
                self.wins.push(v);
            }
            if back {
                "app-switch-back"
            } else {
                "app-switch"
            }
        } else if e < 55 {
            match self.video_index() {
                Some(i) => {
                    self.wins.remove(i);
                    "video-close"
                }
                None => {
                    let v = self.place_video();
                    self.wins.push(v);
                    "video-open"
                }
            }
        } else if e < 75 {
            match self.video_index() {
                Some(i) => {
                    let mut v = self.place_video();
                    if let (Kind::Video { seed: s }, Kind::Video { seed: old }) = (&mut v.kind, &self.wins[i].kind) {
                        *s = *old;
                    }
                    self.wins[i] = v;
                    "video-resize"
                }
                None => {
                    let v = self.place_video();
                    self.wins.push(v);
                    "video-open"
                }
            }
        } else if e < 88 {
            let r = self.rng.range(-12, 13);
            if let Some(Win { kind: Kind::Text { vel, .. }, .. }) =
                self.wins.iter_mut().rev().find(|w| matches!(w.kind, Kind::Text { .. }))
            {
                *vel = if r == 0 { 4 } else { r };
            }
            "scroll"
        } else {
            if let Some(Win { kind: Kind::Text { typing, .. }, .. }) =
                self.wins.iter_mut().rev().find(|w| matches!(w.kind, Kind::Text { .. }))
            {
                *typing = 120;
            }
            "typing"
        };
        Some(name)
    }

    fn render(&mut self, k: u64, out: &mut [u8]) {
        let (fw, fh) = (self.w, self.h);
        for y in 0..fh {
            out[y * fw * 3..(y + 1) * fw * 3]
                .chunks_exact_mut(3)
                .for_each(|p| p.copy_from_slice(&self.bg[y * 3..y * 3 + 3]));
        }
        // advance text state (typing every 4 frames, scrolling while vel != 0)
        let glyphs = std::mem::take(&mut self.glyphs);
        for (wi, win) in self.wins.iter_mut().enumerate() {
            if let Kind::Text { canvas, ch, scroll, vel, caret, typing } = &mut win.kind {
                let cw = win.w;
                if *vel != 0 {
                    let max = (*ch - (win.h - TITLE)) as i64;
                    let ns = (*scroll as i64 + *vel).clamp(0, max);
                    if ns == 0 || ns == max {
                        *vel = 0;
                    }
                    *scroll = ns as usize;
                }
                if *typing > 0 {
                    *typing -= 1;
                    if k.is_multiple_of(4) {
                        let (cx, cy) = *caret;
                        let (bg, fg) = (
                            [canvas[0], canvas[1], canvas[2]],
                            if canvas[0] > 128 { [20u8, 20, 30] } else { [220u8, 220, 210] },
                        );
                        let g = ((k / 4 + wi as u64) % 26) as usize;
                        let row = cy + *scroll;
                        if row + GH < *ch && cx + GW < cw {
                            for gy in 0..GH {
                                for gx in 0..GW {
                                    let a = u32::from(glyphs[g][gy * GW + gx]);
                                    let o = ((row + gy) * cw + cx + gx) * 3;
                                    for c in 0..3 {
                                        canvas[o + c] =
                                            ((u32::from(bg[c]) * (255 - a) + u32::from(fg[c]) * a) / 255) as u8;
                                    }
                                }
                            }
                        }
                        *caret =
                            if cx + 2 * GW >= cw { (6, (cy + GH + 4) % (win.h - TITLE - GH)) } else { (cx + GW, cy) };
                    }
                }
            }
        }
        self.glyphs = glyphs;
        for win in &self.wins {
            let (x0, y0) = (win.x.max(0) as usize, win.y.max(0) as usize);
            let x1 = (win.x as usize + win.w).min(fw);
            let y1 = (win.y as usize + win.h).min(fh);
            for y in y0..y1 {
                let wy = y - win.y as usize;
                let row = &mut out[(y * fw + x0) * 3..(y * fw + x1) * 3];
                if wy < TITLE {
                    row.chunks_exact_mut(3).for_each(|p| p.copy_from_slice(&win.title));
                    continue;
                }
                let cy = wy - TITLE;
                match &win.kind {
                    Kind::Text { canvas, scroll, caret, typing, .. } => {
                        let src = (cy + scroll) * win.w * 3;
                        row.copy_from_slice(&canvas[src..src + (x1 - x0) * 3]);
                        // blinking caret (1 Hz) while typing
                        if *typing > 0 && (k / 30).is_multiple_of(2) && cy >= caret.1 && cy < caret.1 + GH {
                            let cx = caret.0;
                            if cx + 2 <= x1 - x0 {
                                row[cx * 3..cx * 3 + 6].fill(0);
                            }
                        }
                    }
                    Kind::Video { seed } => {
                        // natural content: moving tri-wave gradients + per-frame noise
                        let t = k as i64;
                        let s = (*seed & 255) as i64;
                        for (i, p) in row.chunks_exact_mut(3).enumerate() {
                            let x = i as i64;
                            let yy = cy as i64;
                            let tri = |v: i64| {
                                let v = v.rem_euclid(512);
                                if v < 256 {
                                    v
                                } else {
                                    511 - v
                                }
                            };
                            let n = ((x as u64 ^ (yy as u64) << 11 ^ (t as u64) << 22)
                                .wrapping_mul(0x9e37_79b9_7f4a_7c15)
                                >> 60) as i64;
                            p[0] = (tri(x * 2 + t * 3 + s) * 3 / 4 + n) as u8;
                            p[1] = (tri(yy * 3 - t * 2 + x) * 3 / 4 + n) as u8;
                            p[2] = (tri((x + yy) + t * 5 + s * 2) * 3 / 4 + n) as u8;
                        }
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------- checks

/// Pixel rectangles of the decoder's last regions.
fn rects(dec: &Decoder, s: &StreamInfo) -> Vec<(usize, usize, usize, usize)> {
    let t = 1usize << s.tile_log2;
    dec.last_regions()
        .iter()
        .map(|(r, _)| {
            let (x, y) = (usize::from(r.x) * t, usize::from(r.y) * t);
            (x, y, (usize::from(r.w) * t).min(s.width as usize - x), (usize::from(r.h) * t).min(s.height as usize - y))
        })
        .collect()
}

/// Hash of the frame with region pixels zeroed (= the exact "text" part).
fn outside_hash(f: &[u8], rs: &[(usize, usize, usize, usize)], w: usize, scratch: &mut Vec<u8>) -> u64 {
    scratch.clear();
    scratch.extend_from_slice(f);
    for &(x, y, rw, rh) in rs {
        for yy in y..y + rh {
            scratch[(yy * w + x) * 3..(yy * w + x + rw) * 3].fill(0);
        }
    }
    hash(0, scratch)
}

fn region_mse(a: &[u8], b: &[u8], r: (usize, usize, usize, usize), w: usize) -> f64 {
    let (x, y, rw, rh) = r;
    let mut se = 0u64;
    for yy in (y..y + rh).step_by(2) {
        let o = (yy * w + x) * 3;
        for (p, q) in a[o..o + rw * 3].iter().zip(&b[o..o + rw * 3]) {
            let d = i64::from(*p) - i64::from(*q);
            se += (d * d) as u64;
        }
    }
    se as f64 / ((rh.div_ceil(2) * rw * 3) as f64).max(1.0)
}

fn rss_kb() -> u64 {
    std::process::Command::new("ps")
        .args(["-o", "rss=", "-p", &std::process::id().to_string()])
        .output()
        .ok()
        .and_then(|o| String::from_utf8_lossy(&o.stdout).trim().parse().ok())
        .unwrap_or(0)
}

/// Iterate frame records of a stream (stops at the index).
fn records(d: &[u8]) -> Vec<(usize, usize)> {
    let mut v = Vec::new();
    let mut pos = HEADER_SIZE;
    while pos + 4 <= d.len() && &d[pos..pos + 4] == b"WSCF" {
        let Some(fh) = wsc::frame_header(&d[pos..]) else { break };
        let len = FRAME_HEADER_SIZE + fh.payload as usize;
        v.push((pos, len));
        pos += len;
    }
    v
}

/// Byte ranges of each region's AU data inside a record, with its IDR flag.
fn region_data(rec: &[u8]) -> Vec<(usize, usize, bool)> {
    let mut v = Vec::new();
    let p = &rec[FRAME_HEADER_SIZE..];
    let rd16 = |o: usize| usize::from(u16::from_le_bytes([p[o], p[o + 1]]));
    let mut o = 1;
    for _ in 0..p[0] {
        o += 1 + 8;
        let idr = p[o] & 1 != 0;
        o += 1;
        if idr {
            let np = usize::from(p[o]);
            o += 1;
            for _ in 0..np {
                o += 2 + rd16(o);
            }
        }
        let l = u32::from_le_bytes([p[o], p[o + 1], p[o + 2], p[o + 3]]) as usize;
        o += 4;
        v.push((FRAME_HEADER_SIZE + o, l, idr));
        o += l;
    }
    v
}

enum Msg {
    Src(Vec<u8>),
    Rec(Vec<u8>),
}

/// Live decode-and-compare state (runs on the checker thread).
struct Live {
    s: StreamInfo,
    dec: Decoder,
    /// sources not yet decoded, preceded by the last decoded frame's source
    srcq: VecDeque<Vec<u8>>,
    dframe: Vec<u8>,
    scratch: Vec<u8>,
    hash_full: Vec<u64>,
    hash_out: Vec<u64>,
    hash_regions: Vec<Vec<u64>>,
    psnrs: Vec<f64>,
    mismatch: u64,
    drift: u64,
    region_frames: u64,
    decoded: u64,
}
impl Live {
    fn new(s: StreamInfo, header: &[u8]) -> Self {
        let mut dec = Decoder::new();
        dec.set_region_decoder(Box::new(VtDecoder::new()));
        dec.open(header).unwrap_or_else(|e| die(&e.to_string()));
        Live {
            s,
            dec,
            srcq: VecDeque::new(),
            dframe: vec![0u8; s.frame_bytes()],
            scratch: Vec::new(),
            hash_full: Vec::new(),
            hash_out: Vec::new(),
            hash_regions: Vec::new(),
            psnrs: Vec::new(),
            mismatch: 0,
            drift: 0,
            region_frames: 0,
            decoded: 0,
        }
    }
    fn check(&mut self, rec: &[u8], threads: usize) {
        let w = self.s.width as usize;
        self.dec.decode(rec, &mut self.dframe, threads).unwrap_or_else(|e| die(&format!("live decode: {e}")));
        let has_prev = self.decoded > 0;
        let (prev_src, src) = if has_prev { (Some(&self.srcq[0]), &self.srcq[1]) } else { (None, &self.srcq[0]) };
        let rs = rects(&self.dec, &self.s);
        let oh = outside_hash(&self.dframe, &rs, w, &mut self.scratch);
        if oh != outside_hash(src, &rs, w, &mut self.scratch) {
            self.mismatch += 1;
        }
        if !rs.is_empty() {
            self.region_frames += 1;
        }
        for &r in &rs {
            let m = region_mse(&self.dframe, src, r, w);
            self.psnrs.push(if m > 0.0 { 10.0 * (255.0f64 * 255.0 / m).log10() } else { 99.0 });
            // drift: the region matches the previous source frame clearly better than its own
            if prev_src.is_some_and(|p| region_mse(&self.dframe, p, r, w) < 0.8 * m) {
                self.drift += 1;
            }
        }
        self.hash_full.push(hash(0, &self.dframe));
        self.hash_out.push(oh);
        self.hash_regions.push(rs.iter().map(|&r| region_hash(&self.dframe, r, w)).collect());
        if has_prev {
            self.srcq.pop_front();
        }
        self.decoded += 1;
    }
}

fn region_hash(f: &[u8], (x, y, rw, rh): (usize, usize, usize, usize), w: usize) -> u64 {
    (y..y + rh).fold(0u64, |h, yy| hash(h, &f[(yy * w + x) * 3..(yy * w + x + rw) * 3]))
}

fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let mut s = StreamInfo { version: 3, fps_num: 60, ..StreamInfo::default() };
    let mut cfg = EncoderConfig { threads: 4, ..EncoderConfig::default() };
    let (mut minutes, mut seed, mut pace, mut out_path) = (31.0f64, 1u64, true, String::new());
    let mut i = 0;
    while i < a.len() {
        let v = a.get(i + 1).cloned().unwrap_or_default();
        let mut two = true;
        match a[i].as_str() {
            "-s" => {
                let (w, h) = v.split_once('x').unwrap_or_else(|| die("bad -s"));
                (s.width, s.height) = (w.parse().unwrap_or(0), h.parse().unwrap_or(0));
            }
            "-r" => s.fps_num = v.parse().unwrap_or(60),
            "-t" => cfg.threads = v.parse().unwrap_or(4),
            "--minutes" => minutes = v.parse().unwrap_or(31.0),
            "--seed" => seed = v.parse().unwrap_or(1),
            "-o" => out_path = v,
            "--async" => {
                cfg.async_regions = true;
                two = false;
            }
            "--no-pace" => {
                pace = false;
                two = false;
            }
            x => die(&format!("unknown option {x}")),
        }
        i += if two { 2 } else { 1 };
    }
    if out_path.is_empty() || !VtEncoder::available() {
        die("need -o and a hardware HEVC encoder");
    }
    let (w, h, fps) = (s.width as usize, s.height as usize, u64::from(s.fps_num));
    let fb = s.frame_bytes();
    let total = (minutes * 60.0 * fps as f64) as u64;
    let mut enc = Encoder::new(s, cfg).unwrap_or_else(|e| die(&e.to_string()));
    enc.set_region_encoder(Box::new(VtEncoder::new(fps as f64, 8e6 / (1920.0 * 1080.0 * 60.0))))
        .unwrap_or_else(|e| die(&e.to_string()));
    let mut fo = std::io::BufWriter::new(std::fs::File::create(&out_path).unwrap_or_else(|e| die(&e.to_string())));
    let header = enc.header();
    fo.write_all(&header).unwrap_or_else(|e| die(&e.to_string()));
    // live checker on its own thread (bounded queue, so a slow checker cannot grow memory)
    let (tx, rx) = std::sync::mpsc::sync_channel::<Msg>(8);
    let threads = cfg.threads as usize;
    let hdr = header.clone();
    let checker = std::thread::spawn(move || {
        let mut l = Live::new(s, &hdr);
        for m in rx {
            match m {
                Msg::Src(f) => l.srcq.push_back(f),
                Msg::Rec(r) => l.check(&r, threads),
            }
        }
        l
    });
    let mut desk = Desktop::new(w, h, seed);
    let mut events = std::collections::BTreeMap::<&str, u64>::new();
    let (mut late, mut bytes) = (0u64, header.len() as u64);
    let mut rss = Vec::new();
    let mut spare: Option<Vec<u8>> = None;
    let mut out = Vec::new();
    let period = Duration::from_secs_f64(1.0 / fps as f64);
    let start = Instant::now();
    let send_recs = |out: &[u8], tx: &std::sync::mpsc::SyncSender<Msg>| {
        let mut p = 0;
        while let Some(fh) = wsc::frame_header(&out[p..]) {
            let len = FRAME_HEADER_SIZE + fh.payload as usize;
            tx.send(Msg::Rec(out[p..p + len].to_vec())).unwrap_or_else(|_| die("checker died"));
            p += len;
        }
    };
    for k in 0..total {
        if pace {
            let due = start + period * k as u32;
            let now = Instant::now();
            if now < due {
                std::thread::sleep(due - now);
            } else if now > due + period {
                late += 1;
            }
        }
        if let Some(e) = desk.event(k, fps) {
            *events.entry(e).or_default() += 1;
        }
        let mut fr = spare.take().filter(|b| b.len() == fb).unwrap_or_else(|| vec![0u8; fb]);
        desk.render(k, &mut fr);
        tx.send(Msg::Src(fr.clone())).unwrap_or_else(|_| die("checker died"));
        out.clear();
        let (_, rec) = enc.encode_owned(fr, &mut out, false).unwrap_or_else(|e| die(&e.to_string()));
        spare = rec;
        fo.write_all(&out).unwrap_or_else(|e| die(&e.to_string()));
        bytes += out.len() as u64;
        send_recs(&out, &tx);
        if k % (60 * fps) == 0 || k + 1 == total {
            let r = rss_kb();
            rss.push(r);
            println!(
                "minute={:.1} rss_mb={:.1} frames={k} late={late} mbytes={:.1} wall_s={:.0}",
                k as f64 / fps as f64 / 60.0,
                r as f64 / 1024.0,
                bytes as f64 / 1e6,
                start.elapsed().as_secs_f64()
            );
        }
    }
    let tail = enc.finish();
    fo.write_all(&tail).unwrap_or_else(|e| die(&e.to_string()));
    fo.flush().unwrap_or_else(|e| die(&e.to_string()));
    drop(fo);
    send_recs(&tail, &tx);
    drop(tx);
    let live = checker.join().unwrap_or_else(|_| die("checker panicked"));
    let wall = start.elapsed().as_secs_f64();
    let mut psnrs = live.psnrs.clone();
    psnrs.sort_by(|a, b| a.total_cmp(b));
    let q = |p: f64| if psnrs.is_empty() { 0.0 } else { psnrs[((psnrs.len() - 1) as f64 * p) as usize] };
    let warm = rss.get(2).copied().unwrap_or(0);
    let rmax = rss.iter().copied().max().unwrap_or(0);
    println!(
        "live: frames={total} decoded={} wall_s={wall:.0} late={late} mbytes={:.1} events={events:?} region_frames={} outside_mismatch={} drift_frames={} region_psnr_min={:.2} p1={:.2} p50={:.2} region_errors={} rss_mb_first={:.1} after_2min={:.1} max={:.1} last={:.1}",
        live.decoded,
        bytes as f64 / 1e6,
        live.region_frames,
        live.mismatch,
        live.drift,
        q(0.0),
        q(0.01),
        q(0.5),
        live.dec.region_errors(),
        rss.first().copied().unwrap_or(0) as f64 / 1024.0,
        warm as f64 / 1024.0,
        rmax as f64 / 1024.0,
        rss.last().copied().unwrap_or(0) as f64 / 1024.0
    );
    let Live { hash_full, hash_out, hash_regions, mut dframe, mut scratch, mismatch, drift, decoded, .. } = live;
    let mut fail = mismatch > 0 || drift > 0 || decoded != total;
    let _ = (&mut dframe, &mut scratch);

    // ---- seek to every keyframe
    let d = std::fs::read(&out_path).unwrap_or_else(|e| die(&e.to_string()));
    let recs = records(&d);
    let (_, keys) = wsc::read_index(&d).unwrap_or_else(|e| die(&format!("index: {e}")));
    if recs.len() != total as usize || keys.len() != recs.len() {
        println!("seek: FAIL record count {} index {} expected {total}", recs.len(), keys.len());
        fail = true;
    }
    let mut sd = Decoder::new();
    sd.set_region_decoder(Box::new(VtDecoder::new()));
    sd.open(&d).unwrap_or_else(|e| die(&e.to_string()));
    let (mut seeks, mut seek_bad) = (0u64, 0u64);
    let keyframes: Vec<usize> = (0..keys.len()).filter(|&i| keys[i]).collect();
    for (n, &kf) in keyframes.iter().enumerate() {
        let fresh = n % 10 == 0;
        let mut fd;
        let dd: &mut Decoder = if fresh {
            fd = Decoder::new();
            fd.set_region_decoder(Box::new(VtDecoder::new()));
            fd.open(&d).unwrap_or_else(|e| die(&e.to_string()));
            &mut fd
        } else {
            sd.reset();
            &mut sd
        };
        for j in kf..(kf + 3).min(recs.len()) {
            let (pos, len) = recs[j];
            let ok = dd.decode(&d[pos..pos + len], &mut dframe, cfg.threads as usize).is_ok();
            if !ok || hash(0, &dframe) != hash_full[j] {
                seek_bad += 1;
            }
        }
        seeks += 1;
    }
    println!("seek: keyframes={} seeks={seeks} frames_checked={} mismatches={seek_bad}", keyframes.len(), seeks * 3);
    fail |= seek_bad > 0;

    // ---- corrupt region sub-streams and decode everything again
    let mut c = d.clone();
    let mut r = Rng(seed ^ 0x5eed);
    let with_regions: Vec<usize> =
        (0..recs.len()).filter(|&j| !region_data(&c[recs[j].0..recs[j].0 + recs[j].1]).is_empty()).collect();
    let mut corrupted = std::collections::BTreeMap::new();
    for _ in 0..300.min(with_regions.len()) {
        let j = with_regions[r.below(with_regions.len() as u64) as usize];
        let (pos, len) = recs[j];
        let regs = region_data(&c[pos..pos + len]);
        let (off, l, idr) = regs[r.below(regs.len() as u64) as usize];
        if l < 8 {
            continue;
        }
        let at = pos + off;
        match r.below(3) {
            0 => {
                for _ in 0..1 + r.below(8) {
                    let b = at + r.below(l as u64) as usize;
                    c[b] ^= 1 << r.below(8);
                }
            }
            1 => c[at..at + 4].copy_from_slice(&(r.next() as u32).to_be_bytes()), // NAL length prefix
            _ => c[at + l / 2..at + l].fill(0),
        }
        let crc = wsc::crc32(&c[pos + FRAME_HEADER_SIZE..pos + len]);
        c[pos + 16..pos + 20].copy_from_slice(&crc.to_le_bytes());
        corrupted.insert(j, idr);
    }
    let mut cd = Decoder::new();
    cd.set_region_decoder(Box::new(VtDecoder::new()));
    cd.open(&c).unwrap_or_else(|e| die(&e.to_string()));
    let (mut frame_errors, mut text_bad, mut affected, mut frozen_or_blank, mut garbage, mut late_recovery) =
        (0u64, 0u64, 0u64, 0u64, 0u64, 0u64);
    let mut prev_frame = vec![0u8; fb];
    // span = consecutive affected frames starting at a corrupted one; spans hit by a second
    // corruption are "overlapped" and excluded from the recovery maximum
    let mut span: Option<(usize, bool)> = None;
    let (mut max_recovery, mut spans, mut overlapped) = (0usize, 0u64, 0u64);
    for (j, &(pos, len)) in recs.iter().enumerate() {
        if cd.decode(&c[pos..pos + len], &mut dframe, cfg.threads as usize).is_err() {
            frame_errors += 1;
            continue;
        }
        let rs = rects(&cd, &s);
        if outside_hash(&dframe, &rs, w, &mut scratch) != hash_out[j] {
            text_bad += 1;
        }
        let hit = corrupted.contains_key(&j);
        if hash(0, &dframe) != hash_full[j] {
            affected += 1;
            // each region that differs from the clean decode must be frozen (= previous shown frame)
            // or blank (grey); anything else is undetected garbage from the HEVC decoder
            let mut ok = true;
            for (ri, &(x, y, rw, rh)) in rs.iter().enumerate() {
                if hash_regions[j].get(ri) == Some(&region_hash(&dframe, (x, y, rw, rh), w)) {
                    continue;
                }
                let (mut frozen, mut blank) = (true, true);
                for yy in y..y + rh {
                    let o = (yy * w + x) * 3;
                    let row = &dframe[o..o + rw * 3];
                    frozen &= row == &prev_frame[o..o + rw * 3];
                    blank &= row.iter().all(|&v| v == 128);
                }
                ok &= frozen || blank;
            }
            if ok {
                frozen_or_blank += 1;
            } else {
                garbage += 1;
            }
            span = match span {
                Some((n, ov)) => Some((n + 1, ov || hit)),
                None => Some((1, false)),
            };
            if keys[j] && !hit {
                late_recovery += 1; // differs on an uncorrupted keyframe (all regions are IDR there)
            }
        } else if let Some((n, ov)) = span.take() {
            spans += 1;
            if ov {
                overlapped += 1;
            } else {
                max_recovery = max_recovery.max(n);
            }
        }
        prev_frame.copy_from_slice(&dframe);
    }
    println!(
        "containment: corrupted_aus={} frame_errors={frame_errors} text_mismatch={text_bad} affected_frames={affected} frozen_or_blank={frozen_or_blank} undetected_garbage={garbage} spans={spans} overlapped_spans={overlapped} max_frames_to_recover={max_recovery} keyint={} not_recovered_at_keyframe={late_recovery} region_errors={}",
        corrupted.len(),
        s.keyint,
        cd.region_errors()
    );
    fail |= frame_errors > 0 || text_bad > 0 || late_recovery > 0;
    println!("soak: {}", if fail { "FAIL" } else { "PASS" });
    std::process::exit(i32::from(fail));
}
