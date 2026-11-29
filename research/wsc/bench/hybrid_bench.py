#!/usr/bin/env python3
"""Hybrid (v3) vs pure WSC (v2) on both corpora. Per sequence: sizes, the HEVC share, encode fps,
exactness outside the video regions (md5 of the masked frames vs the source) and region PSNR.
Baselines (x264, whole-frame VT HEVC) are read from the earlier run_bench.py results.

  hybrid_bench.py --build BUILD --out hybrid.jsonl [--seqs a,b] [--threads 8]
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from run_bench import SEQS  # noqa: E402


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for c in iter(lambda: f.read(1 << 22), b""):
            h.update(c)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--seqs")
    ap.add_argument("--threads", type=int, default=8)
    a = ap.parse_args()
    work = os.path.join(a.build, "hybrid-work")
    os.makedirs(work, exist_ok=True)
    wsc = os.path.join(a.build, "cargo", "release", "wsc")
    wvt = os.path.join(a.build, "cargo", "release", "wsc-vt")
    for seq in (a.seqs.split(",") if a.seqs else list(SEQS)):
        cls, W, H, fps, n = SEQS[seq]
        raw = os.path.join(work, seq + ".raw")
        if cls.startswith("web:"):
            gen = [os.path.join(HERE, "gen_browser.py"), cls[4:], str(W), str(H), str(fps), str(n), raw,
                   "--dsf", "2" if W >= 3000 else "1"]
        else:
            gen = [os.path.join(HERE, "gen_content.py"), cls, str(W), str(H), str(fps), str(n), raw]
        subprocess.run([sys.executable] + gen, check=True, stderr=subprocess.DEVNULL)
        src_md5 = md5(raw)
        size = f"{W}x{H}"
        rec = {"seq": seq, "W": W, "H": H, "fps": fps, "frames": n, "raw_bytes": os.path.getsize(raw)}
        v2 = os.path.join(work, "v2.wsc")
        p = subprocess.run([wsc, "encode", "-s", size, "-r", str(fps), "-t", str(a.threads), "--stats", "-i", raw, "-o", v2],
                           capture_output=True, text=True, check=True)
        rec["v2_bytes"] = os.path.getsize(v2)
        rec["v2_enc_fps"] = float(re.search(r"codec_fps=([\d.]+)", p.stderr).group(1))
        out = os.path.join(work, "dec.raw")
        subprocess.run([wsc, "decode", "-t", str(a.threads), "-i", v2, "-o", out], check=True)
        rec["v2_lossless"] = md5(out) == src_md5
        hy = os.path.join(work, "hy.wsc")
        p = subprocess.run([wvt, "encode", "-s", size, "-r", str(fps), "-t", str(a.threads), "--stats", "-i", raw, "-o", hy],
                           capture_output=True, text=True, check=True)
        m = dict(kv.split("=") for kv in p.stderr.split() if "=" in kv)
        rec.update({"hy_bytes": os.path.getsize(hy), "hy_region_bytes": int(m["region_bytes"]),
                    "hy_region_frames": int(m["region_frames"]), "hy_version": int(m["version"]),
                    "hy_enc_fps": float(m["codec_fps"])})
        regs = os.path.join(work, "hy.reg")
        p = subprocess.run([wvt, "decode", "-t", str(a.threads), "--stats", "--regions", regs, "-i", hy, "-o", out],
                           capture_output=True, text=True, check=True)
        rec["hy_dec_fps"] = float(re.search(r"codec_fps=([\d.]+)", p.stderr).group(1))
        rec["hy_region_errors"] = int(re.search(r"region_errors=(\d+)", p.stderr).group(1))
        p = subprocess.run([sys.executable, os.path.join(HERE, "region_check.py"), raw, out, regs, str(W), str(H)],
                           capture_output=True, text=True)
        m = dict(kv.split("=") for kv in p.stdout.split())
        rec.update({"hy_outside_mismatch": int(m["outside_regions_md5_mismatch"]),
                    "hy_region_area_pct": float(m["region_area_pct"]), "hy_region_psnr": m["region_psnr_db"]})
        print(json.dumps(rec), flush=True)
        with open(a.out, "a") as fo:
            fo.write(json.dumps(rec) + "\n")
        for f in (raw, v2, hy, out, regs):
            if os.path.exists(f):
                os.remove(f)


if __name__ == "__main__":
    main()
