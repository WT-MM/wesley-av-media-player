//! v3 hybrid streams with a portable fake region codec (no platform dependency): the WSC part
//! must be exact outside video regions whatever the region codec does, regions must decode to
//! what the region codec produced, and mutated streams must fail cleanly.

mod common;
use common::*;
use std::collections::HashMap;
use wsc::region::{RegionAu, RegionDecoder, RegionEncoder};
use wsc::{Decoder, Encoder, EncoderConfig, StreamInfo};

/// "Lossy" fake: keeps the top 5 bits. IDR carries (w, h) as its parameter set; non-IDR AUs are
/// only valid after an IDR of the same size in that slot (like a real decoder).
#[derive(Default)]
struct Fake {
    sizes: HashMap<usize, (usize, usize)>,
}
fn quant(p: &[u8]) -> Vec<u8> {
    p.iter().map(|&v| v & 0xF8).collect()
}
impl RegionEncoder for Fake {
    fn encode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        _c: usize,
        px: &[u8],
        idr: bool,
        _f: u64,
    ) -> Result<RegionAu, String> {
        let idr = idr || self.sizes.get(&slot) != Some(&(w, h));
        self.sizes.insert(slot, (w, h));
        let params = if idr { vec![vec![(w >> 8) as u8, w as u8, (h >> 8) as u8, h as u8]] } else { Vec::new() };
        Ok(RegionAu { idr, params, data: quant(px) })
    }
    fn end(&mut self, slot: usize) {
        self.sizes.remove(&slot);
    }
}
impl RegionDecoder for Fake {
    fn decode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        c: usize,
        au: &RegionAu,
        out: &mut [u8],
    ) -> Result<(), String> {
        if au.idr {
            let p = au.params.first().ok_or("no params")?;
            if p.len() != 4 {
                return Err("bad params".into());
            }
            self.sizes.insert(
                slot,
                ((usize::from(p[0]) << 8) | usize::from(p[1]), (usize::from(p[2]) << 8) | usize::from(p[3])),
            );
        }
        if self.sizes.get(&slot) != Some(&(w, h)) || au.data.len() != w * h * c {
            return Err("AU does not match the session".into());
        }
        out.copy_from_slice(&au.data);
        Ok(())
    }
    fn end(&mut self, slot: usize) {
        self.sizes.remove(&slot);
    }
}

struct HSeq {
    info: StreamInfo,
    cfg: EncoderConfig,
    frames: Vec<Vec<u8>>,
}

/// Screen-like frames with 1-2 persistent "video" rectangles whose pixels are noise each frame,
/// plus scrolling text-like content and occasional app switches.
fn make_hseq(seed: u64) -> HSeq {
    let mut r = Rng(seed);
    let base = make_seq(seed, true);
    let mut info = base.info;
    info.width &= !1;
    info.height &= !1;
    info.version = 3;
    info.channels = 3 + r.below(2);
    let (w, h, c) = (info.width as usize, info.height as usize, info.channels as usize);
    let mut bg: Vec<u8> = (0..w * h * c).map(|i| if (i / c / 7) % 5 == 0 { 30 } else { 230 }).collect();
    let nvid = 1 + r.below(2) as usize;
    let vids: Vec<(usize, usize, usize, usize)> = (0..nvid)
        .map(|_| {
            // at least 64x64 px (the minimum region), at most about half the frame
            let vw = (64 + r.below((w / 2).saturating_sub(64).max(1) as u32) as usize).min(w - 1);
            let vh = (64 + r.below((h / 2).saturating_sub(64).max(1) as u32) as usize).min(h - 1);
            (r.below((w - vw) as u32) as usize, r.below((h - vh) as u32) as usize, vw, vh)
        })
        .collect();
    let mut frames = Vec::new();
    let n = r.range(8, 20);
    for k in 0..n {
        if r.below(4) == 0 {
            bg.rotate_left(w * c * r.range(1, 12) as usize); // scroll the "text"
        }
        let mut f = bg.clone();
        let playing = !(k > n / 2 && r.below(3) == 0); // sometimes the video pauses/ends
        for &(x0, y0, vw, vh) in &vids {
            for y in y0..y0 + vh {
                for x in x0..x0 + vw {
                    for ch in 0..c {
                        f[(y * w + x) * c + ch] = if playing { r.next() as u8 } else { 77 };
                    }
                }
            }
        }
        frames.push(f);
    }
    HSeq { info, cfg: EncoderConfig { threads: 1 + (seed % 3) as u32, ..base.cfg }, frames }
}

