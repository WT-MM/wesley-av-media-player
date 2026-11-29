#!/usr/bin/env python3
"""Screen-like sequences rendered by real browser text rasterisation (headless Chrome), off-screen.

Not a screen capture: nothing is read from the display. A fresh temporary Chrome profile renders
LOCAL generated HTML; each frame is a deterministic JS `step(i)` followed by a lossless PNG
screenshot over the DevTools protocol (--remote-debugging-pipe, so no port is opened and no window
is shown). DNS is mapped to nowhere, so nothing is fetched. Output: raw rgb24 frames.

  gen_browser.py CLASS WIDTH HEIGHT FPS FRAMES OUT.raw [--dsf 1|2] [--seed N]
  CLASS: article | editor | sheet | chat | switch
WIDTH/HEIGHT are device pixels; CSS size = device / dsf.

What this still is not: macOS WindowServer compositing (window shadows, vibrancy materials, menu
bar), ScreenCaptureKit output (colour conversion, IOSurface padding, frame pacing/duplication),
sub-pixel LCD antialiasing (macOS has not used it since 10.14; Chrome headless renders grayscale AA,
which matches current macOS), or real user behaviour.
"""
import argparse
import base64
import io
import json
import os
import random
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image

CHROME = "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"

WORDS = ("the of and to in is for on that with as it by this be are from at or an was we can not "
         "frame tile codec screen pixel buffer stream decoder latency palette vector entropy table "
         "recorder player window scroll render surface texture shader present").split()
CODE = ["fn encode(&mut self, frame: &[u8]) -> Result<Vec<u8>> {", "    let tiles = self.geo.tiles();",
        "    for (i, t) in tiles.iter().enumerate() {", "        if t.unchanged(&self.prev) { continue; }",
        "        let cost = estimate(t, &self.tables);", "        // pick the cheapest mode for this tile",
        "        modes.push(Mode::best(cost));", "    }", "    Ok(self.rans.finish())", "}", "",
        "struct Encoder { prev: Vec<u8>, tables: Tables, rans: Rans }", "impl Default for Tables {",
        "    fn default() -> Self { Tables::uniform(116) }", "}", "#[test]",
        "fn roundtrip() { assert_eq!(decode(&encode(&f)), f); }"]
EMOJI = "😀 🎉 👍 🚀 ✅ 🔥 💡 📎 🙏 🤔".split()


def photo(path, w, h, seed):
    """Synthetic photo-like image: smooth blobs + grain (no real photos are used)."""
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    img = np.zeros((h, w, 3), np.float32) + rng.uniform(40, 120, 3)
    for _ in range(7):
        cx, cy, r = rng.uniform(0, w), rng.uniform(0, h), rng.uniform(0.15, 0.5) * w
        wgt = np.exp(-((xx - cx) ** 2 + (yy - cy) ** 2) / (2 * r * r))[..., None]
        img = img * (1 - 0.7 * wgt) + rng.uniform(0, 255, 3) * 0.7 * wgt
    img += rng.normal(0, 4, img.shape)
    Image.fromarray(np.clip(img, 0, 255).astype(np.uint8)).save(path)


