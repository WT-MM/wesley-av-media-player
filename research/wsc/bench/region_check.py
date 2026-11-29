#!/usr/bin/env python3
"""Hybrid (v3) verification: per frame, md5 of all pixels OUTSIDE the video regions (decoded vs
source; must match: "exact outside video regions"), and RGB PSNR inside the regions.

  region_check.py SRC.raw DECODED.raw REGIONS.txt W H [C]
REGIONS.txt: lines "frame x y w h" (pixels), as written by `wsc-vt decode --regions`.
"""
import collections
import hashlib
import sys

import numpy as np


def main():
    src, dec, regf, W, H = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), int(sys.argv[5])
    C = int(sys.argv[6]) if len(sys.argv) > 6 else 3
    regs = collections.defaultdict(list)
    for line in open(regf):
        f, x, y, w, h = map(int, line.split())
        regs[f].append((x, y, w, h))
    fb = W * H * C
    n = bad = 0
    se, cnt, region_px = 0.0, 0, 0
    with open(src, "rb") as fa, open(dec, "rb") as fd:
        while True:
            a, b = fa.read(fb), fd.read(fb)
            if len(a) < fb or len(b) < fb:
                break
            A = np.frombuffer(a, np.uint8).reshape(H, W, C).copy()
            B = np.frombuffer(b, np.uint8).reshape(H, W, C).copy()
            mask = np.zeros((H, W), bool)
            for x, y, w, h in regs.get(n, []):
                mask[y:y + h, x:x + w] = True
            if mask.any():
                d = A[mask].astype(np.float64) - B[mask].astype(np.float64)
                se += float((d * d).sum())
                cnt += d.size
                region_px += int(mask.sum())
            A[mask] = 0
            B[mask] = 0
            if hashlib.md5(A.tobytes()).digest() != hashlib.md5(B.tobytes()).digest():
                bad += 1
            n += 1
    psnr = 10 * np.log10(255 ** 2 / (se / cnt)) if cnt and se else float("inf")
    print(f"frames={n} outside_regions_md5_mismatch={bad} region_area_pct={100 * region_px / max(1, n * W * H):.1f} "
          f"region_psnr_db={psnr:.2f}")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