fn encode_hybrid(q: &HSeq) -> (Vec<u8>, u32) {
    let mut e = Encoder::new(q.info, q.cfg).unwrap();
    e.set_region_encoder(Box::new(Fake::default())).unwrap();
    let mut o = e.header();
    let mut regions = 0;
    for f in &q.frames {
        regions += e.encode(f, &mut o, false).unwrap().regions;
    }
    o.extend_from_slice(&e.finish());
    (o, regions)
}

/// Decode, returning frames and per-frame region rectangles in pixels.
type PixelRects = Vec<Vec<(usize, usize, usize, usize)>>;

fn decode_hybrid(d: &[u8], with_regions: bool) -> wsc::Result<(Vec<Vec<u8>>, PixelRects)> {
    let mut dec = Decoder::new();
    if with_regions {
        dec.set_region_decoder(Box::new(Fake::default()));
    }
    dec.open(d)?;
    let s = *dec.info();
    let t = 1usize << s.tile_log2;
    let fb = s.frame_bytes();
    let (mut frames, mut rects) = (Vec::new(), Vec::new());
    let mut pos = wsc::HEADER_SIZE;
    while pos + 4 <= d.len() && &d[pos..pos + 4] == b"WSCF" {
        let fh = wsc::frame_header(&d[pos..]).ok_or(wsc::Error("bad record"))?;
        let len = wsc::FRAME_HEADER_SIZE + fh.payload as usize;
        if len > d.len() - pos {
            return Err(wsc::Error("truncated"));
        }
        let mut f = vec![0u8; fb];
        dec.decode(&d[pos..pos + len], &mut f, 2)?;
        rects.push(
            dec.last_regions()
                .iter()
                .map(|(r, _)| {
                    let (x, y) = (usize::from(r.x) * t, usize::from(r.y) * t);
                    let w = (usize::from(r.w) * t).min(s.width as usize - x);
                    let h = (usize::from(r.h) * t).min(s.height as usize - y);
                    (x, y, w, h)
                })
                .collect(),
        );
        frames.push(f);
        pos += len;
    }
    Ok((frames, rects))
}

#[test]
fn hybrid_exact_outside_regions() {
    let mut total_regions = 0;
    for i in 0..40 {
        let q = make_hseq(70_000 + i);
        let (enc, nreg) = encode_hybrid(&q);
        total_regions += nreg;
        assert_eq!(&enc[4..6], &[3, 0], "v3 header");
        for with in [true, false] {
            let (dec, rects) = decode_hybrid(&enc, with).unwrap_or_else(|e| panic!("seed {i}: {e}"));
            assert_eq!(dec.len(), q.frames.len());
            let (w, c) = (q.info.width as usize, q.info.channels as usize);
            for (k, ((a, b), rs)) in dec.iter().zip(&q.frames).zip(&rects).enumerate() {
                for (p, (&x, &y)) in a.iter().zip(b.iter()).enumerate() {
                    let (px, py) = ((p / c) % w, (p / c) / w);
                    let inside =
                        rs.iter().any(|&(rx, ry, rw, rh)| px >= rx && px < rx + rw && py >= ry && py < ry + rh);
                    if !inside {
                        assert_eq!(
                            x, y,
                            "seed {i} frame {k}: pixel ({px},{py}) outside regions not exact (decoder {with})"
                        );
                    } else if with {
                        assert_eq!(x, y & 0xF8, "seed {i} frame {k}: region pixel ({px},{py}) != region codec output");
                    } else {
                        assert_eq!(x, 128, "seed {i} frame {k}: undecoded region should be grey");
                    }
                }
            }
        }
    }
    assert!(total_regions > 50, "regions were rarely detected ({total_regions})");
}

