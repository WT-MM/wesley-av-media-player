//! Seeded generator of screen-like test sequences (random tiles, scroll shifts, palettes, noise).
#![allow(dead_code)]

use wsc::{EncoderConfig, StreamInfo};

pub struct Rng(pub u64);
impl Rng {
    pub fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }
    pub fn below(&mut self, n: u32) -> u32 {
        if n == 0 {
            0
        } else {
            (self.next() % u64::from(n)) as u32
        }
    }
    pub fn range(&mut self, a: i32, b: i32) -> i32 {
        a + self.below((b - a + 1) as u32) as i32
    }
}

pub struct Seq {
    pub info: StreamInfo,
    pub cfg: EncoderConfig,
    pub frames: Vec<Vec<u8>>,
}

fn paint(r: &mut Rng, f: &mut [u8], s: &StreamInfo) {
    let (w, h, c) = (s.width as i32, s.height as i32, s.channels as usize);
    let (x0, y0) = (r.range(0, w - 1), r.range(0, h - 1));
    let (rw, rh) = (r.range(1, (w / 2).max(1)), r.range(1, (h / 2).max(1)));
    let kind = r.range(0, 4);
    let np = r.range(2, 8) as u32;
    let mut pal = [[0u8; 4]; 8];
    for p in pal.iter_mut() {
        for b in p.iter_mut() {
            *b = r.next() as u8;
        }
    }
    for y in y0..(y0 + rh).min(h) {
        for x in x0..(x0 + rw).min(w) {
            let mut px = [0u8; 4];
            match kind {
                0 => px = pal[0],
                1 => px = pal[if r.below(10) < 7 { 0 } else { r.below(np) as usize }],
                2 => {
                    for b in px.iter_mut().take(c) {
                        *b = r.next() as u8;
                    }
                }
                3 => {
                    for (k, b) in px.iter_mut().enumerate().take(c) {
                        *b = (i32::from(pal[0][k]) + (x - x0) * (k as i32 + 1) + (y - y0) + r.below(3) as i32) as u8;
                    }
                }
                _ => {
                    // anti-aliased-text-like: two colours blended with a blocky coverage pattern
                    let cov = if ((x / 3) ^ (y / 4)) & 1 == 0 { 0 } else { (r.below(5) * 64).min(255) as i32 };
                    for (k, b) in px.iter_mut().enumerate().take(c) {
                        let (bg, fg) = (i32::from(pal[0][k]), i32::from(pal[1][k]));
                        *b = ((bg * (255 - cov) + fg * cov + 127) / 255) as u8;
                    }
                }
            }
            let o = (y as usize * s.width as usize + x as usize) * c;
            f[o..o + c].copy_from_slice(&px[..c]);
        }
    }
}

pub fn make_seq(seed: u64, big: bool) -> Seq {
    let mut r = Rng(seed);
    // Field order = RNG call order (struct expressions evaluate in source order).
    let info = StreamInfo {
        width: if big { r.range(150, 400) } else { r.range(1, 140) } as u32,
        height: if big { r.range(100, 300) } else { r.range(1, 110) } as u32,
        channels: if r.below(3) != 0 { 3 } else { 4 },
        tile_log2: 4 + r.below(3),
        keyint: if r.below(4) != 0 { r.range(0, 6) as u32 } else { 0 },
        ..Default::default()
    };
    let cfg = EncoderConfig {
        slices: r.range(1, 9) as u32,
        threads: r.range(1, 4) as u32,
        palette_max: r.range(2, 254) as u32,
        motion_search: r.below(5) != 0,
        ..Default::default()
    };
    // v2 technique switches are randomised separately so v1 sequences stay identical
    let mut sw = Rng(seed ^ 0x5EED);
    let cfg = EncoderConfig {
        ibc: sw.below(4) != 0,
        ltr: sw.below(4) != 0,
        blend: sw.below(4) != 0,
        ccache: sw.below(4) != 0,
        fast_natural: sw.below(4) != 0,
        ..cfg
    };
    let fb = info.frame_bytes();
    let mut f: Vec<u8> = (0..fb).map(|_| (r.below(4) * 60) as u8).collect();
    for _ in 0..r.range(1, 8) {
        paint(&mut r, &mut f, &info);
    }
    let n = r.range(1, 12);
    let mut frames = Vec::new();
    for _ in 0..n {
        frames.push(f.clone());
        let op = r.range(0, 9);
        let mut g = f.clone();
        let (w, h, c) = (info.width as i32, info.height as i32, info.channels as usize);
        if op <= 2 {
            let (dx, dy) = (r.range(-40, 40), r.range(-40, 40));
            for y in 0..h {
                for x in 0..w {
                    let (sx, sy) = (x + dx, y + dy);
                    if sx >= 0 && sy >= 0 && sx < w && sy < h {
                        let d = (y as usize * w as usize + x as usize) * c;
                        let s = (sy as usize * w as usize + sx as usize) * c;
                        g[d..d + c].copy_from_slice(&f[s..s + c]);
                    }
                }
            }
            if r.below(2) != 0 {
                paint(&mut r, &mut g, &info);
            }
        } else if op <= 5 {
            paint(&mut r, &mut g, &info);
        } else if op == 6 {
            for _ in 0..r.range(1, 20) {
                let i = r.below(fb as u32) as usize;
                g[i] ^= (1 + r.below(255)) as u8;
            }
        } else if op == 7 {
            for b in g.iter_mut() {
                *b = r.next() as u8;
            }
        } else if op == 8 && frames.len() >= 2 {
            // switch back to an earlier screen (window/app switch): exercises the long-term ref
            g = frames[r.below(frames.len() as u32 - 1) as usize].clone();
        }
        f = g;
    }
    Seq { info, cfg, frames }
}

/// Recompute every frame record's CRC so mutations reach the payload parser.
pub fn fix_crcs(c: &mut [u8]) {
    let mut pos = wsc::HEADER_SIZE;
    while pos + wsc::FRAME_HEADER_SIZE <= c.len() && &c[pos..pos + 4] == b"WSCF" {
        let pl = u32::from_le_bytes([c[pos + 4], c[pos + 5], c[pos + 6], c[pos + 7]]) as usize;
        if pl > c.len() - pos - wsc::FRAME_HEADER_SIZE {
            break;
        }
        let crc = wsc::crc32(&c[pos + 20..pos + 20 + pl]);
        c[pos + 16..pos + 20].copy_from_slice(&crc.to_le_bytes());
        pos += wsc::FRAME_HEADER_SIZE + pl;
    }
}
