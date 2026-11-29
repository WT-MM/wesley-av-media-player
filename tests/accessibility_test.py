#!/usr/bin/env python3
"""Accessibility checks through the in-process seams (src/qt/test_seams.cpp).

--case tree      the accessibility tree a VoiceOver user reaches (Qt's own
                 QAccessible interfaces, pruned and flattened the way the Cocoa
                 bridge does), its actions, keyboard focus order and focus
                 return, and coverage of the command registry.
--case captions  the system caption style reaching the subtitle renderer.
--case contrast  text and glyph contrast of the chrome, measured on the
                 window's own QML scene composited over a white and a black
                 picture, with and without Increase Contrast / Reduce
                 Transparency (forced through WAM_TEST_ACCESSIBILITY_DISPLAY,
                 never through the machine's System Settings).

Synthetic, silent media only. Needs no Accessibility or Screen Recording
grant, never activates a window, and controls no other process.
"""
import argparse
import json
import re
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402

INTERACTIVE = {'Button', 'CheckBox', 'RadioButton', 'Slider', 'SpinBox', 'ComboBox',
               'EditableText', 'PageTab', 'Link', 'MenuItem', 'ButtonMenu'}
# Big enough that no width-gated transport control (speed, Vivid, Theater)
# is dropped; parked off the visible screen like every seam launch.
GEOMETRY = '900x506+2400+1000'

p = argparse.ArgumentParser()
p.add_argument('--app', required=True, type=Path)
p.add_argument('--ffmpeg', required=True)
p.add_argument('--case', required=True, choices=['tree', 'contrast', 'captions'])
p.add_argument('--output', type=Path)
a = p.parse_args()
root = a.output or Path(tempfile.mkdtemp(prefix='wam-accessibility-'))
root.mkdir(parents=True, exist_ok=True)
media = root / 'fixture.mp4'
if not media.exists():
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30',
                    '-t', '30', '-an', '-c:v', 'libx264', '-preset', 'ultrafast', str(media)],
                   check=True, timeout=60)

failures = []


def check(condition, why):
    if not condition:
        failures.append(why)
        print('FAIL:', why, flush=True)


def run(name, script, ms, **extra):
    out = root / name
    out.mkdir(exist_ok=True)
    home = out / ('home-' + uuid.uuid4().hex)
    home.mkdir()
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=ms, WAM_TEST_WINDOW_SCRIPT=','.join(script),
                              WAM_TEST_GEOMETRY=GEOMETRY, QT_QPA_PLATFORM='cocoa', **extra)
    rc, log = wam_launch.run(a.app.resolve(), [media], env, out / 'stderr.log', ms / 1000 + 30)
    assert rc == 0, (rc, str(out), log[-2000:])
    return wam_launch.records(log), out


def of(records, kind):
    return [r for r in records if r.get('record') == kind]


def interactive(nodes):
    return [n for n in nodes if n['role'] in INTERACTIVE]


def by_name(nodes, name):
    return next((n for n in nodes if n['name'] == name), None)