#[test]
fn hybrid_corruption_fails_cleanly() {
    for i in 0..20 {
        let q = make_hseq(80_000 + i);
        let (enc, _) = encode_hybrid(&q);
        let mut r = Rng(i);
        for _ in 0..60 {
            let mut c = enc.clone();
            for _ in 0..r.range(1, 6) {
                let at = wsc::HEADER_SIZE + r.below((c.len() - wsc::HEADER_SIZE) as u32) as usize;
                c[at] ^= 1 << r.below(8);
            }
            fix_crcs(&mut c);
            let _ = decode_hybrid(&c, true); // must not panic
            let _ = decode_hybrid(&c, false);
        }
    }
}

#[test]
fn without_a_region_codec_v3_is_pure_wsc() {
    let q = make_hseq(90_001);
    let e = wsc::encode_all(q.info, q.cfg, &q.frames).unwrap();
    let mut d = Vec::new();
    wsc::decode_all(&e, 2, &mut d).unwrap();
    assert!(d == q.frames, "a v3 stream without regions must be exact everywhere");
}

/// A region codec that fails from its `ok`-th encode on (models a VideoToolbox session error).
struct FailAfter {
    inner: Fake,
    ok: usize,
}
impl RegionEncoder for FailAfter {
    fn encode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        c: usize,
        px: &[u8],
        idr: bool,
        f: u64,
    ) -> Result<RegionAu, String> {
        if self.ok == 0 {
            return Err("session lost".into());
        }
        self.ok -= 1;
        RegionEncoder::encode(&mut self.inner, slot, w, h, c, px, idr, f)
    }
    fn end(&mut self, slot: usize) {
        RegionEncoder::end(&mut self.inner, slot);
    }
}

fn encode_with(q: &HSeq, cfg: EncoderConfig, codec: Box<dyn RegionEncoder>) -> Vec<u8> {
    let mut e = Encoder::new(q.info, cfg).unwrap();
    e.set_region_encoder(codec).unwrap();
    let mut o = e.header();
    for f in &q.frames {
        e.encode(f, &mut o, false).unwrap();
    }
    o.extend_from_slice(&e.finish());
    o
}

fn assert_exact_outside(q: &HSeq, enc: &[u8], tag: &str) {
    let (dec, rects) = decode_hybrid(enc, true).unwrap_or_else(|e| panic!("{tag}: {e}"));
    assert_eq!(dec.len(), q.frames.len(), "{tag}: frame count");
    let (w, c) = (q.info.width as usize, q.info.channels as usize);
    for (k, ((a, b), rs)) in dec.iter().zip(&q.frames).zip(&rects).enumerate() {
        for (p, (&x, &y)) in a.iter().zip(b.iter()).enumerate() {
            let (px, py) = ((p / c) % w, (p / c) / w);
            if !rs.iter().any(|&(rx, ry, rw, rh)| px >= rx && px < rx + rw && py >= ry && py < ry + rh) {
                assert_eq!(x, y, "{tag} frame {k}: pixel ({px},{py}) outside regions not exact");
            }
        }
    }
}

#[test]
fn async_regions_same_stream_as_sync() {
    for i in 0..20 {
        let q = make_hseq(95_000 + i);
        let sync = encode_with(&q, q.cfg, Box::new(Fake::default()));
        let asy = encode_with(&q, EncoderConfig { async_regions: true, ..q.cfg }, Box::new(Fake::default()));
        assert!(sync == asy, "seed {i}: async (one-frame-late) region collection changed the stream");
    }
}

