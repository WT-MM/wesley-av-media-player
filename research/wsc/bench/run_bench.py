#!/usr/bin/env python3
"""WSC benchmark harness: generates synthetic screen sequences one at a time (raw rgb24 in the build
dir, deleted afterwards), runs WSC and ffmpeg baselines, records size / wall time / CPU time / peak RSS,
and verifies losslessness by md5 of decoded rgb24.

  run_bench.py --build BUILD_DIR --out results.jsonl [--seqs scroll-1080p60,...] [--codecs a,b]
               [--repeats 3] [--threads 8] [--quick]
  run_bench.py --report results.jsonl      (markdown tables to stdout)

Timing: each (codec, seq, direction, threads) is run --repeats times; any run longer than
--slow seconds is not repeated. Median and min..max are reported. The machine may be shared.
"""
import argparse
import hashlib
import json
import os
import re
import statistics
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))

SEQS = {  # name: (class, W, H, fps, frames)
    "scroll-1080p60": ("scroll", 1920, 1080, 60, 300),
    "terminal-1080p60": ("terminal", 1920, 1080, 60, 300),
    "drag-1080p60": ("drag", 1920, 1080, 60, 300),
    "slides-1080p60": ("slides", 1920, 1080, 60, 300),
    "idle-1080p60": ("idle", 1920, 1080, 60, 300),
    "video-1080p60": ("video", 1920, 1080, 60, 300),
    "scroll-4k30": ("scroll", 3840, 2160, 30, 180),
    "terminal-4k30": ("terminal", 3840, 2160, 30, 180),
    "drag-4k30": ("drag", 3840, 2160, 30, 180),
    "video-4k30": ("video", 3840, 2160, 30, 180),
    # Corpus 2: real browser text rasterisation (headless Chrome, gen_browser.py); 2x = Retina.
    "web-article-1080p60": ("web:article", 1920, 1080, 60, 300),
    "web-editor-1080p60": ("web:editor", 1920, 1080, 60, 300),
    "web-sheet-1080p60": ("web:sheet", 1920, 1080, 60, 300),
    "web-chat-1080p60": ("web:chat", 1920, 1080, 60, 300),
    "web-switch-1080p60": ("web:switch", 1920, 1080, 60, 300),
    "web-article-2x30": ("web:article", 3840, 2160, 30, 180),
    "web-editor-2x30": ("web:editor", 3840, 2160, 30, 180),
    "web-chat-2x30": ("web:chat", 3840, 2160, 30, 180),
}

# name: (ffmpeg output args, extension, lossless). Input is rawvideo rgb24.
FF = {
    "ffv1": (["-c:v", "ffv1", "-level", "3", "-g", "1", "-slices", "8"], "mkv", True),
    "x264-ultrafast": (["-c:v", "libx264rgb", "-qp", "0", "-preset", "ultrafast"], "mkv", True),
    "x264-medium": (["-c:v", "libx264rgb", "-qp", "0", "-preset", "medium"], "mkv", True),
    "x265-fast": (["-c:v", "libx265", "-pix_fmt", "gbrp", "-preset", "fast",
                   "-x265-params", "lossless=1:log-level=error"], "mkv", True),
    "png": (["-c:v", "png"], "mov", True),
    "utvideo": (["-c:v", "utvideo", "-pix_fmt", "gbrp"], "mkv", True),
    "huffyuv": (["-c:v", "huffyuv", "-pix_fmt", "rgb24"], "avi", True),
    "magicyuv": (["-c:v", "magicyuv", "-pix_fmt", "gbrp"], "mkv", True),
    # Lossy reference points (hardware). HEVC is what the WAMKit encoding API ships (Main 8-bit 4:2:0).
    "vt-hevc": (["-c:v", "hevc_videotoolbox", "-realtime", "1", "-pix_fmt", "nv12", "-b:v", "{hevc_rate}"], "mov", False),
    "vt-prores4444": (["-c:v", "prores_videotoolbox", "-profile:v", "4444", "-pix_fmt", "ayuv64le"], "mov", False),
}
ALL_CODECS = ["wsc", "wsc-rust"] + list(FF)
WSC_CODECS = ("wsc", "wsc-rust")  # C++ reference CLI, Rust CLI (same bitstream)