# ---------------------------------------------------------------------------
def tree_case():
    script = [
        'axon@1500',
        'axtree:0@1200',               # 0: chrome faded (window inactive)
        'controls:0:1@200',
        'axtree:0@500',                # 1: chrome held
        'commands:0@50', 'menu@50', 'report@50',
        'axaction:0:Press:Pause@100', 'report@700',
        'axaction:0:Increase:Playback position@100', 'report@900',
        'axaction:0:Increase:Volume@100', 'report@300',
        'axaction:0:Press:Mute@100', 'axtree:0@300', 'report@50',
        'axaction:0:Press:Mute@100',
        'action:0:nextFrame@200',
        # Keyboard: from the picture, Tab walks the transport and wraps.
        'focus:0:1@300', 'controls:0:0@100', 'focusreport:0@200',
    ]
    script += ['press:0:Tab@120', 'focusreport:0@60'] * 16
    script += ['press:0:Backtab@120', 'focusreport:0@60']
    script += ['press:0:Escape@150', 'focusreport:0@100']
    # Quick Edit from its button, by keyboard; Escape returns focus there.
    script += ['axaction:0:SetFocus:Quick Edit@150', 'focusreport:0@60', 'press:0:Space@100',
               'axtree:0@700', 'focusreport:0@60', 'press:0:Escape@200', 'focusreport:0@500']
    # Keyboard navigation ("Full Keyboard Access") on for this process only;
    # the machine's own setting is never touched. Off, macOS Tab reaches text
    # fields only -- Qt follows the platform, exactly as native apps do.
    # The speed panel: Space opens it with focus inside, Escape closes it
    # and gives focus back to the speed button.
    script += ['axaction:0:SetFocus:Playback speed 1×@300', 'press:0:Space@100', 'axtree:0@500',
               'focusreport:0@60', 'press:0:Escape@100', 'focusreport:0@400']
    # Crop by keyboard: Adjust Crop hands the arrows to the rectangle.
    script += ['edit:0@200'] + ['axaction:0:Increase:Quick Edit options@150'] * 8 + \
              ['axaction:0:Press:Draw a crop rectangle over the video@200', 'focusreport:0@500',
               'press:0:Right@100', 'press:0:Shift+Left@100', 'axtree:0@300', 'press:0:Escape@100', 'focusreport:0@400']
    records, out = run('tree', script, 31000, WAM_TEST_FULL_KEYBOARD_ACCESS=1)
    trees = of(records, 'test_axtree')
    check(len(trees) == 6, f'expected 6 tree dumps, got {len(trees)}')
    if len(trees) < 6:
        return
    faded, held, muted, sheet, speed_panel, cropping = (t['nodes'] for t in trees)
    (out / 'tree-held.json').write_text(json.dumps(held, indent=1))
    print('tree sizes: faded', len(faded), 'held', len(held), 'interactive held', len(interactive(held)))

    # Presence: the faded chrome stays reachable.
    check({n['name'] for n in interactive(faded)} == {n['name'] for n in interactive(held)},
          'faded chrome must expose the same controls as held chrome: '
          + str(sorted({n['name'] for n in interactive(held)} ^ {n['name'] for n in interactive(faded)})))
    # Role + name, unique within a container.
    for tree, label in ((held, 'held'), (sheet, 'quick edit')):
        for n in interactive(tree):
            check(n['name'].strip() != '', f'{label}: unnamed {n["role"]} {n.get("type")} at {n["rect"]}')
        seen = {}
        for n in interactive(tree):
            key = (n['container'], n['name'])
            check(key not in seen, f'{label}: duplicate name {n["name"]!r} in {n["container"]!r}')
            seen[key] = n
    # Sliders: value, words for it, and increase/decrease.
    for name, pattern in (('Playback position', r'^\d+:\d\d of \d+:\d\d$'), ('Volume', r'^\d+%')):
        n = by_name(held, name)
        check(n is not None and n['role'] == 'Slider', f'{name} must be a slider')
        if n:
            check('value' in n, f'{name} must expose a value')
            check(re.match(pattern, n.get('valueText', '')) is not None, f'{name} value text {n.get("valueText")!r}')
            check({'Increase', 'Decrease'} <= set(n.get('actions', [])), f'{name} actions {n.get("actions")}')
    speed = by_name(held, 'Playback speed 1×')
    check(speed is not None and 'Press' in speed.get('actions', []), 'Playback speed button')
    video = next((n for n in held if n['role'] == 'Graphic' and n['name'] == 'Video'), None)
    check(video is not None and 'fixture.mp4' in video['description']
          and re.search('playing|paused|opening', video['description']), f'video surface {video}')
    group = by_name(held, 'Playback controls')
    check(group is not None and group['role'] == 'Grouping', 'transport group')
    # Toggles report their state.
    mute_before, mute_after = by_name(held, 'Mute'), by_name(muted, 'Mute')
    check(mute_before and mute_before['role'] == 'CheckBox' and not mute_before['checked'], f'mute {mute_before}')
    # AppKit publishes a toggle's or a radio's value only when it is checkable.
    for tree in (held, sheet):
        for n in tree:
            if n['role'] in ('CheckBox', 'RadioButton'):
                check(n['checkable'], f'{n["name"]!r} ({n["role"]}) is not checkable, so it has no value for VoiceOver')
    check(sum(1 for n in sheet if n['role'] == 'RadioButton' and n['checked']) >= 2,
          'the selected export speed and format are reported as checked')
    check(mute_after and mute_after['checked'], f'mute after press {mute_after}')
    # Every visible command is reachable: in the window, or in the menu bar.
    commands = of(records, 'test_commands')[0]['commands']
    menu_texts = [re.sub(r'^\[[ x]\] ', '', i).replace(' (disabled)', '')
                  for m in of(records, 'test_menu') for i in m['items']]
    names = {n['name'] for n in held}
    for c in commands:
        if not c['text']:
            continue
        check(c['text'] in names or any(t == c['text'] or t.startswith(c['text'] + '  ') for t in menu_texts),
              f'command {c["text"]!r} is reachable neither in the window nor the menu bar')
    texts = {c['text'] for c in commands}
    for button in ('Mute', 'Skip Back', 'Skip Forward', 'Quick Edit', 'Vivid Boost', 'Theater Dim', 'Full Screen'):
        n = next((x for x in interactive(held) if button in x['name']), None)
        check(n is not None and n['name'] in texts, f'transport {button!r} named {n and n["name"]!r}, not a registry label')
    # Actions do what the mouse does.
    windows = of(records, 'test_window')
    acted = of(records, 'test_axaction')
    check(all(r['found'] and r['offered'] for r in acted), f'actions not taken: {[r for r in acted if not r["offered"]]}')
    if len(windows) >= 5:
        w0, paused, seeked, louder, mutedw = windows[:5]
        check(w0['playing'] == 1 and paused['playing'] == 0, 'Press on Pause pauses')
        check(seeked['pos'] > paused['pos'] + 2, f'Increase on the scrubber seeks ({paused["pos"]} -> {seeked["pos"]})')
        check(abs(louder['volume'] - seeked['volume'] - 0.05) < 1e-3, f'Increase on Volume adds 5% ({louder["volume"]})')
        check(mutedw['muted'] == 1, 'Press on Mute mutes')
    check(any(re.match(r'^\d+:\d\d:\d\d\.\d{3}$|^\d+:\d\d\.\d{3}$', r['message']) for r in of(records, 'test_ax_announcement')),
          f'frame step must be announced: {of(records, "test_ax_announcement")}')
    # Keyboard focus order.
    focus = of(records, 'test_focus')
    start, tabs = focus[0], focus[1:17]
    back, escaped = focus[17], focus[18]
    sheet_from, sheet_open, sheet_closed = focus[19], focus[20], focus[21]
    check(start['objectName'] == 'videoStage', f'starts on the picture: {start}')
    order = [f['name'] for f in tabs]
    print('tab order:', order)
    check(order and order[0] == 'Playback position', f'first Tab lands on the scrubber: {order[:1]}')
    check(all(f['transportOpacity'] > 0.5 or f['name'] == '' for f in tabs[:3]),
          'keyboard focus in the transport reveals it')
    # Play/Pause is one control whose label follows the state (paused above).
    expected = {'Play' if n['name'] == 'Pause' else n['name'] for n in interactive(held)
                if n.get('focusable') and n['container'].endswith('Playback controls')}
    check(expected <= set(order), f'Tab never reached {sorted(expected - set(order))}')
    check(len(set(order)) < len(order), 'Tab order wraps instead of trapping or running off')
    check(back['name'] == order[-2] if len(order) > 1 else False, f'Shift-Tab goes back: {back["name"]} vs {order[-2:]}')
    check(escaped['objectName'] == 'videoStage', f'Escape in the transport returns to the picture: {escaped}')
    check(sheet_from['name'] == 'Quick Edit', f'focus on Quick Edit button: {sheet_from}')
    check(by_name(sheet, 'Close Quick Edit') is not None, 'sheet exposes its close button')
    check(sheet_closed['name'] == 'Quick Edit', f'Escape returns focus to the button that opened the sheet: {sheet_closed}')
    panel_open, panel_closed = focus[22], focus[23]
    slider = by_name(speed_panel, 'Speed')
    check(slider is not None and slider.get('valueText') == '1×' and {'Increase', 'Decrease'} <= set(slider.get('actions', [])),
          f'speed panel slider {slider}')
    check(sum(1 for n in speed_panel if n['role'] == 'RadioButton' and n['name'].startswith('Speed ')) == 6, 'speed presets')
    check(panel_open['name'] != 'Playback speed 1×', f'Space on the speed button moves focus into the panel: {panel_open}')
    check(panel_closed['name'] == 'Playback speed 1×', f'Escape returns focus to the speed button: {panel_closed}')
    crop_focus, crop_done = focus[24], focus[25]
    rect = by_name(cropping, 'Crop rectangle')
    check(crop_focus['name'] == 'Crop rectangle', f'Adjust Crop focuses the rectangle: {crop_focus}')
    check(rect is not None and rect['description'].startswith('Left 11%, top 10%, 79% wide'),
          f'arrow keys move and Shift-arrows resize the crop: {rect and rect["description"]}')
    check(crop_done['name'] != 'Crop rectangle' and crop_done['objectName'] != 'videoStage',
          f'Escape leaves crop mode with focus back in the sheet: {crop_done}')