COMMON_JS = r"""
function rng(a){return function(){a|=0;a=a+0x6D2B79F5|0;var t=Math.imul(a^a>>>15,1|a);t=t+Math.imul(t^t>>>7,61|t)^t;return((t^t>>>14)>>>0)/4294967296}}
var R = rng(SEED);
var cur = document.getElementById('cursor');
var cx = 900, cy = 500, tx = 900, ty = 500, cwait = 0;
function cursorStep(i){
  if (Math.abs(cx-tx) < 1 && Math.abs(cy-ty) < 1) { if (cwait-- <= 0 && R() < 0.04) { tx = 100 + R()*1700; ty = 80 + R()*900; cwait = 20 + R()*60; } }
  cx += (tx-cx)*0.12; cy += (ty-cy)*0.12;
  cur.style.transform = 'translate(' + cx.toFixed(2) + 'px,' + cy.toFixed(2) + 'px)';
}
// small embedded moving image (a "GIF"/video thumbnail): blobs + grain on a canvas
function movie(canvas, i){
  var g = canvas.getContext('2d'), w = canvas.width, h = canvas.height;
  var grd = g.createLinearGradient(0,0,w,h); grd.addColorStop(0,'#203050'); grd.addColorStop(1,'#806040');
  g.fillStyle = grd; g.fillRect(0,0,w,h);
  for (var k=0;k<4;k++){ var x = w*(0.5+0.4*Math.sin(i*0.05+k*1.7)), y = h*(0.5+0.4*Math.cos(i*0.037+k));
    var rg = g.createRadialGradient(x,y,0,x,y,w*0.3); rg.addColorStop(0,['#f0c080','#80c0f0','#c0f080','#f080c0'][k]); rg.addColorStop(1,'rgba(0,0,0,0)');
    g.fillStyle = rg; g.fillRect(0,0,w,h); }
  var im = g.getImageData(0,0,w,h), d = im.data, r = rng(SEED*7919+i);
  for (var p=0;p<d.length;p+=4){ var n = (r()-0.5)*14; d[p]+=n; d[p+1]+=n; d[p+2]+=n; }
  g.putImageData(im,0,0);
}
"""

CURSOR = """<svg id="cursor" width="22" height="32" style="position:fixed;left:0;top:0;z-index:99;pointer-events:none"
 viewBox="0 0 22 32"><path d="M1 1 L1 25 L7 19 L11 29 L15 27 L11 18 L19 18 Z" fill="black" stroke="white" stroke-width="1.5"/></svg>"""

BASE_CSS = """body{margin:0;overflow:hidden} .sans{font-family:'Helvetica Neue',Helvetica,Arial}
.serif{font-family:Georgia,'Times New Roman'} .mono{font-family:Menlo,Monaco,monospace}"""


def sentence(r, n=None):
    s = " ".join(r.choice(WORDS) for _ in range(n or r.randint(6, 18)))
    return s[0].upper() + s[1:] + r.choice([".", ".", ",", "?", " " + r.choice(EMOJI) + "."])


def page_article(r, seed):
    parts = []
    for k in range(40):
        kind = r.random()
        if k % 9 == 0:
            parts.append(f"<h2 class='sans' style='font-size:28px'>{sentence(r, 4)[:-1]}</h2>")
        if kind < 0.45:
            cls = r.choice(["serif", "sans"])
            parts.append(f"<p class='{cls}' style='font-size:17px;line-height:1.55'>" +
                         " ".join(sentence(r) for _ in range(r.randint(3, 6))) + "</p>")
        elif kind < 0.6:
            parts.append("<pre class='mono' style='font-size:13px;background:#f4f4f7;padding:12px;border-radius:8px'>" +
                         "\n".join(r.choice(CODE).replace("<", "&lt;") for _ in range(r.randint(4, 9))) + "</pre>")
        elif kind < 0.72:
            rows = "".join("<tr>" + "".join(f"<td style='padding:4px 10px;border-bottom:1px solid #ddd'>{r.randint(0, 99999)}</td>"
                                            for _ in range(6)) + "</tr>" for _ in range(r.randint(3, 8)))
            parts.append(f"<table class='sans' style='font-size:14px;border-collapse:collapse'>{rows}</table>")
        elif kind < 0.82:
            parts.append(f"<img src='photo{r.randint(0, 2)}.png' style='width:560px;border-radius:6px'>")
        elif k == 12:
            parts.append("<canvas id='movie' width='320' height='180' style='border-radius:6px'></canvas>")
        else:
            parts.append("<ul class='sans' style='font-size:16px'>" +
                         "".join(f"<li>{sentence(r, 7)}</li>" for _ in range(r.randint(2, 5))) + "</ul>")
    if "id='movie'" not in "".join(parts):
        parts.insert(6, "<canvas id='movie' width='320' height='180' style='border-radius:6px'></canvas>")
    html = f"""<style>{BASE_CSS}
#hdr{{position:fixed;top:0;left:0;right:0;height:52px;z-index:10;background:rgba(250,250,252,0.72);
backdrop-filter:blur(18px) saturate(1.8);border-bottom:1px solid rgba(0,0,0,0.12)}}
#doc{{max-width:820px;margin:0 auto;padding:70px 40px}}</style>
<div id='hdr' class='sans' style='font-size:15px;padding:16px 24px;box-sizing:border-box'>WSC Notes — Research · Docs · Results 🔎</div>
<div id='doc'>{''.join(parts)}</div>{CURSOR}
<script>var SEED={seed};{COMMON_JS}
var y = 0, v = 0, mode = 0, left = 0;
function step(i, fps){{
  // trackpad-like momentum: flick, decay, pause (fractional offsets)
  if (left-- <= 0) {{ mode = R(); left = 20 + R()*70; if (mode < 0.6) v = (R()*40 + 5) * (R() < 0.8 ? 1 : -1); }}
  v *= 0.93; y = Math.max(0, Math.min(document.body.scrollHeight - innerHeight, y + v * 60 / fps));
  window.scrollTo(0, y);
  movie(document.getElementById('movie'), i);
  cursorStep(i);
}}</script>"""
    return html


