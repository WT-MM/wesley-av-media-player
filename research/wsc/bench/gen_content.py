#!/usr/bin/env python3
"""Synthetic screen-like sequences for the WSC benchmark (raw rgb24 to a file).

This is NOT real screen capture. It renders macOS-ish UI with PIL (Menlo, grayscale anti-aliased
text), numpy compositing and a software cursor. Deterministic for a given seed.

  gen_content.py CLASS WIDTH HEIGHT FPS FRAMES OUT.raw [--seed N]
  CLASS: scroll | terminal | drag | slides | video | idle
"""
import argparse
import random

import numpy as np
from PIL import Image, ImageDraw, ImageFont

MENLO = "/System/Library/Fonts/Menlo.ttc"
HELV = "/System/Library/Fonts/Helvetica.ttc"

KW = ["def", "return", "if", "else", "for", "while", "const", "auto", "struct", "class", "import",
      "static", "inline", "template", "uint32_t", "size_t", "std::vector", "nullptr", "true", "false"]
IDS = ["frame", "tile", "width", "height", "buffer", "decoder", "stream", "pixels", "offset", "count",
       "index", "result", "value", "ctx", "symbol", "table", "slice", "error", "palette", "vector"]


def code_line(rng):
    ind = "    " * rng.randint(0, 3)
    kind = rng.random()
    if kind < 0.1:
        return ""
    if kind < 0.2:
        return ind + "// " + " ".join(rng.choice(IDS) for _ in range(rng.randint(2, 8)))
    toks = [rng.choice(KW if rng.random() < 0.3 else IDS) for _ in range(rng.randint(2, 7))]
    sep = rng.choice([" = ", "(", " + ", ", ", ".", "->", " < "])
    return ind + sep.join(toks) + rng.choice([";", " {", ");", "", "}"])


COLORS = {"kw": (197, 134, 192), "id": (156, 220, 254), "cm": (106, 153, 85), "tx": (212, 212, 212)}


def draw_code(draw, x, y, line, font):
    if line.lstrip().startswith("//"):
        draw.text((x, y), line, font=font, fill=COLORS["cm"])
        return
    cx = x
    for word in line.split(" "):
        col = COLORS["kw"] if word.strip("(){};,.") in KW else COLORS["id"] if word else COLORS["tx"]
        draw.text((cx, y), word + " ", font=font, fill=col)
        cx += font.getlength(word + " ")