# ---------------------------------------------------------------------------
def read_png(path):
    """8-bit RGBA/RGB PNG -> (w, h, rows of (r, g, b, a)); Qt writes these."""
    data = Path(path).read_bytes()
    pos, idat, w = 8, b'', 0
    while pos < len(data):
        length, kind = struct.unpack('>I4s', data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + length]
        if kind == b'IHDR':
            w, h, depth, colour = struct.unpack('>IIBB', chunk[:10])
            assert depth == 8 and colour in (2, 6), (depth, colour)
            channels = 4 if colour == 6 else 3
        elif kind == b'IDAT':
            idat += chunk
        pos += 12 + length
    raw, stride, prev, rows = zlib.decompress(idat), w * channels, bytearray(w * channels), []
    for y in range(h):
        f, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up, ul = prev[i], prev[i - channels] if i >= channels else 0
            if f == 1: line[i] = (line[i] + left) & 255
            elif f == 2: line[i] = (line[i] + up) & 255
            elif f == 3: line[i] = (line[i] + (left + up) // 2) & 255
            elif f == 4:
                pp = left + up - ul
                pa, pb, pc = abs(pp - left), abs(pp - up), abs(pp - ul)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else ul)) & 255
        rows.append([tuple(line[x * channels:(x + 1) * channels]) + ((255,) if channels == 3 else ())
                     for x in range(w)])
        prev = line
    return w, h, rows


