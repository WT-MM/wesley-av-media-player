//! `wsc` CLI (Rust). Same options and `--stats` output as the C++ reference CLI.
//!   wsc encode -s WxH [-c 3|4] [-r N/D] [-g keyint] [--tile 16|32|64] [--low-power] [--slices N] [-t threads]
//!              [--palette N] [--no-search] [--y4m] [--stats] -i in.raw|- -o out.wsc
//!              [--format 1|2] [--no-ibc] [--no-ltr] [--no-blend] [--no-ccache] [--no-fast] [--near D]
//!   (--format 1 writes the frozen v1 bitstream, byte-identical to the C++ reference encoder)
//!   wsc decode [-t threads] [--y4m] [--stats] -i in.wsc -o out.raw|-
//!   wsc info in.wsc
#![forbid(unsafe_code)]

use std::fs::File;
use std::io::{self, BufRead, BufReader, BufWriter, Read, Write};
use std::process::exit;
use std::sync::mpsc;
use std::time::Instant;

use wsc::{Decoder, Encoder, EncoderConfig, StreamInfo, FRAME_HEADER_SIZE, HEADER_SIZE};

fn die(m: &str) -> ! {
    eprintln!("wsc: {m}");
    exit(1)
}

fn open_in(p: &str) -> Box<dyn Read + Send> {
    if p == "-" {
        Box::new(io::stdin())
    } else {
        Box::new(File::open(p).unwrap_or_else(|e| die(&format!("cannot open {p}: {e}"))))
    }
}
fn open_out(p: &str) -> Box<dyn Write> {
    if p == "-" {
        Box::new(BufWriter::with_capacity(1 << 20, io::stdout()))
    } else {
        Box::new(BufWriter::with_capacity(
            1 << 20,
            File::create(p).unwrap_or_else(|e| die(&format!("cannot create {p}: {e}"))),
        ))
    }
}

/// Fill `buf` completely; Ok(false) on clean EOF before the first byte.
fn read_exact_or_eof(r: &mut impl Read, buf: &mut [u8]) -> io::Result<bool> {
    let mut got = 0;
    while got < buf.len() {
        match r.read(&mut buf[got..])? {
            0 if got == 0 => return Ok(false),
            0 => return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "truncated frame")),
            n => got += n,
        }
    }
    Ok(true)
}

fn parse_pair(s: &str, sep: char) -> Option<(u32, u32)> {
    let (a, b) = s.split_once(sep)?;
    Some((a.parse().ok()?, b.parse().ok()?))
}

/// Minimal y4m: "YUV4MPEG2 W.. H.. F.. C444 ...\n", then "FRAME...\n" + 3 planes. Y is coded as
/// the reference ("green") channel.
fn y4m_header(r: &mut BufReader<Box<dyn Read + Send>>, s: &mut StreamInfo) {
    let mut line = String::new();
    r.read_line(&mut line).unwrap_or_else(|e| die(&e.to_string()));
    let mut it = line.trim_end().split(' ');
    if it.next() != Some("YUV4MPEG2") {
        die("not a y4m stream");
    }
    let mut c444 = false;
    for tok in it {
        let (k, v) = tok.split_at(1.min(tok.len()));
        match k {
            "W" => s.width = v.parse().unwrap_or(0),
            "H" => s.height = v.parse().unwrap_or(0),
            "F" => {
                if let Some((n, d)) = parse_pair(v, ':') {
                    (s.fps_num, s.fps_den) = (n, d);
                }
            }
            "C" => c444 = v == "444",
            _ => {}
        }
    }
    if !c444 {
        die("y4m: only C444 (8-bit 4:4:4) is supported");
    }
    s.channels = 3;
}