def timed(cmd, stdin=None, stdout=subprocess.DEVNULL):
    """Run under /usr/bin/time -l; return wall, cpu (user+sys), peak RSS bytes, stderr text."""
    t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-l"] + cmd, stdin=stdin, stdout=stdout, stderr=subprocess.PIPE,
                       text=True)
    wall = time.monotonic() - t0
    if p.returncode:
        raise RuntimeError(f"command failed ({p.returncode}): {' '.join(cmd)}\n{p.stderr[-2000:]}")
    m = re.search(r"([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys", p.stderr)
    rss = re.search(r"(\d+)\s+maximum resident set size", p.stderr)
    return wall, float(m.group(2)) + float(m.group(3)), int(rss.group(1)), p.stderr


def md5_file(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def md5_cmd(cmd):
    h = hashlib.md5()
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    for chunk in iter(lambda: p.stdout.read(1 << 22), b""):
        h.update(chunk)
    p.wait()
    return h.hexdigest() if p.returncode == 0 else "error"


def psnr(raw, W, H, fps, enc):
    out = subprocess.run(["ffmpeg", "-v", "info", "-nostats", "-i", enc, "-f", "rawvideo", "-pix_fmt", "rgb24", "-s",
                          f"{W}x{H}", "-r", str(fps), "-i", raw, "-lavfi", "[0:v]format=rgb24[a];[a][1:v]psnr",
                          "-f", "null", "-"], capture_output=True, text=True).stderr
    m = re.search(r"PSNR .*average:([\d.inf]+)", out)
    return m.group(1) if m else "?"


def run_codec(codec, seq, raw, raw_md5, a, wsc_bin, work):
    cls, W, H, fps, n = SEQS[seq]
    rawin = ["-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(fps), "-i", raw]
    ext = "wsc" if codec in WSC_CODECS else FF[codec][1]
    wsc_bin = a.rust_bin if codec == "wsc-rust" else wsc_bin
    enc = os.path.join(work, f"{seq}.{codec}.{ext}")
    rec = {"seq": seq, "codec": codec, "frames": n, "W": W, "H": H, "fps": fps, "raw_bytes": os.path.getsize(raw)}
    for mode, th in (("st", 1), ("mt", a.threads)):
        for direction in ("enc", "dec"):
            if codec in WSC_CODECS:
                cmd = ([wsc_bin, "encode", "-s", f"{W}x{H}", "-r", str(fps), "-t", str(th), "--stats",
                        "-i", raw, "-o", enc] if direction == "enc" else
                       [wsc_bin, "decode", "-t", str(th), "--stats", "-i", enc, "-o", "/dev/null"])
            else:
                args = [x.replace("{hevc_rate}", "8M" if W <= 1920 else "20M") for x in FF[codec][0]]
                cmd = (["ffmpeg", "-v", "error", "-y"] + rawin + ["-threads", str(th)] + args + [enc]
                       if direction == "enc" else
                       ["ffmpeg", "-v", "error", "-threads", str(th), "-i", enc, "-f", "null", "-"])
            runs = []
            for r in range(a.repeats):
                wall, cpu, rss, err = timed(cmd)
                runs.append({"wall": wall, "cpu": cpu, "rss": rss})
                m = re.search(r"codec_fps=([\d.]+)", err)
                if m:
                    runs[-1]["codec_fps"] = float(m.group(1))
                if wall > a.slow:
                    break
            rec[f"{direction}_{mode}"] = runs
        if direction == "dec" and mode == "st":
            rec["bytes"] = os.path.getsize(enc)
    lossless = codec in WSC_CODECS or FF[codec][2]
    if lossless:
        dec = ([wsc_bin, "decode", "-i", enc, "-o", "-"] if codec in WSC_CODECS else
               ["ffmpeg", "-v", "error", "-i", enc, "-f", "rawvideo", "-pix_fmt", "rgb24", "-"])
        rec["lossless_ok"] = md5_cmd(dec) == raw_md5
    else:
        rec["psnr_rgb"] = psnr(raw, W, H, fps, enc)
    os.remove(enc)
    return rec


def bench(a):
    work = os.path.join(a.build, "bench-work")
    os.makedirs(work, exist_ok=True)
    wsc_bin = os.path.join(a.build, "rel", "wsc")
    seqs = a.seqs.split(",") if a.seqs else list(SEQS)
    codecs = a.codecs.split(",") if a.codecs else ALL_CODECS
    done = set()
    if os.path.exists(a.out):
        for line in open(a.out):
            r = json.loads(line)
            done.add((r["seq"], r["codec"]))
    for seq in seqs:
        todo = [c for c in codecs if (seq, c) not in done]
        if not todo:
            continue
        cls, W, H, fps, n = SEQS[seq]
        if a.quick:
            n = min(n, 60)
            SEQS[seq] = (cls, W, H, fps, n)
        raw = os.path.join(work, f"{seq}.raw")
        print(f"[{time.strftime('%H:%M:%S')}] generating {seq}", flush=True)
        if cls.startswith("web:"):
            gen = [os.path.join(HERE, "gen_browser.py"), cls[4:], str(W), str(H), str(fps), str(n), raw,
                   "--dsf", "2" if W >= 3000 else "1"]
        else:
            gen = [os.path.join(HERE, "gen_content.py"), cls, str(W), str(H), str(fps), str(n), raw]
        subprocess.run([sys.executable] + gen, check=True)
        raw_md5 = md5_file(raw)
        for c in todo:
            print(f"[{time.strftime('%H:%M:%S')}]   {seq} {c}", flush=True)
            try:
                rec = run_codec(c, seq, raw, raw_md5, a, wsc_bin, work)
            except Exception as e:  # record the failure, keep going
                rec = {"seq": seq, "codec": c, "error": str(e)[:500]}
                print("     FAILED:", str(e)[:300], flush=True)
            rec["loadavg"] = os.getloadavg()[0]
            with open(a.out, "a") as fo:
                fo.write(json.dumps(rec) + "\n")
        os.remove(raw)


def med(runs, key):
    v = [r[key] for r in runs if key in r]
    return statistics.median(v) if v else None


def fmt_fps(rec, k):
    runs = rec.get(k)
    if not runs:
        return "–"
    fps = [rec["frames"] / r["wall"] for r in runs]
    m = statistics.median(fps)
    spread = f" ({min(fps):.0f}–{max(fps):.0f})" if len(fps) > 1 else " (n=1)"
    return f"{m:.0f}{spread}" if m >= 10 else f"{m:.1f}{spread}"


def fps_med(rec, k):
    runs = rec.get(k) or []
    return statistics.median([rec["frames"] / r["wall"] for r in runs]) if runs else None


def summary(recs):
    """One row per sequence: WSC against the strongest lossless baseline and the usual suspects."""
    print("| sequence | WSC MB | WSC MB/min | best other lossless | x264-medium | x264-ultrafast | ffv1 | "
          "VT HEVC (lossy) | WSC enc fps 1T / 8T | x264-ultrafast enc 1T / 8T | x264-medium enc 1T / 8T | "
          "WSC dec 1T | x264-medium dec 1T |")
    print("|---|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    by = {(r["seq"], r["codec"]): r for r in recs if "bytes" in r}
    for seq in SEQS:
        w = by.get((seq, "wsc"))
        if not w:
            continue
        lossless = [r for (s, c), r in by.items() if s == seq and c not in WSC_CODECS and FF[c][2]]
        best = min(lossless, key=lambda r: r["bytes"])
        rel = lambda c: f"{by[(seq, c)]['bytes'] / w['bytes']:.2f}×" if (seq, c) in by else "–"
        f = lambda r, k: f"{fps_med(r, k):.0f}" if r and fps_med(r, k) is not None else "–"
        mpm = w["bytes"] / 1e6 / (w["frames"] / w["fps"] / 60)
        x264u, x264m = by.get((seq, "x264-ultrafast")), by.get((seq, "x264-medium"))
        vt = by.get((seq, "vt-hevc"))
        print(f"| {seq} | {w['bytes'] / 1e6:.2f} | {mpm:.1f} | {best['codec']} {best['bytes'] / w['bytes']:.2f}× | "
              f"{rel('x264-medium')} | {rel('x264-ultrafast')} | {rel('ffv1')} | "
              f"{vt['bytes'] / 1e6:.2f} MB ({vt['bytes'] / w['bytes']:.2f}×) | "
              f"{f(w, 'enc_st')} / {f(w, 'enc_mt')} | {f(x264u, 'enc_st')} / {f(x264u, 'enc_mt')} | "
              f"{f(x264m, 'enc_st')} / {f(x264m, 'enc_mt')} | {f(w, 'dec_st')} | {f(x264m, 'dec_st')} |")


def rust_vs_cpp(recs):
    print("| sequence | size identical | C++ enc 1T | Rust enc 1T | C++ enc 8T | Rust enc 8T | C++ dec 1T | Rust dec 1T | "
          "C++ dec 8T | Rust dec 8T | codec-only enc 1T C++ / Rust | peak RSS enc C++ / Rust MB |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    by = {(r["seq"], r["codec"]): r for r in recs if "bytes" in r}
    for seq in SEQS:
        c, r = by.get((seq, "wsc")), by.get((seq, "wsc-rust"))
        if not (c and r):
            continue
        cf = lambda x, k: statistics.median([y["codec_fps"] for y in x[k] if "codec_fps" in y])
        rss = lambda x: max(y["rss"] for y in x["enc_mt"]) / 2**20
        print(f"| {seq} | {'yes' if c['bytes'] == r['bytes'] else 'NO'} | " + " | ".join(
            fmt_fps(x, k) for k in ("enc_st", "enc_mt", "dec_st", "dec_mt") for x in (c, r)) +
            f" | {cf(c, 'enc_st'):.0f} / {cf(r, 'enc_st'):.0f} | {rss(c):.0f} / {rss(r):.0f} |")


def report(a):
    merged = {}  # later files override (seq, codec) entries of earlier ones
    for path in a.report.split(","):
        for line in open(path):
            r = json.loads(line)
            merged[(r["seq"], r["codec"])] = r
    recs = list(merged.values())
    if a.summary:
        summary(recs)
        print()
        rust_vs_cpp(recs)
        return
    seqs = [s for s in SEQS if any(r["seq"] == s for r in recs)]
    for seq in seqs:
        rows = [r for r in recs if r["seq"] == seq]
        ok = [r for r in rows if "bytes" in r]
        if not ok:
            continue
        cls, W, H, fps, _ = SEQS[seq]
        n = ok[0]["frames"]
        print(f"\n#### {seq} ({W}x{H}, {fps} fps, {n} frames, raw {ok[0]['raw_bytes'] / 1e6:.0f} MB)\n")
        print("| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | "
              "enc CPU ms/frame | peak RSS enc/dec MB | check |")
        print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        wscb = next((r["bytes"] for r in ok if r["codec"] == "wsc"), None)
        for r in sorted(ok, key=lambda r: r["bytes"]):
            cpu = med(r["enc_st"], "cpu") * 1000 / n
            rss = f"{max(x['rss'] for x in r['enc_mt']) / 2**20:.0f}/{max(x['rss'] for x in r['dec_mt']) / 2**20:.0f}"
            chk = ("lossless ✓" if r.get("lossless_ok") else "MISMATCH") if "lossless_ok" in r else \
                f"lossy, PSNR {r.get('psnr_rgb')} dB"
            name = f"**{r['codec']}**" if r["codec"] in WSC_CODECS else r["codec"]
            vs = f"{r['bytes'] / wscb:.2f}×" if wscb else "–"
            print(f"| {name} | {r['bytes'] / 1e6:.2f} | {r['raw_bytes'] / r['bytes']:.0f}:1 | {vs} | "
                  f"{fmt_fps(r, 'enc_st')} | {fmt_fps(r, 'enc_mt')} | {fmt_fps(r, 'dec_st')} | {fmt_fps(r, 'dec_mt')} | "
                  f"{cpu:.1f} | {rss} | {chk} |")
        for r in rows:
            if "error" in r:
                print(f"\n{r['codec']}: failed: `{r['error'][:200]}`")
        w = next((r for r in ok if r["codec"] == "wsc"), None)
        if w:
            cf = [x.get("codec_fps") for x in w["enc_st"] if "codec_fps" in x]
            df = [x.get("codec_fps") for x in w["dec_st"] if "codec_fps" in x]
            if cf and df:
                print(f"\nWSC codec-only (excluding file I/O), 1 thread: encode {statistics.median(cf):.0f} fps, "
                      f"decode {statistics.median(df):.0f} fps. Load average during run ≈ {w.get('loadavg', 0):.0f}.")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build")
    ap.add_argument("--out")
    ap.add_argument("--seqs")
    ap.add_argument("--codecs")
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--slow", type=float, default=20.0, help="runs slower than this (s) are not repeated")
    ap.add_argument("--quick", action="store_true", help="60 frames per sequence")
    ap.add_argument("--report", help="comma-separated result files; later ones override")
    ap.add_argument("--summary", action="store_true", help="with --report: cross-sequence summary tables")
    ap.add_argument("--rust-bin", help="Rust wsc binary (default BUILD/cargo/release/wsc)")
    a = ap.parse_args()
    if a.report:
        report(a)
        return
    if not a.rust_bin:
        a.rust_bin = os.path.join(a.build, "cargo", "release", "wsc")
    bench(a)


if __name__ == "__main__":
    main()