#[test]
fn region_codec_failure_is_contained() {
    for i in 0..20 {
        let q = make_hseq(96_000 + i);
        for async_regions in [false, true] {
            let cfg = EncoderConfig { async_regions, ..q.cfg };
            let enc = encode_with(&q, cfg, Box::new(FailAfter { inner: Fake::default(), ok: (i % 7) as usize }));
            assert_exact_outside(&q, &enc, &format!("seed {i} async {async_regions}"));
        }
    }
}

/// A region decoder whose `fail_at`-th call fails (a corrupt AU).
struct FailOnce {
    inner: Fake,
    calls: usize,
    fail_at: usize,
}
impl RegionDecoder for FailOnce {
    fn decode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        c: usize,
        au: &RegionAu,
        out: &mut [u8],
    ) -> Result<(), String> {
        self.calls += 1;
        if self.calls == self.fail_at {
            return Err("corrupt AU".into());
        }
        RegionDecoder::decode(&mut self.inner, slot, w, h, c, au, out)
    }
    fn end(&mut self, slot: usize) {
        RegionDecoder::end(&mut self.inner, slot);
    }
}

#[test]
fn bad_region_au_freezes_slot_until_idr() {
    let mut checked = 0;
    for i in 0..20 {
        let q = make_hseq(97_000 + i);
        let (enc, nreg) = encode_hybrid(&q);
        if nreg < 4 {
            continue;
        }
        for fail_at in [2usize, 3] {
            let mut dec = Decoder::new();
            dec.set_region_decoder(Box::new(FailOnce { inner: Fake::default(), calls: 0, fail_at }));
            dec.open(&enc).unwrap();
            let s = *dec.info();
            let (t, c, w) = (1usize << s.tile_log2, s.channels as usize, s.width as usize);
            let (mut pos, mut k, mut calls) = (wsc::HEADER_SIZE, 0usize, 0usize);
            let mut prev: Vec<u8> = Vec::new();
            let mut frozen = false;
            while pos + 4 <= enc.len() && &enc[pos..pos + 4] == b"WSCF" {
                let fh = wsc::frame_header(&enc[pos..]).unwrap();
                let len = wsc::FRAME_HEADER_SIZE + fh.payload as usize;
                let mut f = vec![0u8; s.frame_bytes()];
                dec.decode(&enc[pos..pos + len], &mut f, 2).expect("a bad region AU must not fail the frame");
                let regs: Vec<_> = dec.last_regions().to_vec();
                for (r, au) in &regs {
                    calls += 1;
                    if au.idr {
                        frozen = false;
                    }
                    if calls == fail_at && !au.idr {
                        frozen = true;
                    }
                    if frozen && !prev.is_empty() {
                        let (x0, y0) = (usize::from(r.x) * t, usize::from(r.y) * t);
                        let rw = (usize::from(r.w) * t).min(w - x0);
                        let rh = (usize::from(r.h) * t).min(s.height as usize - y0);
                        for y in y0..y0 + rh {
                            let o = (y * w + x0) * c;
                            assert_eq!(
                                &f[o..o + rw * c],
                                &prev[o..o + rw * c],
                                "seed {i} frame {k}: region not frozen"
                            );
                        }
                        checked += 1;
                    }
                }
                // text exact regardless
                for (p, (&x, &y)) in f.iter().zip(&q.frames[k]).enumerate() {
                    let (px, py) = ((p / c) % w, (p / c) / w);
                    let inside = regs.iter().any(|(r, _)| {
                        let (x0, y0) = (usize::from(r.x) * t, usize::from(r.y) * t);
                        px >= x0 && px < x0 + usize::from(r.w) * t && py >= y0 && py < y0 + usize::from(r.h) * t
                    });
                    if !inside {
                        assert_eq!(x, y, "seed {i} frame {k}: text not exact after a bad region AU");
                    }
                }
                prev = f;
                pos += len;
                k += 1;
            }
            assert_eq!(k, q.frames.len(), "decoding must continue");
        }
    }
    assert!(checked > 0, "no frozen region was exercised");
}