def luminance(rgb):
    def lin(c):
        c /= 255
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    r, g, b = (lin(c) for c in rgb)
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def contrast(l1, l2):
    hi, lo = max(l1, l2), min(l1, l2)
    return (hi + 0.05) / (lo + 0.05)


def region_contrast(rows, box, under):
    """Contrast of a control's ink against its own background, with the
    window composited over a flat `under` picture. The background is the
    region's most common colour; the ink is the fifth most distant pixel
    from it, so a glyph has to put real ink down (a few stray antialiasing
    pixels cannot pass for it) while a 10pt label still counts."""
    x0, y0, x1, y1 = box
    lums = []
    for y in range(max(0, y0), min(len(rows), y1)):
        for x in range(max(0, x0), min(len(rows[0]), x1)):
            r, g, b, alpha = rows[y][x]
            k = alpha / 255
            lums.append(round(luminance(tuple(c * k + u * (1 - k) for c, u in zip((r, g, b), under))), 4))
    if not lums:
        return None
    bg = max(set(lums), key=lums.count)
    far = sorted(lums, key=lambda v: abs(v - bg))
    return contrast(bg, far[max(0, len(far) - 5)])


def contrast_case():
    arms = [('default', ''), ('dark', ''), ('increase_contrast', 'increaseContrast'),
            ('reduce_transparency', 'reduceTransparency')]
    for arm, display in arms:
        script = ['axon@1500', 'controls:0:1@300', 'pause:0@100']
        if arm == 'dark':
            # Appearance is an app setting and a fresh home starts on Light;
            # switch it the way a VoiceOver user would, from the sheet.
            # The Appearance row is below the fold: scroll to it the way a
            # VoiceOver user does, through the sheet's scroll bar.
            script += ['edit:0@200', 'controls:0:1@600'] + ['axaction:0:Increase:Quick Edit options@120'] * 12 + \
                      ['axaction:0:Press:Use dark appearance@300'] + \
                      ['axaction:0:Decrease:Quick Edit options@120'] * 12 + ['edit:0@100']
        script += ['controls:0:1@600', 'axtree:0@600', 'layout:0@50', 'report@50', f'grab:0:{root / arm}.png@100',
                   'edit:0@200', 'controls:0:1@100', 'axtree:0@900', f'grab:0:{root / arm}-sheet.png@100']
        extra = {'WAM_TEST_ACCESSIBILITY_DISPLAY': display} if display else {}
        records, _ = run('contrast-' + arm, script, 15000, **extra)
        check(all(r['offered'] for r in of(records, 'test_axaction')), f'{arm}: accessibility actions not taken')
        window = of(records, 'test_window')[0]
        gw, gh, gx, gy = map(int, re.match(r'(\d+)x(\d+)\+(-?\d+)\+(-?\d+)', window['geom']).groups())
        for tree, image in zip(of(records, 'test_axtree'), (f'{arm}.png', f'{arm}-sheet.png')):
            w, h, rows = read_png(root / image)
            scale = w / gw
            regions = [(n['name'] or n['role'], n['rect'], 3.0) for n in interactive(tree['nodes'])
                       if n['role'] in ('Button', 'CheckBox', 'RadioButton')]
            for item in of(records, 'test_layout'):
                if item['name'] in ('elapsedLabel', 'durationLabel', 'titleLabel') and item['visible'] and image == f'{arm}.png':
                    regions.append((item['name'], [item['x'] + gx, item['y'] + gy, item['w'], item['h']], 4.5))
            worst = []
            for label, (rx, ry, rw, rh), floor in regions:
                box = [int((rx - gx) * scale), int((ry - gy) * scale), int((rx - gx + rw) * scale), int((ry - gy + rh) * scale)]
                for under, picture in (((255, 255, 255), 'white'), ((0, 0, 0), 'black')):
                    ratio = region_contrast(rows, box, under)
                    if ratio is None:
                        continue
                    worst.append((ratio, label, picture))
                    check(ratio >= floor, f'{arm}/{image}: {label!r} over {picture} video is {ratio:.2f}:1 (< {floor}:1)')
            worst.sort()
            print(arm, image, 'lowest:', [(round(r, 2), l, p) for r, l, p in worst[:4]], flush=True)