fn encode(args: &[String]) {
    let mut s = StreamInfo::default();
    let mut cfg = EncoderConfig::default();
    let (mut input, mut output) = ("-".to_string(), String::new());
    let (mut y4m, mut stats) = (false, false);
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        let mut val = || {
            i += 1;
            args.get(i).cloned().unwrap_or_else(|| die(&format!("missing value for {a}")))
        };
        let num = |v: String| v.parse::<u32>().unwrap_or_else(|_| die(&format!("bad value for {a}")));
        match a {
            "-s" => (s.width, s.height) = parse_pair(&val(), 'x').unwrap_or_else(|| die("bad -s")),
            "-c" => s.channels = num(val()),
            "-r" => {
                let v = val();
                (s.fps_num, s.fps_den) = parse_pair(&v, '/').unwrap_or_else(|| (num(v), 1));
            }
            "-g" => s.keyint = num(val()),
            "--tile" => {
                s.tile_log2 = match num(val()) {
                    64 => 6,
                    16 => 4,
                    _ => 5,
                }
            }
            "--slices" => cfg.slices = num(val()),
            "-t" => cfg.threads = num(val()),
            "--palette" => cfg.palette_max = num(val()),
            "--no-search" => cfg.motion_search = false,
            "--format" => s.version = num(val()) as u16,
            "--low-power" => {
                cfg = cfg.low_power();
                s.tile_log2 = 5;
            }
            "--mix" => cfg.mix_candidates = num(val()),
            "--no-ibc" => cfg.ibc = false,
            "--no-ltr" => cfg.ltr = false,
            "--no-blend" => cfg.blend = false,
            "--no-ccache" => cfg.ccache = false,
            "--no-fast" => cfg.fast_natural = false,
            "--scalar-kernels" => cfg.fast_kernels = false,
            "--near" => s.near_delta = num(val()),
            "--y4m" => y4m = true,
            "--stats" => stats = true,
            "-i" => input = val(),
            "-o" => output = val(),
            _ => die(&format!("unknown option {a}")),
        }
        i += 1;
    }
    if output.is_empty() {
        die("-o required");
    }
    let mut rd = BufReader::with_capacity(1 << 20, open_in(&input));
    if y4m {
        y4m_header(&mut rd, &mut s);
    }
    let mut enc = Encoder::new(s, cfg).unwrap_or_else(|e| die(&e.to_string()));
    let mut out = open_out(&output);
    let mut buf = enc.header();
    out.write_all(&buf).unwrap_or_else(|e| die(&e.to_string()));
    let px = s.width as usize * s.height as usize;
    let fb = s.frame_bytes();
    // Reader thread: file I/O overlaps encoding (like ffmpeg's demuxer thread).
    let (tx, rx) = mpsc::sync_channel::<Vec<u8>>(0); // rendezvous: one frame read ahead, like the C++ CLI
    let (back_tx, back_rx) = mpsc::channel::<Vec<u8>>(); // retired buffers go back to the reader
    let reader = std::thread::spawn(move || {
        let mut planar = vec![0u8; if y4m { px * 3 } else { 0 }];
        loop {
            let mut f = back_rx.try_recv().unwrap_or_else(|_| vec![0u8; fb]);
            if y4m {
                let mut line = String::new();
                match rd.read_line(&mut line) {
                    Ok(0) => break,
                    Ok(_) if line.starts_with("FRAME") => {}
                    _ => die("y4m: bad FRAME marker"),
                }
                if !read_exact_or_eof(&mut rd, &mut planar).unwrap_or(false) {
                    die("y4m: truncated frame");
                }
                for p in 0..px {
                    f[p * 3] = planar[px + p];
                    f[p * 3 + 1] = planar[p];
                    f[p * 3 + 2] = planar[2 * px + p];
                }
            } else {
                match read_exact_or_eof(&mut rd, &mut f) {
                    Ok(true) => {}
                    Ok(false) => break,
                    Err(e) => die(&e.to_string()),
                }
            }
            if tx.send(f).is_err() {
                break;
            }
        }
    });
    let (mut t_codec, mut total, mut nframes) = (0f64, buf.len() as u64, 0u64);
    let (mut modes, mut coded, mut secs, mut tables) = ([0u64; 6], [0f64; 5], [0f64; 5], 0u64);
    let (mut modes2, mut refs, mut saves) = ([0u64; 8], [0u64; 3], 0u64);
    for frame in rx {
        buf.clear();
        let t0 = Instant::now();
        let (st, recycled) = enc.encode_owned(frame, &mut buf, false).unwrap_or_else(|e| die(&e.to_string()));
        if let Some(r) = recycled {
            let _ = back_tx.send(r);
        }
        t_codec += t0.elapsed().as_secs_f64();
        for (m, &t) in modes.iter_mut().zip(&st.tiles) {
            *m += u64::from(t);
        }
        for k in 0..5 {
            coded[k] += st.coded[k];
            secs[k] += st.seconds[k];
        }
        tables += u64::from(st.table_bytes);
        for (a, &b) in modes2.iter_mut().zip(&st.modes_v2) {
            *a += u64::from(b);
        }
        for (a, &b) in refs.iter_mut().zip(&st.ref_uses) {
            *a += u64::from(b);
        }
        saves += u64::from(st.ltr_saved);
        out.write_all(&buf).unwrap_or_else(|e| die(&e.to_string()));
        total += buf.len() as u64;
        nframes += 1;
    }
    let _ = reader.join();
    let tail = enc.finish();
    out.write_all(&tail).unwrap_or_else(|e| die(&e.to_string()));
    out.flush().unwrap_or_else(|e| die(&e.to_string()));
    total += tail.len() as u64;
    if stats {
        let fps = if t_codec > 0.0 { nframes as f64 / t_codec } else { 0.0 };
        eprintln!("frames={nframes} bytes={total} codec_s={t_codec:.4} codec_fps={fps:.2}");
        eprintln!(
            "tiles skip={} move={} solid={} palette={} intra={} mix={}",
            modes[0], modes[1], modes[2], modes[3], modes[4], modes[5]
        );
        eprintln!(
            "bytes side={:.0} solid={:.0} palette={:.0} intra={:.0} mix={:.0} tables={tables}",
            coded[0], coded[1], coded[2], coded[3], coded[4]
        );
        eprintln!(
            "v2 tiles skip={} move={} solid={} pal={} intra={} mix={} blend={} near={} refs prev={} ltr={} cur={} ltr_saves={saves}",
            modes2[0], modes2[1], modes2[2], modes2[3], modes2[4], modes2[5], modes2[6], modes2[7], refs[0], refs[1], refs[2]
        );
        eprintln!(
            "seconds detect={:.3} search={:.3} model={:.3} tables={:.3} entropy+assembly={:.3}",
            secs[0], secs[1], secs[2], secs[3], secs[4]
        );
    }
}

