#!/usr/bin/env python3
"""Markdown tables for the second-round report: v1 vs v2 vs baselines per sequence (both corpora),
thread scaling, real-time / energy proxy.

  report2.py --build BUILD
reads BUILD/{results,results-rust,results-web,results-v2}.jsonl, scaling.jsonl, rt.jsonl
"""
import argparse
import collections
import json
import os
import statistics


def load(path):
    return [json.loads(l) for l in open(path)] if os.path.exists(path) else []


def fps(rec, k):
    runs = rec.get(k) or []
    return statistics.median([rec["frames"] / r["wall"] for r in runs]) if runs else None


def size_table(b):
    recs = {}
    for f in ("results.jsonl", "results-web.jsonl", "results-rust.jsonl", "results-v2.jsonl"):
        for r in load(os.path.join(b, f)):
            if "bytes" in r:
                recs[(r["seq"], r["codec"])] = r
    seqs = sorted({s for s, _ in recs}, key=lambda s: (s.startswith("web"), s))
    print("| sequence | WSC v1 (C++) MB | WSC v2 (Rust) MB | v2 vs v1 | x264-medium | x264-ultrafast | ffv1 | png | "
          "VT HEVC (lossy) | v2 enc fps 1T / 8T | v2 dec fps 1T / 8T | x264-ultrafast enc 1T / 8T |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for s in seqs:
        v1, v2 = recs.get((s, "wsc")), recs.get((s, "wsc-rust"))
        if not (v1 and v2):
            continue
        rel = lambda c: f"{recs[(s, c)]['bytes'] / v2['bytes']:.2f}×" if (s, c) in recs else "–"
        f = lambda r, k: f"{fps(r, k):.0f}" if r and fps(r, k) else "–"
        xu = recs.get((s, "x264-ultrafast"))
        vt = recs.get((s, "vt-hevc"))
        vts = f"{vt['bytes'] / 1e6:.2f} MB ({vt['bytes'] / v2['bytes']:.2f}×)" if vt else "–"
        print(f"| {s} | {v1['bytes'] / 1e6:.2f} | {v2['bytes'] / 1e6:.2f} | {(v2['bytes'] / v1['bytes'] - 1) * 100:+.1f}% | "
              f"{rel('x264-medium')} | {rel('x264-ultrafast')} | {rel('ffv1')} | {rel('png')} | {vts} | ", end="")
        print(f"{f(v2, 'enc_st')} / {f(v2, 'enc_mt')} | {f(v2, 'dec_st')} / {f(v2, 'dec_mt')} | "
              f"{f(xu, 'enc_st')} / {f(xu, 'enc_mt')} |")


def scaling_table(b):
    rows = load(os.path.join(b, "scaling.jsonl"))
    by = collections.defaultdict(dict)
    for r in rows:
        by[(r["clip"], r["impl"])][r["threads"]] = r
    print("| clip | impl | enc fps 1 / 2 / 4 / 8 threads | enc speedup 8T | dec fps 1 / 2 / 4 / 8 | dec speedup 8T | "
          "peak RSS enc / dec MB |")
    print("|---|---|---:|---:|---:|---:|---:|")
    for (clip, impl), d in by.items():
        if 1 not in d:
            continue
        e = " / ".join(f"{d[t]['enc_fps']:.0f}" for t in (1, 2, 4, 8) if t in d)
        dd = " / ".join(f"{d[t]['dec_fps']:.0f}" for t in (1, 2, 4, 8) if t in d)
        se = d[8]["enc_fps"] / d[1]["enc_fps"] if 8 in d else 0
        sd = d[8]["dec_fps"] / d[1]["dec_fps"] if 8 in d else 0
        rss = f"{d[8]['enc_rss_mb']:.0f} / {d[8]['dec_rss_mb']:.0f}" if 8 in d else "–"
        print(f"| {clip} | {impl} | {e} | {se:.2f}× | {dd} | {sd:.2f}× | {rss} |")


def rt_table(b, name="rt.jsonl"):
    rows = load(os.path.join(b, name))
    by = collections.defaultdict(list)
    for r in rows:
        by[(r["case"], r["qos"], r["codec"])].append(r)
    print("| content | QoS | encoder | kept up? | CPU s per min of video | late frames / speed | latency p50 / p99 ms | "
          "output Mbit/s |")
    print("|---|---|---|---|---:|---|---:|---:|")
    for (case, qos, codec), rs in by.items():
        cpu = statistics.median([r["cpu_s_per_min"] for r in rs if r.get("cpu_s_per_min")])
        if codec in ("wsc-v2", "wsc-hybrid"):
            late = statistics.median([r["late_pct"] for r in rs])
            kept = "yes" if late < 1 else ("mostly" if late < 5 else "no")
            lat = f"{statistics.median([r['lat_ms_p50'] for r in rs]):.1f} / {statistics.median([r['lat_ms_p99'] for r in rs]):.1f}"
            extra, mb = f"{late:.1f}% late", f"{statistics.median([r['mbit_s'] for r in rs]):.1f}"
        else:
            sp = statistics.median([r["speed"] for r in rs if r.get("speed")] or [0])
            kept = "yes" if sp >= 0.99 else "no"
            extra, lat, mb = f"speed {sp:.2f}×", "–", "–"
        print(f"| {case} | {qos} | {codec} | {kept} | {cpu:.1f} | {extra} | {lat} | {mb} |")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    a = ap.parse_args()
    print("### Sizes and speed: v1, v2 and baselines\n")
    size_table(a.build)
    print("\n### Thread scaling\n")
    scaling_table(a.build)
    print("\n### Real-time / energy proxy\n")
    rt_table(a.build)


if __name__ == "__main__":
    main()
