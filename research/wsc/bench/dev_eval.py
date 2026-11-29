#!/usr/bin/env python3
"""Per-change evaluation on a dev corpus: encode every clip with the given flags, verify the
round trip (md5 of decoded frames vs source), print size / byte breakdown / codec-only fps.

  dev_eval.py --bin BUILD/cargo/release/wsc --dir BUILD/dev [--label NAME] [--json out.jsonl] -- <encoder flags>
Clip names: s_<class>.raw (synthetic) / w_<class>.raw (browser, 1080p) / w2_<class>.raw (browser 2x).
"""
import argparse
import glob
import hashlib
import json
import os
import re
import subprocess


def md5_file(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 22), b""):
            h.update(c)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--dir", required=True)
    ap.add_argument("--label", default="")
    ap.add_argument("--json")
    ap.add_argument("--only", help="comma-separated clip name substrings")
    ap.add_argument("--no-verify", action="store_true")
    ap.add_argument("flags", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    flags = [f for f in a.flags if f != "--"]
    out = os.path.join(a.dir, "eval.wsc")
    tot = 0
    rows = []
    for raw in sorted(glob.glob(os.path.join(a.dir, "*.raw"))):
        name = os.path.basename(raw)[:-4]
        if a.only and not any(s in name for s in a.only.split(",")):
            continue
        size = "3840x2160" if name.startswith("w2_") else "1920x1080"
        p = subprocess.run([a.bin, "encode", "-s", size, "--stats", "-i", raw, "-o", out] + flags,
                           capture_output=True, text=True)
        if p.returncode:
            print(name, "ENCODE FAILED", p.stderr[-500:])
            continue
        st = p.stderr
        b = int(re.search(r"bytes=(\d+)", st).group(1))
        fps = float(re.search(r"codec_fps=([\d.]+)", st).group(1))
        brk = re.search(r"bytes (side=.*)", st).group(1)
        ok = "-"
        lossy = "--near" in " ".join(flags)
        extra = {}
        if not a.no_verify:
            d = subprocess.run([a.bin, "decode", "-i", out, "-o", os.path.join(a.dir, "eval.out")], capture_output=True)
            if not lossy:
                ok = "ok" if d.returncode == 0 and md5_file(os.path.join(a.dir, "eval.out")) == md5_file(raw) else "MISMATCH"
            elif d.returncode == 0:
                import numpy as np
                se, n, worst = 0.0, 0, 0
                with open(raw, "rb") as fa, open(os.path.join(a.dir, "eval.out"), "rb") as fb:
                    while True:
                        x, y = fa.read(1 << 24), fb.read(1 << 24)
                        if not x:
                            break
                        dx = np.frombuffer(x, np.uint8).astype(np.int16) - np.frombuffer(y, np.uint8).astype(np.int16)
                        se += float((dx.astype(np.int64) ** 2).sum())
                        n += dx.size
                        worst = max(worst, int(np.abs(dx).max()))
                mse = se / n
                extra = {"psnr": 99.0 if mse == 0 else 10 * np.log10(255 ** 2 / mse), "max_err": worst}
                ok = f"psnr={extra['psnr']:.2f}dB max_err={worst}"
        tot += b
        rows.append({"clip": name, "bytes": b, "fps": fps, "label": a.label, "flags": flags, "ok": ok, **extra})
        print(f"{name:12s} {b / 1e3:9.1f} KB  {fps:7.1f} fps  rt={ok}  {brk}", flush=True)
    print(f"{'TOTAL':12s} {tot / 1e3:9.1f} KB  [{a.label}] {' '.join(flags)}")
    for f in ("eval.wsc", "eval.out"):
        if os.path.exists(os.path.join(a.dir, f)):
            os.remove(os.path.join(a.dir, f))
    if a.json:
        with open(a.json, "a") as fo:
            for r in rows:
                fo.write(json.dumps(r) + "\n")


if __name__ == "__main__":
    main()