def page_editor(r, seed):
    lines = [r.choice(CODE) for _ in range(400)]
    html_lines = []
    for n, l in enumerate(lines):
        esc = l.replace("&", "&amp;").replace("<", "&lt;")
        for kw in ("fn ", "let ", "for ", "if ", "struct ", "impl ", "continue", "Ok", "Self", "mut "):
            esc = esc.replace(kw, f"<span style='color:#c586c0'>{kw}</span>")
        if "//" in esc:
            a, b = esc.split("//", 1)
            esc = a + "<span style='color:#6a9955'>//" + b + "</span>"
        html_lines.append(f"<div class='ln'><span class='no'>{n + 1}</span>{esc}</div>")
    html = f"""<style>{BASE_CSS}
body{{background:#1e1e1e;color:#d4d4d4}}
#side{{position:fixed;left:0;top:0;bottom:0;width:240px;background:#252526;color:#ccc;font:13px 'Helvetica Neue';padding:8px 12px;box-sizing:border-box}}
#tabs{{position:fixed;left:240px;right:0;top:0;height:34px;background:#2d2d2d;font:13px 'Helvetica Neue';color:#fff;padding:9px 14px;box-sizing:border-box}}
#view{{position:fixed;left:240px;right:120px;top:34px;bottom:22px;overflow:hidden}}
#code{{font:13px/19px Menlo;white-space:pre;padding-left:6px;will-change:auto}}
.no{{display:inline-block;width:48px;color:#858585;text-align:right;margin-right:16px}}
#mini{{position:fixed;right:0;top:34px;width:120px;bottom:22px;overflow:hidden;background:#1e1e1e;opacity:0.8}}
#mini div{{transform:scale(0.12);transform-origin:0 0;font:13px/19px Menlo;white-space:pre}}
#status{{position:fixed;left:0;right:0;bottom:0;height:22px;background:#007acc;color:#fff;font:12px 'Helvetica Neue';padding:4px 10px;box-sizing:border-box}}
#caret{{position:absolute;width:2px;height:17px;background:#aeafad}}
.cur{{background:rgba(255,255,255,0.06)}}</style>
<div id='side'>EXPLORER<br>{'<br>'.join(r.choice(['src/','  encoder.rs','  decoder.rs','  common.rs','tests/','  roundtrip.rs','Cargo.toml','README.md']) for _ in range(40))}</div>
<div id='tabs'>encoder.rs &nbsp;&nbsp; decoder.rs &nbsp;&nbsp; common.rs</div>
<div id='view'><div id='code'>{''.join(html_lines)}</div><div id='caret'></div></div>
<div id='mini'><div>{chr(10).join(l.replace('<', '&lt;') for l in lines)}</div></div>
<div id='status'>main ⎇ &nbsp; Ln 1, Col 1 &nbsp; Spaces: 4 &nbsp; UTF-8 &nbsp; Rust</div>{CURSOR}
<script>var SEED={seed};{COMMON_JS}
var code = document.getElementById('code'), caret = document.getElementById('caret');
var row = 12, col = 8, y = 0, vy = 0, left = 0, typing = "", st = document.getElementById('status');
var snippets = ["let x = tiles.len();", "self.encode_tile(t)?;", "// TODO: SIMD", "assert!(ok);", "return Err(e);"];
function step(i, fps){{
  if (left-- <= 0) {{ left = 30 + R()*90; var m = R();
    if (m < 0.35) {{ vy = (R()*14 + 2) * (R() < 0.7 ? 1 : -1); }} else if (m < 0.8 && !typing) {{ typing = snippets[Math.floor(R()*snippets.length)]; row = Math.floor(y/19) + 5 + Math.floor(R()*30); col = 4; }} }}
  vy *= 0.92; y = Math.max(0, y + vy * 60 / fps);
  code.style.transform = 'translateY(' + (-y).toFixed(3) + 'px)';   // fractional: text re-rasterised
  var lns = code.children;
  if (typing && i % Math.max(1, Math.round(fps/12)) == 0) {{
    var ln = lns[row]; ln.appendChild(document.createTextNode(typing[0])); typing = typing.slice(1); col++;
    for (var k = 0; k < lns.length; k++) lns[k].className = k == row ? 'ln cur' : 'ln';
  }}
  var ln = lns[row];
  caret.style.left = (ln.offsetWidth + 6) + 'px'; caret.style.top = (row*19 + 1 - y).toFixed(3) + 'px';
  caret.style.opacity = (Math.floor(i * 2 / fps) % 2 == 0) ? 1 : 0;   // 1 Hz blink
  st.textContent = 'main ⎇   Ln ' + (row+1) + ', Col ' + col + '   Spaces: 4   UTF-8   Rust';
  cursorStep(i);
}}</script>"""
    return html


