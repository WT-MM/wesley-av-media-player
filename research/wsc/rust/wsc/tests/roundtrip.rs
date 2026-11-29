//! Property-style round trips, determinism, seek, truncation, bit flips and a mutation fuzz loop.
//! Scale with WSC_TEST_SCALE (default 1).

mod common;
use common::*;
use wsc::{decode_all, encode_all, read_index, Decoder, Encoder, EncoderConfig, StreamInfo};

fn scale() -> u64 {
    std::env::var("WSC_TEST_SCALE").ok().and_then(|v| v.parse().ok()).unwrap_or(1).max(1)
}

#[test]
fn roundtrip_property() {
    let n = 200 * scale();
    let mut modes = [0u64; 6];
    for i in 0..n {
        let seed = 1000 + i;
        let q = make_seq(seed, i % 10 == 0);
        let mut e = Encoder::new(q.info, q.cfg).unwrap();
        let mut enc = e.header();
        for f in &q.frames {
            let st = e.encode(f, &mut enc, false).unwrap();
            for (m, &t) in modes.iter_mut().zip(&st.tiles) {
                *m += u64::from(t);
            }
        }
        enc.extend_from_slice(&e.finish());
        let mut dec = Vec::new();
        decode_all(&enc, 1 + (i % 3) as usize, &mut dec).unwrap_or_else(|e| panic!("seed {seed}: {e}"));
        assert!(dec == q.frames, "seed {seed}: mismatch");
        let mut c1 = q.cfg;
        c1.threads = if c1.threads == 1 { 4 } else { 1 };
        assert!(encode_all(q.info, c1, &q.frames).unwrap() == enc, "seed {seed}: output depends on threads");
    }
    for (m, &c) in modes.iter().enumerate() {
        assert!(c > 0, "tile mode {m} never exercised");
    }
}

#[test]
fn edge_cases() {
    for ch in [3u32, 4] {
        let info = StreamInfo { width: 1, height: 1, channels: ch, ..Default::default() };
        let mut fr = vec![vec![7u8; ch as usize]; 5];
        fr[2][0] = 255;
        let e = encode_all(info, EncoderConfig::default(), &fr).unwrap();
        let mut d = Vec::new();
        decode_all(&e, 1, &mut d).unwrap();
        assert_eq!(d, fr);
    }
    let info = StreamInfo { width: 64, height: 64, ..Default::default() };
    let f: Vec<u8> = (0..64 * 64 * 3).map(|i: usize| (i * 7 + i / 192) as u8).collect();
    let fr = vec![f; 3];
    let e = encode_all(info, EncoderConfig::default(), &fr).unwrap();
    let mut d = Vec::new();
    decode_all(&e, 2, &mut d).unwrap();
    assert_eq!(d, fr);
    assert!(Encoder::new(StreamInfo { width: 0, ..Default::default() }, EncoderConfig::default()).is_err());
    assert!(Encoder::new(
        StreamInfo { width: 8, height: 8, tile_log2: 3, ..Default::default() },
        EncoderConfig::default()
    )
    .is_err());
}

#[test]
fn seek_via_index() {
    let mut q = make_seq(77, true);
    q.info.keyint = 3;
    while q.frames.len() < 10 {
        let last = q.frames.last().unwrap().clone();
        q.frames.push(last);
    }
    let e = encode_all(q.info, q.cfg, &q.frames).unwrap();
    let (off, key) = read_index(&e).unwrap();
    assert_eq!(off.len(), q.frames.len());
    let target = 7;
    let k = (0..=target).rev().find(|&k| key[k]).unwrap();
    assert_eq!(k, 6);
    let mut d = Decoder::new();
    d.open(&e).unwrap();
    let mut out = vec![0u8; q.info.frame_bytes()];
    for i in k..=target {
        let fh = wsc::frame_header(&e[off[i] as usize..]).unwrap();
        let end = off[i] as usize + wsc::FRAME_HEADER_SIZE + fh.payload as usize;
        d.decode(&e[off[i] as usize..end], &mut out, 1).unwrap();
    }
    assert!(out == q.frames[target]);
    let mut d2 = Decoder::new();
    d2.open(&e).unwrap();
    let rec = &e[off[7] as usize..off[8] as usize];
    assert!(d2.decode(rec, &mut out, 1).is_err(), "inter frame decoded without reference");
}

#[test]
fn truncation_and_bit_flips_fail_cleanly() {
    for i in 0..20 * scale() {
        let q = make_seq(5000 + i, false);
        let e = encode_all(q.info, q.cfg, &q.frames).unwrap();
        let mut r = Rng(i);
        let step = (e.len() / 60).max(1);
        let mut cut = 0;
        while cut < e.len() {
            let mut d = Vec::new();
            assert!(decode_all(&e[..cut], 1, &mut d).is_err(), "seed {i}: truncated stream accepted");
            for (k, f) in d.iter().enumerate() {
                assert!(*f == q.frames[k], "seed {i}: bad prefix frame");
            }
            cut += step + r.below(3) as usize;
        }
        for _ in 0..40 {
            let mut c = e.clone();
            let at = r.below(c.len() as u32) as usize;
            c[at] ^= 1 << r.below(8);
            let mut d = Vec::new();
            let ok = decode_all(&c, 1, &mut d).is_ok();
            assert!(!ok || d == q.frames, "seed {i}: corrupted stream decoded to wrong pixels");
        }
    }
}

#[test]
fn mutation_fuzz_with_valid_crcs() {
    // In-tree mutational fuzz loop (cargo-fuzz is not installed): CRCs are fixed after mutation so
    // hostile data reaches the table/slice/mode/vector/palette/rANS parsers. Must never panic.
    let mut accepted = 0;
    for i in 0..40 * scale() {
        let q = make_seq(9000 + i, false);
        let e = encode_all(q.info, q.cfg, &q.frames).unwrap();
        let mut r = Rng(i * 31 + 7);
        for k in 0..100 {
            let mut c = e.clone();
            for _ in 0..r.range(1, 8) {
                let at = wsc::HEADER_SIZE + r.below((c.len() - wsc::HEADER_SIZE) as u32) as usize;
                match r.below(4) {
                    0 => c[at] ^= 1 << r.below(8),
                    1 => c[at] = r.next() as u8,
                    2 => c[at] = if r.below(2) != 0 { 0 } else { 255 },
                    _ => c.insert(at, r.next() as u8),
                }
            }
            fix_crcs(&mut c);
            let mut d = Vec::new();
            accepted += usize::from(decode_all(&c, 1 + k % 2, &mut d).is_ok());
        }
    }
    eprintln!("fuzz: {accepted} mutated streams decoded without error, no panics");
}
