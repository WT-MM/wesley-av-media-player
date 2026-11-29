//! Real-time driver: feeds preloaded frames to the streaming encoder at a fixed wall-clock rate
//! (frame k is due at start + k/fps) and reports latency and deadline misses. Measure CPU time and
//! context switches from outside (`/usr/bin/time -l`), and QoS with `taskpolicy -c <class>`.
//!   wsc-rt -s WxH [-c 3|4] -r FPS -i frames.raw [--frames N] --seconds S [-t threads] [--format 1|2]
//! Encoded bytes are counted and discarded (no disk I/O in the loop).
#![forbid(unsafe_code)]

use std::io::Read;
use std::time::{Duration, Instant};

use wsc::{Encoder, EncoderConfig, StreamInfo};

fn die(m: &str) -> ! {
    eprintln!("wsc-rt: {m}");
    std::process::exit(1)
}

fn main() {
    let a: Vec<String> = std::env::args().skip(1).collect();
    let mut s = StreamInfo::default();
    let mut cfg = EncoderConfig::default();
    let (mut input, mut fps, mut secs, mut nload) = (String::new(), 60u32, 10f64, 120usize);
    let mut i = 0;
    while i < a.len() {
        let v = a.get(i + 1).cloned().unwrap_or_default();
        let n = || v.parse::<u32>().unwrap_or_else(|_| die("bad number"));
        match a[i].as_str() {
            "-s" => {
                let (w, h) = v.split_once('x').unwrap_or_else(|| die("bad -s"));
                s.width = w.parse().unwrap_or(0);
                s.height = h.parse().unwrap_or(0);
            }
            "-c" => s.channels = n(),
            "-r" => fps = n(),
            "-i" => input = v.clone(),
            "--frames" => nload = n() as usize,
            "--seconds" => secs = v.parse().unwrap_or(10.0),
            "-t" => cfg.threads = n(),
            "--format" => s.version = n() as u16,
            _ => die(&format!("unknown option {}", a[i])),
        }
        i += 2;
    }
    s.fps_num = fps;
    let fb = s.frame_bytes();
    let mut f = std::fs::File::open(&input).unwrap_or_else(|e| die(&e.to_string()));
    let mut frames = Vec::new();
    while frames.len() < nload {
        let mut b = vec![0u8; fb];
        if f.read_exact(&mut b).is_err() {
            break;
        }
        frames.push(b);
    }
    if frames.is_empty() {
        die("no frames");
    }
    let mut enc = Encoder::new(s, cfg).unwrap_or_else(|e| die(&e.to_string()));
    let mut out = enc.header();
    let total = (secs * f64::from(fps)).round() as usize;
    let period = Duration::from_secs_f64(1.0 / f64::from(fps));
    let (mut lat, mut late, mut bytes) = (Vec::with_capacity(total), 0usize, 0u64);
    let start = Instant::now() + Duration::from_millis(50);
    for k in 0..total {
        let due = start + period * k as u32;
        let now = Instant::now();
        if now < due {
            std::thread::sleep(due - now);
        }
        // ping-pong through the clip (forward then backward) so motion stays continuous
        let n = frames.len();
        let idx = if n == 1 {
            0
        } else {
            let p = k % (2 * n - 2);
            if p < n {
                p
            } else {
                2 * n - 2 - p
            }
        };
        out.clear();
        enc.encode(&frames[idx], &mut out, false).unwrap_or_else(|e| die(&e.to_string()));
        bytes += out.len() as u64;
        let done = Instant::now();
        let l = done.saturating_duration_since(due);
        if l > period {
            late += 1;
        }
        lat.push(l.as_secs_f64() * 1e3);
    }
    let wall = start.elapsed().as_secs_f64();
    lat.sort_by(|a, b| a.total_cmp(b));
    let q = |p: f64| lat[((lat.len() - 1) as f64 * p) as usize];
    println!(
        "frames={total} wall_s={wall:.2} late={late} late_pct={:.2} lat_ms_p50={:.2} lat_ms_p99={:.2} lat_ms_max={:.2} mbit_s={:.2}",
        100.0 * late as f64 / total as f64,
        q(0.5),
        q(0.99),
        lat[lat.len() - 1],
        bytes as f64 * 8.0 / 1e6 / (total as f64 / f64::from(fps))
    );
}