def caption_case():
    """A system caption style with "allow video to override" off reaches the
    text subtitle renderer: yellow on an opaque black box, half again as big."""
    cue = root / 'cue.srt'
    cue.write_text('1\n00:00:00,000 --> 00:00:29,000\nCaption style check\n')
    sizes = {}
    for arm, style in (('plain', ''), ('styled', 'color=#ffffff00,background=#ff000000,scale=1.5')):
        extra = {'WAM_TEST_CAPTION_APPEARANCE': style} if style else {}
        records, _ = run('captions-' + arm, [f'subsload:0:{cue}@1500', 'pause:0@400', 'layout:0@600',
                                             'report@50', f'grab:0:{root / ("captions-" + arm)}.png@100'], 5000, **extra)
        layer = next(r for r in of(records, 'test_layout') if r['name'] == 'subtitleLayer')
        sizes[arm] = layer['h']
        if arm == 'styled':
            gw = int(of(records, 'test_window')[0]['geom'].split('x')[0])
            w, _, rows = read_png(root / 'captions-styled.png')
            scale = w / gw
            pixels = [rows[y][x] for y in range(int(layer['y'] * scale), int((layer['y'] + layer['h']) * scale))
                      for x in range(int(layer['x'] * scale), int((layer['x'] + layer['w']) * scale))]
            yellow = sum(1 for r, g, b, al in pixels if r > 200 and g > 200 and b < 80 and al > 200)
            box = sum(1 for r, g, b, al in pixels if r < 20 and g < 20 and b < 20 and al > 240)
            check(yellow > 50, f'caption foreground colour not applied ({yellow} yellow pixels)')
            check(box > 500, f'caption background not applied ({box} black pixels)')
    check(sizes['styled'] > sizes['plain'] * 1.3, f'caption size not applied: {sizes}')


{'tree': tree_case, 'contrast': contrast_case, 'captions': caption_case}[a.case]()
if failures:
    print(f'{len(failures)} accessibility failure(s); evidence in {root}')
    sys.exit(1)
print('ok; evidence in', root)
