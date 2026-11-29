//! `wsc-vt`: hybrid (v3) encode/decode/real-time driver using VideoToolbox HEVC for
//! natural-content regions.
//!   wsc-vt encode -s WxH [-c 3|4] [-r FPS] [-t N] [--bpp B] [--no-hybrid] [--stats] -i in.raw -o out.wsc
//!   wsc-vt decode [-t N] [--no-vt] [--regions FILE] [--stats] -i in.wsc -o out.raw
//!   wsc-vt rt -s WxH [-c 3|4] -r FPS -i in.raw [--frames N] [--seconds S] [-t N] [--bpp B] [--no-hybrid]
//! `--low-power` (encode, rt): EncoderConfig::low_power() with 32 px tiles.
//! `--async` (encode, rt): region AUs are collected one frame late (EncoderConfig::async_regions).
//! Without a hardware HEVC encoder, encode writes a plain v2 stream (pure WSC) and says so.
use std::io::{Read, Write};
use std::time::{Duration, Instant};

use wsc::{Decoder, Encoder, EncoderConfig, StreamInfo, FRAME_HEADER_SIZE, HEADER_SIZE};
use wsc_vt::{VtDecoder, VtEncoder};

fn die(m: &str) -> ! {
    eprintln!("wsc-vt: {m}");
    std::process::exit(1)
}

struct Opts {
    s: StreamInfo,
    cfg: EncoderConfig,
    input: String,
    output: String,
    regions: String,
    bpp: f64,
    hybrid: bool,
    vt_dec: bool,
    stats: bool,
    frames: usize,
    seconds: f64,
}

fn parse(a: &[String]) -> Opts {
    let mut o = Opts {
        s: StreamInfo::default(),
        cfg: EncoderConfig::default(),
        input: String::new(),
        output: String::new(),
        regions: String::new(),
        bpp: 8e6 / (1920.0 * 1080.0 * 60.0), // same per-pixel rate as the whole-frame VT reference
        hybrid: true,
        vt_dec: true,
        stats: false,
        frames: 120,
        seconds: 10.0,
    };
    let mut i = 0;
    while i < a.len() {
        let v = a.get(i + 1).cloned().unwrap_or_default();
        let n = || v.parse::<u32>().unwrap_or_else(|_| die(&format!("bad value for {}", a[i])));
        let mut flag = true;
        match a[i].as_str() {
            "-s" => {
                let (w, h) = v.split_once('x').unwrap_or_else(|| die("bad -s"));
                o.s.width = w.parse().unwrap_or(0);
                o.s.height = h.parse().unwrap_or(0);
            }
            "-c" => o.s.channels = n(),
            "-r" => o.s.fps_num = n(),
            "-g" => o.s.keyint = n(),
            "-t" => o.cfg.threads = n(),
            "-i" => o.input = v.clone(),
            "-o" => o.output = v.clone(),
            "--regions" => o.regions = v.clone(),
            "--bpp" => o.bpp = v.parse().unwrap_or_else(|_| die("bad --bpp")),
            "--frames" => o.frames = n() as usize,
            "--seconds" => o.seconds = v.parse().unwrap_or(10.0),
            "--no-hybrid" => {
                o.hybrid = false;
                flag = false;
            }
            "--low-power" => {
                o.cfg = o.cfg.low_power();
                o.s.tile_log2 = 5;
                flag = false;
            }
            "--async" => {
                o.cfg.async_regions = true;
                flag = false;
            }
            "--no-vt" => {
                o.vt_dec = false;
                flag = false;
            }
            "--stats" => {
                o.stats = true;
                flag = false;
            }
            x => die(&format!("unknown option {x}")),
        }
        i += if flag { 2 } else { 1 };
    }
    o
}

fn make_encoder(o: &mut Opts) -> Encoder {
    let use_vt = o.hybrid && VtEncoder::available();
    if o.hybrid && !use_vt {
        eprintln!("wsc-vt: no hardware HEVC encoder: writing a pure-WSC v2 stream");
    }
    o.s.version = if use_vt { 3 } else { 2 };
    let mut e = Encoder::new(o.s, o.cfg).unwrap_or_else(|e| die(&e.to_string()));
    if use_vt {
        e.set_region_encoder(Box::new(VtEncoder::new(f64::from(o.s.fps_num), o.bpp)))
            .unwrap_or_else(|e| die(&e.to_string()));
    }
    e
}

