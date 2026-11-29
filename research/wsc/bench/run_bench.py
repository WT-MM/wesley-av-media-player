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
ALL_CODECS = ["wsc"] + list(FF)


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
    ext = "wsc" if codec == "wsc" else FF[codec][1]
    enc = os.path.join(work, f"{seq}.{codec}.{ext}")
    rec = {"seq": seq, "codec": codec, "frames": n, "W": W, "H": H, "fps": fps, "raw_bytes": os.path.getsize(raw)}
    for mode, th in (("st", 1), ("mt", a.threads)):
        for direction in ("enc", "dec"):
            if codec == "wsc":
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
    lossless = codec == "wsc" or FF[codec][2]
    if lossless:
        dec = ([wsc_bin, "decode", "-i", enc, "-o", "-"] if codec == "wsc" else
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
        subprocess.run([sys.executable, os.path.join(HERE, "gen_content.py"), cls, str(W), str(H), str(fps), str(n), raw],
                       check=True)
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


def report(a):
    recs = [json.loads(l) for l in open(a.report)]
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
            name = f"**{r['codec']}**" if r["codec"] == "wsc" else r["codec"]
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
    ap.add_argument("--report")
    a = ap.parse_args()
    if a.report:
        report(a)
    else:
        bench(a)


if __name__ == "__main__":
    main()