def page_sheet(r, seed):
    cols, rows = 26, 300
    head = "".join(f"<th>{chr(65 + c)}</th>" for c in range(cols))
    body = "".join("<tr><th>" + str(rr + 1) + "</th>" + "".join(
        f"<td>{r.choice(['', f'{r.uniform(0, 9999):.2f}', str(r.randint(0, 500)), r.choice(WORDS)])}</td>"
        for _ in range(cols)) + "</tr>" for rr in range(rows))
    html = f"""<style>{BASE_CSS}
body{{background:#fff;font:13px 'Helvetica Neue'}}
#bar{{position:fixed;top:0;left:0;right:0;height:64px;background:#f3f3f3;border-bottom:1px solid #ccc;z-index:5;padding:8px 12px;box-sizing:border-box}}
#wrap{{position:fixed;top:64px;left:0;right:420px;bottom:0;overflow:hidden}}
table{{border-collapse:collapse;will-change:auto}} td,th{{border:1px solid #e1e1e1;min-width:72px;height:21px;padding:0 4px;text-align:right;white-space:nowrap}}
th{{background:#f6f6f6;color:#555;font-weight:normal;text-align:center}}
#sel{{position:absolute;border:2px solid #1a73e8;background:rgba(26,115,232,0.08);pointer-events:none}}
#chart{{position:fixed;right:0;top:64px;width:420px;bottom:0;background:#fafafa;border-left:1px solid #ddd}}</style>
<div id='bar'><b>Budget.xlsx</b> &nbsp; File Edit View Insert Format Data<br><span id='fx' class='mono' style='font-size:12px'>=SUM(B2:B40)</span></div>
<div id='wrap'><table id='t'><thead><tr><th></th>{head}</tr></thead><tbody>{body}</tbody></table><div id='sel'></div></div>
<svg id='chart' viewBox='0 0 420 1000'></svg>{CURSOR}
<script>var SEED={seed};{COMMON_JS}
var t = document.getElementById('t'), sel = document.getElementById('sel'), chart = document.getElementById('chart');
var sr = 3, sc = 2, y = 0, vy = 0, x = 0, left = 0, fx = document.getElementById('fx');
function drawChart(){{ var s = ''; for (var k = 0; k < 12; k++) {{ var v = parseFloat(t.rows[k+2].cells[2].textContent) || 50;
  var h = (v % 400) * 0.6 + 20; s += '<rect x="'+(20+k*32)+'" y="'+(420-h)+'" width="24" height="'+h+'" fill="hsl('+(k*30)+',60%,55%)"/>'; }}
  chart.innerHTML = s + '<text x="20" y="460" font-family="Helvetica Neue" font-size="14">Revenue by month</text>'; }}
drawChart();
function step(i, fps){{
  if (left-- <= 0) {{ left = 15 + R()*50; var m = R();
    if (m < 0.4) {{ sr = Math.max(1, sr + Math.floor(R()*7) - 2); sc = Math.max(1, Math.min(20, sc + Math.floor(R()*5) - 2)); }}
    else if (m < 0.7) {{ var c = t.rows[sr].cells[sc]; c.textContent = (R()*9999).toFixed(2); fx.textContent = '=B' + sr + '*1.07'; drawChart(); }}
    else {{ vy = (R()*30 + 4) * (R() < 0.75 ? 1 : -1); }} }}
  vy *= 0.9; y = Math.max(0, y + vy * 60 / fps);
  t.style.transform = 'translate(' + (-x) + 'px,' + (-Math.round(y)) + 'px)';   // sheets scroll by whole px
  var c = t.rows[sr].cells[sc];
  sel.style.left = (c.offsetLeft - x - 1) + 'px'; sel.style.top = (c.offsetTop - Math.round(y) - 1) + 'px';
  sel.style.width = (c.offsetWidth - 2) + 'px'; sel.style.height = (c.offsetHeight - 2) + 'px';
  cursorStep(i);
}}</script>"""
    return html


