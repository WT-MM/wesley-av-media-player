#!/usr/bin/env python3
"""Quality-matched hybrid (v3) vs whole-frame VideoToolbox HEVC.

For each sequence: whole-frame HEVC (ffmpeg hevc_videotoolbox, BT.709 4:2:0) at a few bitrates,
and the hybrid at a sweep of region rates (`wsc-vt encode --bpp`). Quality is measured in the
hybrid's own region rectangles ("video") and in their complement ("text"): RGB PSNR and luma SSIM
(7x7 uniform window). The rectangles depend only on the source pixels, so they are the same at
every region rate. Matched sizes: the hybrid size, interpolated in log-size, at which its in-region
PSNR (and separately SSIM) equals the whole-frame reference's. PNG crops: source / whole-frame /
hybrid of the busiest text tile and of the video region, at the default rates.

  quality_match.py --build BUILD [--vt BIN] [--seqs s_video,w_article,s_video4k]
Writes BUILD/quality.jsonl, BUILD/quality.md and BUILD/crops/*.png. Deletes its decoded files.
"""
import argparse
import collections
import json
import math
import os
import subprocess

import numpy as np
from PIL import Image

SEQS = {"s_video": (1920, 1080, 60), "w_article": (1920, 1080, 60), "s_video4k": (3840, 2160, 60)}
REF_MBPS = {1080: [4, 8, 16], 2160: [10, 20, 40]}  # whole-frame HEVC; 8 / 20 = round-3 rates
BPP0 = 8e6 / (1920 * 1080 * 60)  # hybrid default region rate (bits per pixel per frame)
SWEEP = [0.25, 0.5, 1, 2, 4, 8]


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, capture_output=True, text=True, **kw)


def box(a, r=3):
    """Mean over a (2r+1)^2 window (edge-clamped), via 2-D cumulative sums."""
    p = np.pad(a, r + 1, mode="edge")
    c = p.cumsum(0).cumsum(1)
    k = 2 * r + 1
    s = c[k:, k:] - c[:-k, k:] - c[k:, :-k] + c[:-k, :-k]
    return s[: a.shape[0], : a.shape[1]] / (k * k)


def luma(x):
    return x[..., 0] * 0.2126 + x[..., 1] * 0.7152 + x[..., 2] * 0.0722


def ssim_map(a, b):
    a, b = luma(a.astype(np.float64)), luma(b.astype(np.float64))
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    ma, mb = box(a), box(b)
    va, vb, cov = box(a * a) - ma * ma, box(b * b) - mb * mb, box(a * b) - ma * mb
    return ((2 * ma * mb + c1) * (2 * cov + c2)) / ((ma * ma + mb * mb + c1) * (va + vb + c2))


def read_regions(path):
    regs = collections.defaultdict(list)
    for line in open(path):
        f, x, y, w, h = map(int, line.split())
        regs[f].append((x, y, w, h))
    return regs


def measure(src, dec, regs, W, H, crop_frame=None):
    """Aggregate RGB PSNR (from summed MSE) and mean luma SSIM, inside / outside the regions."""
    fb = W * H * 3
    acc = {"in": [0.0, 0, 0.0, 0, 0.0, 0], "out": [0.0, 0, 0.0, 0, 0.0, 0]}  # se, n, ssim, frames, se_y, n_y
    keep = None
    with open(src, "rb") as fa, open(dec, "rb") as fd:
        n = 0
        while True:
            a, b = fa.read(fb), fd.read(fb)
            if len(a) < fb or len(b) < fb:
                break
            A = np.frombuffer(a, np.uint8).reshape(H, W, 3)
            B = np.frombuffer(b, np.uint8).reshape(H, W, 3)
            m = np.zeros((H, W), bool)
            for x, y, w, h in regs.get(n, []):
                m[y:y + h, x:x + w] = True
            sm = ssim_map(A, B)
            dy = luma(A.astype(np.float64)) - luma(B.astype(np.float64))
            for k, sel in (("in", m), ("out", ~m)):
                if sel.any():
                    d = A[sel].astype(np.float64) - B[sel]
                    acc[k][0] += float((d * d).sum())
                    acc[k][1] += d.size
                    acc[k][2] += float(sm[sel].mean())
                    acc[k][3] += 1
                    acc[k][4] += float((dy[sel] ** 2).sum())
                    acc[k][5] += int(sel.sum())
            if n == crop_frame:
                keep = (A.copy(), B.copy(), m.copy())
            n += 1
    out = {"frames": n}
    for k, (se, cnt, ss, nf, sey, ny) in acc.items():
        out[f"psnr_{k}"] = 10 * math.log10(255 ** 2 / (se / cnt)) if cnt and se else float("inf")
        out[f"psnry_{k}"] = 10 * math.log10(255 ** 2 / (sey / ny)) if ny and sey else float("inf")
        out[f"ssim_{k}"] = ss / nf if nf else None
    return out, keep


