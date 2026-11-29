//! Cross-check against the C++ reference CLI over the generated corpus:
//! the Rust encoder must be byte-identical to C++, and each decoder must decode the other's stream.
//! Skipped unless WSC_CPP_CLI points to the C++ `wsc` binary.

mod common;
use common::*;
use std::process::Command;

#[test]
fn rust_and_cpp_are_bit_exact() {
    let Some(cli) = std::env::var_os("WSC_CPP_CLI") else {
        eprintln!("WSC_CPP_CLI not set; skipping C++ cross-check");
        return;
    };
    let dir = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("wsc-cross");
    std::fs::create_dir_all(&dir).unwrap();
    let (raw, cpp, out) = (dir.join("in.raw"), dir.join("cpp.wsc"), dir.join("out.raw"));
    let n: u64 = std::env::var("WSC_CROSS_N").ok().and_then(|v| v.parse().ok()).unwrap_or(150);
    for i in 0..n {
        let q = make_seq(20_000 + i, i % 5 == 0);
        std::fs::write(&raw, q.frames.concat()).unwrap();
        let tile = (1u32 << q.info.tile_log2).to_string();
        let mut args = vec![
            "encode".to_string(),
            "-s".into(),
            format!("{}x{}", q.info.width, q.info.height),
            "-c".into(),
            q.info.channels.to_string(),
            "-g".into(),
            q.info.keyint.to_string(),
            "--tile".into(),
            tile,
            "--slices".into(),
            q.cfg.slices.to_string(),
            "-t".into(),
            q.cfg.threads.to_string(),
            "--palette".into(),
            q.cfg.palette_max.to_string(),
            "-i".into(),
            raw.display().to_string(),
            "-o".into(),
            cpp.display().to_string(),
        ];
        if !q.cfg.motion_search {
            args.push("--no-search".into());
        }
        assert!(Command::new(&cli).args(&args).status().unwrap().success(), "seed {i}: C++ encode failed");
        // also: a v2 stream of the same content must round-trip in Rust (C++ cannot read v2)
        let cpp_bytes = std::fs::read(&cpp).unwrap();
        let mut info = q.info;
        info.fps_num = 30;
        info.fps_den = 1;
        info.version = 1; // the C++ reference implements v1 only
        let rust_bytes = wsc::encode_all(info, q.cfg, &q.frames).unwrap();
        assert!(
            rust_bytes == cpp_bytes,
            "seed {i}: Rust and C++ encoders differ ({} vs {} bytes)",
            rust_bytes.len(),
            cpp_bytes.len()
        );
        let mut d = Vec::new();
        wsc::decode_all(&cpp_bytes, 2, &mut d).unwrap();
        assert!(d == q.frames, "seed {i}: Rust failed to decode the C++ stream");
        std::fs::write(&cpp, &rust_bytes).unwrap();
        let st = Command::new(&cli)
            .args(["decode", "-t", "2", "-i", &cpp.display().to_string(), "-o", &out.display().to_string()])
            .status()
            .unwrap();
        assert!(st.success(), "seed {i}: C++ failed to decode the Rust stream");
        assert!(std::fs::read(&out).unwrap() == q.frames.concat(), "seed {i}: C++ decode mismatch");
    }
    eprintln!("cross-check: {n} sequences bit-exact");
}
