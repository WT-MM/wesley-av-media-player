#!/usr/bin/env python3
"""Thread scaling and memory: codec-only encode/decode fps (the CLIs' internal timer, excluding
file I/O) at 1/2/4/8 threads for the C++ v1 reference, Rust v1 and Rust v2; peak RSS from
/usr/bin/time -l. Median of --repeats runs.

  scaling.py --build BUILD --out scaling.jsonl [--clips s_scroll,w_editor,w_article,w2_article]
"""
import argparse
import json
import os
import re
import statistics
import subprocess


def run(cmd):
    p = subprocess.run(["/usr/bin/time", "-l"] + cmd, capture_output=True, text=True)
    fps = re.search(r"codec_fps=([\d.]+)", p.stderr)
    rss = re.search(r"(\d+)\s+maximum resident set size", p.stderr)
    if p.returncode or not fps:
        raise SystemExit(f"failed: {' '.join(cmd)}\n{p.stderr[-800:]}")
    return float(fps.group(1)), int(rss.group(1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--clips", default="s_scroll,w_editor,w_article,w2_article")
    ap.add_argument("--repeats", type=int, default=3)
    a = ap.parse_args()
    impls = {
        "cpp-v1": (os.path.join(a.build, "rel", "wsc"), []),
        "rust-v1": (os.path.join(a.build, "cargo", "release", "wsc"), ["--format", "1"]),
        "rust-v2": (os.path.join(a.build, "cargo", "release", "wsc"), []),
    }
    enc = os.path.join(a.build, "dev", "scaling.wsc")
    for clip in a.clips.split(","):
        raw = os.path.join(a.build, "dev", clip + ".raw")
        size = "3840x2160" if clip.startswith("w2_") else "1920x1080"
        for name, (binp, flags) in impls.items():
            for t in (1, 2, 4, 8):
                e, d, er, dr = [], [], [], []
                for _ in range(a.repeats):
                    f, r = run([binp, "encode", "-s", size, "-t", str(t), "--stats", "-i", raw, "-o", enc] + flags)
                    e.append(f)
                    er.append(r)
                    f, r = run([binp, "decode", "-t", str(t), "--stats", "-i", enc, "-o", "/dev/null"])
                    d.append(f)
                    dr.append(r)
                rec = {"clip": clip, "impl": name, "threads": t, "enc_fps": statistics.median(e), "enc_min": min(e),
                       "enc_max": max(e), "dec_fps": statistics.median(d), "dec_min": min(d), "dec_max": max(d),
                       "enc_rss_mb": max(er) / 2**20, "dec_rss_mb": max(dr) / 2**20, "bytes": os.path.getsize(enc),
                       "loadavg": os.getloadavg()[0]}
                print(json.dumps(rec), flush=True)
                with open(a.out, "a") as fo:
                    fo.write(json.dumps(rec) + "\n")
    os.remove(enc)


if __name__ == "__main__":
    main()