fn encode(a: &[String]) {
    let mut o = parse(a);
    let mut e = make_encoder(&mut o);
    let fb = o.s.frame_bytes();
    let mut fi = std::fs::File::open(&o.input).unwrap_or_else(|e| die(&e.to_string()));
    let mut fo = std::io::BufWriter::new(std::fs::File::create(&o.output).unwrap_or_else(|e| die(&e.to_string())));
    let mut buf = e.header();
    fo.write_all(&buf).unwrap_or_else(|e| die(&e.to_string()));
    let (mut total, mut rbytes, mut nreg, mut n, mut t) = (buf.len() as u64, 0u64, 0u64, 0u64, 0f64);
    let mut secs = [0f64; 5];
    let mut frame = vec![0u8; fb];
    while fi.read_exact(&mut frame).is_ok() {
        buf.clear();
        let t0 = Instant::now();
        let (st, rec) =
            e.encode_owned(std::mem::take(&mut frame), &mut buf, false).unwrap_or_else(|e| die(&e.to_string()));
        t += t0.elapsed().as_secs_f64();
        frame = rec.unwrap_or_else(|| vec![0u8; fb]);
        rbytes += u64::from(st.region_bytes);
        nreg += u64::from(st.regions);
        for (s, v) in secs.iter_mut().zip(st.seconds) {
            *s += v;
        }
        fo.write_all(&buf).unwrap_or_else(|e| die(&e.to_string()));
        total += buf.len() as u64;
        n += 1;
    }
    let tail = e.finish();
    fo.write_all(&tail).unwrap_or_else(|e| die(&e.to_string()));
    total += tail.len() as u64;
    if o.stats {
        eprintln!(
            "frames={n} bytes={total} region_bytes={rbytes} region_frames={nreg} version={} codec_s={t:.4} codec_fps={:.2}",
            o.s.version,
            n as f64 / t.max(1e-9)
        );
        eprintln!(
            "seconds analysis+regions={:.3} model+region-wait={:.3} tables={:.3} entropy+assembly={:.3}",
            secs[0] + secs[1],
            secs[2],
            secs[3],
            secs[4]
        );
    }
}

fn decode(a: &[String]) {
    let o = parse(a);
    let d = std::fs::read(&o.input).unwrap_or_else(|e| die(&e.to_string()));
    let mut dec = Decoder::new();
    if o.vt_dec {
        dec.set_region_decoder(Box::new(VtDecoder::new()));
    }
    dec.open(&d).unwrap_or_else(|e| die(&e.to_string()));
    let s = *dec.info();
    let t = 1usize << s.tile_log2;
    let mut fo = std::io::BufWriter::new(std::fs::File::create(&o.output).unwrap_or_else(|e| die(&e.to_string())));
    let mut regions = String::new();
    let mut frame = vec![0u8; s.frame_bytes()];
    let (mut pos, mut n, mut tt) = (HEADER_SIZE, 0usize, 0f64);
    while pos + 4 <= d.len() && &d[pos..pos + 4] == b"WSCF" {
        let fh = wsc::frame_header(&d[pos..]).unwrap_or_else(|| die("bad record"));
        let len = FRAME_HEADER_SIZE + fh.payload as usize;
        let t0 = Instant::now();
        dec.decode(&d[pos..pos + len], &mut frame, o.cfg.threads as usize)
            .unwrap_or_else(|e| die(&format!("frame {n}: {e}")));
        tt += t0.elapsed().as_secs_f64();
        for (r, _) in dec.last_regions() {
            let (x, y) = (usize::from(r.x) * t, usize::from(r.y) * t);
            let w = (usize::from(r.w) * t).min(s.width as usize - x);
            let h = (usize::from(r.h) * t).min(s.height as usize - y);
            regions += &format!("{n} {x} {y} {w} {h}\n");
        }
        fo.write_all(&frame).unwrap_or_else(|e| die(&e.to_string()));
        pos += len;
        n += 1;
    }
    if !o.regions.is_empty() {
        std::fs::write(&o.regions, regions).unwrap_or_else(|e| die(&e.to_string()));
    }
    if o.stats {
        eprintln!(
            "frames={n} region_errors={} codec_s={tt:.4} codec_fps={:.2}",
            dec.region_errors(),
            n as f64 / tt.max(1e-9)
        );
    }
}