def cursor_sprite(s):
    """Arrow cursor with an anti-aliased edge (rendered 4x, downsampled). Returns RGBA array."""
    big = Image.new("RGBA", (24 * s * 4, 34 * s * 4), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    k = s * 4
    pts = [(1, 1), (1, 25), (7, 19), (11, 29), (15, 27), (11, 18), (19, 18)]
    d.polygon([(px * k, py * k) for px, py in pts], fill=(255, 255, 255, 255))
    inner = [(3, 5), (3, 21), (8, 16), (12, 25), (13, 24), (9, 15), (15, 15)]
    d.polygon([(px * k, py * k) for px, py in inner], fill=(0, 0, 0, 255))
    return np.asarray(big.resize((24 * s, 34 * s), Image.LANCZOS)).astype(np.float32)


def blit_alpha(frame, spr, x, y):
    h, w = spr.shape[:2]
    H, W = frame.shape[:2]
    x0, y0, x1, y1 = max(0, x), max(0, y), min(W, x + w), min(H, y + h)
    if x0 >= x1 or y0 >= y1:
        return
    s = spr[y0 - y:y1 - y, x0 - x:x1 - x]
    a = s[..., 3:4] / 255.0
    region = frame[y0:y1, x0:x1].astype(np.float32)
    frame[y0:y1, x0:x1] = np.clip(region * (1 - a) + s[..., :3] * a + 0.5, 0, 255).astype(np.uint8)


def wallpaper(W, H, rng):
    """Smooth photographic-ish gradient blobs (no sensor noise)."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    img = np.zeros((H, W, 3), np.float32) + np.array([40, 60, 110], np.float32)
    for _ in range(6):
        cx, cy, r = rng.uniform(0, W), rng.uniform(0, H), rng.uniform(0.2, 0.6) * W
        col = np.array([rng.uniform(0, 255) for _ in range(3)], np.float32)
        wgt = np.exp(-((xx - cx) ** 2 + (yy - cy) ** 2) / (2 * r * r))[..., None]
        img = img * (1 - 0.6 * wgt) + col * 0.6 * wgt
    return np.clip(img, 0, 255).astype(np.uint8)


def window(w, h, s, title, rng, body="code"):
    img = Image.new("RGB", (w, h), (30, 30, 30))
    d = ImageDraw.Draw(img)
    d.rectangle([0, 0, w, 28 * s], fill=(50, 50, 52))
    for i, c in enumerate([(255, 95, 86), (255, 189, 46), (39, 201, 63)]):
        d.ellipse([(10 + 20 * i) * s, 8 * s, (22 + 20 * i) * s, 20 * s], fill=c)
    tf = ImageFont.truetype(HELV, 13 * s)
    d.text((w // 2 - 40 * s, 7 * s), title, font=tf, fill=(200, 200, 200))
    f = ImageFont.truetype(MENLO, 12 * s)
    y = 36 * s
    while y < h - 16 * s:
        if body == "code":
            draw_code(d, 10 * s, y, code_line(rng), f)
        else:
            d.text((10 * s, y), " ".join(rng.choice(IDS) for _ in range(rng.randint(1, 9))), font=f,
                   fill=(220, 220, 220))
        y += 16 * s
    return np.asarray(img).copy()


def editor_page(w, lines, s, rng):
    lh = 17 * s
    img = Image.new("RGB", (w, lines * lh + 8 * s), (30, 30, 30))
    d = ImageDraw.Draw(img)
    f = ImageFont.truetype(MENLO, 13 * s)
    for i in range(lines):
        y = 4 * s + i * lh
        d.text((8 * s, y), f"{i + 1:5d}", font=f, fill=(110, 110, 110))
        draw_code(d, 64 * s, y, code_line(rng), f)
    return np.asarray(img).copy()


def ui_chrome(W, H, s, rng):
    """Editor-like chrome: menu bar, sidebar file tree, status bar."""
    img = Image.new("RGB", (W, H), (37, 37, 38))
    d = ImageDraw.Draw(img)
    f = ImageFont.truetype(HELV, 13 * s)
    d.rectangle([0, 0, W, 24 * s], fill=(236, 236, 236))
    for i, m in enumerate(["File", "Edit", "Selection", "View", "Go", "Run", "Terminal", "Help"]):
        d.text(((40 + 70 * i) * s, 4 * s), m, font=f, fill=(20, 20, 20))
    d.rectangle([0, 24 * s, 260 * s, H], fill=(25, 25, 26))
    y = 34 * s
    while y < H - 40 * s:
        d.text(((14 + 14 * rng.randint(0, 3)) * s, y), rng.choice(IDS) + rng.choice([".cpp", ".h", ".py", "/"]),
               font=f, fill=(190, 190, 190))
        y += 22 * s
    d.rectangle([0, H - 22 * s, W, H], fill=(0, 122, 204))
    d.text((10 * s, H - 19 * s), "main  Ln 1, Col 1  UTF-8  C++", font=f, fill=(255, 255, 255))
    return np.asarray(img).copy()


class Cursor:
    def __init__(self, W, H, s, rng):
        self.spr, self.W, self.H, self.rng = cursor_sprite(s), W, H, rng
        self.x, self.y = W * 0.6, H * 0.5
        self.tx, self.ty, self.wait = self.x, self.y, 0

    def step(self, frame, idle_prob=0.97):
        if abs(self.x - self.tx) < 2 and abs(self.y - self.ty) < 2:
            if self.wait > 0:
                self.wait -= 1
            elif self.rng.random() > idle_prob:
                self.tx, self.ty = self.rng.uniform(0, self.W), self.rng.uniform(0, self.H)
                self.wait = self.rng.randint(5, 40)
        self.x += (self.tx - self.x) * 0.15
        self.y += (self.ty - self.y) * 0.15
        blit_alpha(frame, self.spr, int(self.x), int(self.y))

    def at(self, frame, x, y):
        blit_alpha(frame, self.spr, int(x), int(y))


def gen(cls, W, H, fps, n, seed):
    rng = random.Random(seed)
    s = 2 if W >= 3000 else 1  # "Retina" UI scale at 4K
    cur = Cursor(W, H, s, rng)
    if cls == "scroll":
        chrome = ui_chrome(W, H, s, rng)
        ex, ey, ew, eh = 260 * s, 24 * s, W - 260 * s, H - 46 * s
        page = editor_page(ew, 1200, s, rng)
        pos, vel, t = 0.0, 0.0, 0
        for i in range(n):
            # bursts of scrolling (trackpad-like easing) with pauses, speed in px per 1/60 s
            if t <= 0:
                vel, t = rng.choice([0, 0, rng.uniform(2, 30) * s, -rng.uniform(2, 12) * s]), rng.randint(10, 50)
            t -= 1
            pos = min(max(0.0, pos + vel * 60 / fps), page.shape[0] - eh - 1)
            f = chrome.copy()
            off = int(pos)
            f[ey:ey + eh, ex:ex + ew] = page[off:off + eh]
            cur.step(f)
            yield f
    elif cls == "terminal":
        lh, cw = 16 * s, None
        font = ImageFont.truetype(MENLO, 13 * s)
        cw = font.getlength("M")
        rows = (H - 30 * s) // lh
        lines, pending = [], ""
        for _ in range(rows - 3):  # start with a full screen of earlier history
            lines.append(rng.choice(["$ make", "$ ls"]) if rng.random() < 0.1 else
                         " ".join(rng.choice(IDS) for _ in range(rng.randint(1, 14))))
        lines.append("$ ")
        canvas = Image.new("RGB", (W, H), (20, 20, 24))
        for i in range(n):
            if not pending and rng.random() < 0.08:
                pending = rng.choice(["ls -la", "make -j8", "git status", "cat " + rng.choice(IDS) + ".log",
                                      "grep -rn " + rng.choice(IDS) + " src"]) + "\n"
            if pending and rng.random() < 15 / fps * 2:  # ~15-30 chars/s
                ch, pending = pending[0], pending[1:]
                if ch == "\n":
                    for _ in range(rng.randint(1, 25)):  # command output burst
                        lines.append(" ".join(rng.choice(IDS) for _ in range(rng.randint(1, 10))))
                    lines.append("$ ")
                else:
                    lines[-1] += ch
            vis = lines[-rows:]
            img = canvas.copy()
            d = ImageDraw.Draw(img)
            d.rectangle([0, 0, W, 22 * s], fill=(56, 56, 58))
            d.text((W // 2 - 60 * s, 4 * s), "Terminal — zsh — 240x67", font=ImageFont.truetype(HELV, 13 * s),
                   fill=(200, 200, 200))
            for r, l in enumerate(vis):
                d.text((6 * s, 28 * s + r * lh), l, font=font, fill=(204, 204, 204))
            if (i * 2 // fps) % 2 == 0:  # caret blinks at 1 Hz
                cx = 6 * s + font.getlength(vis[-1])
                d.rectangle([cx, 28 * s + (len(vis) - 1) * lh, cx + cw, 28 * s + len(vis) * lh - 2], fill=(204, 204, 204))
            yield np.asarray(img).copy()
    elif cls in ("drag", "idle"):
        bg = wallpaper(W, H, rng)
        w1 = window(W // 2, H // 2, s, "notes.txt", rng, "text")
        w2 = window(W // 3, H // 2, s, "main.cpp", rng, "code")
        base = bg.copy()
        base[H // 10:H // 10 + w1.shape[0], W // 12:W // 12 + w1.shape[1]] = w1
        base[H // 3:H // 3 + w2.shape[0], W // 2:W // 2 + w2.shape[1]] = w2
        mov = window(W // 3, H // 3, s, "drag me", rng, "text")
        wx, wy, tx, ty, hold = W * 0.1, H * 0.5, W * 0.1, H * 0.5, 0
        clock_font = ImageFont.truetype(HELV, 13 * s)
        for i in range(n):
            f = base.copy()
            if cls == "drag":
                if abs(wx - tx) < 3 and abs(wy - ty) < 3:
                    if hold <= 0:
                        tx, ty = rng.uniform(0, W - mov.shape[1]), rng.uniform(0, H - mov.shape[0])
                        hold = rng.randint(0, 20)
                    hold -= 1
                step = 12 * s * 60 / fps
                dx, dy = tx - wx, ty - wy
                dist = max(1e-6, (dx * dx + dy * dy) ** 0.5)
                wx, wy = wx + dx / dist * min(step, dist), wy + dy / dist * min(step, dist)
                ix, iy = int(wx), int(wy)
                f[iy:iy + mov.shape[0], ix:ix + mov.shape[1]] = mov
                cur.at(f, ix + 120 * s, iy + 10 * s)
            else:
                cur.step(f, idle_prob=0.985)
                # menu-bar clock ticks once per second
                img = Image.fromarray(f)
                ImageDraw.Draw(img).text((W - 90 * s, 4 * s), f"10:{(i // fps) % 60:02d}:{i // fps % 60:02d}",
                                         font=clock_font, fill=(255, 255, 255))
                f = np.asarray(img).copy()
            yield f
    elif cls == "slides":
        tf = ImageFont.truetype(HELV, 64 * s)
        bf = ImageFont.truetype(HELV, 36 * s)

        def slide(k):
            r2 = random.Random(seed * 100 + k)
            img = Image.new("RGB", (W, H), r2.choice([(255, 255, 255), (245, 245, 240), (28, 32, 48)]))
            d = ImageDraw.Draw(img)
            dark = img.getpixel((0, 0))[0] < 100
            fg = (240, 240, 240) if dark else (30, 30, 30)
            d.text((W // 12, H // 10), " ".join(r2.choice(IDS).title() for _ in range(3)), font=tf, fill=fg)
            for b in range(r2.randint(2, 5)):
                d.text((W // 10, H // 3 + b * 60 * s), "• " + " ".join(r2.choice(IDS) for _ in range(6)), font=bf, fill=fg)
            for b in range(5):  # bar chart
                hgt = r2.randint(40, 300) * s
                d.rectangle([W * 2 // 3 + b * 60 * s, H * 5 // 6 - hgt, W * 2 // 3 + b * 60 * s + 40 * s, H * 5 // 6],
                            fill=(0, 122 + b * 20, 204 - b * 30))
            return np.asarray(img).astype(np.float32)

        per = int(fps * 1.5)
        a = slide(0)
        for i in range(n):
            k, t = divmod(i, per)
            cur_s = slide(k) if t == 0 and k > 0 else a
            a = cur_s
            fade = 10 * fps // 60
            if k % 2 == 1 and t < fade:  # every other transition is a dissolve
                prev = slide(k - 1)
                al = (t + 1) / (fade + 1)
                f = np.clip(prev * (1 - al) + a * al + 0.5, 0, 255).astype(np.uint8)
            else:
                f = a.astype(np.uint8)
            cur.step(f, idle_prob=0.99)
            yield f
    elif cls == "video":
        chrome = ui_chrome(W, H, s, rng)
        vw, vh = W // 2, H // 2
        vx, vy = (W - vw) // 2, (H - vh) // 2
        yy, xx = np.mgrid[0:vh, 0:vw].astype(np.float32)
        nprng = np.random.default_rng(seed)
        blobs = [(rng.uniform(0, vw), rng.uniform(0, vh), rng.uniform(-3, 3), rng.uniform(-2, 2),
                  rng.uniform(0.1, 0.3) * vw, np.array([rng.uniform(0, 255) for _ in range(3)], np.float32))
                 for _ in range(5)]
        for i in range(n):
            img = np.zeros((vh, vw, 3), np.float32) + 60
            for (bx, by, bvx, bvy, r, col) in blobs:
                cx, cy = bx + bvx * i * s, by + bvy * i * s
                wgt = np.exp(-((xx - cx) ** 2 + (yy - cy) ** 2) / (2 * r * r))[..., None]
                img = img * (1 - wgt) + col * wgt
            img += nprng.normal(0, 3.0, img.shape).astype(np.float32)  # sensor grain
            f = chrome.copy()
            f[vy:vy + vh, vx:vx + vw] = np.clip(img, 0, 255).astype(np.uint8)
            f[vy + vh - 30 * s:vy + vh, vx:vx + vw] = (f[vy + vh - 30 * s:vy + vh, vx:vx + vw] * 0.4).astype(np.uint8)
            prog = int(vw * i / n)
            f[vy + vh - 14 * s:vy + vh - 10 * s, vx + 10 * s:vx + 10 * s + prog] = (255, 255, 255)
            cur.step(f)
            yield f
    else:
        raise SystemExit("unknown class " + cls)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cls")
    ap.add_argument("width", type=int)
    ap.add_argument("height", type=int)
    ap.add_argument("fps", type=int)
    ap.add_argument("frames", type=int)
    ap.add_argument("out")
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    with open(a.out, "wb") as fo:
        for f in gen(a.cls, a.width, a.height, a.fps, a.frames, a.seed):
            assert f.shape == (a.height, a.width, 3) and f.dtype == np.uint8, f.shape
            fo.write(np.ascontiguousarray(f).tobytes())


if __name__ == "__main__":
    main()