def busiest_text_tile(A, m, s):
    """Top-left of the s x s tile outside the regions with the most luma gradient energy."""
    y = luma(A.astype(np.float64))
    g = np.abs(np.diff(y, axis=1, prepend=0)) + np.abs(np.diff(y, axis=0, prepend=0))
    best, at = -1.0, (0, 0)
    H, W = m.shape
    for ty in range(0, H - s + 1, s // 2):
        for tx in range(0, W - s + 1, s // 2):
            if m[ty:ty + s, tx:tx + s].any():
                continue
            e = float(g[ty:ty + s, tx:tx + s].sum())
            if e > best:
                best, at = e, (tx, ty)
    return at


def save_crops(name, frames, regs_f, outdir, s):
    """frames: {label: HxWx3}. Writes a text crop and a video crop per label."""
    os.makedirs(outdir, exist_ok=True)
    A, m = frames["source"], frames["_mask"]
    tx, ty = busiest_text_tile(A, m, s)
    crops = {"text": (tx, ty, s, s)}
    if regs_f:
        x, y, w, h = regs_f[0]
        cw, ch = min(w, 2 * s), min(h, 2 * s)
        crops["video"] = (x + (w - cw) // 2, y + (h - ch) // 2, cw, ch)
    written = []
    for kind, (x, y, w, h) in crops.items():
        for label, F in frames.items():
            if label.startswith("_"):
                continue
            p = os.path.join(outdir, f"{name}_{kind}_{label}.png")
            # 2x nearest-neighbour so individual pixels (and HEVC chroma bleed) are visible
            Image.fromarray(F[y:y + h, x:x + w]).resize((2 * w, 2 * h), Image.NEAREST).save(p)
            written.append(p)
    return crops, written


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--vt", default=None)
    ap.add_argument("--seqs", default=",".join(SEQS))
    a = ap.parse_args()
    dev = os.path.join(a.build, "dev")
    vt = a.vt or os.path.join(a.build, "cargo", "release", "wsc-vt")
    jl = os.path.join(a.build, "quality.jsonl")
    recs = []
    for name in a.seqs.split(","):
        W, H, fps = SEQS[name]
        src = os.path.join(dev, name + ".raw")
        tmp = os.path.join(dev, f"q_{name}")
        regf = tmp + ".regions"
        dec = tmp + ".dec.raw"
        mid = os.path.getsize(src) // (W * H * 3) // 2
        crop = {"source": None}
        # hybrid sweep (region rectangles come from the first decode; identical at every rate)
        for mul in SWEEP:
            wsc = tmp + ".wsc"
            run([vt, "encode", "-s", f"{W}x{H}", "-r", str(fps), "-t", "8", "--bpp", str(BPP0 * mul),
                 "-i", src, "-o", wsc])
            run([vt, "decode", "-t", "8", "--regions", regf, "-i", wsc, "-o", dec])
            regs = read_regions(regf)
            q, keep = measure(src, dec, regs, W, H, mid if mul == 1 else None)
            r = {"seq": name, "codec": "hybrid", "rate": mul, "bpp": BPP0 * mul,
                 "bytes": os.path.getsize(wsc), **q}
            if keep:
                crop["source"], crop["hybrid"], crop["_mask"] = keep
            recs.append(r)
            print(json.dumps(r), flush=True)
            os.remove(wsc)
            os.remove(dec)
        regs = read_regions(regf)
        for mbps in REF_MBPS[H]:
            hv = tmp + ".hevc"
            run(["ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r",
                 str(fps), "-i", src, "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=nv12",
                 "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
                 "-c:v", "hevc_videotoolbox", "-b:v", f"{mbps}M", "-f", "hevc", hv])
            run(["ffmpeg", "-v", "error", "-y", "-i", hv, "-vf",
                 "scale=in_color_matrix=bt709:in_range=tv,format=rgb24", "-f", "rawvideo", dec])
            default = mbps == REF_MBPS[H][1]
            q, keep = measure(src, dec, regs, W, H, mid if default else None)
            if keep:
                crop["wholeframe_hevc"] = keep[1]
            r = {"seq": name, "codec": "vt-hevc-wholeframe", "rate": mbps, "bytes": os.path.getsize(hv), **q}
            recs.append(r)
            print(json.dumps(r), flush=True)
            os.remove(hv)
            os.remove(dec)
        if crop["source"] is not None and "wholeframe_hevc" in crop:
            frames = {"source": crop["source"], "wholeframe_hevc": crop["wholeframe_hevc"],
                      "hybrid": crop["hybrid"], "_mask": crop["_mask"]}
            _, files = save_crops(name, frames, regs.get(mid, []), os.path.join(a.build, "crops"),
                                  256 if H > 1080 else 160)
            print("crops:", *files)
        os.remove(regf)
    with open(jl, "w") as f:
        for r in recs:
            f.write(json.dumps(r) + "\n")
    report(recs, os.path.join(a.build, "quality.md"))


def interp_bytes(hy, key, target):
    """Hybrid size (log-interpolated) at which hy[key] reaches target; None if out of range."""
    pts = sorted((r[key], r["bytes"]) for r in hy if r[key] is not None and math.isfinite(r[key]))
    for (q0, b0), (q1, b1) in zip(pts, pts[1:]):
        if q0 <= target <= q1 and q1 > q0:
            t = (target - q0) / (q1 - q0)
            return math.exp(math.log(b0) + t * (math.log(b1) - math.log(b0)))
    if pts and target <= pts[0][0]:
        return pts[0][1]  # the lowest swept rate already matches: an upper bound
    return None


def report(recs, path):
    L = ["# Quality-matched hybrid vs whole-frame VideoToolbox HEVC", "",
         "In = inside the hybrid's video regions; out = everything else (text/UI). PSNR is RGB and "
         "luma (Y, BT.709 weights); SSIM is luma (7x7; windows straddling a region edge make the hybrid's "
         "SSIM out slightly < 1 although every pixel outside is exact).", "",
         "| seq | codec | rate | MB | PSNR in | Y-PSNR in | SSIM in | PSNR out | Y-PSNR out | SSIM out |",
         "|---|---|---|---|---|---|---|---|---|---|"]
    for r in recs:
        rate = f"{r['rate']}x bpp0" if r["codec"] == "hybrid" else f"{r['rate']} Mb/s"
        L.append(f"| {r['seq']} | {r['codec']} | {rate} | {r['bytes'] / 1e6:.2f} | {r['psnr_in']:.2f} | "
                 f"{r['psnry_in']:.2f} | {r['ssim_in']:.4f} | {r['psnr_out']:.2f} | {r['psnry_out']:.2f} | "
                 f"{r['ssim_out']:.4f} |")
    L += ["", "## Matched in-region quality", "",
          "| seq | whole-frame rate | whole-frame MB | hybrid MB @ same Y-PSNR in | ratio | hybrid MB @ same SSIM in | ratio |",
          "|---|---|---|---|---|---|---|"]
    for seq in dict.fromkeys(r["seq"] for r in recs):
        hy = [r for r in recs if r["seq"] == seq and r["codec"] == "hybrid"]
        for ref in (r for r in recs if r["seq"] == seq and r["codec"] != "hybrid"):
            bp, bs = interp_bytes(hy, "psnry_in", ref["psnry_in"]), interp_bytes(hy, "ssim_in", ref["ssim_in"])
            f = lambda b: (f"{b / 1e6:.2f}", f"{b / ref['bytes']:.2f}x") if b else ("> sweep", "-")
            L.append(f"| {seq} | {ref['rate']} Mb/s | {ref['bytes'] / 1e6:.2f} | {' | '.join(f(bp))} | "
                     f"{' | '.join(f(bs))} |")
    open(path, "w").write("\n".join(L) + "\n")
    print("\n".join(L))


if __name__ == "__main__":
    main()
