//! Builds tests/ffi_test.c with the system C compiler against the static library and runs it.
use std::path::PathBuf;
use std::process::Command;

#[test]
fn c_program_links_and_round_trips() {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    // The test binary lives in target/<profile>/deps; the staticlib is in target/<profile>.
    let exe = std::env::current_exe().unwrap();
    let profile_dir = exe.parent().unwrap().parent().unwrap();
    let lib = profile_dir.join("libwsc_ffi.a");
    if !lib.exists() {
        eprintln!("{} not built yet (run `cargo build -p wsc-ffi` first); skipping", lib.display());
        return;
    }
    let bin = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("ffi_test");
    let st = Command::new("cc")
        .args(["-std=c11", "-Wall", "-Werror", "-I"])
        .arg(root.join("include"))
        .arg(root.join("tests/ffi_test.c"))
        .arg(&lib)
        .args([
            "-framework",
            "VideoToolbox",
            "-framework",
            "CoreMedia",
            "-framework",
            "CoreVideo",
            "-framework",
            "CoreFoundation",
        ])
        .arg("-o")
        .arg(&bin)
        .status()
        .expect("cc");
    assert!(st.success(), "C compile/link failed");
    let out = Command::new(&bin).output().unwrap();
    eprintln!("{}", String::from_utf8_lossy(&out.stdout));
    assert!(out.status.success(), "C ABI test failed");
}