def page_chat(r, seed):
    msgs = [(r.random() < 0.5, sentence(r, r.randint(3, 22))) for _ in range(400)]
    html = f"""<style>{BASE_CSS}
body{{background:#fff;font:15px 'Helvetica Neue'}}
#list{{position:fixed;left:300px;right:0;top:56px;bottom:64px;overflow:hidden}}
#inner{{padding:10px 24px}}
.m{{display:flex;margin:8px 0;align-items:flex-end}} .m.me{{flex-direction:row-reverse}}
.b{{max-width:560px;padding:8px 13px;border-radius:18px;background:#e9e9eb;color:#000;line-height:1.35}}
.me .b{{background:#0a84ff;color:#fff}} .av{{width:34px;height:34px;border-radius:17px;margin:0 8px}}
#side{{position:fixed;left:0;top:0;bottom:0;width:300px;background:rgba(240,240,245,0.85);border-right:1px solid #ddd;padding:60px 14px;box-sizing:border-box}}
#top{{position:fixed;left:300px;right:0;top:0;height:56px;background:rgba(255,255,255,0.8);backdrop-filter:blur(16px);border-bottom:1px solid #e3e3e3;z-index:3;padding:17px 20px;box-sizing:border-box;font-weight:600}}
#inp{{position:fixed;left:300px;right:0;bottom:0;height:64px;border-top:1px solid #e3e3e3;padding:16px 20px;box-sizing:border-box;color:#888}}
.dot{{display:inline-block;width:8px;height:8px;border-radius:4px;background:#999;margin:0 2px}}</style>
<div id='side'>{''.join(f"<div style='padding:10px 0;border-bottom:1px solid #e5e5e5'><b>{r.choice(WORDS).title()} {r.choice(WORDS).title()}</b><br><span style='color:#888;font-size:13px'>{sentence(r, 5)}</span></div>" for _ in range(14))}</div>
<div id='top'>Team chat · 4 members {EMOJI[3]}</div>
<div id='list'><div id='inner'></div></div><div id='inp'>iMessage <span id='typing'></span></div>{CURSOR}
<script>var SEED={seed};{COMMON_JS}
var MSGS = {json.dumps(msgs)}, inner = document.getElementById('inner'), list = document.getElementById('list');
var shown = 0, y = 0, anim = [], typing = document.getElementById('typing'), movieC = null;
function add(i){{ var m = MSGS[shown % MSGS.length], d = document.createElement('div'); d.className = 'm' + (m[0] ? ' me' : '');
  var html = "<img class='av' src='photo" + (shown % 3) + ".png'><div class='b'>" + m[1] + "</div>";
  if (shown == 3) html = "<img class='av' src='photo1.png'><div class='b'><canvas id='mv' width='240' height='135' style='border-radius:10px;display:block'></canvas></div>";
  d.innerHTML = html; d.style.opacity = 0; inner.appendChild(d); anim.push([d, i]); shown++;
  if (shown == 4) movieC = document.getElementById('mv'); }}
for (var k = 0; k < 14; k++) {{ add(-100); }}
function step(i, fps){{
  if (i % Math.round(fps * 0.8) == 0) add(i);
  for (var k = 0; k < anim.length; k++) {{ var a = anim[k], p = Math.min(1, (i - a[1]) / (0.2 * fps));
    a[0].style.opacity = p; a[0].style.transform = 'translateY(' + ((1 - p) * 18).toFixed(2) + 'px)'; }}
  var target = Math.max(0, inner.offsetHeight - list.clientHeight); y += (target - y) * 0.2;   // smooth auto-scroll
  inner.style.transform = 'translateY(' + (-y).toFixed(2) + 'px)';
  typing.innerHTML = ' &nbsp; ' + [0,1,2].map(function(k){{ return "<span class='dot' style='opacity:" + (0.3 + 0.7 * (Math.floor(i * 4 / fps + 3 - k) % 3 == 0)) + "'></span>"; }}).join('');
  if (movieC) movie(movieC, i);
  cursorStep(i);
}}</script>"""
    return html


