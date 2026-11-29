#!/usr/bin/env python3
"""Round-4 tables: real time (rt4.jsonl from `rt_bench.py --round4`) and the low-power size cost
(lowpower.jsonl: lines {"seq", "profile", "bytes", "codec_fps"}).

  report4.py BUILD
"""
import collections
import json
import os
import statistics
import sys


def load(p):
    return [json.loads(l) for l in open(p)] if os.path.exists(p) else []


def main():
    b = sys.argv[1]
    rt = load(os.path.join(b, "rt4.jsonl"))
    L = ["# Round 4 real time (60 fps, 4 threads, 20 s, median of repeats)", "",
         "frame = encode call; e2e = capture deadline -> the frame's record is written (async: one call later).",
         "", "| case | QoS | codec | late % | frame p50/p95/p99 ms | e2e p50/p95/p99 ms | CPU-s/min | Mb/s | load |",
         "|---|---|---|---|---|---|---|---|---|"]
    g = collections.defaultdict(list)
    for r in rt:
        g[(r["case"], r["qos"], r["codec"])].append(r)
    med = lambda rs, k: statistics.median(r[k] for r in rs if r.get(k) is not None) if any(
        r.get(k) is not None for r in rs) else None
    for (case, qos, codec), rs in g.items():
        if codec.startswith("wsc-"):
            ft = "/".join(f"{med(rs, k):.1f}" for k in ("frame_ms_p50", "frame_ms_p95", "frame_ms_p99"))
            e2e = "/".join(f"{med(rs, k):.1f}" for k in ("e2e_ms_p50", "e2e_ms_p95", "e2e_ms_p99"))
            late = f"{med(rs, 'late_pct'):.1f}"
            mb = f"{med(rs, 'mbit_s'):.1f}"
        else:
            sp = med(rs, "speed")
            ft, e2e, late, mb = "-", "-", (f"speed {sp:.2f}x" if sp else "-"), "-"
        cpu = med(rs, "cpu_s_per_min")
        L.append(f"| {case} | {qos} | {codec} | {late} | {ft} | {e2e} | {cpu:.0f} | {mb} | "
                 f"{med(rs, 'loadavg'):.1f} |")
    lp = load(os.path.join(b, "lowpower.jsonl"))
    if lp:
        L += ["", "# Low-power profile: size and encode speed (v2, lossless)", "",
              "| seq | default MB | low-power MB | size cost | default fps | low-power fps |", "|---|---|---|---|---|---|"]
        by = collections.defaultdict(dict)
        for r in lp:
            by[r["seq"]][r["profile"]] = r
        for seq, d in by.items():
            if "default" in d and "lowpower" in d:
                a, c = d["default"], d["lowpower"]
                L.append(f"| {seq} | {a['bytes'] / 1e6:.2f} | {c['bytes'] / 1e6:.2f} | "
                         f"{100 * (c['bytes'] / a['bytes'] - 1):+.1f}% | {a['codec_fps']:.0f} | {c['codec_fps']:.0f} |")
    out = os.path.join(b, "round4.md")
    open(out, "w").write("\n".join(L) + "\n")
    print("\n".join(L))


if __name__ == "__main__":
    main()
