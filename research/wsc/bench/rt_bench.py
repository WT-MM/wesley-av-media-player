#!/usr/bin/env python3
"""Real-time / energy-proxy comparison: each encoder is fed the same frames at the target frame
rate in wall-clock time, for a fixed duration, under a given QoS class. Reports CPU seconds per
minute of video (user+sys from /usr/bin/time; an energy proxy, not energy), whether the encoder
kept up, latency (WSC only: per-frame) and output bitrate. No powermetrics (needs root).

  rt_bench.py --build BUILD --out rt.jsonl [--seconds 20] [--repeats 2]
Inputs (raw rgb24) are taken from BUILD/dev: s_scroll, w_article (1080p) and w2_article (4K).
QoS: default, and `taskpolicy -c background` (efficiency cores, throttled I/O).
"""
import argparse
import json
import os
import re
import subprocess
import time

CASES = [("s_scroll", 1920, 1080, 60), ("w_article", 1920, 1080, 60), ("w2_article", 3840, 2160, 60)]
# round 3 (hybrid): video in a window at 1080p and 4K, plus the browser pages with a moving image
CASES3 = [("s_video", 1920, 1080, 60), ("w_article", 1920, 1080, 60), ("w2_article", 3840, 2160, 60),
          ("s_video4k", 3840, 2160, 60)]
# round 4: one-frame-delayed region encode and the low-power profile; screen-only 1080p cases
# answer "does 1080p60 screen content hold on efficiency cores"
CASES4 = CASES3 + [("s_scroll", 1920, 1080, 60), ("w_editor", 1920, 1080, 60)]
QOS = {"default": [], "background": ["/usr/sbin/taskpolicy", "-c", "background"]}


def timed(cmd):
    t0 = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-l"] + cmd, capture_output=True, text=True)
    wall = time.monotonic() - t0
    m = re.search(r"([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys", p.stderr)
    inv = re.search(r"(\d+)\s+involuntary context switches", p.stderr)
    return {"rc": p.returncode, "wall": wall, "cpu": float(m.group(2)) + float(m.group(3)) if m else None,
            "invcsw": int(inv.group(1)) if inv else None, "stdout": p.stdout, "stderr": p.stderr[-3000:]}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--seconds", type=float, default=20)
    ap.add_argument("--repeats", type=int, default=2)
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--round3", action="store_true", help="hybrid cases and the wsc-hybrid encoder")
    ap.add_argument("--round4", action="store_true", help="sync vs async regions vs low-power (wsc-vt rt)")
    ap.add_argument("--cases", default=None, help="comma list of case names")
    ap.add_argument("--qos", default=None, help="comma list: default,background")
    ap.add_argument("--vt-bin", default=None, help="wsc-vt binary (default BUILD/cargo/release/wsc-vt)")
    a = ap.parse_args()
    dev = os.path.join(a.build, "dev")
    rt = os.path.join(a.build, "cargo", "release", "wsc-rt")
    vt = a.vt_bin or os.path.join(a.build, "cargo", "release", "wsc-vt")
    for name, W, H, fps in (CASES4 if a.round4 else CASES3 if a.round3 else CASES):
        if a.cases and name not in a.cases.split(","):
            continue
        raw = os.path.join(dev, name + ".raw")
        nv12 = os.path.join(dev, name + ".nv12")
        if not os.path.exists(nv12):
            subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}",
                            "-i", raw, "-f", "rawvideo", "-pix_fmt", "nv12", nv12], check=True)
        nframes = os.path.getsize(raw) // (W * H * 3)
        for qos, pre in QOS.items():
            if a.qos and qos not in a.qos.split(","):
                continue
            for rep in range(a.repeats):
                cmds = {
                    "wsc-v2": pre + [rt, "-s", f"{W}x{H}", "-r", str(fps), "-i", raw, "--frames", str(min(nframes, 90)),
                                     "--seconds", str(a.seconds), "-t", str(a.threads)],
                    "x264-ultrafast-lossless": pre + ["ffmpeg", "-v", "error", "-stats", "-re", "-stream_loop", "-1",
                        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(fps), "-i", raw,
                        "-t", str(a.seconds), "-threads", str(a.threads), "-c:v", "libx264rgb", "-qp", "0",
                        "-preset", "ultrafast", "-f", "null", "-"],
                    "vt-hevc": pre + ["ffmpeg", "-v", "error", "-stats", "-re", "-stream_loop", "-1",
                        "-f", "rawvideo", "-pix_fmt", "nv12", "-s", f"{W}x{H}", "-r", str(fps), "-i", nv12,
                        "-t", str(a.seconds), "-c:v", "hevc_videotoolbox", "-realtime", "1",
                        "-b:v", "8M" if W <= 1920 else "20M", "-f", "null", "-"],
                }
                if a.round4:
                    base = pre + [vt, "rt", "-s", f"{W}x{H}", "-r", str(fps), "-i", raw, "--frames",
                                  str(min(nframes, 90)), "--seconds", str(a.seconds), "-t", str(a.threads)]
                    cmds = {"vt-hevc": cmds["vt-hevc"], "wsc-hybrid": base, "wsc-hybrid-async": base + ["--async"],
                            "wsc-hybrid-async-lowpower": base + ["--async", "--low-power"]}
                elif a.round3:
                    cmds["wsc-hybrid"] = pre + [vt, "rt", "-s", f"{W}x{H}", "-r", str(fps), "-i", raw, "--frames",
                                                str(min(nframes, 90)), "--seconds", str(a.seconds), "-t", str(a.threads)]
                for codec, cmd in cmds.items():
                    r = timed(cmd)
                    rec = {"case": name, "W": W, "H": H, "fps": fps, "qos": qos, "codec": codec, "rep": rep,
                           "seconds": a.seconds, "wall": r["wall"], "cpu": r["cpu"], "invcsw": r["invcsw"],
                           "rc": r["rc"], "loadavg": os.getloadavg()[0]}
                    if codec.startswith("wsc-"):
                        m = dict(kv.split("=") for kv in r["stdout"].split())
                        rec.update({k: float(v) if v not in ("true", "false") else v == "true" for k, v in m.items()})
                    else:
                        sp = re.findall(r"speed=\s*([\d.]+)x", r["stderr"])
                        fr = re.findall(r"frame=\s*(\d+)", r["stderr"])
                        rec["speed"] = float(sp[-1]) if sp else None
                        rec["frames_done"] = int(fr[-1]) if fr else None
                    rec["cpu_s_per_min"] = rec["cpu"] / a.seconds * 60 if rec["cpu"] else None
                    print(json.dumps(rec), flush=True)
                    with open(a.out, "a") as fo:
                        fo.write(json.dumps(rec) + "\n")


if __name__ == "__main__":
    main()
