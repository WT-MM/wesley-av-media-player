#!/usr/bin/env python3
"""Accessibility checks through the in-process seams (src/qt/test_seams.cpp).

--case tree      the accessibility tree a VoiceOver user reaches (Qt's own
                 QAccessible interfaces, pruned and flattened the way the Cocoa
                 bridge does), its actions, keyboard focus order and focus
                 return, and coverage of the command registry.
--case captions  the system caption style reaching the subtitle renderer,
                 text and bitmap, and "prefer closed captions and SDH".
--case windows   the generic rules (tests/support/wam_accessibility.py) over
                 every window in WINDOWS -- the player and Preferences today;
                 a new window joins by adding one row -- plus each window's
                 Tab walk and Escape.
--case panels    queue, time and media info focus, chapter/loop/transform feedback and native menus.
--case narrow    a 460 pt window: the overflow "More" menu carries the
                 controls the bar drops.
--case error     the error dialog: named, message announced, keyboard on OK.
--case speech    subtitle lines spoken while playing, the line a seek lands
                 on skipped, nothing spoken with the preference off.
--case transcript the main window read aloud in three states, diffed against
                 tests/accessibility/main_window.transcript (--update rewrites).
--case contrast  text and glyph contrast of the chrome, the played part of
                 the timeline against the rest, and the Preferences steppers,
                 measured on the window's own QML scene composited over a white
                 and a black picture, with and without Increase Contrast /
                 Reduce Transparency (forced through
                 WAM_TEST_ACCESSIBILITY_DISPLAY, never through the machine's
                 System Settings).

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
from wam_accessibility import (by_name, contrast, interactive, luminance, read_png,  # noqa: E402
                               region_contrast, transcript, window_problems)

# Big enough that no width-gated transport control (speed, Vivid, Theater)
# is dropped; parked off the visible screen like every seam launch.
GEOMETRY = '900x506+2400+1000'

p = argparse.ArgumentParser()
p.add_argument('--app', required=True, type=Path)
p.add_argument('--ffmpeg', required=True)
CASES = ['tree', 'contrast', 'captions', 'windows', 'narrow', 'error', 'speech', 'transcript', 'panels']
p.add_argument('--case', required=True, choices=CASES)
p.add_argument('--update', action='store_true', help='transcript: rewrite the expected file')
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


def run(name, script, ms, sources=None, geometry=GEOMETRY, **extra):
    out = root / name
    out.mkdir(exist_ok=True)
    home = out / ('home-' + uuid.uuid4().hex)
    home.mkdir()
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=ms, WAM_TEST_WINDOW_SCRIPT=','.join(script),
                              WAM_TEST_GEOMETRY=geometry, QT_QPA_PLATFORM='cocoa', **extra)
    rc, log = wam_launch.run(a.app.resolve(), [media] if sources is None else sources, env,
                             out / 'stderr.log', ms / 1000 + 30)
    assert rc == 0, (rc, str(out), log[-2000:])
    return wam_launch.records(log), out


def of(records, kind):
    return [r for r in records if r.get('record') == kind]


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
    # The rules every window must satisfy (tests/support/wam_accessibility.py).
    for tree, label in ((held, 'held'), (sheet, 'quick edit'), (speed_panel, 'speed panel')):
        for problem in window_problems(tree, label):
            check(False, problem)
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
    check(sum(1 for n in sheet if n['role'] == 'RadioButton' and n['checked']) >= 2,
          'the selected export speed and format are reported as checked')
    check(mute_after and mute_after['checked'], f'mute after press {mute_after}')
    # Every visible command is reachable: in the window, or in the menu bar.
    commands = of(records, 'test_commands')[0]['commands']
    menu_texts = [re.sub(r'^\[[ x]\] ', '', i).replace(' (disabled)', '')
                  for m in of(records, 'test_menu') for i in m['items']]
    names = {n['name'] for n in held}
    for c in commands:
        # Offered only for a file with chapters.
        if not c['text'] or (c['text'] == 'Loop This Chapter' and not c['enabled']):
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
    check('Show in Finder' in order, 'Tab reaches Show in Finder in the titlebar')
    check(len(set(order)) < len(order), 'Tab order wraps instead of trapping or running off')
    check(back['name'] == order[-2] if len(order) > 1 else False, f'Shift-Tab goes back: {back["name"]} vs {order[-2:]}')
    check(escaped['objectName'] == 'videoStage', f'Escape in the transport returns to the picture: {escaped}')
    check(sheet_from['name'] == 'Quick Edit', f'focus on Quick Edit button: {sheet_from}')
    check(by_name(sheet, 'Close Quick Edit') is not None, 'sheet exposes its close button')
    check(by_name(sheet, 'Generate Captions') is not None,
          'below-the-fold Quick Edit sections stay in the tree (Captions)')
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
def contrast_case():
    arms = [('default', ''), ('dark', ''), ('increase_contrast', 'increaseContrast'),
            ('reduce_transparency', 'reduceTransparency,reduceMotion')]
    for arm, display in arms:
        # Half of the 30 s clip, for a played and an unplayed part to compare.
        script = ['axon@1500', 'controls:0:1@300', 'pause:0@100', 'gototime:0:15@100', 'menuclick:Preferences@200']
        if arm == 'dark':
            # Appearance is an app setting and a fresh home starts on Light;
            # switch it the way a VoiceOver user would, in Preferences.
            script += ['axaction:Preferences:Press:Use dark appearance@800']
        script += ['axtree:Preferences@800', f'prefsgrab:{root / arm}-prefs.png@50', 'press:Preferences:Escape@200',
                   'controls:0:1@600', 'axtree:0@600', 'layout:0@50', 'report@50', f'grab:0:{root / arm}.png@100',
                   'edit:0@200', 'controls:0:1@100', 'axtree:0@900', f'grab:0:{root / arm}-sheet.png@100']
        extra = {'WAM_TEST_ACCESSIBILITY_DISPLAY': display} if display else {}
        records, _ = run('contrast-' + arm, script, 17000, **extra)
        check(all(r['offered'] for r in of(records, 'test_axaction')), f'{arm}: accessibility actions not taken')
        window = of(records, 'test_window')[0]
        gw, gh, gx, gy = map(int, re.match(r'(\d+)x(\d+)\+(-?\d+)\+(-?\d+)', window['geom']).groups())
        # The window zoom reads Reduce Motion through the same seam.
        check(window['zoomms'] == (0 if 'reduceMotion' in display else 240),
              f'{arm}: window zoom takes {window["zoomms"]} ms')
        prefs = of(records, 'test_axtree')[0]
        w, h, rows = read_png(root / f'{arm}-prefs.png')
        px, py, pw, _ = prefs['geom']
        spin = by_name(prefs['nodes'], 'Custom seek step in seconds')['rect']
        for sign, x in (('-', spin[0]), ('+', spin[0] + spin[2] - spin[3])):
            # The square at each end of the field: the button and its sign.
            box = [int(v * w / pw) for v in (x - px, spin[1] - py, x - px + spin[3], spin[1] - py + spin[3])]
            ratio = region_contrast(rows, box, (0, 0, 0))
            check(ratio >= 3, f'{arm}: the {sign} of the Preferences stepper is {ratio:.2f}:1 on its button (< 3:1)')
        line = next(r for r in of(records, 'test_layout') if r['name'] == 'timeline')
        w, h, rows = read_png(root / f'{arm}.png')
        at = [rows[int((line['y'] + line['h'] / 2) * w / gw)][int((line['x'] + line['w'] * part) * w / gw)]
              for part in (0.25, 0.75)]
        ratio = contrast(*(luminance([c * alpha / 255 for c in rgb]) for *rgb, alpha in at))
        print(arm, f'timeline, played against unplayed over black video: {ratio:.2f}:1', flush=True)
        check(ratio >= 3, f'{arm}: the played part of the timeline is {ratio:.2f}:1 against the rest (< 3:1)')
        for tree, image in zip(of(records, 'test_axtree')[1:], (f'{arm}.png', f'{arm}-sheet.png')):
            w, h, rows = read_png(root / image)
            scale = w / gw
            # Wholly inside the window: scrolled-away panel content is kept
            # in the tree on purpose and has nothing on screen to measure.
            regions = [(n['name'] or n['role'], n['rect'], 3.0) for n in interactive(tree['nodes'])
                       if n['role'] in ('Button', 'CheckBox', 'RadioButton')
                       and gx <= n['rect'][0] and n['rect'][0] + n['rect'][2] <= gx + gw
                       and gy <= n['rect'][1] and n['rect'][1] + n['rect'][3] <= gy + gh - 20]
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


def captions_case():
    """A system caption style with "allow video to override" off reaches the
    text subtitle renderer: yellow on an opaque black box, half again as big;
    half transparent white stays white, and nothing dark shows through it."""
    cue = root / 'cue.srt'
    cue.write_text('1\n00:00:00,000 --> 00:00:29,000\nCaption style check\n')
    sizes = {}
    for arm, style in (('plain', ''), ('styled', 'color=#ffffff00,background=#ff000000,scale=1.5'),
                       ('translucent', 'color=#80ffffff')):
        extra = {'WAM_TEST_CAPTION_APPEARANCE': style} if style else {}
        records, _ = run('captions-' + arm, [f'subsload:0:{cue}@1500', 'pause:0@400', 'layout:0@600',
                                             'report@50', f'grab:0:{root / ("captions-" + arm)}.png@100'], 5000, **extra)
        layer = next(r for r in of(records, 'test_layout') if r['name'] == 'subtitleLayer')
        sizes[arm] = layer['h']
        if arm != 'plain':
            gw = int(of(records, 'test_window')[0]['geom'].split('x')[0])
            w, _, rows = read_png(root / f'captions-{arm}.png')
            scale = w / gw
            pixels = [rows[y][x] for y in range(int(layer['y'] * scale), int((layer['y'] + layer['h']) * scale))
                      for x in range(int(layer['x'] * scale), int((layer['x'] + layer['w']) * scale))]
        if arm == 'translucent':
            letters = [max(r, g, b) for r, g, b, al in pixels if al > 100]
            dark = sum(1 for value in letters if value < 230)
            check(len(letters) > 200 and not dark, f'the edge shows through translucent letters ({dark} of {len(letters)} pixels)')
        if arm == 'styled':
            yellow = sum(1 for r, g, b, al in pixels if r > 200 and g > 200 and b < 80 and al > 200)
            box = sum(1 for r, g, b, al in pixels if r < 20 and g < 20 and b < 20 and al > 240)
            check(yellow > 50, f'caption foreground colour not applied ({yellow} yellow pixels)')
            check(box > 500, f'caption background not applied ({box} black pixels)')
    check(sizes['styled'] > sizes['plain'] * 1.3, f'caption size not applied: {sizes}')

    # "Prefer closed captions and SDH": an SDH-labelled embedded track comes
    # on by itself; without the preference the same file opens with none.
    sdh = root / 'sdh.mkv'
    if not sdh.exists():
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-i', str(cue), '-map', '0:v', '-map', '1:s',
                        '-c:v', 'copy', '-c:s', 'srt', '-metadata:s:s:0', 'title=English SDH',
                        '-metadata:s:s:0', 'language=eng', str(sdh)], check=True, timeout=60)
    for arm, style in (('sdh-preferred', 'alwaysOn=1'), ('sdh-default', '')):
        extra = {'WAM_TEST_CAPTION_APPEARANCE': style} if style else {}
        records, _ = run('captions-' + arm, ['report@3000'], 4500, sources=[sdh], **extra)
        subs = of(records, 'test_subtitles')[0]
        print(arm, 'tracks', subs['count'], 'active', subs['active'], 'visible', subs['visible'], flush=True)
        check(subs['count'] >= 1, f'{arm}: the SDH track is listed')
        check(bool(subs['visible']) == (arm == 'sdh-preferred'),
              f'{arm}: captions {"on" if subs["visible"] else "off"} at open')


# ---------------------------------------------------------------------------
# Every window the app shows, by title prefix ("0" is the first player
# window) and the script steps that bring it up. A window another branch
# adds joins with one row; docs/ACCESSIBILITY.md lists what it must satisfy.
WINDOWS = [
    ('0', ['controls:0:1@300']),
    ('Preferences', ['menuclick:Preferences@300']),
]
# Tab presses per window: more than any of them has controls.
TABS = 30


def windows_case():
    script = ['axon@1500']
    for target, opener in WINDOWS:
        script += opener + [f'axtree:{target}@800', f'focusreport:{target}@100']
        script += [f'press:{target}:Tab@120', f'focusreport:{target}@60'] * TABS
        script += [f'press:{target}:Escape@200', f'axtree:{target}@400']
    records, _ = run('windows', script, 4000 + (180 * TABS + 1700) * len(WINDOWS), WAM_TEST_FULL_KEYBOARD_ACCESS=1)
    trees = {t['target']: t for t in of(records, 'test_axtree')}
    focus = of(records, 'test_focus')
    for i, (target, _) in enumerate(WINDOWS):
        tree = trees.get(target)
        check(tree is not None, f'{target}: no tree')
        if tree is None:
            continue
        nodes = tree['nodes']
        print(target, len(nodes), 'nodes,', len(interactive(nodes)), 'interactive', flush=True)
        for problem in window_problems(nodes, target):
            check(False, problem)
        walk = focus[i * (TABS + 1):(i + 1) * (TABS + 1)]
        reached = {f['name'] for f in walk}
        focusable = {n['name'] for n in interactive(nodes) if n.get('focusable') and n['role'] != 'ScrollBar'}
        missing = focusable - reached - {'Pause', 'Play'}
        check(not missing, f'{target}: Tab never reached {sorted(missing)}')
    prefs = trees.get('Preferences')
    if prefs:
        groups = [n['name'] for n in prefs['nodes'] if n['role'] == 'Grouping']
        check(len(groups) >= 6 and all(groups), f'Preferences sections are named groups: {groups}')
        check(groups[:2] == ['Appearance', 'When a video ends'], f'what people look for comes first: {groups}')
        check(sum(1 for n in prefs['nodes'] if n['role'] == 'Heading') >= 6, 'Preferences section headers are headings')
        check(by_name(prefs['nodes'], 'Speak subtitles with VoiceOver') is not None, 'speak-subtitles toggle')
    # Escape closed Preferences: the second dump of it found no window.
    check(sum(1 for t in of(records, 'test_axtree') if t['target'] == 'Preferences') == 1,
          'Escape closes Preferences')


def panels_case():
    clips = root / 'queue-clips'
    clips.mkdir(exist_ok=True)
    first = clips / 'first.mp4'
    meta = root / 'chapters.ffmeta'
    meta.write_text(';FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1\nSTART=0\nEND=8\ntitle=Opening\n'
                    '[CHAPTER]\nTIMEBASE=1/1\nSTART=8\nEND=30\ntitle=Finale\n')
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-i', str(meta), '-f', 'lavfi',
                    '-i', 'anullsrc=r=48000:cl=stereo', '-map', '0:v', '-map', '2:a', '-map', '2:a',
                    '-map_chapters', '1', '-c:v', 'copy', '-c:a', 'aac', '-metadata:s:a:1', 'language=fra',
                    '-t', '30', str(first)], check=True, timeout=60)
    second = clips / 'second.mp4'
    if not second.exists():
        second.hardlink_to(first)
    script = ['axon@1500', 'pause:0@100', 'controls:0:1@50',
              'axaction:0:SetFocus:Quick Edit@300', 'action:0:goToTime@100', 'axtree:0@300',
              'press:0:Tab@80', 'focusreport:0@60', 'press:0:Tab@80', 'focusreport:0@60',
              'press:0:Tab@80', 'focusreport:0@60', 'gototime:0:bad@100', 'press:0:Escape@100', 'focusreport:0@100',
              'action:0:queuePanel@100', 'axtree:0@400', 'press:0:Down@100', 'queuepanel:0@100',
              'axaction:0:Press:Close Queue@100', 'focusreport:0@200',
              'action:0:mediaInfo@100', 'axtree:0@300', 'focusreport:0@100', 'press:0:Tab@80', 'focusreport:0@60',
              'press:0:Tab@80', 'focusreport:0@60', 'press:0:Backtab@80', 'focusreport:0@60',
              # Go to Time over Media Info: Escape goes back to the report.
              'press:0:Backtab@80', 'action:0:goToTime@100', 'focusreport:0@200', 'press:0:Escape@100', 'focusreport:0@200',
              'press:0:Escape@100',
              'focusreport:0@200', 'action:0:nextChapter@100', 'await:0:settled@1', 'action:0:setLoopPoint@500',
              'action:0:loopChapter@200', 'report@100', 'axaction:0:Decrease:Loop end@100', 'report@100',
              'action:0:rotateRight@200', 'action:0:flipHorizontal@200', 'axtree:0@400', 'menu@100',
              'action:0:copyScreenshot@200', 'action:0:nextAudioTrack@400', 'await:0:activeAudioTrack=1@1',
              'await:0:settled@1', 'menu@500', 'quit@1']
    records, _ = run('panels', script, 240000, sources=[first], WAM_TEST_FULL_KEYBOARD_ACCESS=1,
                     WAM_TEST_ACCESSIBILITY_DISPLAY='reduceMotion,increaseContrast')
    time, queue, info, playback = [t['nodes'] for t in of(records, 'test_axtree')]
    for nodes, label in ((time, 'Go to Time'), (queue, 'Queue'), (info, 'Media Info')):
        for problem in window_problems(nodes, label):
            check(False, problem)
    field = by_name(time, 'Time to go to')
    check(field and field['role'] == 'EditableText' and field['focused'] and re.fullmatch(r'\d+:\d\d', field.get('value', '')),
          'time field takes focus with the current position')
    check(by_name(queue, 'Queue') and by_name(queue, 'Queue')['role'] == 'Grouping', 'named queue group')
    check(by_name(queue, 'Paused: first.mp4') and by_name(queue, 'second.mp4'), 'the loaded entry says it is paused')
    check(by_name(queue, 'Remove second.mp4') is not None, 'unselected queue entry exposes Remove')
    check(of(records, 'test_queuepanel')[0]['selected'] == 1, 'Down selects the second entry')
    report = by_name(info, 'Media details')
    check(report and report['role'] == 'EditableText' and report['focused'] and report.get('readOnly')
          and 'first.mp4' in report.get('value', ''), 'report is focused and exposes the file details as text')
    focus = [f['name'] for f in of(records, 'test_focus')]
    check(focus == ['Cancel', 'Go to this time', 'Time to go to', 'Quick Edit', 'Quick Edit', 'Media details',
                    'Copy media info', 'Close Media Info', 'Copy media info', 'Time to go to', 'Media details',
                    'Quick Edit'], f'panel focus: {focus}')
    slider = by_name(playback, 'Playback position')
    check(slider and 'Finale' in slider['description'] and 'Loop start' in slider['description'],
          'scrubber describes the current chapter and loop')
    # Both ends of the loop are sliders that say their time and can be stepped.
    for problem in window_problems(playback, 'Player with a loop'):
        check(False, problem)
    ends = [by_name(playback, name) for name in ('Loop start', 'Loop end')]
    check(all(e and e['role'] == 'Slider' and re.fullmatch(r'\d+:\d\d\.\d', e.get('valueText', '')) for e in ends),
          f'loop ends: {ends}')
    before, after = [r['b'] for r in of(records, 'test_abloop')][:2]
    check(abs(before - after - 0.1) < 1e-3, f'Decrease moves the loop end back a tenth: {before} -> {after}')
    video = by_name(playback, 'Video')
    check(video and '90°' in video['description'] and 'horizontal' in video['description'],
          'picture describes current rotation and flip')
    said = [r['message'] for r in of(records, 'test_ax_announcement')]
    for phrase in ('Not a time', 'Chapter 2: Finale', 'Loop start', '90°', 'Screenshot copied', 'Audio:'):
        check(any(phrase in line for line in said), f'{phrase!r} absent from announcements: {said}')
    menus = {m['title']: m['items'] for m in of(records, 'test_menu')}
    audio = [[i for i in m['items'] if i.startswith('[x] ')] for m in of(records, 'test_menu')
             if m['title'] == 'Audio']
    check(len(audio) == 2 and all(len(items) == 1 for items in audio) and audio[0] != audio[1],
          f'one selected audio track before and after switching: {audio}')
    check('[x] Finale' in menus['Playback > Chapters'] and '[x] Flip Horizontal' in menus['View'],
          'native chapter and transform menu marks follow the player')
    check(any(s.startswith('[x] System Default') for s in menus['Audio > Output Device']),
          'output menu exposes the selected device')
    check({'Save Screenshot', 'Copy Screenshot'} <= set(menus['File']), 'both screenshot commands reachable')


def narrow_case():
    script = ['axon@1500', 'controls:0:1@300', 'layout:0@300', 'axtree:0@100', 'axaction:0:Press:More@100', 'axtree:0@500',
              'axaction:0:Press:Theater Dim@100', 'report@400',
              'axaction:0:SetFocus:More@200', 'press:0:Space@100', 'focusreport:0@400',
              'press:0:Escape@100', 'focusreport:0@400']
    records, _ = run('narrow', script, 7000, geometry='460x259+2400+1000', WAM_TEST_FULL_KEYBOARD_ACCESS=1)
    closed, opened = (t['nodes'] for t in of(records, 'test_axtree')[:2])
    names = {n['name'] for n in closed}
    check('Playback speed 1×' not in names and 'More' in names, 'narrow bar drops the speed button for More')
    items = [n['name'] for n in opened if n['role'] in ('MenuItem', 'CheckBox')]
    print('More menu:', items)
    for wanted in ('Speed 1×', 'Subtitles', 'Vivid Boost', 'Theater Dim'):
        check(any(i.startswith(wanted) for i in items), f'More menu offers {wanted!r}: {items}')
    for problem in window_problems(opened, 'narrow + More'):
        check(False, problem)
    check(of(records, 'test_window')[0]['theater'] == 1, 'Theater Dim from the More menu works')
    play, utility = (next(r for r in of(records, 'test_layout') if r['name'] == n) for n in ('playCluster', 'utilityCluster'))
    check(play['x'] + play['w'] + 4 <= utility['x'], f'More fits without overlapping the play cluster: {play} {utility}')
    focus = of(records, 'test_focus')
    check(focus[0]['role'] in ('PopupMenu', 'MenuItem'), f'Space on More moves focus into its menu: {focus[0]}')
    check(focus[1]['name'] == 'More', f'Escape returns focus to More: {focus[1]}')

    # Quick Edit takes the bar's place, so it carries the timeline. Driven by
    # keyboard: the faded bar stays in the tree and answers to the same names.
    records, _ = run('narrow-sheet', ['axon@1000', 'pause:0@500', 'edit:0@100', 'axaction:0:SetFocus:Close Quick Edit@600',
                                      'press:0:Tab@100', 'focusreport:0@50', 'press:0:Tab@50', 'focusreport:0@50', 'report@50',
                                      'press:0:Right@50', 'press:0:Backtab@700', 'press:0:Space@50', 'report@900', 'axtree:0@1'],
                     6500, geometry='460x259+2400+1000', WAM_TEST_FULL_KEYBOARD_ACCESS=1)
    focus = of(records, 'test_focus')
    check(focus[0]['name'] == 'Play' and focus[1]['objectName'] == 'sheetTimeline',
          f'narrow Quick Edit carries Play and the timeline: {focus}')
    before, after = of(records, 'test_window')
    check(after['pos'] > before['pos'] + 4.5 and before['paused'] and after['playing'],
          f'the sheet seeks and plays: {before["pos"]} {after["pos"]}')
    for problem in window_problems(of(records, 'test_axtree')[0]['nodes'], 'narrow + Quick Edit'):
        check(False, problem)


def error_case():
    garbage = root / 'garbage.mp4'
    garbage.write_bytes(b'not a media container\x00' * 100)
    script = ['axon@1', 'axtree:0@3500', 'focusreport:0@50', 'press:0:Escape@200', 'axtree:0@500']
    records, _ = run('error', script, 7000, sources=[garbage])
    shown, closed = (t['nodes'] for t in of(records, 'test_axtree')[:2])
    dialog = next((n for n in shown if n['role'] == 'Dialog'), None)
    message = next((n for n in shown if n['role'] == 'StaticText' and n['name'] == 'Unrecognized file format.'), None)
    check(dialog is not None and message is not None and message['container'].startswith('/' + dialog['name']),
          f'error dialog and its message: {dialog} {message}')
    check(dialog and dialog['name'] == 'Could not open “garbage.mp4”', f'the dialog names the file: {dialog}')
    check(by_name(shown, 'OK') is not None, 'error dialog OK button')
    check(by_name(shown, 'Open Another File…') is not None, 'error dialog offers another file')
    focus = of(records, 'test_focus')[0]
    check(focus['name'] == 'OK', f'the keyboard starts on OK: {focus}')
    spoken_now = [r for r in of(records, 'test_ax_announcement') if r['assertive']]
    check(spoken_now and message and spoken_now[0]['message'] == dialog['name'] + '. ' + message['name'],
          f'the message is announced assertively: {spoken_now}')
    check(not any(n['role'] == 'Dialog' for n in closed), 'Escape dismisses the error dialog')


def speech_case():
    cues = root / 'lines.srt'
    cues.write_text(''.join(f'{i}\n00:00:{i - 1:02d},000 --> 00:00:{i - 1:02d},900\nLine {i}\n\n' for i in range(1, 30)))
    for arm, extra in (('on', {}), ('off', {})):
        script = ['axon@800', f'subsload:0:{cues}@200', 'play:0@100', 'report@4500', 'skip:0:8@0', 'report@50', 'report@3500']
        if arm == 'off':
            # Through the real control: Preferences, as a VoiceOver user would.
            script = ['axon@800', 'menuclick:Preferences@200',
                      'axaction:Preferences:Press:Speak subtitles with VoiceOver@600'] + script[1:]
        records, _ = run('speech-' + arm, script, 11000, **extra)
        said = [r['message'] for r in of(records, 'test_ax_announcement') if r['message'].startswith('Line ')]
        print(arm, 'spoken:', said, flush=True)
        if arm == 'off':
            check(not said, f'nothing is spoken with the preference off: {said}')
            continue
        before, after = of(records, 'test_window')[0], of(records, 'test_window')[1]
        check(len([m for m in said if int(m.split()[1]) <= int(before['pos']) + 1]) >= 3,
              f'lines are spoken as they arrive: {said}')
        landed = int(after['pos']) + 1  # the cue showing when the seek lands
        check(f'Line {landed}' not in said, f'the line a seek lands on ({landed}) is not read out: {said}')
        check(f'Line {landed + 2}' in said, f'speech resumes after the seek: {said}')
        check(len(said) == len(set(said)), f'no line is spoken twice: {said}')


TRANSCRIPT = Path(__file__).resolve().parent / 'accessibility' / 'main_window.transcript'
# Positions move with time and the machine; everything else is a label.
MASK = ((r'^\d+:\d\d of', '<position> of'),)


def transcript_case():
    cue = root / 'still.srt'
    cue.write_text('1\n00:00:00,000 --> 00:00:29,500\nA line of dialogue\n')
    script = ['axon@1500', 'pause:0@100', 'controls:0:1@300', 'axtree:0@500',
              f'subsload:0:{cue}@200', 'play:0@100', 'controls:0:1@300', 'axtree:0@800',
              'pause:0@100', 'edit:0@200', 'controls:0:1@100', 'axtree:0@900']
    # What can be translated depends on the macOS version; the fake is the same.
    records, _ = run('transcript', script, 8000, WAM_TEST_TRANSLATOR='fake')
    states = ['idle (paused)', 'playing with captions', 'Quick Edit open']
    lines = []
    for state, tree in zip(states, of(records, 'test_axtree')):
        lines += [f'== {state}'] + transcript(tree['nodes'], MASK) + ['']
    text = '\n'.join(lines)
    if a.update:
        TRANSCRIPT.parent.mkdir(exist_ok=True)
        TRANSCRIPT.write_text(text)
        print('wrote', TRANSCRIPT)
        return
    expected = TRANSCRIPT.read_text() if TRANSCRIPT.exists() else ''
    if text != expected:
        import difflib
        diff = '\n'.join(difflib.unified_diff(expected.splitlines(), text.splitlines(),
                                               'expected', 'spoken', lineterm=''))
        (root / 'transcript.diff').write_text(diff)
        print(diff)
        check(False, f'the spoken transcript changed (rerun with --update if intended): {root / "transcript.diff"}')


{name: globals()[name + '_case'] for name in CASES}[a.case]()
if failures:
    print(f'{len(failures)} accessibility failure(s); evidence in {root}')
    sys.exit(1)
print('ok; evidence in', root)