def page_switch(r, seed, w, h):
    # Two "apps" alternate in front (cmd-tab / window switch); each keeps a little activity.
    html = f"""<style>{BASE_CSS} iframe{{position:fixed;left:0;top:0;width:100%;height:100%;border:0}}</style>
<iframe id='a' src='article.html'></iframe><iframe id='b' src='sheet.html' style='visibility:hidden'></iframe>
<script>
var a = document.getElementById('a'), b = document.getElementById('b'), ta = 0, tb = 0;
function step(i, fps){{
  var front = Math.floor(i / (fps * 1.5)) % 2;   // switch every 1.5 s
  a.style.visibility = front ? 'hidden' : 'visible'; b.style.visibility = front ? 'visible' : 'hidden';
  if (front) b.contentWindow.step(tb++, fps); else a.contentWindow.step(ta++, fps);
}}</script>"""
    return html


class Chrome:
    def __init__(self, workdir):
        self.profile = os.path.join(workdir, "chrome-profile")
        shutil.rmtree(self.profile, ignore_errors=True)
        r_in, w_in = os.pipe()
        r_out, w_out = os.pipe()

        # Chrome expects the pipe on fds 3 (in) and 4 (out); a tiny sh wrapper does the redirect.
        self.p = subprocess.Popen(
            ["/bin/sh", "-c", f'exec "$0" "$@" 3<&{r_in} 4>&{w_out}', CHROME, "--headless=new", "--remote-debugging-pipe", f"--user-data-dir={self.profile}",
             "--no-first-run", "--no-default-browser-check", "--disable-extensions", "--disable-sync",
             "--disable-background-networking", "--disable-component-update", "--disable-default-apps",
             "--mute-audio", "--hide-scrollbars", "--host-resolver-rules=MAP * ~NOTFOUND",
             "--allow-file-access-from-files", "--force-color-profile=srgb", "about:blank"],
            pass_fds=(r_in, w_out), stdout=subprocess.DEVNULL, stderr=open(os.path.join(workdir, "chrome.log"), "w"))
        os.close(r_in)
        os.close(w_out)
        self.w, self.r, self.buf, self.n = os.fdopen(w_in, "wb"), os.fdopen(r_out, "rb"), b"", 0

    def call(self, method, sid=None, **params):
        self.n += 1
        msg = {"id": self.n, "method": method, "params": params}
        if sid:
            msg["sessionId"] = sid
        self.w.write(json.dumps(msg).encode() + b"\0")
        self.w.flush()
        while True:
            while b"\0" not in self.buf:
                chunk = os.read(self.r.fileno(), 1 << 20)
                if not chunk:
                    raise SystemExit("chrome exited")
                self.buf += chunk
            line, self.buf = self.buf.split(b"\0", 1)
            m = json.loads(line)
            if m.get("id") == self.n:
                if "error" in m:
                    raise SystemExit(f"{method}: {m['error']}")
                return m.get("result", {})

    def close(self):
        try:
            self.call("Browser.close")
        except SystemExit:
            pass
        self.p.wait(timeout=20)
        shutil.rmtree(self.profile, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    for a in ("cls", "width", "height", "fps", "frames", "out"):
        ap.add_argument(a)
    ap.add_argument("--dsf", type=int, default=1)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    W, H, fps, n = int(a.width), int(a.height), int(a.fps), int(a.frames)
    work = os.path.join(os.path.dirname(os.path.abspath(a.out)), "browser-pages")
    os.makedirs(work, exist_ok=True)
    for k in range(3):
        photo(os.path.join(work, f"photo{k}.png"), 640, 400, a.seed * 10 + k)
    r = random.Random(a.seed)
    pages = {"article": page_article(random.Random(a.seed), a.seed), "sheet": page_sheet(random.Random(a.seed + 1), a.seed + 1),
             "editor": page_editor(r, a.seed), "chat": page_chat(r, a.seed)}
    pages["switch"] = page_switch(r, a.seed, W, H)
    for name, html in pages.items():
        with open(os.path.join(work, name + ".html"), "w") as f:
            f.write("<!doctype html><meta charset='utf-8'>" + html)
    ch = Chrome(work)
    try:
        tid = ch.call("Target.createTarget", url="about:blank")["targetId"]
        sid = ch.call("Target.attachToTarget", targetId=tid, flatten=True)["sessionId"]
        ch.call("Emulation.setDeviceMetricsOverride", sid, width=W // a.dsf, height=H // a.dsf,
                deviceScaleFactor=a.dsf, mobile=False)
        ch.call("Page.enable", sid)
        ch.call("Page.navigate", sid, url="file://" + os.path.join(work, a.cls + ".html"))
        for _ in range(200):  # wait for load (incl. iframes and images)
            st = ch.call("Runtime.evaluate", sid, expression="document.readyState", returnByValue=True)
            if st["result"].get("value") == "complete":
                break
        ch.call("Runtime.evaluate", sid, expression="document.fonts.ready.then(()=>1)", awaitPromise=True)
        with open(a.out, "wb") as fo:
            for i in range(n):
                ch.call("Runtime.evaluate", sid, expression=f"step({i},{fps})")
                png = base64.b64decode(ch.call("Page.captureScreenshot", sid, format="png", fromSurface=True)["data"])
                im = Image.open(io.BytesIO(png)).convert("RGB")
                if im.size != (W, H):
                    raise SystemExit(f"screenshot is {im.size}, expected {(W, H)}")
                fo.write(im.tobytes())
                if i % 50 == 0:
                    print(f"  {a.cls} frame {i}/{n}", file=sys.stderr, flush=True)
    finally:
        ch.close()


if __name__ == "__main__":
    main()