fn decode(args: &[String]) {
    let (mut input, mut output) = (String::new(), "-".to_string());
    let (mut threads, mut y4m, mut stats) = (1usize, false, false);
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "-i" if i + 1 < args.len() => {
                i += 1;
                input = args[i].clone();
            }
            "-o" if i + 1 < args.len() => {
                i += 1;
                output = args[i].clone();
            }
            "-t" if i + 1 < args.len() => {
                i += 1;
                threads = args[i].parse().unwrap_or_else(|_| die("bad -t"));
            }
            "--y4m" => y4m = true,
            "--stats" => stats = true,
            a => die(&format!("unknown option {a}")),
        }
        i += 1;
    }
    if input.is_empty() {
        die("-i required");
    }
    let mut rd = BufReader::with_capacity(1 << 20, open_in(&input));
    let mut hdr = [0u8; HEADER_SIZE];
    if !read_exact_or_eof(&mut rd, &mut hdr).unwrap_or(false) {
        die("truncated header");
    }
    let mut dec = Decoder::new();
    dec.open(&hdr).unwrap_or_else(|e| die(&e.to_string()));
    let s = *dec.info();
    let px = s.width as usize * s.height as usize;
    if y4m && s.channels != 3 {
        die("--y4m needs a 3-channel stream");
    }
    let mut out = open_out(&output);
    if y4m {
        let h = format!("YUV4MPEG2 W{} H{} F{}:{} Ip A1:1 C444\n", s.width, s.height, s.fps_num, s.fps_den);
        out.write_all(h.as_bytes()).unwrap_or_else(|e| die(&e.to_string()));
    }
    let mut frame = vec![0u8; s.frame_bytes()];
    let mut planar = vec![0u8; if y4m { s.frame_bytes() } else { 0 }];
    let mut rec = vec![0u8; FRAME_HEADER_SIZE];
    let (mut t_codec, mut n) = (0f64, 0u64);
    loop {
        rec.resize(FRAME_HEADER_SIZE, 0);
        let mut got = 0;
        while got < FRAME_HEADER_SIZE {
            match rd.read(&mut rec[got..]) {
                Ok(0) => break,
                Ok(k) => got += k,
                Err(e) => die(&e.to_string()),
            }
        }
        if got >= 4 && &rec[..4] == b"WSCI" {
            break; // index: end of frames
        }
        if got == 0 {
            break; // no index: recording cut at a frame boundary
        }
        let fh = if got == FRAME_HEADER_SIZE { wsc::frame_header(&rec) } else { None };
        let fh = fh.unwrap_or_else(|| die("bad or truncated frame record"));
        if fh.payload > 1 << 30 {
            die("frame payload too large");
        }
        rec.resize(FRAME_HEADER_SIZE + fh.payload as usize, 0);
        if !read_exact_or_eof(&mut rd, &mut rec[FRAME_HEADER_SIZE..]).unwrap_or(false) && fh.payload > 0 {
            die("truncated frame");
        }
        let t0 = Instant::now();
        dec.decode(&rec, &mut frame, threads).unwrap_or_else(|e| die(&format!("frame {n}: {e}")));
        t_codec += t0.elapsed().as_secs_f64();
        let res = if y4m {
            for p in 0..px {
                planar[p] = frame[p * 3 + 1];
                planar[px + p] = frame[p * 3];
                planar[2 * px + p] = frame[p * 3 + 2];
            }
            out.write_all(b"FRAME\n").and_then(|_| out.write_all(&planar))
        } else {
            out.write_all(&frame)
        };
        res.unwrap_or_else(|e| die(&e.to_string()));
        n += 1;
    }
    out.flush().unwrap_or_else(|e| die(&e.to_string()));
    if stats {
        let fps = if t_codec > 0.0 { n as f64 / t_codec } else { 0.0 };
        eprintln!("frames={n} codec_s={t_codec:.4} codec_fps={fps:.2}");
    }
}

fn info(args: &[String]) {
    let path = args.first().unwrap_or_else(|| die("usage: wsc info file.wsc"));
    let d = std::fs::read(path).unwrap_or_else(|e| die(&e.to_string()));
    let mut dec = Decoder::new();
    dec.open(&d).unwrap_or_else(|e| die(&e.to_string()));
    let s = dec.info();
    println!(
        "{}x{} ch={} tile={} fps={}/{} keyint={} bytes={}",
        s.width,
        s.height,
        s.channels,
        1u32 << s.tile_log2,
        s.fps_num,
        s.fps_den,
        s.keyint,
        d.len()
    );
    match wsc::read_index(&d) {
        Ok((off, key)) => println!("index: {} frames, {} keyframes", off.len(), key.iter().filter(|&&k| k).count()),
        Err(e) => println!("index: none ({e})"),
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    match args.get(1).map(String::as_str) {
        Some("encode") => encode(&args[2..]),
        Some("decode") => decode(&args[2..]),
        Some("info") => info(&args[2..]),
        _ => die("usage: wsc encode|decode|info ..."),
    }
}