fn rt(a: &[String]) {
    let mut o = parse(a);
    let fps = o.s.fps_num;
    let mut e = make_encoder(&mut o);
    let fb = o.s.frame_bytes();
    let mut f = std::fs::File::open(&o.input).unwrap_or_else(|e| die(&e.to_string()));
    let mut frames = Vec::new();
    while frames.len() < o.frames {
        let mut b = vec![0u8; fb];
        if f.read_exact(&mut b).is_err() {
            break;
        }
        frames.push(b);
    }
    if frames.is_empty() {
        die("no frames");
    }
    let mut out = e.header();
    let total = (o.seconds * f64::from(fps)).round() as usize;
    let period = Duration::from_secs_f64(1.0 / f64::from(fps));
    let (mut lat, mut late, mut bytes, mut rbytes) = (Vec::with_capacity(total), 0usize, 0u64, 0u64);
    // frame time = encode call duration; e2e = capture due -> that frame's record is in `out`
    let (mut ft, mut e2e) = (Vec::with_capacity(total), Vec::with_capacity(total));
    let mut dues = std::collections::VecDeque::new();
    let mut spare: Option<Vec<u8>> = None;
    let start = Instant::now() + Duration::from_millis(50);
    for k in 0..total {
        let due = start + period * k as u32;
        let now = Instant::now();
        if now < due {
            std::thread::sleep(due - now);
        }
        let nf = frames.len();
        let idx = if nf == 1 {
            0
        } else {
            let p = k % (2 * nf - 2);
            if p < nf {
                p
            } else {
                2 * nf - 2 - p
            }
        };
        // the capture copy a real integration would do (IOSurface -> owned frame)
        let mut fr = spare.take().unwrap_or_else(|| vec![0u8; fb]);
        fr.copy_from_slice(&frames[idx]);
        out.clear();
        dues.push_back(due);
        let c0 = Instant::now();
        let (st, rec) = e.encode_owned(fr, &mut out, false).unwrap_or_else(|e| die(&e.to_string()));
        let c1 = Instant::now();
        ft.push((c1 - c0).as_secs_f64() * 1e3);
        let mut p = 0;
        while let Some(fh) = wsc::frame_header(&out[p..]) {
            let d = dues.pop_front().unwrap_or(due);
            e2e.push(c1.saturating_duration_since(d).as_secs_f64() * 1e3);
            p += FRAME_HEADER_SIZE + fh.payload as usize;
        }
        spare = rec;
        bytes += out.len() as u64;
        rbytes += u64::from(st.region_bytes);
        let l = Instant::now().saturating_duration_since(due);
        if l > period {
            late += 1;
        }
        lat.push(l.as_secs_f64() * 1e3);
    }
    let wall = start.elapsed().as_secs_f64();
    for v in [&mut lat, &mut ft, &mut e2e] {
        v.sort_by(|a, b| a.total_cmp(b));
    }
    let q = |v: &[f64], p: f64| if v.is_empty() { 0.0 } else { v[((v.len() - 1) as f64 * p) as usize] };
    let secs = total as f64 / f64::from(fps);
    println!(
        "frames={total} wall_s={wall:.2} late={late} late_pct={:.2} frame_ms_p50={:.2} frame_ms_p95={:.2} frame_ms_p99={:.2} e2e_ms_p50={:.2} e2e_ms_p95={:.2} e2e_ms_p99={:.2} lat_ms_p50={:.2} lat_ms_p99={:.2} lat_ms_max={:.2} mbit_s={:.2} region_mbit_s={:.2} version={} async={}",
        100.0 * late as f64 / total as f64,
        q(&ft, 0.5),
        q(&ft, 0.95),
        q(&ft, 0.99),
        q(&e2e, 0.5),
        q(&e2e, 0.95),
        q(&e2e, 0.99),
        q(&lat, 0.5),
        q(&lat, 0.99),
        lat[lat.len() - 1],
        bytes as f64 * 8.0 / 1e6 / secs,
        rbytes as f64 * 8.0 / 1e6 / secs,
        o.s.version,
        o.cfg.async_regions
    );
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    match a.get(1).map(String::as_str) {
        Some("encode") => encode(&a[2..]),
        Some("decode") => decode(&a[2..]),
        Some("rt") => rt(&a[2..]),
        _ => die("usage: wsc-vt encode|decode|rt ..."),
    }
}
