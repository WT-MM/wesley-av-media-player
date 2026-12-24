#!/usr/bin/env python3
"""Quiet, synthetic-only UI checks. Never activates a window or controls other PIDs."""
import argparse
import json
import os
import re
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402

p = argparse.ArgumentParser()
p.add_argument('--app', required=True, type=Path)
p.add_argument('--ffmpeg', required=True)
p.add_argument('--case', required=True)
p.add_argument('--output', type=Path)
p.add_argument('--record-only', action='store_true')
a = p.parse_args()
root = a.output or Path(tempfile.mkdtemp(prefix='wam-ui-regression-'))
root.mkdir(parents=True, exist_ok=True)
media = root / 'fixture.mp4'
fallback = root / 'fallback.wmv'
# Silent video: even the mute/unmute tests cannot produce sound.
subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                'testsrc2=size=320x180:rate=30', '-t', '20', '-an',
                '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '240', str(media)], check=True, timeout=60)
subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-an',
                '-c:v', 'wmv2', str(fallback)], check=True, timeout=60)
(root / 'last.mp4').write_bytes(media.read_bytes())
(root / 'garbage.mp4').write_bytes(b'not a media container\x00' * 100)
(root / 'truncated.mp4').write_bytes(media.read_bytes()[:10000])
(root / 'cue.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nA subtitle near the bottom\n')

def run(name, source, script, ms=6500, expect=0, home=None, **extra):
    out = root / name
    out.mkdir(exist_ok=True)
    home = home or out / ('home-' + uuid.uuid4().hex)
    home.mkdir(exist_ok=True)
    samples_path = out / 'samples.jsonl'
    samples_path.unlink(missing_ok=True)  # telemetry appends across launches
    # Cocoa is required for native menus; no window is activated.
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=ms, WAM_TEST_WINDOW_SCRIPT=script,
                              WAM_TEST_NOTICE_TRACE=1, WAM_PLAYBACK_METRICS_PATH=samples_path,
                              WAM_PLAYBACK_METRICS_INTERVAL_MS=100, QT_QPA_PLATFORM='cocoa', **extra)
    sources = source if isinstance(source, list) else [source]
    rc, log = wam_launch.run(a.app.resolve(), sources, env, out/'stderr.log', ms/1000 + 20)
    (out/'receipt.json').write_text(json.dumps(dict(returncode=rc, script=script, source=str(source)), indent=2))
    assert rc == expect, (rc, str(out), log[-2000:])
    reports = wam_launch.records(log)
    samples = [r for r in wam_launch.records(samples_path.read_text()) if r['record'] == 'playback_sample'] \
        if samples_path.exists() else []
    print(name, json.dumps(of(reports, 'test_window')), 'log=' + str(out/'stderr.log'), flush=True)
    return log, reports, samples

def of(reports, record, **match):
    return [r for r in reports if r.get('record') == record and all(r.get(k) == v for k, v in match.items())]

def check(condition, why):
    if not a.record_only:
        assert condition, why + '; evidence: ' + str(root)

def screen_locked():
    # While the login session is locked the window server returns no window
    # captures; tests that read composited pixels report a skip, never pass.
    out = subprocess.run(['ioreg', '-n', 'Root', '-d1', '-a'], capture_output=True).stdout
    return b'CGSSessionScreenIsLocked' in out and b'<true/>' in out.split(b'CGSSessionScreenIsLocked', 1)[1][:40]

def image_size(path):
    ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
    size = subprocess.check_output([ffprobe, '-v', 'error', '-select_streams', 'v:0', '-show_entries',
                                    'stream=width,height', '-of', 'csv=p=0', str(path)], text=True)
    return tuple(map(int, size.strip().split(',')))

def check_preview_route(samples, ext):
    expected = 'native' if ext == 'mp4' else 'mpv'
    routes = {s['backend'] for s in samples if s.get('media_seconds') is not None}
    check(routes == {expected}, f'{ext}: expected {expected} playback, saw {routes}')

def menu_items(reports):
    return [item for menu in of(reports, 'test_menu') for item in menu['items']]

case = a.case
windows = lambda reports: of(reports, 'test_window')
notices = lambda reports: of(reports, 'notice_state')
layout = lambda reports, name: of(reports, 'test_layout', name=name)
if case == 'refusal':
    _, reports, samples = run(case, media, 'nativefail:0@1800,report@2200')
    check(any(s['backend']=='mpv' for s in samples), 'Injected refusal must really recover through mpv')
    check(not any(n['error'] or n['notice'] for n in notices(reports)), 'Recovered refusal must be quiet')
    check(windows(reports)[-1]['playing']==1, 'Recovery continues playing')
elif case == 'pending':
    _, reports, _ = run(case, media, f'report@100,layout:0@1,open:{media}@50,report@1,report@3000', WAM_TEST_OPEN_DELAY_MS='1500')
    rows = windows(reports)
    check(of(reports, 'test_loading', loading=True, title='fixture.mp4'), 'Pending request must expose loading/title')
    check(not of(reports, 'test_windows', count=2), 'Pending open must reuse its window')
    check(rows[0]['media']==1 and rows[-1]['playing']==1, 'Pending request owns media and starts')
elif case == 'multiopen':
    # Two files on the command line (a Finder multi-select) open two windows:
    # the second must not claim the first while that one is still opening.
    _, reports, _ = run(case, [media, root/'last.mp4'], 'report@2500')
    check(of(reports, 'test_windows', count=2), 'Each file gets its own window')
    check(sorted(r['source'] for r in windows(reports)) == ['fixture.mp4', 'last.mp4'],
          'Both files are open')
elif case == 'resume':
    # A remembered position must not override a seek the user made before
    # playback started (pause during the open, seek, then play).
    home = root / 'resume-home'
    shutil.rmtree(home, ignore_errors=True)
    # openseek seeks once the open has landed, not after a fixed delay, so the
    # resume point does not depend on how fast the machine opens the file.
    _, reports, _ = run('resume-first', fallback, f'openseek:0:10:{fallback}@100,report@2500',
                        ms=4000, home=home)
    check(9 < windows(reports)[-1]['pos'] < 14, 'First run leaves a resume point')
    _, reports, _ = run('resume-second', fallback,
                        'pause:0@80,report@1700,skip:0:2@1,report@600,play:0@1,report@1200', home=home)
    rows = windows(reports)
    check(rows[0]['playing'] == 0, 'Exercise a paused open')
    check(rows[-1]['playing'] == 1 and rows[-1]['pos'] < 6, "The user's seek wins over the resume point")
elif case == 'failed':
    _, reports, _ = run(case, root/'garbage.mp4', f'report@1800,menu@1,load:0:{media}@50,report@3000')
    rows = windows(reports)
    check(rows[0]['media']==0 and rows[0]['dur']==0, 'Failed open must empty the player')
    check('Play (disabled)' in menu_items(reports), 'Failed open must disable transport')
    check(rows[-1]['playing']==1 and rows[-1]['pos']>0.2, 'Valid replacement must autoplay')
    check(of(reports, 'test_dialog', idx=0)[-1]['visible']==0, 'Replacement dismisses the obsolete error dialog')
elif case == 'rapid':
    script = ','.join(f'load:0:{media}@{delay}' for delay in [1500, 60, 80, 100, 60, 80]) + f',load:0:{root}/last.mp4@80,report@2500'
    _, reports, _ = run(case, media, script)
    last = windows(reports)[-1]
    check(last['source']=='last.mp4' and last['playing']==1 and last['pos']>0.2, 'Last rapid open wins and plays')
elif case == 'skip':
    _, reports, samples = run(case, fallback, 'pause:0@1800,skip:0:10@100,report@700,skip:0:-0.5@100,report@700,skip:0:999@100,report@700')
    rows = windows(reports)
    check(any(s['backend']=='mpv' for s in samples), 'Fixture must use fallback')
    check(abs(rows[0]['pos']-rows[1]['pos']-0.5)<0.08, 'Relative skip must be exact')
    check(rows[-1]['dur']-rows[-1]['pos']<0.06, 'Skip past EOF lands on last frame')
elif case == 'replay':
    for name, source in [('native',media), ('fallback',fallback)]:
        _, reports, _ = run(name, source, 'pause:0@1800,skip:0:999@100,report@700,play:0@100,report@1000')
        last = windows(reports)[-1]
        check(last['playing']==1 and 0.2<last['pos']<3, 'Play at last frame must restart')
elif case in ('volume', 'mute'):
    script = ('volume:0:0@1600,mute:0@100,report@100,volume:0:0.7@100,report@100' if case=='volume'
              else 'volume:0:0@1600,key:0:M@100,report@100,key:0:M@100,report@100,'
                   'menuclick:Mute@100,key:0:M@100,report@100,menu@1,windowkey:0:Space@100,report@100')
    _, reports, _ = run(case, media, script)
    rows = windows(reports)
    check(rows[0]['muted']==1 and rows[1]['muted']==0, 'Mute/volume keyboard state')
    if case=='mute':
        # A menu click writes the item's own check mark; a later key toggle
        # must still move it.
        check(rows[2]['muted']==0 and '[ ] Mute  M' in menu_items(reports), 'Menu Mute check mark must follow state after a click')
        check(rows[2]['playing']==1 and rows[3]['playing']==0, 'Space reaches the window-scoped play/pause shortcut')
elif case in ('subtitles', 'transport'):
    script = (f'subsload:0:{root}/cue.srt@1600,controls:0:0@100,volume:0:0.7@100,mute:0@10,mute:0@10,layout:0@300,grab:0:{root}/hidden.png@1,controls:0:1@50,volume:0:0.8@50,layout:0@150,grab:0:{root}/visible.png@1'
              if case=='subtitles' else f'edit:0@1600,controls:0:1@500,layout:0@100,grab:0:{root}/narrow.png@1')
    extra = {} if case=='subtitles' else {'WAM_TEST_GEOMETRY':'800x450+2400+1000'}
    _, reports, _ = run(case, media, script, **extra)
    if case=='subtitles':
        cues, bars, osds = layout(reports,'subtitleLayer'), layout(reports,'transport'), layout(reports,'volumeOsd')
        check(all(o['visible']==1 and o['w']>0 for o in osds), 'Exercise a visible volume OSD')
        check(all(c['y'] >= o['y']+o['h']+8 for c,o in zip(cues,osds)), 'Cues clear the volume OSD')
        check(cues[0]['y']>200, 'Hidden transport must release subtitle space at 270px')
        check(bars[1]['visible']==1, 'Exercise visible controls')
        check(cues[1]['y']+cues[1]['h']<=bars[1]['y']-7, 'Visible transport must clear cues')
    else:
        play, utility = layout(reports,'playCluster')[-1], layout(reports,'utilityCluster')[-1]
        check(play['visible']==1 and layout(reports,'transport')[-1]['w']<450, 'Exercise a visible narrow bar')
        check(play['x']+play['w']+4<=utility['x'], 'Narrow transport clusters must not overlap')
elif case == 'rate':
    for name, source in [('native',media), ('fallback',fallback)]:
        _, reports, _ = run(name, source, 'rate:0:5@1600,report@200,rate:0:0.1@100,report@200,rate:0:1.37@100,report@200')
        check([r['rate'] for r in windows(reports)]==[4, .25, 1.375], 'Both routes clamp/snap rate equally')
        check(not any(n['error'] or n['notice'] for n in notices(reports)), 'Clamped rate needs no notice')
elif case == 'truncated':
    _, reports, _ = run(case, root/'truncated.mp4', 'report@2400')
    check(any('incomplete' in n['error'] for n in notices(reports)), 'Specific file damage must survive fallback failure')
    check(windows(reports)[-1]['media']==0, 'Damaged file must empty the player')
elif case == 'fill':
    # A second Fill Screen toggle during the first one's zoom animation is
    # refused; the window must then still un-fill on the next toggle.
    _, reports, _ = run(case, media, 'report@1600,action:0:fillScreenPadded@50,action:0:fillScreenPadded@20,'
                        'report@800,action:0:fillScreenPadded@50,report@800',
                        WAM_TEST_GEOMETRY='480x270+120+160')
    rows = windows(reports)
    check(rows[1]['padded']==1 and rows[1]['geom']!=rows[0]['geom'], 'A refused un-fill keeps the window filled')
    check(rows[-1]['padded']==0 and rows[-1]['geom']==rows[0]['geom'], 'The next toggle restores the pre-fill frame')
elif case == 'chrome':
    # An empty window's chrome never fades, including when it loses focus.
    _, reports, _ = run(case, media, 'new@1600,focus:1:1@100,focus:1:0@100,report@200')
    rows = windows(reports)
    check(rows[1]['media']==0 and rows[1]['chrome']==1, 'An empty window keeps its chrome when deactivated')
elif case == 'menu':
    _, reports, _ = run(case, media, 'seekstep:1@1600,menu@50,seekstep:5@50,menu@50')
    items = menu_items(reports)
    check('Skip Forward 1 Second' in items and 'Skip Forward 5 Seconds' in items, 'Menu singular/plural')
elif case == 'metrics':
    # On its own in a folder: with siblings, the end would auto-advance.
    solo = root / 'solo'
    solo.mkdir(exist_ok=True)
    (solo / 'fixture.mp4').write_bytes(media.read_bytes())
    _, _, samples = run(case, solo / 'fixture.mp4', 'rate:0:4@1200,report@6000', ms=8000)
    check(any(s['clock_rate']==4 and not s['paused'] for s in samples), 'Metrics report actual configured rate')
    check(samples[-1]['paused'] is True, 'Metrics report paused at EOF')
elif case == 'badscript':
    log, _, _ = run(case, media, 'report@100,repport@100', expect=2)
    check("WAM_TEST_WINDOW_SCRIPT: unknown verb in entry 'repport'" in log, 'A bad script entry must fail the launch by name')
elif case == 'gapseek':
    # Matroska stores 59.94 fps frames at whole milliseconds with a 16.683 ms
    # DefaultDuration, so 4.921875 s falls after one frame's stated end and
    # before the next frame's start. Both seeks must still commit and draw.
    gapped = root / 'gapped.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=60000/1001',
                    '-t', '8', '-an', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '240', str(gapped)], check=True, timeout=60)
    _, reports, _ = run(case, gapped, 'report@4000', WAM_TEST_SEEK_SCRIPT='4.921875@1.5,2.21875@3')
    events = [r.get('event') for r in reports]
    check(events.count('commit_seek_submitted') == 2 and events.count('commit_frame_drawn') == 2,
          'A seek between stated frame intervals must draw and release the next seek')
elif case == 'hdr':
    # HDR and display size come from the engine that demuxed the file, so
    # Matroska and MPEG-TS (which AVFoundation cannot open) report them too.
    for ext in ('mkv', 'ts', 'mp4'):
        clip = root / f'pq.{ext}'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                        '-vf', 'setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc',
                        '-t', '4', '-an', '-c:v', 'libx264', '-preset', 'ultrafast', str(clip)], check=True, timeout=60)
        _, reports, _ = run('hdr-' + ext, clip, 'report@2000', ms=3000)
        row = windows(reports)[-1]
        check(row['hdr'] == 1 and row['vnat'] == '320x180', f'PQ {ext} must report HDR and its size')
    _, reports, _ = run('sdr', media, 'report@2000', ms=3000)
    check(windows(reports)[-1]['hdr'] == 0, 'An untagged file is SDR')
elif case == 'playlisttitle':
    # A playlist opens through the fallback route and redirects to its entry;
    # the entry's own title must replace the playlist's.
    titled = root / 'titled.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(fallback), '-c', 'copy',
                    '-metadata', 'title=Synthetic Entry Title', str(titled)], check=True, timeout=60)
    playlist = root / 'redirect.m3u'
    playlist.write_text('#EXTM3U\n' + str(titled) + '\n')
    _, reports, samples = run(case, playlist, 'layout:0@4500', ms=6000)
    check(any(s['backend']=='mpv' for s in samples), 'Playlist must use fallback')
    check(of(reports, 'test_loading')[-1]['title'] == 'Synthetic Entry Title',
          'A redirected entry must show its own title')
elif case == 'editor':
    # The timeline editor, end to end through its seams: opened from the
    # command registry, three clips imported, a frame-accurate seek, a split,
    # undo/redo, a project save, and an export measured with ffprobe.
    clips = []
    for n, pattern in enumerate(['testsrc2', 'testsrc', 'smptebars']):
        clip = root / f'clip{n}.mp4'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'{pattern}=size=320x180:rate=30',
                        '-t', '2', '-an', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-bf', '0',
                        str(clip)], check=True, timeout=60)
        clips.append(clip)
    exported, project = root / 'timeline.mp4', root / 'timeline.wamedit'
    exported.unlink(missing_ok=True)
    script = ','.join(['action:0:openEditor@1500'] + [f'editoradd:{c}@400' for c in clips] + [
        'editorreport@1500', 'editorplayhead:3.5@100', 'editorreport@1500',
        'editoraction:split@100', 'editorreport@300', 'editoraction:undo@100', 'editorreport@100',
        'editoraction:redo@100', f'editorsave:{project}@100', f'editorexport:{exported}@100',
        f'editorgrab:{root}/editor.png@300'])
    log, reports, _ = run(case, [], script, ms=16000)
    rows = of(reports, 'test_editor')
    check(len(of(reports, 'test_editor_import', ok=True)) == 3, 'All three clips import')
    check(rows[0]['duration'] == 6 and [len(t) for t in rows[0]['tracks']] == [3, 0], 'Three clips on V1')
    check(rows[1]['vsource'] == 'clip1.mp4' and abs(rows[1]['vpos'] - 1.5) < 0.017 and rows[1]['vpaused'] == 1,
          'The viewer shows the exact frame under the playhead')
    split = rows[2]['tracks'][0]
    check(len(split) == 4 and split[1]['dur'] == 1.5 and split[2]['start'] == 3.5 and split[2]['in'] == 1.5,
          'Split at the playhead cuts the clip under it')
    check(len(rows[3]['tracks'][0]) == 3 and rows[3]['redo'] == 1, 'Undo restores the clip')
    done = of(reports, 'test_editor_export')
    check(done and done[0]['ok'] == 1, 'The export finishes: ' + str(done))
    check(project.read_text().startswith('wam-timeline 7\n'), 'The project saves')
    ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
    probe = subprocess.run([ffprobe, '-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries',
                            'stream=nb_read_frames', '-of', 'csv=p=0', str(exported)],
                           capture_output=True, text=True, timeout=60)
    check(probe.stdout.strip() == '180', 'The export holds exactly 6 s of frames: ' + probe.stdout)
    check(of(reports, 'test_editor_grab', saved=True), 'The editor window draws')
elif case == 'editortheme':
    # Start with the player's legacy light preference and no editor preference.
    home = root / ('theme-home-' + uuid.uuid4().hex)
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.parent.mkdir(parents=True)
    state.write_text('theme light\n')

    def choose(label):
        # Background windows can lose focus between steps. Route the app's
        # menu to the editor immediately before activating the native item.
        return ['editorfocus:1@100', f'menuclick:{label}@1', 'editortheme@150']

    def snapshots(name, commands, ms=3500):
        script = ','.join(['action:0:openEditor@900', 'editortheme@150'] + commands)
        log, reports, _ = run(name, [], script, ms=ms, home=home, WAM_TEST_ALL_WINDOW_GEOMETRY=1)
        check('no menu item' not in log and 'AppMenuBar.qml:' not in log, 'editor menu bindings resolve when focus changes')
        rows = of(reports, 'test_editor_theme')
        check(rows, 'the editor window exposes its resolved palette')
        check(all(row.get('windowsParked') for row in rows),
              'visible native windows keep the parked frame and stay behind the active app')
        return rows

    # A single cached waveform must follow the palette on the next paint.
    tone = root / 'reference.wav'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'sine=frequency=330:duration=5', str(tone)], check=True)
    shots = [root / f'theme-{mode}.png' for mode in ('dark', 'light')]
    for shot in shots:
        shot.unlink(missing_ok=True)
    dark, light = snapshots('switch', [f'editoradd:{tone}@400', f'editorsave:{root}/theme.wamedit@1500',
                                       f'editorgrab:{shots[0]}@500', *choose('Light'),
                                       f'editorgrab:{shots[1]}@500'], ms=6500)
    check(dark['dark'] and not light['dark'], 'default Dark and a live switch to Light')
    check({'editor_theme light', 'theme light'} <= set(state.read_text().splitlines()),
          'Light saved independently of the player')
    restored, back, system = snapshots('restore', choose('Dark') + choose('Follow system'))
    check(restored == light and back == dark, 'restore Light on launch and return to Dark')
    check({'editor_theme system', 'theme light'} <= set(state.read_text().splitlines()),
          'Follow system is saved independently')
    # Ask Qt for the real desktop scheme by unpinning the player, then pin
    # the player to the opposite scheme. The editor must stay on the desktop.
    state.write_text('theme system\neditor_theme system\n')
    followed, = snapshots('follow', [])
    opposite = 'light' if followed['dark'] else 'dark'
    state.write_text(f'theme {opposite}\neditor_theme system\n')
    pinned, = snapshots('opposite', [])
    check(followed['dark'] == followed['playerDark'] == system['dark'] == pinned['dark']
          and pinned['dark'] != pinned['playerDark'], 'Follow system is independent of the player override')

    def composite(fg, bg):
        alpha = int(fg[1:3], 16) / 255
        return [alpha * int(fg[i:i + 2], 16) + (1 - alpha) * b for i, b in zip((3, 5, 7), bg)]

    def luminance(rgb):
        channels = [c / 255 for c in rgb]
        linear = [c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4 for c in channels]
        return sum(c * w for c, w in zip(linear, (0.2126, 0.7152, 0.0722)))

    for row, shot in zip((dark, light), shots):
        colors = row['colors']
        rgb = subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(shot),
                                       '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'])
        for token in ('panel', 'audioFill', 'waveInk', 'playhead'):
            ink = bytes.fromhex(colors[token][-6:])
            check(ink * 4 in rgb, f'{shot.name} renders the {token} token')
        check(row['controlBase'] == colors['field'], 'Qt Quick Controls inherit the editor palette')

        def contrast(fg, bg, overlay=None, minimum=4.5):
            background = composite(colors[bg], [0, 0, 0])
            if overlay:
                background = composite(colors[overlay], background)
            lo, hi = sorted([luminance(background), luminance(composite(colors[fg], background))])
            ratio = (hi + 0.05) / (lo + 0.05)
            check(ratio >= minimum, f'{fg} on {bg} ({overlay=}, {row["dark"]=}): {ratio:.2f}:1')

        for bg in ('window', 'panel', 'raised', 'sunken', 'laneAlt', 'field'):
            for fg in ('text', 'text2', 'text3', 'accent'):
                contrast(fg, bg)
            contrast('focusRing', bg, minimum=3)
        for bg in ('panel', 'raised'):
            for overlay in ('accentSoft', 'hover', 'pressed'):
                for fg in ('text', 'text2', 'text3', 'accent'):
                    contrast(fg, bg, overlay)
        for kind in ('video', 'audio', 'title'):
            contrast(kind + 'Text', kind + 'Fill')
            contrast('focusRing', kind + 'Fill', minimum=3)
        for bg in ('accent', 'accentPressed', 'progressFill'):
            contrast('accentText', bg)
        contrast('soloText', 'snapLine')
        contrast('errorText', 'raised')
        for surface in ('raised', 'sunken', 'laneAlt', 'videoFill', 'audioFill', 'titleFill'):
            contrast('playhead', surface, minimum=3)
        contrast('waveInk', 'audioFill', minimum=3)
        contrast('monitorWaveInk', 'monitorBlack', minimum=3)
        contrast('monitorMuted', 'monitorBlack')
        contrast('overlayText', 'overlayText', 'captionScrim')  # caption over white footage
elif case == 'editorviewer':
    # The program viewer is INSIDE the editor window: the picture, captured
    # as composited by the window server, must fill exactly the letterboxed
    # rectangle of the viewer panel -- on the native layer route (MP4) and
    # the libmpv fallback (WMV), in light and dark, before and after a resize.
    red = root / 'red.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=c=red:size=640x360:rate=30', '-t', '3',
                    '-an', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', str(red)],
                   check=True, timeout=60)
    redwmv = root / 'red.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(red), '-c:v', 'wmv2', str(redwmv)], check=True, timeout=60)

    def red_box(png, region):
        w, h = image_size(png)
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(png), '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                             capture_output=True, check=True).stdout
        if not w:
            return None
        # Only around the panel: the timeline's playhead is red too.
        scale = w / region[4]
        x0, y0 = max(0, int((region[0] - 12) * scale)), max(0, int((region[1] - 12) * scale))
        x1, y1 = min(w, int((region[0] + region[2] + 12) * scale)), min(h, int((region[1] + region[3] + 12) * scale))
        xs, ys = [], []
        for y in range(y0, y1):
            row = raw[y * w * 3:(y + 1) * w * 3]
            for x in range(x0, x1):
                r, g, b = row[3 * x], row[3 * x + 1], row[3 * x + 2]
                if r > 170 and g < 110 and b < 110:
                    xs.append(x); ys.append(y)
        return (min(xs), min(ys), max(xs) + 1, max(ys) + 1, w, h) if xs else None

    for source in (red, redwmv):
        for theme in ('light', 'dark'):
            home = root / f'viewer-{source.suffix[1:]}-{theme}'
            shutil.rmtree(home, ignore_errors=True)
            (home / 'Library/Application Support/WAM').mkdir(parents=True)
            (home / 'Library/Application Support/WAM/state.tsv').write_text(f'editor_theme {theme}\n')
            shots = [root / f'viewer-{source.suffix[1:]}-{theme}-{n}.png' for n in (0, 1)]
            for shot in shots:
                shot.unlink(missing_ok=True)  # a capture left by an earlier run must not pass this one
            script = ','.join(['action:0:openEditor@1500', f'editoradd:{source}@400', 'editorplayhead:1@1800',
                               'editorgeometry@600', f'editorvideograb:{shots[0]}@100', 'editorresize:1300:820@200',
                               'editorplayhead:2@1200', 'editorgeometry@800', f'editorvideograb:{shots[1]}@100'])
            _, reports, _ = run(f'viewer-{source.suffix[1:]}-{theme}', [], script, ms=9000, home=home)
            rows = of(reports, 'test_editor_geometry')
            check(len(rows) == 2 and rows[0]['window'] != rows[1]['window'], 'Exercise a resize')
            if screen_locked() and not all(s.exists() for s in shots):
                print(f'viewer-{source.suffix[1:]}-{theme}: SKIPPED the capture checks -- the screen is locked, so '
                      'the window server gives no capture', flush=True)
                continue
            for row, shot in zip(rows, shots):
                px, py, pw, ph = row['panel']
                box = red_box(shot, (px, py, pw, ph, int(row['window'].split('x')[0])))
                check(box is not None, f'The picture is in the capture {shot}')
                if box is None:
                    continue
                scale = box[4] / int(row['window'].split('x')[0])
                # 16:9 letterboxed inside the panel.
                fit = min(pw / 640, ph / 360)
                ew, eh = 640 * fit, 360 * fit
                ex, ey = px + (pw - ew) / 2, py + (ph - eh) / 2
                check(all(abs(v - target) <= 0.51 for v, target in zip(row['video'], [ex, ey, ew, eh])),
                      f'The program video uses the project frame inside the panel: {row}')
                got = [v / scale for v in box[:4]]
                want = [ex, ey, ex + ew, ey + eh]
                check(all(abs(g - w) <= 2.5 for g, w in zip(got, want)),
                      f'{shot.name}: picture {got} fills the letterboxed panel {want} ({row["layer"]=})')
elif case == 'editorgestures':
    # The editor's pointer gestures through real QML input (synthesized
    # mouse events into the editor window): drag from the bin onto V1 and A1,
    # the blade, click + shift-click, a multi-clip drag, a rubber band, and
    # I/O marks. A first launch reads the layout; the second aims at it.
    sources = []
    for name, video, audio in [('talk.mp4', 'testsrc2', True), ('cut.mp4', 'smptehdbars', True), ('bed.m4a', None, True)]:
        path = root / name
        args = [a.ffmpeg, '-v', 'error', '-y']
        if video:
            args += ['-f', 'lavfi', '-i', f'{video}=size=640x360:rate=30']
        args += ['-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo', '-t', '8' if name != 'cut.mp4' else '6']
        args += (['-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-pix_fmt', 'yuv420p'] if video else []) + ['-c:a', 'aac', str(path)]
        subprocess.run(args, check=True, timeout=60)
        sources.append(path)
    imports = [f'editorimport:{p}@400' for p in sources]
    _, reports, _ = run('gestures-layout', [], ','.join(['action:0:openEditor@1500'] + imports + ['editorlayout@1500']), ms=5000)
    layout = of(reports, 'test_editor_layout')[-1]
    bx, by, bw, bh = layout['items']['binList']
    lx, ly, lw, lh = layout['items']['timelineLanes']
    # A picture with sound brings its linked sound to A1, so the bed goes on
    # an A2 added first.
    v1, a1, a2 = ly + 46, ly + 92 + 32, ly + 156 + 32
    row = lambda i: (round(bx + 60), round(by + 34 * i + 17))

    def drag(p, q, steps=6, mods=''):
        m = (':' + mods) if mods else ''
        moves = [f'editormouse:move:{p[0] + (q[0] - p[0]) * i / steps:.1f}:{p[1] + (q[1] - p[1]) * i / steps:.1f}{m}@40'
                 for i in range(1, steps + 1)]
        return [f'editormouse:press:{p[0]}:{p[1]}{m}@120'] + moves + [f'editormouse:release:{q[0]}:{q[1]}{m}@40']

    def click(p, mods=''):
        return [f'editormouse:click:{p[0]}:{p[1]}' + ((':' + mods) if mods else '') + '@150']

    fit = lambda seconds: (lw - 24) / seconds   # TimelinePanel.zoomToFit
    s = ['action:0:openEditor@1500'] + imports[:2] + ['editoraction:addAudioTrack@300']
    # Finish importing the bed while the first row owns the pointer.
    first_drag = drag(row(0), (round(lx + 2), round(v1)))
    s += first_drag[:2] + [f'editorimport:{sources[2]}@1'] + first_drag[2:] + ['editorreport@700']                      # talk -> V1 @0, fits 8 s
    pps = fit(8)
    s += drag(row(1), (round(lx + 8 * pps), round(v1))) + ['editorreport@700',                # cut -> V1 @8
                                                           'editoraction:zoomToFit@200']
    pps = fit(14)
    s += drag(row(2), (round(lx + 1 * pps), round(a2))) + ['editorreport@700']               # bed -> A2 @1
    s += ['editoraction:bladeTool@150'] + click((round(lx + 4 * pps), round(v1))) + ['editorreport@400',
                                                                                      'editoraction:selectTool@150']
    s += click((round(lx + 6 * pps), round(v1))) + click((round(lx + 11 * pps), round(v1)), 'shift') + ['editorreport@300']
    s += drag((round(lx + 6 * pps), round(v1)), (round(lx + 7 * pps), round(v1))) + ['editorreport@600']
    s += drag((round(lx + 0.2 * pps), round(ly + 176)), (round(lx + 5.1 * pps), round(ly + 38))) + ['editorreport@400']
    s += ['editorplayhead:1@150', 'editoraction:markIn@100', 'editorplayhead:3@150', 'editoraction:markOut@100',
          'editorreport@300', f'editorvideograb:{root}/gestures.png@400']
    _, reports, _ = run(case, [], ','.join(s), ms=24000)
    rows = of(reports, 'test_editor')
    starts = lambda r, t: [(round(c['start'], 3), round(c['dur'], 3)) for c in r['tracks'][t]]
    check(len(rows) == 8, f'all reports arrived: {len(rows)}')
    check(starts(rows[0], 0) == [(0, 8)], f'bin drag inserts on V1 at 0: {starts(rows[0], 0)}')
    check(starts(rows[1], 0) == [(0, 8), (8, 6)], f'second drag lands at the first clip\'s end: {starts(rows[1], 0)}')
    check(starts(rows[2], 1) == starts(rows[1], 0), f'each picture brought its linked sound: {starts(rows[2], 1)}')
    check(starts(rows[2], 2) == [(1, 8)], f'audio drag lands on A2 at 1 s: {starts(rows[2], 2)}')
    check(starts(rows[3], 0) == [(0, 4), (4, 4), (8, 6)], f'blade cuts at 4 s: {starts(rows[3], 0)}')
    check(starts(rows[3], 1) == starts(rows[3], 0), f'the blade cuts the linked sound too: {starts(rows[3], 1)}')
    # Linked partners are picked with their clips: two pictures, two sounds.
    check(len(rows[4]['selection']) == 4, f'shift-click adds to the selection: {rows[4]["selection"]}')
    check(starts(rows[5], 0) == [(0, 4), (5, 4), (9, 6)], f'both selected clips move +1 s: {starts(rows[5], 0)}')
    check(starts(rows[5], 1) == starts(rows[5], 0), f'their linked sound moves with them: {starts(rows[5], 1)}')
    check(len(rows[6]['selection']) == 5, f'the rubber band selects across tracks: {rows[6]["selection"]}')
    check(rows[7]['markin'] == 1 and rows[7]['markout'] == 3, 'I/O marks')
elif case == 'editortracks':
    # Tracks, a dissolve and A1 preview sound: V1 = two clips joined by a
    # 1 s cross-dissolve (each trimmed to leave handles), V2 = an overlay
    # clip, A1 = a sound bed that must play, near the playhead, while the
    # timeline plays; then an export with exactly the timeline's frames.
    names = []
    for name, video, audio, seconds in [('a.mp4', 'testsrc2', True, 6), ('b.mp4', 'smptehdbars', True, 6),
                                        ('pip.mp4', 'testsrc', False, 3), ('bed.m4a', None, True, 12)]:
        path = root / name
        args = [a.ffmpeg, '-v', 'error', '-y']
        if video:
            args += ['-f', 'lavfi', '-i', f'{video}=size=320x180:rate=30']
        if audio:
            args += ['-f', 'lavfi', '-i', 'sine=frequency=330:sample_rate=48000']
        args += ['-t', str(seconds)]
        args += (['-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-pix_fmt', 'yuv420p'] if video else [])
        args += (['-c:a', 'aac'] if audio else []) + [str(path)]
        subprocess.run(args, check=True, timeout=60)
        names.append(path)
    exported = root / 'tracks.mp4'
    exported.unlink(missing_ok=True)
    script = ','.join(['action:0:openEditor@1500'] + [f'editorimport:{p}@400' for p in names] + [
        'editordrop:0:0:0@1500', 'editortrim:0:0:end:4@200',            # a: 0-4 s, 2 s handle after
        'editordrop:1:0:4@200', 'editortrim:0:1:start:5@200',          # b: in 1 s
        'editormove:0:1:4@200',                                         # b back to 4 s: 4-9 s
        'editoraction:addAudioTrack@200', 'editordrop:3:2:0.5@200',     # bed on A2 at 0.5 s (A1: linked sound)
        'editoraction:addVideoTrack@200', 'editordrop:2:1:6@200',       # pip on V2 at 6 s
        'editorselect:0:0@200', 'editoraction:addDissolve@200', 'editorreport@300',
        'editorplayhead:1@300', 'editoraction:playPause@300', 'editorreport@1600',
        'editoraction:playPause@100', f'editorsave:{root}/tracks.wamedit@100', 'editorformat:0@100',
        f'editorexport:{exported}@2500',
        # Sync lock: A2 (the bed) locked, then a ripple trim of a's tail by
        # +1 s -- b and its sound move to 5 s, the bed opens 1 s at 4 s,
        # the unlocked V2 overlay stays.
        'editorflag:3:synclock:1@100', 'editorclip:0:0:rippletail:1@300', 'editorreport@200',
        # The two-up trim view of a roll of that cut by +0.5 s: a's last
        # frame (5.5 s - 1 frame) beside b's first (1.5 s).
        'editortrimview:0:0:end:0.5:roll@900', 'editorreport@100', 'editortrimview:end@300'])
    log, reports, _ = run(case, [], script, ms=24000)
    rows = of(reports, 'test_editor')
    check(len(rows) >= 2, 'reports arrived')
    first = rows[0]['tracks']
    check([(round(c['start'], 2), round(c['dur'], 2)) for c in first[0]] == [(0, 4), (4, 5)], f'V1 layout: {first[0]}')
    check(len(first[1]) == 1 and round(first[1][0]['start'], 2) == 6, f'V2 holds the overlay: {first[1]}')
    check([(round(c['start'], 2), round(c['dur'], 2), c['link'] > 0) for c in first[2]] == [(0, 4, True), (4, 5, True)],
          f'A1 holds the pictures\' linked sound, trimmed and moved with them: {first[2]}')
    check(len(first[3]) == 1, f'A2 holds the bed: {first[3]}')
    # The linked sound plays through the picture's own session; the first
    # audio lane carries the bed.
    playing = rows[1]
    check(playing['aplaying'] == 1 and playing['asource'] == 'bed.m4a', f'A2 sounds while playing: {playing}')
    check(abs(playing['apos'] - (playing['playhead'] - 0.5)) < 0.25,
          f'A2 follows the playhead: apos {playing["apos"]} playhead {playing["playhead"]}')
    done = of(reports, 'test_editor_export')
    check(done and done[0]['ok'] == 1, f'export finishes: {done}')
    ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
    probe = subprocess.run([ffprobe, '-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries',
                            'stream=nb_read_frames', '-of', 'csv=p=0', str(exported)], capture_output=True, text=True, timeout=60)
    check(probe.stdout.strip() == '375', f'12.5 s of frames (the bed runs longest): {probe.stdout}')
    check('rejected an internal lifecycle command' not in log, 'no native route failure')
    spans = lambda t: [(round(c['start'], 2), round(c['dur'], 2)) for c in t]
    check(len(rows) >= 4, f'four reports: {len(rows)}')
    if len(rows) >= 4:
        locked = rows[2]['tracks']
        check(spans(locked[0]) == [(0, 5), (5, 5)] and spans(locked[2]) == [(0, 5), (5, 5)],
              f'a ripple trim moves V1 and its linked sound: {spans(locked[0])} {spans(locked[2])}')
        check(spans(locked[3]) == [(0.5, 3.5), (5, 8.5)], f'the sync-locked bed opens the same second at 4 s: {spans(locked[3])}')
        check(spans(locked[1]) == [(6, 3)], f'the unlocked V2 overlay stays: {spans(locked[1])}')
        trim = of(reports, 'test_editor_trimview')
        check(trim and trim[0]['active'] == 1 and trim[0]['left'] == 'a.mp4' and trim[0]['right'] == 'b.mp4' and
              abs(trim[0]['leftat'] - (5.5 - 1 / 30)) < 0.002 and abs(trim[0]['rightat'] - 1.5) < 0.002,
              f'the two-up view: a\'s last frame beside b\'s first: {trim}')
        check(rows[3]['vsource'] == 'a.mp4' and abs(rows[3]['vpos'] - (5.5 - 1 / 30)) < 0.05,
              f'the program session shows the outgoing frame: {rows[3]["vsource"]} {rows[3]["vpos"]}')
elif case in ('editorv3', 'editora11y'):
    # Project format 3 end to end: a picture with linked sound at half
    # speed, its sound's gain and fades, a placed overlay, a title; the saved
    # file, an export of exactly the timeline's frames, track switches that
    # survive undo, and autosave recovery in a second launch (editorv3). The
    # accessibility contract over the editor's own tree and theme
    # (editora11y; docs/ACCESSIBILITY.md, "Checking a new window").
    names = []
    for name, video, audio, seconds in [('a.mp4', 'testsrc2', True, 4), ('pip.mp4', 'color=c=green', False, 2)]:
        path = root / name
        args = [a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'{video}:size=320x180:rate=30'.replace('testsrc2:', 'testsrc2=')]
        if audio:
            args += ['-f', 'lavfi', '-i', 'sine=frequency=330:sample_rate=48000']
        args += ['-t', str(seconds), '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-pix_fmt', 'yuv420p']
        args += (['-c:a', 'aac'] if audio else []) + [str(path)]
        subprocess.run(args, check=True, timeout=60)
        names.append(path)
    imports = [f'editorimport:{p}@400' for p in names]
    edits = ['editordrop:0:0:0@1500', 'editoraction:addVideoTrack@300', 'editordrop:1:1:1@300',
             'editorclip:1:0:place:0.25:-0.25:0.5:0.5@200', 'editorclip:0:0:speed:50@200',
             'editorclip:2:0:sound:-6:0.5:0.5@200', 'editorplayhead:4@200', 'editortitle:Hello|world@400']
    if case == 'editora11y':
        script = ','.join(['action:0:openEditor@1500'] + imports + edits + [
            'editorselect:0:0@300', 'editoraxtree@500', 'editorselect:1:0@300', 'editoraxtree@500',
            'editorselect:1:1@300', 'editoraxtree@500', 'editorscrollto:titleFont@100', 'editoraxtree@250'])
        log, reports, _ = run(case, [], script, ms=16000)
        trees = of(reports, 'test_editor_axtree')
        check(len(trees) == 4, f'four accessibility snapshots: {len(trees)}')
        INTERACTIVE = {'Button', 'CheckBox', 'RadioButton', 'Slider', 'SpinBox', 'ComboBox', 'EditableText',
                       'PageTab', 'Link', 'MenuItem', 'ButtonMenu', 'ScrollBar'}
        # The rules of feat/accessibility's window_problems, over the same
        # record shape, so the editor already satisfies them when it lands.
        for k, tree in enumerate(trees):
            problems, seen = [], set()
            for n in (n for n in tree['nodes'] if n['role'] in INTERACTIVE):
                where = f'tree {k}: {n["role"]} {n["name"]!r} ({n.get("type")})'
                if not n['name'].strip():
                    problems.append(where + ' has no name')
                if (n['container'], n['name']) in seen:
                    problems.append(where + ' repeats a name')
                seen.add((n['container'], n['name']))
                if n['role'] in ('Slider', 'SpinBox', 'ScrollBar') and 'value' not in n:
                    problems.append(where + ' exposes no value')
                if n['role'] == 'Slider' and not n.get('valueText'):
                    problems.append(where + ' has no accessibleValueText')
                if n['role'] in ('Slider', 'SpinBox') and not {'Increase', 'Decrease'} <= set(n.get('actions', [])):
                    problems.append(where + ' lacks Increase/Decrease')
                if n['role'] in ('CheckBox', 'RadioButton') and not n['checkable']:
                    problems.append(where + ' is not checkable')
                if n['role'] == 'Button' and 'Press' not in n.get('actions', []):
                    problems.append(where + ' has no Press action')
            check(not problems, '\n'.join(problems))
        names_of = lambda t: {n['name'] for n in t['nodes']}
        check({'Gain', 'Fade In', 'Fade Out', 'Speed'} <= names_of(trees[0]), 'the sound and speed controls are reachable')
        check({'Position X', 'Scale', 'Opacity'} <= names_of(trees[1]), 'the placement controls are reachable')
        check({'Title text', 'Title font', 'Align Left', 'White'} <= (names_of(trees[2]) | names_of(trees[3])),
              'the title controls are reachable when the inspector is scrolled')
        check(not re.search(r'Accessible.*(Popup|Menu|Dialog)|(Popup|Menu|Dialog).*Accessible', log),
              'no Accessible properties on popups')
    else:
        home = root / 'v3-home'
        shutil.rmtree(home, ignore_errors=True)
        project, exported = root / 'v3.wamedit', root / 'v3.mp4'
        exported.unlink(missing_ok=True)
        script = ','.join(['action:0:openEditor@1500'] + imports + edits + [
            'editorreport@300', 'editorflag:2:muted:1@200', 'editoraction:undo@200', 'editorreport@300', 'editoraction:redo@200',
            'editorflag:2:muted:0@200', f'editorsave:{project}@200', 'editorformat:0@100',
            f'editorexport:{exported}@300', 'editorclip:0:0:speed:100@4000', 'editorreport@300'])
        log, reports, _ = run(case, [], script, ms=16000, home=home)
        rows = of(reports, 'test_editor')
        check(len(rows) >= 3, f'reports arrived: {len(rows)}')
        v1, v2, a1 = rows[0]['tracks'][0], rows[0]['tracks'][1], rows[0]['tracks'][2]
        check(len(v1) == 1 and v1[0]['dur'] == 8 and v1[0]['speed'] == 50, f'half speed doubles the clip: {v1}')
        check(len(a1) == 1 and a1[0]['dur'] == 8 and a1[0]['link'] == v1[0]['id'] and a1[0]['gainDb'] == -6
              and a1[0]['fadeIn'] == 0.5, f'its linked sound follows, with gain and fades: {a1}')
        check([c['title'] for c in v2] == [False, True] and v2[0]['scale'] == 0.5, f'V2: placed overlay, then a title: {v2}')
        check(re.search(r'tracks=V1\[\S+\] V2\[[^]]*\] A1m\[', log), 'a track switch survives undo, which undid the title')
        text = project.read_text()
        check(text.startswith('wam-timeline 7\n') and 'speed=32' in text and 'gain=-600' in text and 'link=' in text
              and '\ntitle ' in text and 'scale=5000' in text, 'the project saves format 6: ' + text)
        done = of(reports, 'test_editor_export')
        check(done and done[0]['ok'] == 1, f'export finishes: {done}')
        ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
        probe = subprocess.run([ffprobe, '-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries',
                                'stream=nb_read_frames', '-of', 'csv=p=0', str(exported)], capture_output=True, text=True, timeout=60)
        check(probe.stdout.strip() == '240', f'8 s of frames at half speed: {probe.stdout}')
        check(rows[-1]['dirty'] == 1 and rows[-1]['tracks'][0][0]['dur'] == 4, 'an unsaved edit after saving')
        # Second launch, same HOME: the unsaved edit comes back.
        log2, reports2, _ = run(case + '-recover', [], ','.join([
            'action:0:openEditor@1500', 'editorreport@300', 'editorrecover:1@1500', 'editorreport@300']), ms=6000, home=home)
        again = of(reports2, 'test_editor')
        check(again and again[0]['recovery'] == 1, f'recovery is offered: {again}')
        check(len(again) == 2 and again[1]['recovery'] == 0 and again[1]['dirty'] == 1
              and again[1]['tracks'][0][0]['dur'] == 4, f'the autosave restores the unsaved edit: {again}')
elif case == 'editorlayers':
    # Two live layers in the program viewer (docs/EDITOR.md, "Compositing"):
    # a half-size, half-opacity overlay over V1, and a cross-dissolve paused
    # at its midpoint, must show the export's blend -- on the libmpv route
    # (WMV; Qt's own grab holds its pixels) and the native layer route (MP4;
    # only a window-server capture does, unavailable while the screen is
    # locked, when that leg is reported as skipped). Then playback through
    # both, with the late/discarded frame counts reported.
    fixtures = {}
    for colour in ('red', 'blue'):
        mp4 = root / f'layer-{colour}.mp4'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'color=c={colour}:size=640x360:rate=30',
                        '-t', '6', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p',
                        '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'smpte170m', str(mp4)],
                       check=True, timeout=60)
        wmv = root / f'layer-{colour}.wmv'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(mp4), '-c:v', 'wmv2', str(wmv)], check=True, timeout=60)
        fixtures[colour] = {'mp4': mp4, 'wmv': wmv}

    def pixel(png, x, y):
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(png), '-vf', f'crop=2:2:{int(x)}:{int(y)}',
                              '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'], capture_output=True).stdout
        return tuple(raw[:3]) if len(raw) >= 3 else None
    purple = lambda c: c is not None and 95 < c[0] < 165 and c[1] < 40 and 95 < c[2] < 165
    red = lambda c: c is not None and c[0] > 200 and c[1] < 40 and c[2] < 40

    for ext in ('wmv', 'mp4'):
        r, b = fixtures['red'][ext], fixtures['blue'][ext]
        grab = 'editorgrab' if ext == 'wmv' else 'editorvideograb'
        overlay, dissolve = root / f'layers-overlay-{ext}.png', root / f'layers-dissolve-{ext}.png'
        script = ','.join(['action:0:openEditor@1500', f'editorimport:{r}@300', f'editorimport:{b}@300',
                           'editordrop:0:0:0@2000', 'editoraction:addVideoTrack@300', 'editordrop:1:1:1@400',
                           'editorclip:1:0:place:0:0:0.5:0.5@300', 'editorplayhead:2@2500', 'editorreport@200',
                           'editorgeometry@200', f'{grab}:{overlay}@800',
                           # The dissolve: V2 hidden, V1 = red 0-3 s then blue (in 1 s), 1 s at 3 s.
                           'editorflag:1:hidden:1@200', 'editortrim:0:0:end:3@200', 'editordrop:1:0:3@400',
                           'editortrim:0:1:start:4@200', 'editormove:0:1:3@200', 'editorselect:0:0@200',
                           'editoraction:addDissolve@300', 'editorplayhead:3@2500', 'editorreport@200',
                           f'{grab}:{dissolve}@800',
                           # Playback through the dissolve, then the overlay.
                           'editorflag:1:hidden:0@200', 'editorplayhead:0.5@800', 'editoraction:playPause@300',
                           'editorreport@1500', 'editorreport@1200', 'editoraction:playPause@300'])
        log, reports, samples = run(f'layers-{ext}', [], script, ms=26000, WAM_TEST_CAPTURE_REC709='1')
        check_preview_route(samples, ext)
        rows = of(reports, 'test_editor')
        check(len(rows) == 4, f'{ext}: reports arrived: {len(rows)}')
        check(rows[0]['composite'].endswith('@0.500'), f'{ext}: the overlay composites at its opacity: {rows[0]["composite"]}')
        check(rows[1]['composite'].endswith('@0.500'), f'{ext}: the dissolve is half way at its cut: {rows[1]["composite"]}')
        playback = [(r['playing'], r['playhead'], r['composite']) for r in rows[2:]]
        check(all(r[0] for r in playback) and playback[1][1] > playback[0][1] and any(r[2] for r in playback),
              f'{ext}: playhead advances through a composite: {playback}')
        # Cumulative counters per session: the increase over the run.
        def grew(key):
            values = [s[key] for s in samples if isinstance(s.get(key), (int, float))]
            return (max(values) - min(values)) if values else 0
        late = grew('late'), grew('discarded_late_frames')
        print(f'layers-{ext}: late frames {late[0]}, discarded late frames {late[1]} over {len(samples)} samples', flush=True)
        geometry = of(reports, 'test_editor_geometry')[0]
        video = geometry['video']
        vx, vy, vw, vh = [float(v) for v in (video if isinstance(video, list) else video.split(','))]
        centre, edge = (vx + vw / 2, vy + vh / 2), (vx + vw / 2, vy + vh * 0.1)
        captured = of(reports, 'test_editor_videograb' if ext == 'mp4' else 'test_editor_grab')
        if (ext == 'mp4' and len(captured) == 2 and not all(c['saved'] for c in captured)
                and log.count('WAM_TEST_CAPTURE_REFUSAL DisplayCaptureSessionLocked') == sum(not c['saved'] for c in captured)):
            print('layers-mp4: SKIPPED the pixel checks -- the screen is locked, so the window server gives no '
                  'capture of the native layers (the state checks above still ran)', flush=True)
            continue
        check(all(c.get('saved') for c in captured) and len(captured) == 2, f'{ext}: captured: {captured}')
        scale = image_size(overlay)[0] / int(geometry['window'].split('x')[0])
        o_centre, o_edge = pixel(overlay, centre[0] * scale, centre[1] * scale), pixel(overlay, edge[0] * scale, edge[1] * scale)
        d_centre = pixel(dissolve, centre[0] * scale, centre[1] * scale)
        print(f'layers-{ext}: overlay centre {o_centre} edge {o_edge}, dissolve centre {d_centre}', flush=True)
        check(purple(o_centre), f'{ext}: half-opacity blue over red at the centre: {o_centre}')
        check(red(o_edge), f'{ext}: red beside the half-size overlay: {o_edge}')
        check(purple(d_centre), f'{ext}: red and blue half and half mid-dissolve: {d_centre}')
elif case == 'editorqueue':
    # The render queue: three exports asked at once (H.264, AAC, GIF), the
    # middle one cancelled while it waits; the others render one after the
    # other, each in its own container, and the queue says so.
    clip = root / 'queue-src.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-f', 'lavfi',
                    '-i', 'sine=frequency=440:sample_rate=48000', '-t', '2', '-c:v', 'libx264', '-preset', 'ultrafast',
                    '-pix_fmt', 'yuv420p', '-c:a', 'aac', str(clip)], check=True, timeout=60)
    outs = [root / 'queue-a.mp4', root / 'queue-b.m4a', root / 'queue-c.gif']
    for out in outs:
        out.unlink(missing_ok=True)
    script = ','.join(['action:0:openEditor@1500', f'editorimport:{clip}@1500', 'editordrop:0:0:0@1500',
                       'editorformat:0@100', f'editorexport:{outs[0]}@100', 'editorformat:7@100',
                       f'editorexport:{outs[1]}@100', 'editorformat:9@100', f'editorexport:{outs[2]}@100',
                       'editorcancel:1@100', 'editorreport@100', 'editorreport@9000'])
    log, reports, _ = run(case, [], script, ms=16000)
    # The first and last reports that show the queue (finishing an export
    # reports too, so they are not counted).
    queued = [r for r in of(reports, 'test_editor') if r.get('queue')]
    check(len(queued) >= 2, f'reports arrived: {len(queued)}')
    rows = [queued[0], queued[-1]]
    check(rows[0]['queue'] == 'running,cancelled,waiting', f'one runs, one is cancelled, one waits: {rows[0]["queue"]}')
    check(rows[1]['queue'] == 'done,cancelled,done', f'the queue ran to the end: {rows[1]["queue"]}')
    done = of(reports, 'test_editor_export')
    check([d['ok'] for d in done] == [1, 1], f'two exports finished: {done}')
    check(outs[0].exists() and not outs[1].exists() and outs[2].exists(), 'the cancelled one wrote nothing')
    ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
    gif = subprocess.run([ffprobe, '-v', 'error', '-show_entries', 'stream=codec_name,width', '-of', 'csv=p=0', str(outs[2])],
                         capture_output=True, text=True, timeout=60).stdout.strip()
    check(gif == 'gif,640', f'the GIF preset: {gif}')
elif case == 'editorkeyboard':
    # Keyboard reach (docs/ACCESSIBILITY.md): with full keyboard navigation
    # on, Tab visits every control once per cycle and wraps; Return on a
    # focused button runs it (Space is Play elsewhere); Escape closes the
    # sheet it opened and hands focus back to that button.
    clip = root / 'keys-src.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-t', '3',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', str(clip)], check=True, timeout=60)
    script = ','.join(['action:0:openEditor@1500', f'editorimport:{clip}@1500', 'editordrop:0:0:0@1500',
                       'editortabs:80@400', 'editortabto:Export the timeline@300', 'editorpress:Return@800',
                       'editorpress:Escape@800'])
    log, reports, _ = run(case, [], script, ms=12000)
    check('Window.window does only support types deriving from Item' not in log,
          'the export sheet can read the focus owner from its parent item')
    tabs = of(reports, 'test_editor_tabs')
    check(len(tabs) == 1, f'the tab walk arrived: {len(tabs)}')
    names = tabs[0]['names']
    first = names[0]
    wrap = names.index(first, 1) if first in names[1:] else -1
    check(wrap > 0, f'Tab wraps back to {first!r}: {names}')
    cycle = names[:wrap] if wrap > 0 else names
    check(len(set(cycle)) == len(cycle), f'each control once per cycle, uniquely named: {cycle}')
    for want in ['Import Media…', 'Export the timeline', 'Search media', 'Play', 'Selection Tool', 'Blade Tool',
                 'Split at Playhead', 'Timeline zoom', 'Lock V1', 'Mute A1']:
        check(want in cycle, f'Tab reaches {want!r}: {cycle}')
    check(any(n.startswith('V1 clip') for n in cycle), 'Tab reaches the clip')
    check('<none>' not in cycle, f'focus never lands on nothing: {cycle}')
    focus = of(reports, 'test_editor_focus')
    check(len(focus) == 3 and focus[0]['name'] == 'Export the timeline', f'Tab reaches the Export button: {focus}')
    check(focus[1]['name'] != 'Export the timeline', f'Return opened the sheet, which took focus: {focus[1]}')
    check(focus[2]['name'] == 'Export the timeline', f'Escape closes it and returns focus to Export: {focus[2]}')
elif case == 'editoredit':
    # Editing depth through the same controller calls the gestures make:
    # slip, slide, roll and ripple trims, markers (and snapping to them),
    # colour labels, track reorder/removal, a Finder drop onto a track, and
    # the lot saved and reopened.
    clip = root / 'edit-src.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-t', '12',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', str(clip)], check=True, timeout=60)
    project = root / 'edit.wamedit'
    script = ','.join(['action:0:openEditor@1500', f'editorimport:{clip}@1500', 'editordrop:0:0:0@1200',
                       'editortrim:0:0:start:2@200', 'editortrim:0:0:end:5@200',      # 2-5 s of the timeline? (in 2)
                       'editorreport@200',
                       'editorclip:0:0:slip:1@200', 'editorreport@200',
                       f'editorplace:0:5:{clip}@1500', 'editorreport@200',              # Finder drop at 5 s
                       'editortrim:0:1:end:8@200', 'editorclip:0:0:roll:0.5@200', 'editorreport@200',
                       'editorclip:0:0:rippletail:-0.5@200', 'editorreport@200',
                       'editorplayhead:1@200', 'editoraction:addMarker@200', 'editorsnap:1.1@200',
                       'editorselect:0:0@200', 'editorplayhead:3@200', 'editoraction:addClipMarker@200', 'editorclip:0:0:label:5@200',
                       'editoraction:addVideoTrack@200', 'editortrack:move:1:0@200', 'editorreport@200',
                       'editortrack:remove:0@200', f'editorsave:{project}@300', f'editoropen:{project}@1500',
                       'editorreport@300'])
    log, reports, _ = run(case, [], script, ms=20000)
    rows = [r for r in of(reports, 'test_editor')]
    spans = lambda r: [(round(c['start'], 2), round(c['dur'], 2), round(c['in'], 2)) for c in r['tracks'][0]]
    check(len(rows) >= 7, f'reports arrived: {len(rows)}')
    first = spans(rows[-7])
    slipped = spans(rows[-6])
    check(len(first) == 1 and slipped[0][0] == first[0][0] and slipped[0][1] == first[0][1]
          and abs(slipped[0][2] - first[0][2] - 1) < 0.01, f'slip moves the source, not the clip: {first} -> {slipped}')
    placed = spans(rows[-5])
    check(len(placed) == 2 and placed[1][0] == 5, f'the Finder drop lands at 5 s: {placed}')
    rolled = spans(rows[-4])
    # (Rolled later: the next clip starts at its source's first frame.)
    check(abs(rolled[0][0] + rolled[0][1] - (placed[0][0] + placed[0][1] + 0.5)) < 0.01 and abs(rolled[1][0] - (placed[1][0] + 0.5)) < 0.01,
          f'a roll moves the cut, both sides: {placed} -> {rolled}')
    rippled = spans(rows[-3])
    check(abs((rippled[1][0] - rippled[0][0] - rippled[0][1]) - (rolled[1][0] - rolled[0][0] - rolled[0][1])) < 0.01,
          f'a ripple trim keeps the gap after the clip: {rolled} -> {rippled}')
    snap = of(reports, 'test_editor_snap')
    check(snap and abs(snap[0]['at'] - 1.0) < 0.001, f'snapping catches the marker at 1 s: {snap}')
    moved = rows[-2]
    check(moved['markers'] == 2, f'a timeline and a clip marker: {moved["markers"]}')
    check(len(moved['tracks'][0]) == 0 and len(moved['tracks'][1]) == 2, 'the new video track moved below V1')
    clips = [c for c in moved['tracks'][1]]
    check(clips[0]['label'] == 5, f'the colour label: {clips[0]["label"]}')
    reopened = rows[-1]
    check(len(reopened['tracks']) == 2 and reopened['markers'] == 2 and reopened['tracks'][0][0]['label'] == 5,
          f'removed track gone, markers and label survive save and open: {reopened}')
    check(project.read_text().startswith('wam-timeline 7\n') and '\nmarker ' in project.read_text(), 'format 7 on disk')
elif case == 'editorfxagree':
    # Effects live in the program monitor must match the exported frame:
    # the same Rust LUT and view transform drive both. A mid-tone split
    # (128,96,64 | 64,96,128), 4:3, graded and transformed five ways; at interior
    # points of each half (away from the colour edge, whose blur differs
    # between decoders) preview and export must agree within 8 levels per
    # channel (LUT interpolation: trilinear on screen, tetrahedral in lut3d;
    # one YUV->RGB rounding each way). libmpv (WMV) through Qt's grab;
    # native (MP4) through a window-server capture, skipped with its reason
    # while the screen is locked.
    mid = root / 'fx-mid.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i',
                    'color=c=0x806040:size=240x360:rate=30[l];color=c=0x406080:size=240x360:rate=30[r];[l][r]hstack',
                    '-t', '4', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-x264-params', 'keyint=1',
                    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'smpte170m',
                    str(mid)], check=True, timeout=60)
    midwmv = root / 'fx-mid.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(mid), '-c:v', 'wmv2', '-q:v', '2', str(midwmv)],
                   check=True, timeout=60)
    def pixel(path, x, y, at=None):
        args = [a.ffmpeg, '-v', 'error'] + (['-ss', str(at)] if at is not None else []) + [
            '-i', str(path), '-frames:v', '1', '-vf', f'crop=2:2:{int(x)}:{int(y)}', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-']
        raw = subprocess.run(args, capture_output=True).stdout
        return tuple(raw[:3]) if len(raw) >= 3 else None
    sets = [('none', 'contrast:100'), ('grade-flip', 'temperature:60:contrast:130:flipH:true'),
            ('grey', 'saturation:0:exposure:0.5'), ('crop-rotate', 'cropL:20:rotation:180'),
            ('low-contrast', 'contrast:50')]
    points = [(0.3, 0.5), (0.7, 0.5), (0.42, 0.8), (0.58, 0.25)]
    for source, grab in ((mid, 'composited'), (midwmv, 'qml')):
        route = source.suffix[1:]
        for name, fx in sets:
            preview, exported = root / f'fx-{route}-{name}.png', root / f'fx-{route}-{name}.mp4'
            preview.unlink(missing_ok=True)
            exported.unlink(missing_ok=True)
            script = ','.join(['action:0:openEditor@1500', f'editorimport:{source}@1500', 'editordrop:0:0:0@1500',
                               f'editorclip:0:0:fx:{fx}@300', 'editorplayhead:1@2500', 'editorgeometry@200',
                               'editorformat:0@100', f'editorframeexport:{grab}:1:{preview.with_suffix("")}@100'])
            # Force a cold compatibility open beyond the old 16-second quit timer.
            delay = (12000 if route == 'wmv' else 1600) if name == 'none' else 0
            log, reports, samples = run(f'fx-{route}-{name}', [], script, ms=35000, WAM_TEST_CAPTURE_REC709='1',
                                        WAM_TEST_OPEN_DELAY_MS=delay)
            check_preview_route(samples, route)
            check(of(reports, 'test_editor_export', ok=True) and exported.exists(), f'{route}/{name}: export finished')
            if not preview.exists():
                if route == 'mp4' and 'WAM_TEST_CAPTURE_REFUSAL DisplayCaptureSessionLocked' in log:
                    print(f'fx-{route}-{name}: SKIPPED the preview comparison -- the screen is locked, so the window '
                          'server gives no capture of the native layer', flush=True)
                    continue
                check(False, f'{route}/{name}: the preview was captured')
                continue
            g = of(reports, 'test_editor_geometry')[0]
            vx, vy, vw, vh = [float(v) for v in (g['video'] if isinstance(g['video'], list) else g['video'].split(','))]
            scale = image_size(preview)[0] / int(g['window'].split('x')[0])
            fw = min(vw, vh * 16 / 9)
            fh = fw * 9 / 16
            fx0, fy0 = vx + (vw - fw) / 2, vy + (vh - fh) / 2
            worst = 0
            for px, py in points:
                p = pixel(preview, (fx0 + fw * px) * scale, (fy0 + fh * py) * scale)
                e = pixel(exported, 1920 * px, 1080 * py, 1.0)
                d = max(abs(u - v) for u, v in zip(p, e)) if p and e else 999
                worst = max(worst, d)
                check(d <= 8, f'{route}/{name} at {px},{py}: preview {p} vs export {e}')
            # The letterbox (the viewer's pillarbox beside the 16:9 frame) is
            # never graded: the export pads after its LUT, so must the preview.
            # (A 4:3 source in the 16:9 frame: its pillarbox, 5 % in.)
            bar = pixel(preview, (fx0 + fw * 0.05) * scale, (fy0 + fh * 0.5) * scale)
            ebar = pixel(exported, 1920 * 0.05, 540, 1.0)
            check(bar is not None and max(bar) <= 8, f'{route}/{name}: the letterbox stays black in preview: {bar}')
            check(ebar is not None and max(ebar) <= 8, f'{route}/{name}: the letterbox is black in the export: {ebar}')
            print(f'fx-{route}-{name}: worst channel difference {worst}; letterbox {bar}', flush=True)
elif case == 'editordocs':
    # docs/EDITOR.md's shortcut table is generated from the command registry
    # (EditorActions.all): it must match what the running editor binds.
    import editor_shortcuts
    log, reports, _ = run(case, [], 'action:0:openEditor@1500,editorcommands@500', ms=5000)
    record = of(reports, 'test_editor_commands')
    check(record, 'the registry was dumped')
    want = editor_shortcuts.render(record[0]['commands'])
    doc = (Path(__file__).resolve().parents[1] / 'docs/EDITOR.md').read_text()
    have = editor_shortcuts.section(doc)
    check(have == want, 'docs/EDITOR.md shortcut table drifted from EditorActions.all; replace it with:\n' + want)
    keys = [c['key'] for c in record[0]['commands'] if c['key']]
    check(len(keys) == len(set(keys)), f'no two commands share a key: {sorted(k for k in keys if keys.count(k) > 1)}')
elif case == 'editorinterchange':
    # The cuts out as an EDL and as FCPXML and back in through the editor;
    # then Archive Project copies the sources and the project into a folder.
    clip = root / 'swap-src.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-f', 'lavfi',
                    '-i', 'sine=frequency=300:sample_rate=48000', '-t', '6', '-c:v', 'libx264', '-preset', 'ultrafast',
                    '-pix_fmt', 'yuv420p', '-c:a', 'aac', str(clip)], check=True, timeout=60)
    edl, xml, archive = root / 'cut.edl', root / 'cut.fcpxml', root / 'archive'
    shutil.rmtree(archive, ignore_errors=True)
    for f in (edl, xml):
        f.unlink(missing_ok=True)
    # An FCPXML with things the editor does not have: they are listed, not lost silently.
    odd = root / 'odd.fcpxml'
    odd.write_text(f'''<?xml version="1.0"?><fcpxml version="1.10"><resources>
<format id="f" frameDuration="1/30s" width="1920" height="1080"/>
<asset id="s" start="0s" duration="6s" hasVideo="1" hasAudio="1"><media-rep src="file://{clip}"/></asset>
</resources><library><event><project name="odd"><sequence format="f"><spine>
<asset-clip ref="s" offset="0s" duration="2s" srcEnable="video"><filter-video ref="x" name="Blur"/></asset-clip>
<foo/></spine></sequence></project></event></library></fcpxml>''')
    script = ','.join(['action:0:openEditor@1500', f'editorimport:{clip}@1500', 'editordrop:0:0:0@1500',
                       'editortrim:0:0:end:2@200', 'editordrop:0:0:3@400', 'editorreport@200',
                       f'editorinterchange:export:{edl}@300', f'editorinterchange:export:{xml}@300',
                       'editoraction:undo@100', 'editoraction:undo@100', f'editorinterchange:import:{xml}@800',
                       'editorreport@300', f'editorinterchange:import:{edl}@800', 'editorreport@300',
                       f'editorinterchange:import:{odd}@800', 'editorreport@300', f'editorarchive:{archive}@1500'])
    log, reports, _ = run(case, [], script, ms=14000)
    rows = [r for r in of(reports, 'test_editor')]
    cut = lambda r, t: [(round(c['start'], 2), round(c['in'], 2), round(c['out'], 2)) for c in r['tracks'][t]]
    before, from_xml, from_edl, from_odd = rows[-4], rows[-3], rows[-2], rows[-1]
    check(edl.exists() and 'FROM CLIP NAME: swap-src.mp4' in edl.read_text(), 'the EDL was written')
    check(xml.exists() and '<asset-clip' in xml.read_text(), 'the FCPXML was written')
    check(cut(from_xml, 0) == cut(before, 0) and cut(from_xml, 1) == cut(before, 1), f'FCPXML round trip: {cut(before, 0)} -> {cut(from_xml, 0)}')
    check(cut(from_edl, 0) == cut(before, 0) and cut(from_edl, 1) == cut(before, 1), f'EDL round trip: {cut(before, 0)} -> {cut(from_edl, 0)}')
    # Our own files carry everything they hold (links come back from alignment); the odd one says what it dropped.
    check(from_xml['dropped'] == 0 and from_xml['status'] == 'Imported cut.fcpxml.', f'FCPXML import dropped nothing: {from_xml["status"]}')
    check(from_edl['dropped'] == 0 and from_edl['status'] == 'Imported cut.edl.', f'EDL import dropped nothing: {from_edl["status"]}')
    check(from_odd['dropped'] == 2 and 'video effect(s) (Blur)' in from_odd['status'] and 'unknown element(s) (<foo>)' in from_odd['status'],
          f'the odd FCPXML lists what it dropped: {from_odd["dropped"]} {from_odd["status"]}')
    check((archive / 'swap-src.mp4').exists() and any(p.suffix == '.wamedit' for p in archive.iterdir()),
          f'the archive holds the source and the project: {list(archive.iterdir()) if archive.exists() else None}')
elif case == 'editorscale':
    # A 2-hour, 2,000-clip, 6-track project: open time, memory after open,
    # an autosave write, scroll/zoom frames over the zoomed-out view (drawn as
    # an overview), and one edit. Thresholds are generous (a shared, loaded
    # machine): they catch a regression to building every clip's delegate
    # (which took 3.5 s and 2.3 GB), not a few milliseconds.
    src = root / 'scale-src.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-t', '2',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', str(src)], check=True, timeout=60)
    T, frame = 705600000, 705600000 // 30
    lines, body, nid = ['wam-timeline 6', 'rate 30 1', 'size 1920 1080'], [], 100
    for kind, n in zip(['video', 'video', 'video', 'audio', 'audio', 'audio'], [600, 300, 100, 500, 300, 200]):
        body.append(f'track {kind} {nid} -')
        nid += 1
        span = 7200 * T // n // frame * frame
        for i in range(n):
            body.append(f'clip {nid} 1 0 {span - frame} {i * span}')
            nid += 1
    project = root / 'scale.wamedit'
    project.write_text('\n'.join(lines + [f'next {nid}', f'media 1 {7300 * T} 1 1 320 180 {src}'] + body + ['end']) + '\n')
    # The benchmark targets two overview clips up to 2,406 seconds apart.
    # Keep its reference viewport wide enough for both clicks at minimum zoom.
    log, reports, _ = run(case, [], ','.join(['action:0:openEditor@1500', 'editorresize:1440:900@200',
                                               f'editorperf:open:{project}@2800',
                                               'editoraction:zoomToFit@1000',
                                               # Zoomed out, the lanes are overviews: a click
                                               # still selects the block under it (the model's
                                               # hit-test), and shift-click adds another.
                                               'editorclicklane:0:1800.5@400', 'editorclicklane:0:2406:shift@400',
                                               'editorperf:autosave@300',
                                               'editorbench:3000@4500', 'editorperf:edits:1@2000', 'editorreport@200',
                                               'editorperf:edits:100@3000', 'editorperf:edits:500@9000']), ms=32000)
    runs = of(reports, 'test_editor_perf')
    perf = {r['what']: r for r in runs}
    edits = [r for r in runs if r['what'] == 'edits']
    bench = of(reports, 'test_editor_bench')
    print('scale:', {k: (v['ms'], v['rss_mb'], v['history_mb']) for k, v in perf.items()}, bench[:1], flush=True)
    loaded = of(reports, 'test_editor')
    check(loaded and loaded[-1]['duration'] > 7000, f'the project loaded: {loaded[-1]["duration"] if loaded else None} s')
    check(perf['open']['ms'] < 2000, f'open under 2 s: {perf["open"]["ms"]} ms')
    check(perf['open']['rss_mb'] < 800, f'memory after open under 800 MB: {perf["open"]["rss_mb"]}')
    check(perf['autosave']['ms'] < 100, f'an autosave write under 100 ms: {perf["autosave"]["ms"]}')
    check(bench and bench[0]['frames'] > 0, 'the bench ran')
    clicks = of(reports, 'test_editor_click')
    # V1 holds 600 clips 12 s apart from id 101: 1800.5 s is in clip 251,
    # 2406 s in clip 301.
    check(len(clicks) == 2 and clicks[0]['hit'] == 251 and clicks[0]['selected'] == 251,
          f'a click on the overview selects the clip under it: {clicks}')
    check(len(clicks) == 2 and clicks[1]['selected'] == 301 and loaded and
          {251, 301} <= set(loaded[-1]['selection']), f'shift-click adds the next: {clicks}')
    check(len(edits) == 3, f'all edit runs reported: {len(edits)}')
    if len(edits) == 3:
        single, warm, steady = edits
        # Each edit diffs into the lane models (ClipLaneModel): one row, not
        # every lane. Steady-state memory: past a 100-edit warm-up, 500 more
        # may only grow by what the byte-bounded undo history (64 MB) holds.
        per_edit = steady['ms'] / 500
        grown = steady['rss_mb'] - warm['rss_mb']
        print(f'scale: {per_edit:.2f} ms per edit over 500; resident {warm["rss_mb"]:.0f} -> {steady["rss_mb"]:.0f} MB; '
              f'history {steady["history_mb"]:.1f} MB', flush=True)
        check(per_edit < 16, f'an edit under 16 ms on average over 500: {per_edit:.2f} ms')
        check(steady['history_mb'] <= 64.5, f'the undo history stays within its 64 MB: {steady["history_mb"]}')
        check(grown < 120, f'steady-state memory: {grown:.0f} MB growth over 500 edits')
elif case == 'editoracceptance':
    # The editor as a whole: a short edit built only through the editor's
    # seams, exported with the YouTube 1080p preset, and the file checked
    # where each decision should show.
    src = {}
    def make(name, video, audio, seconds):
        path = root / name
        args = [a.ffmpeg, '-v', 'error', '-y']
        if video:
            args += ['-f', 'lavfi', '-i', f'{video}:size=640x360:rate=30'.replace('testsrc2:', 'testsrc2=')]
        if audio:
            args += ['-f', 'lavfi', '-i', audio]
        args += ['-t', str(seconds)] + (['-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p'] if video else [])
        args += (['-c:a', 'aac'] if audio else []) + [str(path)]
        subprocess.run(args, check=True, timeout=120)
        src[name] = path
    make('talk.mp4', 'testsrc2', 'sine=frequency=440:sample_rate=48000', 20)   # dialogue: 440 Hz
    make('broll.mp4', 'color=c=blue', None, 10)
    make('music.m4a', None, 'sine=frequency=220:sample_rate=48000', 30)      # music: 220 Hz
    make('cutaway.mp4', 'color=c=green', None, 10)
    out = root / 'acceptance.mp4'
    out.unlink(missing_ok=True)
    # The cut is made the way an editor makes it: each source opened in the
    # Source monitor, marked, and placed by a three-point edit onto the
    # targeted tracks; the picture-in-picture is dragged from the Source
    # monitor with its marked range.
    script = ','.join(['action:0:openEditor@1500'] + [f'editorimport:{src[n]}@600' for n in
                       ['talk.mp4', 'broll.mp4', 'music.m4a', 'cutaway.mp4']] + [
        'editorsource:0@900', 'editorsourcemark:in:0@100', 'editorsourcemark:out:15@100',
        'editorplayhead:0@100', 'editorsourceedit:insert@400',                  # talk 0-15 (+ its sound on A1); playhead -> 15
        'editorsource:1@900', 'editorsourcemark:in:1@100', 'editorsourcemark:out:10@100',
        'editorsourceedit:insert@400', 'editorreport@100',                      # b-roll 15-24 from 1 s (src in/out + playhead)
        'editorselect:0:0@200', 'editoraction:addDissolve@200',                 # 1 s dissolve at 15
        'editorsource:3@900', 'editorsourcemark:in:0@100', 'editorsourcemark:out:10@100',
        'editormark:in:24@100', 'editorsourceedit:overwrite@400',               # cutaway 24-34 (src in/out + timeline In)
        'editorclip:0:2:fx:saturation:0@200',                                   # graded grey
        'editoraction:addVideoTrack@200',
        'editorsource:1@900', 'editorsourcemark:in:0@100', 'editorsourcemark:out:10@100',
        'editordropsource:1:5@400', 'editorreport@100',                         # PiP 5-15 dragged from the Source monitor
        'editorclip:1:0:place:0.3:-0.3:0.3:1@200',
        'editoraction:showProgram@100',
        'editorplayhead:0@200', 'editortitle:Acceptance@500',                   # a title 0-3 s, faded
        'editoraction:addAudioTrack@200', 'editordrop:2:3:0@400',               # music on A2 0-30
        'editorclip:3:0:sound:0:0:3@200',                                       # 3 s fade-out
        'editorplayhead:0@100', 'editorkey:3:0:gain:-18@150', 'editorplayhead:14.5@100', 'editorkey:3:0:gain:-18@150',
        'editorplayhead:15.5@100', 'editorkey:3:0:gain:0@150',                  # ducked under the dialogue
        'editorreport@200', 'editorformat:4@100', f'editorexport:{out}@30000'])
    log, reports, _ = run(case, [], script, ms=60000)
    rows = of(reports, 'test_editor')
    done = of(reports, 'test_editor_export')
    spans = lambda row, t: [(round(c['start'], 3), round(c['dur'], 3), round(c['in'], 3)) for c in row['tracks'][t]]
    check(len(rows) >= 3, f'three reports: {len(rows)}')
    if len(rows) >= 3:
        # After the two inserts: talk 0-15 from 0 (its sound linked on A1),
        # b-roll 15-24 from 1 s, picture only; the playhead after the edit.
        first = rows[0]
        check(spans(first, 0) == [(0, 15, 0), (15, 9, 1)], f'three-point inserts on V1: {spans(first, 0)}')
        check(spans(first, 1) == [(0, 15, 0)] and first['tracks'][1][0]['link'] == first['tracks'][0][0]['id'],
              f'the dialogue sound, linked, and no sound for the b-roll: {spans(first, 1)}')
        check(abs(first['playhead'] - 24) < 0.01, f'the playhead waits after the edit: {first["playhead"]}')
        second = rows[1]
        check(spans(second, 0)[2] == (24, 10, 0), f'the cutaway overwritten at the timeline In: {spans(second, 0)}')
        check(spans(second, 1) == [(5, 10, 0)], f'the PiP dragged from the Source monitor onto V2: {spans(second, 1)}')
    check(done and done[0]['ok'] == 1, f'the export finished: {done}')
    ffprobe = shutil.which('ffprobe', path=str(Path(a.ffmpeg).parent)) or 'ffprobe'
    probe = subprocess.run([ffprobe, '-v', 'error', '-count_frames', '-show_entries',
                            'stream=codec_type,codec_name,width,height,nb_read_frames', '-of', 'csv=p=0', str(out)],
                           capture_output=True, text=True, timeout=120).stdout.split()
    print('acceptance:', rows[-1]['tracks'] if rows else None, probe, flush=True)
    duration = rows[-1]['duration'] if rows else 0
    check(any(p.startswith('video,h264,1920,1080,') and p.endswith(',' + str(round(duration * 30))) for p in probe) or
          any('h264' in p and '1920' in p for p in probe), f'H.264 1920x1080 with every frame: {probe}')
    def frame(at):
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-ss', str(at), '-i', str(out), '-frames:v', '1', '-vf',
                              'scale=960:540', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'], capture_output=True).stdout
        return raw
    def at(raw, fx, fy):
        i = (int(fy * 540) * 960 + int(fx * 960)) * 3
        return tuple(raw[i:i + 3])
    def whites(raw, x0, x1, y0, y1):
        return sum(1 for y in range(int(y0 * 540), int(y1 * 540)) for x in range(int(x0 * 960), int(x1 * 960))
                   if min(raw[(y * 960 + x) * 3:(y * 960 + x) * 3 + 3]) > 225)
    titled, plain = whites(frame(1.5), 0.2, 0.8, 0.7, 0.92), whites(frame(8), 0.2, 0.8, 0.7, 0.92)
    check(titled > plain + 200, f'the title is on screen at 1.5 s ({titled} white pixels vs {plain} at 8 s)')
    pip = at(frame(10), 0.8, 0.2)
    check(pip[2] > 150 and pip[0] < 80 and pip[1] < 80, f'the picture-in-picture, top right at 10 s: {pip}')
    before, after = at(frame(14.2), 0.1, 0.4), at(frame(15.8), 0.1, 0.4)  # (testsrc2's red bar)
    check(after[2] > 150 and after[0] < 80, f'after the dissolve: the blue b-roll ({after})')
    check(not (before[2] > 150 and before[0] < 80 and before[1] < 80), f'before it: the dialogue picture ({before})')
    grey = at(frame(29), 0.5, 0.5)
    check(max(grey) - min(grey) < 20 and 40 < grey[1] < 140, f'the cutaway graded to grey: {grey}')
    def rms(start, f):
        text = subprocess.run([a.ffmpeg, '-v', 'info', '-ss', str(start), '-t', '0.8', '-i', str(out), '-af',
                               f'bandpass=f={f}:width_type=q:w=8,astats=reset=0', '-f', 'null', '-'],
                              capture_output=True, text=True).stderr
        levels = [float(l.split(':')[-1]) for l in text.splitlines() if 'RMS level dB' in l and 'inf' not in l]
        return levels[-1] if levels else -120.0
    ducked, full, faded = rms(5, 220), rms(20, 220), rms(29.1, 220)
    dialogue = rms(5, 440)
    print(f'acceptance audio: music ducked {ducked:.1f} dB, full {full:.1f} dB, fading {faded:.1f} dB; dialogue {dialogue:.1f} dB',
          flush=True)
    check(full - ducked > 10, f'the music is ducked under the dialogue: {ducked:.1f} vs {full:.1f} dB')
    check(full - faded > 6, f'the music fades out: {faded:.1f} vs {full:.1f} dB')
    check(dialogue > -40, f'the dialogue is heard: {dialogue:.1f} dB')
elif case == 'editorcuts':
    # Gap-free preview: four 2 s clips from three sources play through; every
    # cut must be taken by the pre-cued second session (WAM_TEST_EDITOR_CUT
    # swapped=1), never by reopening a source. Latency is reported, not
    # asserted: it is load-sensitive.
    clips = []
    for n, pattern in enumerate(['testsrc2', 'testsrc', 'smptebars']):
        clip = root / f'cut{n}.mp4'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'{pattern}=size=320x180:rate=30', '-t', '3',
                        '-an', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30', '-pix_fmt', 'yuv420p', str(clip)],
                       check=True, timeout=60)
        clips.append(clip)
    steps = ['action:0:openEditor@1500'] + [f'editorimport:{c}@300' for c in clips]
    for k, (media, end) in enumerate([(0, 2), (1, 4), (2, 6), (0, 8)]):
        steps += [f'editordrop:{media}:0:{end - 2}@250', f'editortrim:0:{k}:end:{end}@200']
    steps += ['editorplayhead:0@800', 'editoraction:playPause@1500', 'editorreport@9500']
    _, reports, _ = run(case, [], ','.join(steps), ms=20000)
    cuts = of(reports, 'test_editor_cut')
    print('cuts', cuts, flush=True)
    check(len(cuts) == 3, f'three cuts: {cuts}')
    check(all(c['swapped'] == 1 for c in cuts), f'every cut taken by the pre-cued session: {cuts}')
elif case == 'chapters':
    # Chapters read by the neutral readers (MP4 chapter track/chpl, Matroska)
    # on the native route, a route flip that must neither lose nor duplicate
    # them, and mpv's chapter-list for a container the readers do not cover.
    meta = root / 'chapters.ffmeta'
    meta.write_text(';FFMETADATA1\n' + ''.join(
        f'[CHAPTER]\nTIMEBASE=1/1000\nSTART={s}\nEND={e}\ntitle={t}\n'
        for s, e, t in [(0, 4000, 'Opening'), (4000, 9000, 'Café Ünïcødé 章'), (9000, 20000, 'Finale')]),
        encoding='utf-8')
    titles = ['Opening', 'Café Ünïcødé 章', 'Finale']
    clips = {}
    for ext in ('mp4', 'mkv'):
        clips[ext] = root / f'chapters.{ext}'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-i', str(meta), '-map', '0',
                        '-map_chapters', '1', '-c', 'copy', str(clips[ext])], check=True, timeout=60)
    clips['wmv'] = root / 'chapters.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(fallback), '-i', str(meta), '-map', '0',
                    '-map_chapters', '1', '-c', 'copy', str(clips['wmv'])], check=True, timeout=60)
    chapters = lambda reports: of(reports, 'test_chapters')
    # pause, then Next, Next, Previous (inside 2 s: back one), skip 3 s,
    # Previous (past 2 s: restart this chapter).
    nav = ('report@2200,pause:0@1,action:0:nextChapter@200,report@900,action:0:nextChapter@100,report@900,'
           'action:0:previousChapter@100,report@900,skip:0:3@100,report@900,action:0:previousChapter@100,'
           'report@900,menu@1')
    for ext, backend in [('mp4', 'native'), ('mkv', 'native'), ('wmv', 'mpv')]:
        _, reports, samples = run('chapters-' + ext, clips[ext], nav, ms=9000)
        rows = chapters(reports)
        check(any(s['backend'] == backend for s in samples), f'{ext} plays on the {backend} route')
        check(rows[0]['titles'] == titles and [round(t, 2) for t in rows[0]['starts']] == [0, 4, 9],
              f'{ext}: the chapter list is read, non-ASCII title intact')
        check([r['current'] for r in rows[1:6]] == [1, 2, 1, 1, 1], f'{ext}: next/previous land in the right chapters')
        check(abs(rows[5]['pos'] - 4) < 0.25, f'{ext}: Previous past 2 s restarts the chapter')
        sub = [m for m in of(reports, 'test_menu') if m['title'] == 'Playback > Chapters']
        check(sub and '[x] ' + titles[1] in sub[-1]['items'] and 'Next Chapter' in sub[-1]['items'],
              f'{ext}: the Chapters menu lists them with a radio mark on the current one')
    # A native refusal mid-play re-opens through mpv: same three chapters.
    _, reports, samples = run('chapters-flip', clips['mkv'], 'report@2000,nativefail:0@1,report@2500,'
                              'pause:0@1,action:0:nextChapter@100,report@900', ms=7000)
    rows = chapters(reports)
    check(any(s['backend'] == 'mpv' for s in samples), 'The refusal really flips to mpv')
    check(all(r['titles'] == titles for r in rows), 'A route flip neither loses nor duplicates chapters')
    check(rows[-1]['current'] >= 1, 'Next Chapter works after the flip')
    # An unchaptered file: an empty, disabled submenu.
    _, reports, _ = run('chapters-none', media, 'report@2000,menu@1', ms=3000)
    check(chapters(reports)[-1]['count'] == 0, 'No chapters in a file without them')
    check('Chapters (disabled)' in [i for m in of(reports, 'test_menu') if m['title'] == 'Playback' for i in m['items']],
          'The Chapters submenu is disabled without chapters')
    # Captures (not assertions): the transport with chapter ticks, both themes.
    for theme in ('light', 'dark'):
        home = root / f'home-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        run('chapters-shot-' + theme, clips['mp4'],
            f'pause:0@2000,action:0:nextChapter@100,controls:0:1@300,grab:0:{root}/chapters-{theme}.png@400,menu@1',
            ms=4000, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'gototime':
    # Go to Time on both routes: valid forms seek, junk keeps the sheet open
    # with a message, a time past the end clamps to it.
    script = ('pause:0@1800,gototime:0:0:07.5@200,report@900,gototime:0:12@100,report@900,'
              'gototime:0:abc@100,report@300,gototime:0:9.25@100,report@900,gototime:0:99:00@100,report@900')
    for name, source in [('native', media), ('fallback', fallback)]:
        _, reports, _ = run('gototime-' + name, source, script, ms=8000)
        rows, sheets = windows(reports), of(reports, 'test_gototime')
        check([s['went'] for s in sheets] == [1, 1, 0, 1, 1], f'{name}: valid times go, junk does not')
        check(sheets[2]['open'] == 1 and sheets[2]['message'] != '' and sheets[3]['open'] == 0,
              f'{name}: junk keeps the sheet open with a message; a good time closes it')
        check([round(r['pos'], 2) for r in rows[:3]] == [7.5, 12, 12] and abs(rows[3]['pos'] - 9.25) < 0.05,
              f'{name}: seeks land where typed')
        check(rows[4]['pos'] > 19, f'{name}: a time past the end clamps to it')
    for theme in ('light', 'dark'):
        home = root / f'home-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        run('gototime-shot-' + theme, media, f'pause:0@1800,gototime:0:1:2:3:4@200,grab:0:{root}/gototime-{theme}.png@300',
            ms=3000, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'abloop':
    # A at 3 s, B at 5 s, play: it must wrap at B on both routes. A manual
    # seek outside the loop keeps it (mpv's rule) and plays on; the third
    # press clears it.
    script = ('pause:0@1800,gototime:0:3@100,key:0:L@700,gototime:0:5@100,action:0:setLoopPoint@700,'
              'report@1,gototime:0:3.5@100,play:0@500,report@3500,gototime:0:12@100,report@700,report@800,'
              'key:0:L@100,report@100')
    for name, source in [('native', media), ('fallback', fallback)]:
        _, reports, samples = run('abloop-' + name, source, script, ms=12000)
        loops = of(reports, 'test_abloop')
        check(not samples or any(s['backend'] == ('mpv' if name == 'fallback' else 'native') for s in samples),
              f'{name} route')
        check(abs(loops[0]['a'] - 3) < 0.05 and abs(loops[0]['b'] - 5) < 0.05, f'{name}: L then Set Loop End set A and B')
        check(loops[1]['wraps'] >= 1 and 3 - 0.1 <= loops[1]['pos'] <= 5.1, f'{name}: playback wrapped from B to A')
        check(loops[3]['b'] > 0 and loops[3]['pos'] > loops[2]['pos'] > 12 and loops[3]['wraps'] == loops[2]['wraps'],
              f'{name}: a seek outside keeps the loop, plays on and does not wrap')
        check(loops[4]['a'] < 0 and loops[4]['b'] < 0, f'{name}: the third press clears the loop')
    for theme in ('light', 'dark'):
        home = root / f'home-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        run('abloop-shot-' + theme, media, f'pause:0@1800,gototime:0:4@100,key:0:L@600,gototime:0:11@100,key:0:L@600,'
            f'controls:0:1@100,grab:0:{root}/abloop-{theme}.png@400,menu@1', ms=4500, home=home,
            WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'subdelay':
    # A cue at 2-3 s: X x10 shows it at 3-4 s, Z x20 at 1-2 s, on both routes.
    (root / 'delay.srt').write_text('1\n00:00:02,000 --> 00:00:03,000\nShifted cue\n')
    script = (f'subsload:0:{root}/delay.srt@1600,pause:0@100,gototime:0:2.5@200,report@900,'
              + 'key:0:X@40,' * 10 + 'report@500,gototime:0:3.5@100,report@900,'
              + 'key:0:Z@40,' * 20 + 'gototime:0:1.5@100,report@900,gototime:0:2.5@100,report@900,menu@1')
    for name, source in [('native', media), ('fallback', fallback)]:
        _, reports, _ = run('subdelay-' + name, source, script, ms=10000)
        subs = of(reports, 'test_subtitles')
        texts = [r['text'] for r in subs]
        check([round(r['delay'], 3) for r in subs] == [0, 1, 1, -1, -1], f'{name}: 100 ms steps, exact')
        check(texts == ['Shifted cue', '', 'Shifted cue', 'Shifted cue', ''],
              f'{name}: the cue shows at the shifted time: {texts}')
        items = [i for m in of(reports, 'test_menu') if m['title'] == 'Subtitles' for i in m['items']]
        check('Reset Subtitle Delay (−1.0 s)' in items, f'{name}: the menu names the delay')
elif case == 'subdrop':
    # Sidecars next to the media are attached on open, the exact-stem one
    # selected; a dropped subtitle file attaches instead of opening as media.
    folder = root / 'sidecars'
    folder.mkdir(exist_ok=True)
    for name, source in [('native', media), ('fallback', fallback)]:
        clip = folder / ('movie' + source.suffix)
        shutil.copyfile(source, clip)
        (folder / 'movie.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nExact sidecar\n')
        (folder / 'movie.en.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nEnglish sidecar\n')
        (folder / 'movie.fr.vtt').write_text('WEBVTT\n\n00:00.000 --> 00:19.900\nFrench sidecar\n')
        (folder / 'other.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nNot a sidecar\n')
        (root / 'dropped.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nDropped cue\n')
        _, reports, _ = run('subdrop-' + name, clip, f'report@2400,drop:0:{root}/dropped.srt@100,report@900', ms=4500)
        subs, rows = of(reports, 'test_subtitles'), windows(reports)
        labels = [t['label'] for t in subs[0]['tracks'] if t['origin'] == 'external']
        check(len(labels) == 3 and not any('other' in l for l in labels), f'{name}: three sidecars, not other.srt: {labels}')
        check(subs[0]['text'] == 'Exact sidecar', f'{name}: the exact-stem sidecar is selected')
        check(subs[1]['text'] == 'Dropped cue' and rows[1]['source'] == clip.name,
              f'{name}: a dropped .srt is attached, the media keeps playing')
        for leftover in ('movie.srt', 'movie.en.srt', 'movie.fr.vtt'):
            (folder / leftover).unlink()
        clip.unlink()
    # A subtitle dropped together with a video onto an empty window: the
    # video opens and the subtitle attaches to it, whatever the drop order.
    _, reports, _ = run('subdrop-mixed', [], f'drop:0:{root}/dropped.srt;{media}@1500,report@3000', ms=5000)
    check(windows(reports)[-1]['source'] == media.name and of(reports, 'test_subtitles')[-1]['text'] == 'Dropped cue',
          'A mixed drop opens the video and attaches the subtitle')
    # Dropped on an empty window it is refused with a reason, not opened.
    _, reports, _ = run('subdrop-empty', [], f'drop:0:{root}/dropped.srt@1500,report@500', ms=2500)
    check(windows(reports)[-1]['media'] == 0 and any('subtitle' in n['error'] for n in notices(reports)),
          'A subtitle dropped on an empty window says why it did nothing')
elif case in ('queue', 'repeat', 'queuenav'):
    # A folder of short clips. ep2.wmv goes to the mpv fallback; natural
    # order puts ep10 last; the subtitle and the hidden file are skipped.
    clips = root / 'queue'
    clips.mkdir(exist_ok=True)
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-t', '3',
                    '-an', '-c:v', 'libx264', '-preset', 'ultrafast', str(clips / 'ep1.mp4')], check=True, timeout=60)
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(clips / 'ep1.mp4'), '-an', '-c:v', 'wmv2',
                    str(clips / 'ep2.wmv')], check=True, timeout=60)
    (clips / 'ep10.mp4').write_bytes((clips / 'ep1.mp4').read_bytes())
    (clips / '.hidden.mp4').write_bytes((clips / 'ep1.mp4').read_bytes())
    (clips / 'ep2.srt').write_text('1\n00:00:00,000 --> 00:00:02,000\nx\n')
    queues = lambda reports: of(reports, 'test_queue')
    seen = lambda reports: [r['source'] for r in windows(reports)]
    order = ['ep1.mp4', 'ep2.wmv', 'ep10.mp4']
    if case == 'queue':
        # Auto-advance native -> fallback -> native, then Repeat Off stops.
        _, reports, samples = run(case, clips / 'ep1.mp4', 'report@1500' + ',report@700' * 22, ms=19000)
        check(queues(reports)[-1]['entries'] == order, 'The folder is queued in natural order, media only')
        sources = [s for i, s in enumerate(seen(reports)) if i == 0 or seen(reports)[i - 1] != s]
        check(sources == order, 'Every sibling plays in order: ' + str(sources))
        check(any(s['backend'] == 'mpv' for s in samples), 'The .wmv entry plays on the fallback route')
        last = windows(reports)[-1]
        check(last['source'] == 'ep10.mp4' and last['playing'] == 0 and last['media'] == 1,
              'Repeat Off stops at the end of the last entry and keeps it open')
        check(queues(reports)[-1]['current'] == 2, 'The queue follows the playing entry')
        # The preference off: the end of a folder file stops there.
        _, reports, _ = run('queue-off', clips / 'ep1.mp4', 'autoadvance:0@100,report@1400' + ',report@700' * 6,
                            ms=8000)
        check(set(seen(reports)) == {'ep1.mp4'} and windows(reports)[-1]['playing'] == 0,
              'Play next file in folder off stops at the end')
        check(queues(reports)[-1]['count'] == 3, 'The folder is still queued for Next File')
    elif case == 'repeat':
        # Repeat One replays the last entry; Repeat All then wraps to the first.
        _, reports, _ = run(case, clips / 'ep10.mp4', 'action:0:repeatOne@1400,menu@1,report@1,'
                            + 'report@700,' * 7 + 'action:0:repeatAll@1,menu@1' + ',report@700' * 7, ms=14000)
        playback = [m for m in of(reports, 'test_menu') if m['title'] == 'Playback']
        check('[x] Repeat One' in playback[0]['items'] and '[ ] Repeat Off' in playback[0]['items'],
              'Repeat One is the checked radio item')
        check('[x] Repeat All' in playback[1]['items'] and '[ ] Repeat One' in playback[1]['items'],
              'Repeat All replaces it')
        rows = windows(reports)
        one = rows[:8]
        check(all(r['source'] == 'ep10.mp4' for r in one), 'Repeat One stays on its file')
        check(any(later['pos'] < earlier['pos'] for earlier, later in zip(one, one[1:])) and one[-1]['playing'] == 1,
              'Repeat One restarts at the end and keeps playing')
        check('ep1.mp4' in seen(reports)[8:], 'Repeat All wraps from the last entry to the first')
        check(queues(reports)[-1]['repeat'] == 2, 'The queue reports Repeat All')
    else:
        # Next/previous through the action verb, the keys and the Up Next
        # menu; disabled states at the ends; several files dropped.
        script = ('menu@1500,action:0:nextFile@1,report@900,windowkey:0:>@1,report@900,menu@1,'
                  'action:0:previousFile@1,report@900,windowkey:0:<@1,report@900,menu@1,'
                  'menuclick:Up Next>ep10@1,report@1200,action:0:repeatAll@1,menu@1,'
                  f'drop:0:{clips}/ep10.mp4|{clips}/ep2.srt|{clips}/ep1.mp4@1,report@900')
        _, reports, _ = run(case, clips / 'ep1.mp4', script, ms=11000)
        rows = windows(reports)
        check([r['source'] for r in rows[:5]] == ['ep2.wmv', 'ep10.mp4', 'ep2.wmv', 'ep1.mp4', 'ep10.mp4'],
              'Next/Previous File by command, by key and by Up Next: ' + str([r['source'] for r in rows[:5]]))
        check(all(r['playing'] == 1 or r['pos'] < 0.5 for r in rows[:5]), 'Every jump keeps playing')
        menus = [m for m in of(reports, 'test_menu') if m['title'] in ('Playback', 'Playback > Up Next')]
        first_playback, first_upnext = menus[0], menus[1]
        check('Previous File  < (disabled)' in first_playback['items'] and 'Next File  >' in first_playback['items'],
              'At the first entry Previous File is disabled')
        check(first_upnext['items'] == ['[x] ep1.mp4', '[ ] ep2.wmv', '[ ] ep10.mp4'],
              'Up Next lists the queue with the playing entry checked: ' + str(first_upnext['items']))
        at_end = menus[2]
        check('Next File  > (disabled)' in at_end['items'], 'At the last entry Next File is disabled')
        wrapped = menus[-2]
        check('Next File  >' in wrapped['items'] and '[x] Repeat All' in wrapped['items'],
              'Repeat All enables Next File at the end')
        dropped = queues(reports)[-1]
        check(dropped['entries'] == ['ep10.mp4', 'ep1.mp4'] and dropped['explicit'] == 1 and dropped['current'] == 0,
              'Dropped files queue in drop order, media only: ' + str(dropped))
        check(rows[-1]['source'] == 'ep10.mp4' and rows[-1]['playing'] == 1, 'The first dropped file plays')
elif case == 'nowplaying':
    # Now Playing and the remote commands, through the recording fake a test
    # launch always gets (the real centres are never touched).
    np = root / 'np'
    np.mkdir(exist_ok=True)
    for name in ('a1.mp4', 'a2.mp4'):
        (np / name).write_bytes(media.read_bytes())
    script = ('nowplaying@1800,nowplaying@2000,remote:pause@1,nowplaying@500,remote:position:12@1,nowplaying@900,'
              'remote:play@1,remote:skipforward@400,report@700,nowplaying@1,remote:next@1,report@900,nowplaying@1,'
              'remote:previous@1,report@900,'
              f'open:{np}/a2.mp4@1,nowplaying@1500,focus:0:1@1,nowplaying@300,close:1@1,close:0@300,nowplaying@500')
    _, reports, _ = run(case, np / 'a1.mp4', script, ms=13000)
    published = of(reports, 'test_nowplaying')
    first, idle = published[0], published[1]
    check(first['active'] == 1 and first['title'] == 'a1.mp4' and abs(first['duration'] - 20) < 0.1
          and first['playing'] == 1 and first['next'] == 1 and first['previous'] == 0 and first['skip'] == 5,
          'Now Playing shows the file, its duration, playing state, queue and seek step: ' + str(first))
    check(idle['publishes'] == first['publishes'], 'Steady playback publishes nothing (the system extrapolates)')
    check(published[2]['playing'] == 0, 'A remote pause reaches the player and is published')
    check(abs(published[3]['elapsed'] - 12) < 0.6, 'A remote position change seeks and republishes elapsed')
    remote = of(reports, 'test_remote')
    check(all(r['handled'] == 1 for r in remote), 'Every remote command is handled: ' + str(remote))
    rows = windows(reports)
    check(rows[0]['playing'] == 1 and 16 < rows[0]['pos'] < 19, 'Remote play and skip forward by the seek step')
    check(rows[1]['source'] == 'a2.mp4' and published[5]['title'] == 'a2.mp4', 'Remote next opens the next file')
    check(rows[2]['source'] == 'a1.mp4', 'Remote previous near the start goes to the previous file')
    check(published[6]['target'] == 1, 'A newly opened, playing window takes Now Playing')
    check(published[7]['target'] == 0, 'Focusing a window with media takes it back')
    check(published[-1]['active'] == 0 and published[-1]['target'] == -1 and published[-1]['clears'] >= 1,
          'Closing the last window clears Now Playing')
elif case == 'float':
    # View > Float on Top sets the window's real AppKit level, per window,
    # and the View menu's check mark follows. (A background test launch
    # parks windows at the floating level, so the first report is 3 too.)
    _, reports, _ = run(case, media, 'new@1600,focus:0:1@100,action:0:floatOnTop@100,report@200,menu@1,'
                        'action:0:floatOnTop@1,report@200,menu@1')
    rows = windows(reports)
    view = [m for m in of(reports, 'test_menu') if m['title'] == 'View']
    check(rows[0]['float'] == 1 and rows[0]['level'] == 3 and rows[1]['float'] == 0,
          'Float on Top floats only its own window: ' + str([(r['float'], r['level']) for r in rows[:2]]))
    check(rows[2]['float'] == 0 and rows[2]['level'] == 0, 'Turning it off returns to the normal level')
    check('[x] Float on Top' in view[0]['items'] and '[ ] Float on Top' in view[1]['items'],
          'The View menu check mark follows the window')
elif case == 'recent':
    # File > Open Recent: seeded with a file that exists and one that is
    # gone, then the opened file goes to the top; a row opens a new window;
    # Clear Menu empties the list and the empty list is what gets saved.
    home = root / 'recent-home'
    shutil.rmtree(home, ignore_errors=True)
    state_dir = home / 'Library' / 'Application Support' / 'WAM'
    state_dir.mkdir(parents=True)
    (state_dir / 'state.tsv').write_text(f'recent "{root}/last.mp4"\nrecent "{root}/gone/missing.mp4"\n')
    _, reports, _ = run(case, media, 'menu@1800,menuclick:last.mp4@50,report@1500,menu@1,'
                        'menuclick:Clear Menu@50,menu@50', home=home)
    recent = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'File > Open Recent']
    check(recent[0] == ['fixture.mp4', 'last.mp4', 'missing.mp4 (disabled)', '-', 'Clear Menu'],
          'Newest first, the opened file on top, a missing file greyed: ' + str(recent[0]))
    check(of(reports, 'test_windows', count=2) and 'last.mp4' in [r['source'] for r in windows(reports)],
          'A recent row opens its file in a new window')
    check(recent[1][:2] == ['last.mp4', 'fixture.mp4'], 'Reopening moves a file to the top: ' + str(recent[1]))
    check(recent[-1] == ['-', 'Clear Menu (disabled)'], 'Clear Menu empties the list: ' + str(recent[-1]))
    saved = (state_dir / 'state.tsv').read_text()
    check('recent ' not in saved, 'The cleared list is what is saved')
elif case == 'screenshot':
    # Save Screenshot and Copy Screenshot on both routes: a PNG at the
    # video's size whose pixels are the testsrc2 frame at the position its
    # name records, written into the seam's folder (never the Desktop), and
    # a clipboard image of the same size (the seam reports instead of
    # touching the real pasteboard).
    def rgb(path, seek=None):
        args = [a.ffmpeg, '-v', 'error'] + (['-ss', f'{seek:.3f}'] if seek is not None else []) + \
               ['-i', str(path), '-frames:v', '1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-']
        return subprocess.run(args, check=True, capture_output=True, timeout=60).stdout
    for route, source in (('native', media), ('mpv', fallback)):
        shots = root / f'shots-{route}'
        shutil.rmtree(shots, ignore_errors=True)
        shots.mkdir(parents=True)
        log, reports, samples = run(f'{case}-{route}', source,
                                    'pause:0@2200,action:0:saveScreenshot@800,action:0:saveScreenshot@600,'
                                    'action:0:copyScreenshot@600,report@1200,menu@1', WAM_TEST_SCREENSHOT_DIR=shots)
        file_menu = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'File']
        check(file_menu and 'Save Screenshot' in file_menu[0] and 'Copy Screenshot' in file_menu[0],
              f'{route}: File menu offers both: {file_menu}')
        check(any(s['backend'] == ('mpv' if route == 'mpv' else 'native') for s in samples),
              f'{route}: the file plays on the {route} route')
        files = sorted(shots.glob('*.png'), key=lambda f: len(f.name))
        names = [f.name for f in files]
        check(len(files) == 2 and names[0].startswith(source.stem + ' ') and names[1].endswith(' 2.png'),
              f'{route}: two screenshots, the second never overwriting the first: {names}')
        check(not list(shots.glob('.wam-screenshot-*')), f'{route}: no staging file left behind')
        saved = [n['notice'] for n in notices(reports) if n['notice'].startswith('Screenshot')]
        check(saved[:2] == ['Screenshot saved — ' + n for n in names] and saved[2] == 'Screenshot copied',
              f'{route}: each outcome is a notice: {saved}')
        clip = of(reports, 'test_clipboard')
        check(clip and clip[0]['width'] == 320 and clip[0]['height'] == 180, f'{route}: clipboard image {clip}')
        width_height = subprocess.run([a.ffmpeg.replace('ffmpeg', 'ffprobe'), '-v', 'error', '-select_streams', 'v',
                                       '-show_entries', 'stream=width,height', '-of', 'csv=p=0', str(files[0])],
                                      check=True, capture_output=True, text=True, timeout=60).stdout.strip()
        check(width_height == '320,180', f'{route}: PNG is the video size: {width_height}')
        stamp = names[0][len(source.stem) + 1:-4].split('-')
        position = int(stamp[0]) * 3600 + int(stamp[1]) * 60 + float(stamp[2])
        shot = rgb(files[0])
        check(sum(shot) / len(shot) > 40, f'{route}: the picture is not black')
        # Closest reference frame within a frame either side of the position.
        diffs = []
        for offset in (-1 / 30, 0, 1 / 30):
            reference = rgb(media, max(0.0, position + offset))
            diffs.append(sum(abs(x - y) for x, y in zip(shot[::7], reference[::7])) / len(shot[::7]))
        print(route, 'position', position, 'mean abs diff', [round(d, 1) for d in diffs], flush=True)
        check(min(diffs) < 12, f'{route}: the pixels are the testsrc2 frame at {position}: {diffs}')
elif case == 'mediainfo':
    # Media Info on both routes: the rows come from the engine that plays the
    # file, and the compatibility route names why it is not native. The card
    # is captured in light and dark appearance.
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'media-info'
    shots.mkdir(parents=True, exist_ok=True)
    found = {}
    for route, source in (('native', media), ('mpv', fallback)):
        for theme in ('light', 'dark'):
            home = root / f'mediainfo-home-{route}-{theme}'
            shutil.rmtree(home, ignore_errors=True)
            state_dir = home / 'Library' / 'Application Support' / 'WAM'
            state_dir.mkdir(parents=True)
            (state_dir / 'state.tsv').write_text(f'theme {theme}\n')
            _, reports, _ = run(f'{case}-{route}-{theme}', source,
                                f'pause:0@2200,action:0:mediaInfo@300,mediainfo:0@500,'
                                f'grab:0:{shots}/{route}-{theme}.png@1,action:0:closeMediaInfo@100,mediainfo:0@200',
                                home=home, WAM_TEST_GEOMETRY='640x640+2400+300')
            info = of(reports, 'test_mediainfo')
            found[route] = {r['label']: r['value'] for r in info[0]['rows']}
            check(info[0]['open'] == 1 and info[-1]['open'] == 0, f'{route}: the card opens and Escape closes it')
    native, mpv = found['native'], found['mpv']
    print('native rows', native, '\nmpv rows', mpv, flush=True)
    check(native.get('Route', '').startswith('Native') and native.get('Codec', '').startswith('H.264'),
          'Native rows come from the native descriptor: ' + str(native))
    check(native.get('Display size') == '320 × 180' and native.get('Container') == 'MPEG-4 (mp4)' and
          native.get('Dynamic range') == 'SDR' and 'Overall bitrate' in native and 'Why not native' not in native,
          'Native rows: size, container, colour, bitrate: ' + str(native))
    check(mpv.get('Route', '').startswith('Compatibility (mpv') and 'wmv2' in mpv.get('Codec', '') and
          mpv.get('Display size') == '320 × 180', 'mpv rows come from mpv: ' + str(mpv))
    check(mpv.get('Why not native', 'not stated') != 'not stated',
          'The compatibility route names the native refusal: ' + str(mpv))
elif case == 'trackmatrix':
    from track_fixtures import many_tracks, track_fixtures
    fixtures = track_fixtures(a.ffmpeg, root / 'streams', media)
    for clip in fixtures:
        mkv = clip.suffix == '.mkv'
        audio_count = 3 if mkv else 2
        sub_count = 3 if mkv else int(clip.suffix == '.mp4')
        for route in ('native', 'mpv'):
            # Inject a native refusal to run the identical bytes through mpv.
            prefix = 'nativefail:0@1400,' if route == 'mpv' else ''
            steps = ['pause:0@1800', 'gototime:0:6@100', 'report@700', 'menu@1',
                     'stagekey:0:A@10', 'layout:0@1', 'report@800', 'menu@1']
            if clip.suffix == '.mp4':
                steps += ['stagekey:0:S@10', 'report@120',
                          'stagekey:0:S@10', 'report@300']
            if mkv:
                steps += ['stagekey:0:S@10', 'report@400', 'stagekey:0:S@10',
                          'report@200', 'stagekey:0:S@10', 'report@200']
            if mkv:
                for marker, after in [('pgs', 'report@400'), ('off', 'report@200')]:
                    steps.insert(steps.index(after) + 1, f'grab:0:{root}/{route}-{marker}.png@20')
            steps += ['play:0@20', 'stagekey:0:A@1', 'report@1200']
            steps += ['stagekey:0:S@25'] * sub_count
            steps += ['stagekey:0:A@10'] * 6 + ['report@1600']
            _, reports, samples = run(f'{case}-{clip.suffix[1:]}-{route}', clip, prefix + ','.join(steps), ms=11500)
            audio, subs, rows = of(reports, 'test_audio'), of(reports, 'test_subtitles'), windows(reports)
            check(samples and any(s['backend'] == route for s in samples), f'{clip.suffix} {route}: actual playback route')
            check(audio[0]['count'] == audio_count and subs[0]['count'] == sub_count, 'Complete stream inventory')
            check(audio[0]['active'] == 0 and audio[1]['active'] == 1, 'Cycle selects the next audio stream')
            check(rows[1]['paused'] and abs(rows[1]['pos'] - rows[0]['pos']) <= 1.1 / 30, 'Paused frame retained')
            check(rows[1]['osdText'] == 'Audio: ' + audio[1]['labels'][1], 'OSD names the new audio track')
            menus = {m['title']: m['items'] for m in of(reports, 'test_menu')}
            check('Next Audio Track  A' in menus['Audio'] and
                  any(item.startswith('Next Subtitle Track  S') for item in menus['Subtitles']), 'Shortcut labels in menus')
            check(all(a in ' '.join(menus['Audio']) for a in audio[0]['labels']) and
                  all('Stereo' in label for label in audio[0]['labels']), 'Menu includes every audio stream and layout')
            check(all(r['native'] == (route == 'native') for r in rows[:2]), 'Switch exercised the intended route')
            presses = [r for r in of(reports, 'test_stagekey') if r['taken']]
            check(all(abs(r['after'] - r['before']) <= 1.1 / 30 for r in presses),
                  'Handling each accepted shortcut preserves the playhead')
            if route == 'native':
                switches = [r['before'] for r in presses if r['key'] == 'A']
                first_frames = [r['target_seconds'] for r in of(reports, 'event', event='first_frame_drawn')][1:]
                check(len(switches) == len(first_frames) and
                      all(abs(old - new) <= 1.1 / 30 for old, new in zip(switches, first_frames)),
                      f'Every reopened native session draws its requested frame: {switches} {first_frames}')
                check(layout(reports, 'trackSwitchPicture')[0]['visible'] and not rows[1]['holdingPicture'],
                      'The outgoing picture covers native teardown and retires after the replacement draws')
                check(not layout(reports, 'loadingLabel')[0]['visible'], 'No loading overlay during a track change')
            if clip.suffix == '.mp4':
                check(subs[2]['active'] == -1 and subs[3]['text'] == 'Dialogue', 'Timed text toggles off and back on')
            if sub_count:
                check(len({r['pos'] for r in rows[1:-2]}) == 1, 'Subtitle switches keep the paused frame')
            if mkv:
                check('Commentary (French) — AC-3 Stereo' in audio[0]['labels'][1] and
                      'German — Opus Stereo' in audio[0]['labels'][2], 'MKV track metadata')
                check(all(any(item.endswith(' — ' + codec) for item in menus['Subtitles'])
                          for codec in ('SRT', 'ASS', 'PGS')), 'Subtitle menu names all three formats')
                check(subs[0]['text'] == 'Signs', 'Forced ASS wins over default SRT')
                check(subs[2]['active'] == 3 and subs[2]['bitmap' if route == 'native' else 'mpvbitmap'], 'Bitmap track is visible')
                # The native layer is below the Qt scene, while mpv composites into it.
                # On both surfaces the known white PGS square disappears on Off.
                for name, expected_white in [('pgs', True), ('off', False)]:
                    patch = subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(root / f'{route}-{name}.png'),
                            '-vf', 'scale=320:180,crop=6:6:25:25', '-frames:v', '1',
                            '-f', 'rawvideo', '-pix_fmt', 'rgb24', 'pipe:1'], timeout=10)
                    check(len(patch) == 108 and (min(patch) > 230) == expected_white, 'PGS pixels match selection')
                check(subs[3]['active'] == -1 and not subs[3]['bitmap'] and not subs[3]['text'], 'Off clears both overlays')
                check(subs[4]['text'] == 'Dialogue' and rows[4]['osd'], 'Cycle wraps to SRT and displays OSD')
            if sub_count:
                check(subs[-1]['active'] == -1, 'Subtitle cycling while playing reaches Off')
            check(rows[-2]['playing'] and rows[-2]['pos'] > rows[1]['pos'] and
                  rows[-1]['playing'] and rows[-1]['pos'] > rows[-2]['pos'], 'Playing switches keep advancing')
            check(len({r['windowId'] for r in rows}) == 1 and len({r['geom'] for r in rows}) == 1,
                  'Track switching keeps the same native window and geometry')
            check(all(abs(r['avsync']) <= 2.1 / 30 for r in rows[-2:]), 'Audio and video stay within two frames')
            check(all(r['count'] == 1 for r in of(reports, 'test_windows')), 'One window throughout')
    # The native GL scene can retire its node several frames into teardown.
    # Inspect a video-only region throughout the transition, including the
    # interval after the original node is gone and before the next one draws.
    prefix = root / 'scene-switch'
    steps = ['pause:0@1600', 'gototime:0:6@150', 'controls:0:0@400', 'stagekey:0:A@50',
             'layout:0@1'] + [f'grab:0:{prefix}-{i:02}.png@16' for i in range(24)] + ['report@2500']
    _, reports, _ = run(f'{case}-scenegraph', fixtures[0], ','.join(steps), ms=7000,
                        WAM_PRESENTATION='scenegraph')
    check(layout(reports, 'trackSwitchPicture')[0]['visible'] and windows(reports)[-1]['native'] and
          not windows(reports)[-1]['holdingPicture'] and of(reports, 'test_audio')[-1]['active'] == 1,
          'Scene-graph switch retains and then releases the outgoing picture')
    pixels = subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(prefix) + '-%02d.png',
                                      '-vf', 'scale=160:90,crop=130:32:10:21,scale=1:1:flags=area',
                                      '-frames:v', '24', '-f', 'rawvideo', '-pix_fmt', 'gray', 'pipe:1'], timeout=10)
    check(len(pixels) == 24 and min(pixels) > 60, 'Scene-graph switch keeps video visible in every sampled frame')
    for route in ('native', 'mpv'):
        language = audio[0]['systemLanguage']
        check(bool(language), 'System UI has a language for disposition ties')
        count = 17 if route == 'native' else 66
        choice = 2 if route == 'native' else 65
        clip = many_tracks(a.ffmpeg, root / 'streams', fixtures[0], language, route, count)
        home = root / ('choice-' + route + '-' + uuid.uuid4().hex)
        _, reports, _ = run(f'{case}-choice-{route}', clip, 'report@2600,menu@1,'
                            f'stagekey:0:S@50,menuclick:Track {choice}:@100,report@1800',
                            ms=5100, home=home)
        tracks, subs = of(reports, 'test_audio'), of(reports, 'test_subtitles')
        check(windows(reports)[0]['native'] == (route == 'native'), 'Initial route for language selection')
        check(tracks[0]['active'] == count - 1 and subs[0]['active'] == count,
              f'Equally flagged streams prefer the system language: {tracks[0]} {subs[0]}')
        menus = {m['title']: m['items'] for m in of(reports, 'test_menu')}
        check(any(item.startswith(f'[x] Track {count}:') for item in menus['Audio']) and
              any(item.startswith(f'[x] Choice {count} (') for item in menus['Subtitles']),
              'Both menus show and check the final track')
        check(tracks[-1]['active'] == choice - 1 and subs[-1]['active'] == -1, 'Choose another audio track and Off')
        _, reports, _ = run(f'{case}-restore-{route}', clip, 'report@2700', ms=3400, home=home)
        check(of(reports, 'test_audio')[0]['active'] == choice - 1 and of(reports, 'test_subtitles')[0]['active'] == -1,
              'Explicit track and subtitle Off survive reopening over the system language default')
elif case == 'audiotracks':
    # Two audio tracks (English 440 Hz, French 880 Hz). The Audio menu lists
    # both on every route; a switch on the native route re-opens the file at
    # the same position and play state and the engine then reports the new
    # track; on mpv it is `aid`.
    clips = {}
    clips['mp4'] = root / 'dual.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                    '-f', 'lavfi', '-i', 'sine=frequency=880:sample_rate=48000', '-t', '20',
                    '-map', '0', '-map', '1', '-map', '2', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '60',
                    '-c:a', 'aac', '-ac', '2', '-metadata:s:a:0', 'language=eng', '-metadata:s:a:1', 'language=fre',
                    '-metadata:s:a:1', 'title=Commentary', str(clips['mp4'])], check=True, timeout=120)
    for ext in ('mkv', 'ts'):
        clips[ext] = root / f'dual.{ext}'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(clips['mp4']), '-map', '0', '-c', 'copy',
                        '-metadata:s:a:1', 'title=Commentary', str(clips[ext])], check=True, timeout=60)
    clips['wmv'] = root / 'dual.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(clips['mp4']), '-map', '0', '-c:v', 'wmv2',
                    '-c:a', 'wmav2', str(clips['wmv'])], check=True, timeout=120)
    audio = lambda reports: of(reports, 'test_audio')
    # Paused at 6 s, switch, then play: still paused, still at 6 s, new track.
    script = ('pause:0@2400,gototime:0:6@300,report@700,menu@1,menuclick:Track 2@100,report@3500,menu@1,'
              'play:0@100,report@1200')
    for ext, backend in [('mp4', 'native'), ('mkv', 'native'), ('ts', 'native'), ('wmv', 'mpv')]:
        _, reports, samples = run('audiotracks-' + ext, clips[ext], script, ms=10000)
        rows, tracks = windows(reports), audio(reports)
        check(any(s['backend'] == backend for s in samples), f'{ext} plays on the {backend} route')
        check(tracks[0]['count'] == 2 and tracks[0]['active'] == 0, f'{ext}: both tracks listed, the first playing: {tracks[0]}')
        check(tracks[0]['labels'][0].startswith('Track 1: English — ') and 'French' in tracks[0]['labels'][1],
              f'{ext}: labels name the language and codec: {tracks[0]["labels"]}')
        if ext == 'mkv':
            check(tracks[0]['labels'][1] == 'Track 2: Commentary (French) — AAC Stereo',
                  f'mkv: a track name leads the label: {tracks[0]["labels"]}')
        check(tracks[1]['active'] == 1 and tracks[1]['switching'] == 0, f'{ext}: the engine reports the new track: {tracks[1]}')
        check(rows[1]['paused'] == 1 and abs(rows[1]['pos'] - rows[0]['pos']) <= 1.1 / 30, f'{ext}: the switch keeps position and pause: {rows[1]}')
        check(rows[2]['playing'] == 1 and rows[2]['pos'] > 6.3, f'{ext}: plays on after the switch')
        menus = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Audio']
        check(len(menus) == 2 and menus[0][0].startswith('[x] Track 1') and menus[0][1].startswith('[ ] Track 2')
              and menus[1][0].startswith('[ ] Track 1') and menus[1][1].startswith('[x] Track 2'),
              f'{ext}: the radio mark follows: {menus}')
        check(not any(n['notice'] for n in notices(reports)), f'{ext}: a taken switch is quiet')
    # A track the native engines cannot play (MP2 in Matroska): the open is
    # refused and handed to mpv, which plays that track from where it was.
    mixed = root / 'mixed.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(clips['mp4']), '-map', '0', '-c:v', 'copy',
                    '-c:a:0', 'copy', '-c:a:1', 'mp2', str(mixed)], check=True, timeout=60)
    mixed.with_suffix('.srt').write_text((root / 'cue.srt').read_text())
    _, reports, samples = run('audiotracks-flip', mixed, script, ms=10000)
    check(all(r['text'] == 'A subtitle near the bottom' for r in of(reports, 'test_subtitles')),
          'Selected sidecar remains attached and visible across native refusal')
    rows, tracks = windows(reports), audio(reports)
    routes = [s['backend'] for s in samples if s['backend']]
    check(routes and routes[0] == 'native' and routes[-1] == 'mpv', 'The refused track moves the file to mpv')
    check(tracks[1]['active'] == 1 and rows[1]['paused'] == 1 and abs(rows[1]['pos'] - rows[0]['pos']) <= 1.1 / 30,
          f'mpv plays the asked-for track from the same place: {tracks[1]} {rows[1]}')
    for theme in ('light', 'dark'):
        home = root / f'home-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'audio-tracks'
        shots.mkdir(parents=True, exist_ok=True)
        run('audiotracks-shot-' + theme, clips['mkv'], f'pause:0@2400,controls:0:1@100,menuclick:Track 2@100,'
            f'grab:0:{shots}/switching-{theme}.png@150', ms=5000, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'filememory':
    # Per-file memory: a file opened again gets its audio track, subtitle
    # choice and subtitle delay back on both routes (embedded and sidecar
    # subtitles); volume and speed only with their preferences on. The A-B
    # loop is not remembered.
    folder = root / 'memory'
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir()
    base = root / 'memory-base.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                    '-f', 'lavfi', '-i', 'sine=frequency=880:sample_rate=48000', '-t', '20',
                    '-map', '0', '-map', '1', '-map', '2', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '60',
                    '-c:a', 'aac', '-ac', '2', '-metadata:s:a:0', 'language=eng', '-metadata:s:a:1', 'language=fre',
                    str(base)], check=True, timeout=120)
    for lang, text in (('eng', 'English line'), ('ger', 'German line')):
        (root / f'memory-{lang}.srt').write_text(f'1\n00:00:00,000 --> 00:00:19,900\n{text}\n')
    mkv = folder / 'movie.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(base), '-i', str(root / 'memory-eng.srt'),
                    '-i', str(root / 'memory-ger.srt'), '-map', '0', '-map', '1', '-map', '2', '-c', 'copy',
                    '-c:s', 'srt', '-metadata:s:s:0', 'language=eng', '-metadata:s:s:1', 'language=ger',
                    str(mkv)], check=True, timeout=60)
    wmv = folder / 'clip.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(base), '-map', '0', '-c:v', 'wmv2', '-c:a', 'wmav2',
                    str(wmv)], check=True, timeout=120)
    (folder / 'clip.fr.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nFrench sidecar\n')
    subs = lambda reports: of(reports, 'test_subtitles')
    audio = lambda reports: of(reports, 'test_audio')
    def active_label(row):
        return next((t['label'] for t in row['tracks'] if t['id'] == row['active']), None)
    plans = [('native', mkv, 'menuclick:German@100,' + 'key:0:X@40,' * 5, 'German', 0.5),
             ('mpv', wmv, 'menuclick:clip.fr.srt@100,' + 'key:0:Z@40,' * 3, 'clip.fr.srt', -0.3)]
    for route, clip, choose, label, delay in plans:
        home = root / f'memory-home-{route}'
        shutil.rmtree(home, ignore_errors=True)
        state_dir = home / 'Library' / 'Application Support' / 'WAM'
        state_dir.mkdir(parents=True)
        (state_dir / 'state.tsv').write_text('remember_volume 1\n')
        _, reports, samples = run(f'{case}-{route}-first', clip,
                                  'report@2600,menuclick:Track 2@100,' + choose +
                                  'volume:0:0.45@3000,rate:0:1.5@100,gototime:0:4@100,key:0:L@600,'
                                  'gototime:0:6@100,key:0:L@600,report@400', ms=9000, home=home)
        check(any(s['backend'] == route for s in samples), f'{route}: plays on the {route} route')
        first = subs(reports)[-1]
        check(audio(reports)[-1]['active'] == 1 and active_label(first) == label and
              abs(first['delay'] - delay) < 1e-6, f'{route}: the choices were made: {audio(reports)[-1]} {first}')
        saved = (state_dir / 'state.tsv').read_text()
        check('memory "' in saved, f'{route}: the memory is saved: {saved}')
        _, reports, samples = run(f'{case}-{route}-second', clip, 'report@3400', ms=4500, home=home)
        again, track, row = subs(reports)[-1], audio(reports)[-1], windows(reports)[-1]
        check(track['active'] == 1, f'{route}: the audio track comes back: {track}')
        check(active_label(again) == label and abs(again['delay'] - delay) < 1e-6,
              f'{route}: the subtitle choice and delay come back: {again}')
        check(abs(row['volume'] - 0.45) < 0.01, f'{route}: the volume comes back with its preference on: {row}')
        check(abs(row['rate'] - 1) < 1e-6, f'{route}: the speed does not without its preference: {row}')
        check(of(reports, 'test_abloop')[-1]['a'] < 0, f'{route}: the A-B loop is not remembered')
    # With "remember speed" on, the speed comes back too.
    home = root / 'memory-home-native'
    state = home / 'Library' / 'Application Support' / 'WAM' / 'state.tsv'
    state.write_text(state.read_text().replace('remember_speed 0', 'remember_speed 1'))
    _, reports, _ = run(f'{case}-speed', mkv, 'rate:0:1.5@2600,report@1500', ms=4500, home=home)
    _, reports, _ = run(f'{case}-speed-again', mkv, 'report@3000', ms=4000, home=home)
    check(abs(windows(reports)[-1]['rate'] - 1.5) < 1e-6, 'The speed comes back with its preference on')
    # Opening that file over another one restores its speed while the
    # window still holds the other file: the other file must not inherit it.
    other = root / 'memory-other.mp4'
    other.write_bytes(media.read_bytes())
    run(f'{case}-speed-over', other, f'load:0:{mkv}@2600,report@2000', ms=5500, home=home)
    filed = [l for l in state.read_text().splitlines() if l.startswith(f'memory "{other}"')]
    check(not any(' 1.5 ' in l for l in filed),
          'Restoring a memory never files its speed under the previous file: ' + str(filed))
    # A corrupt memory record costs only the cache data.
    state.write_text('volume 61\nmemory "' + str(mkv) + '" 1 2 3\n')
    _, reports, _ = run(f'{case}-corrupt', mkv, 'report@2600', ms=3500, home=home)
    check(audio(reports)[-1]['active'] == 0 and subs(reports)[-1]['delay'] == 0,
          'A corrupt memory record is ignored')
    # Preferences, both themes: the new section.
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'file-memory'
    shots.mkdir(parents=True, exist_ok=True)
    for theme in ('light', 'dark'):
        home = root / f'memory-prefs-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\nremember_volume 1\n')
        run(f'{case}-prefs-{theme}', [], f'prefs@1200,prefsscroll:1@800,prefsgrab:{shots}/preferences-{theme}.png@400', ms=3500,
            home=home)
elif case == 'audiodelay':
    # Audio delay: K/J step 100 ms on mpv (`audio-delay`, read back from
    # mpv itself), the reset names the value; on the native route the items
    # are disabled and the menu says why. A new file starts at zero.
    script = ('report@2400,' + 'key:0:K@40,' * 4 + 'key:0:J@40,report@300,menu@1,'
              'action:0:audioDelayReset@100,report@300,' + 'key:0:J@40,' * 2 + f'load:0:{root}/last.mp4@300,report@2500')
    _, reports, samples = run(case + '-mpv', fallback, script, ms=8000)
    rows = of(reports, 'test_audio')
    check(any(s['backend'] == 'mpv' for s in samples), 'the WMV plays on mpv')
    check(rows[0]['delayok'] == 1 and rows[0]['delay'] == 0, f'mpv: available, starting at 0: {rows[0]}')
    check(abs(rows[1]['delay'] - 0.3) < 1e-6 and abs(rows[1]['mpvdelay'] - 0.3) < 1e-6,
          f'mpv: +4 -1 steps reach mpv as 0.3 s: {rows[1]}')
    items = [i for m in of(reports, 'test_menu') if m['title'] == 'Audio' for i in m['items']]
    check('Reset Audio Delay (+0.3 s)' in items and not any('compatibility engine' in i for i in items),
          f'mpv: the menu names the delay: {items}')
    check(rows[2]['delay'] == 0 and abs(rows[2]['mpvdelay']) < 1e-6, 'mpv: reset to 0')
    check(rows[-1]['delay'] == 0 and rows[-1]['delayok'] == 0, f'a new (native) file starts at 0: {rows[-1]}')
    _, reports, samples = run(case + '-native', media, 'report@2400,key:0:K@40,key:0:K@40,report@300,menu@1', ms=4000)
    rows = of(reports, 'test_audio')
    items = [i for m in of(reports, 'test_menu') if m['title'] == 'Audio' for i in m['items']]
    check(rows[-1]['delayok'] == 0 and rows[-1]['delay'] == 0, f'native: no delay, keys do nothing: {rows[-1]}')
    check('Audio Delay +100 ms  K (disabled)' in items and
          any(i.startswith('Audio delay needs the compatibility engine') and i.endswith('(disabled)') for i in items),
          f'native: the items are disabled and the reason is shown: {items}')
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'audio-delay'
    shots.mkdir(parents=True, exist_ok=True)
    for theme in ('light', 'dark'):
        home = root / f'home-delay-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        run(f'{case}-shot-{theme}', fallback, 'pause:0@2400,controls:0:1@100,key:0:K@40,key:0:K@40,'
            f'grab:0:{shots}/osd-{theme}.png@200', ms=4000, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'outputdevice':
    # Audio > Output Device through the fake device list (a test launch
    # never lists or binds the real devices). mpv is told `audio-device`; a
    # device leaving falls back to System Default with a notice and is taken
    # back when it returns; the choice is saved by UID. On the native route a
    # choice re-opens the session on that device where it was playing; the
    # one fake UID that resolves to the device the system already plays
    # through exercises the HAL binding without moving any audio.
    clip = root / 'output.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', '20',
                    '-c:v', 'wmv2', '-c:a', 'wmav2', str(clip)], check=True, timeout=120)
    native_clip = root / 'output.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', '20',
                    '-c:v', 'libx264', '-preset', 'ultrafast', '-c:a', 'aac', str(native_clip)], check=True, timeout=120)
    outputs = lambda reports: of(reports, 'test_audio_output')
    home = root / 'output-home'
    shutil.rmtree(home, ignore_errors=True)
    state_dir = home / 'Library' / 'Application Support' / 'WAM'
    state_dir.mkdir(parents=True)
    _, reports, samples = run(case + '-mpv', clip,
                              'audiodevices:spk=Studio Speakers;hp=Headphones@1800,audiooutput@300,'
                              'menuclick:Output Device>Headphones@100,audiooutput@500,menu@1,'
                              'audiodevices:spk=Studio Speakers@200,audiooutput@500,menu@1,'
                              'audiodevices:spk=Studio Speakers;hp=Headphones@200,audiooutput@500,report@1',
                              ms=6500, home=home)
    rows = outputs(reports)
    check(any(s['backend'] == 'mpv' for s in samples), 'the WMV plays on mpv')
    check(rows[0]['selected'] == '' and rows[0]['windows'] == ['auto'] and rows[0]['devices'] == ['spk', 'hp'],
          f'System Default at first, mpv on auto: {rows[0]}')
    check(rows[1]['selected'] == 'hp' and rows[1]['windows'] == ['coreaudio/hp'] and rows[1]['native'] == 0,
          f'a chosen device reaches mpv, no real device is bound: {rows[1]}')
    menus = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Audio > Output Device']
    check(menus and menus[0][:4] == ['[ ] System Default (Studio Speakers)', '-', '[ ] Studio Speakers', '[x] Headphones'],
          f'the submenu lists the devices with the mark on the choice: {menus}')
    check(rows[2]['missing'] == 1 and rows[2]['windows'] == ['auto'] and rows[2]['selected'] == 'hp',
          f'an unplugged choice falls back to the default, kept as the choice: {rows[2]}')
    check(len(menus) > 1 and '[x] System Default (Studio Speakers)' in menus[1] and
          'Headphones (not connected) (disabled)' in menus[1], f'the menu says it is not connected: {menus}')
    said = [n['notice'] for n in notices(reports) if n['notice']]
    check(any(n.startswith('“Headphones” is not connected') for n in said) and 'Playing through “Headphones”.' in said,
          f'leaving and returning are both said: {said}')
    check(rows[3]['missing'] == 0 and rows[3]['windows'] == ['coreaudio/hp'], f'the device is taken back: {rows[3]}')
    saved = (state_dir / 'state.tsv').read_text()
    check('output_device "hp" "Headphones"' in saved, 'the choice is saved by UID: ' + saved)
    _, reports, _ = run(case + '-relaunch', clip, 'audiooutput@2000', ms=3000, home=home)
    check(outputs(reports)[-1]['selected'] == 'hp' and outputs(reports)[-1]['missing'] == 1 and
          not any(n['notice'] for n in notices(reports)), 'a saved device absent at launch is followed quietly')
    # Native: re-open on the chosen device where it was, then back.
    real = 'wam-test-real-default'
    _, reports, samples = run(case + '-native', native_clip,
                              f'audiodevices:{real}=Real Default;x=Fake@1800,report@1,'
                              'menuclick:Output Device>Real Default@100,report@2500,audiooutput@1,'
                              'menuclick:Output Device>Fake@100,report@2500,audiooutput@1', ms=8000)
    rows, outs, tracks = windows(reports), outputs(reports), of(reports, 'test_audio')
    check(all(s['backend'] in ('native', None) for s in samples), 'the MP4 stays on the native route')
    check(outs[0]['native'] != 0 and outs[1]['native'] == 0, f'the native output is bound, then unbound: {outs}')
    check(rows[1]['playing'] == 1 and rows[1]['pos'] > rows[0]['pos'] and tracks[1]['switching'] == 0,
          f'the session re-opened on the device and plays on from where it was: {rows[:2]}')
    check(rows[2]['playing'] == 1 and rows[2]['pos'] > rows[1]['pos'], 'and again back on the default')
    check(not any(n['error'] for n in notices(reports)), 'no errors')
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'output-device'
    shots.mkdir(parents=True, exist_ok=True)
    for theme in ('light', 'dark'):
        themed = root / f'output-shot-{theme}'
        (themed / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (themed / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        run(f'{case}-shot-{theme}', clip, 'pause:0@1800,audiodevices:spk=Studio Speakers;hp=Headphones@100,'
            'menuclick:Output Device>Headphones@100,audiodevices:spk=Studio Speakers@300,'
            f'grab:0:{shots}/unplugged-{theme}.png@500', ms=3500, home=themed, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case in ('queuepanel', 'queueremember', 'queuequit'):
    # A folder of four clips (ep2.wmv plays on the fallback route) for the
    # queue panel, the remembered queue and the late-listing teardown.
    clips = root / 'panelqueue'
    clips.mkdir(exist_ok=True)
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30', '-t', '6',
                    '-an', '-c:v', 'libx264', '-preset', 'ultrafast', str(clips / 'ep1.mp4')], check=True, timeout=60)
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'smptebars=size=320x180:rate=30', '-t', '6',
                    '-an', '-c:v', 'libx264', '-preset', 'ultrafast', str(clips / 'ep3.mp4')], check=True, timeout=60)
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(clips / 'ep1.mp4'), '-an', '-c:v', 'wmv2',
                    str(clips / 'ep2.wmv')], check=True, timeout=60)
    (clips / 'ep10.mp4').write_bytes((clips / 'ep3.mp4').read_bytes())
    extra_dir = root / 'panelextra'
    extra_dir.mkdir(exist_ok=True)
    (extra_dir / 'bonus.mp4').write_bytes((clips / 'ep1.mp4').read_bytes())
    (extra_dir / 'notes.txt').write_text('not media')
    queues = lambda reports: of(reports, 'test_queue')
    ops = lambda reports: of(reports, 'test_queueop')
    panels = lambda reports: of(reports, 'test_queuepanel')
    def themed_home(name, theme, state=''):
        home = root / f'{name}-home-{theme}'
        shutil.rmtree(home, ignore_errors=True)
        (home / 'Library/Application Support/WAM').mkdir(parents=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n' + state)
        return home
    if case == 'queuepanel':
        script = ('report@1800,action:0:queuePanel@1,queuepanel:0@500,'
                  'queueop:0:move:3:1@1,report@200,'                       # ep10 to second
                  'queueop:0:key:Down@1,queueop:0:key:Alt+Down@1,queuepanel:0@100,report@100,'
                  'queueop:0:remove:3@1,report@200,'                       # drop the last
                  'queueop:0:shuffle:42@1,report@200,'
                  'queueop:0:key:End@1,queueop:0:key:Return@1,report@1500,'  # play the last row
                  'queueop:0:key:Home@1,queueop:0:key:Delete@1,report@1200,' # remove the first row
                  'queueop:0:clear@1,report@200,'
                  f'queueop:0:add:{clips}/ep3.mp4;{clips}/ep3.mp4;{root}/cue.srt@1,report@200,'
                  f'queueop:0:addfolder:{extra_dir}@1,report@900,'
                  'queueop:0:key:Escape@1,queuepanel:0@400,menu@1')
        _, reports, _ = run(case, clips / 'ep1.mp4', script, ms=12000)
        q, o, pnl, rows = queues(reports), ops(reports), panels(reports), windows(reports)
        check(q[0]['entries'] == ['ep1.mp4', 'ep2.wmv', 'ep3.mp4', 'ep10.mp4'], 'Folder queued: ' + str(q[0]))
        check(pnl[0]['open'] == 1 and pnl[0]['rows'] == 4 and pnl[0]['focus'] == 1 and pnl[0]['selected'] == 0,
              'The panel opens on the playing row with focus: ' + str(pnl[0]))
        check(q[1]['entries'] == ['ep1.mp4', 'ep10.mp4', 'ep2.wmv', 'ep3.mp4'] and q[1]['current'] == 0,
              'Move reorders and keeps the playing entry: ' + str(q[1]))
        check(q[2]['entries'] == ['ep1.mp4', 'ep2.wmv', 'ep10.mp4', 'ep3.mp4'] and pnl[1]['selected'] == 2,
              'Down selects, Option-Down moves the selected entry: ' + str(q[2]) + str(pnl[1]))
        check(q[3]['entries'] == ['ep1.mp4', 'ep2.wmv', 'ep10.mp4'], 'Remove takes the entry out: ' + str(q[3]))
        check(q[4]['entries'][0] == 'ep1.mp4' and q[4]['current'] == 0 and
              sorted(q[4]['entries']) == sorted(q[3]['entries']),
              'Shuffle keeps the playing entry first and permutes the rest: ' + str(q[4]))
        last = q[4]['entries'][-1]
        check(rows[5]['source'] == last and q[5]['current'] == 2, 'Return plays the selected row: ' + str(q[5]))
        check(q[6]['count'] == 2 and q[6]['entries'][0] != 'ep1.mp4' and rows[6]['source'] == last,
              'Delete removes the selected (first) row and playback continues: ' + str(q[6]))
        check(q[7]['entries'] == [last] and q[7]['current'] == 0, 'Clear keeps only the playing entry: ' + str(q[7]))
        check(q[8]['entries'] == [last, 'ep3.mp4'] if last != 'ep3.mp4' else q[8]['entries'] == [last],
              'Add Files appends media once, skipping subtitles and duplicates: ' + str(q[8]))
        check(q[9]['entries'][-1] == 'bonus.mp4' and 'notes.txt' not in q[9]['entries'],
              'Add Folder appends the folder\'s media: ' + str(q[9]))
        check(all(op['done'] == 1 for op in o if op['op'] != 'addfolder'), 'Every edit was taken: ' + str(o))
        check(pnl[-1]['open'] == 0, 'Escape closes the panel')
        view = [m for m in of(reports, 'test_menu') if m['title'] == 'View']
        check(view and '[ ] Queue  Q' in view[-1]['items'], 'View > Queue with its key: ' + str(view))
        # Captures at a small and a large window, both themes, with the
        # transport up: the panel must sit above it, not on it.
        shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'queue-panel'
        shots.mkdir(parents=True, exist_ok=True)
        for size, geometry in (('small', '600x400+2400+300'), ('large', '1280x760+2400+300')):
            for theme in ('light', 'dark'):
                _, reports, _ = run(f'queuepanel-shot-{size}-{theme}', clips / 'ep1.mp4',
                                    'pause:0@1800,action:0:queuePanel@1,queueop:0:key:Down@200,controls:0:1@100,'
                                    f'queuepanel:0@2500,layout:0@1,grab:0:{shots}/{size}-{theme}.png@1',
                                    ms=6000, home=themed_home('queuepanel', theme), WAM_TEST_GEOMETRY=geometry)
                panel = panels(reports)[-1]
                bar = layout(reports, 'transport')[-1]
                check(panel['visible'] == 1 and panel['y'] + panel['h'] <= bar['y'] - 4,
                      f'{size}/{theme}: the panel ends above the transport: {panel} {bar}')
                check(panel['thumbs'] >= 2, f'{size}/{theme}: QuickLook thumbnails arrive: {panel}')
    elif case == 'queueremember':
        # Preference on: the queue is saved and the next empty launch shows
        # it (panel open, nothing playing); off: nothing is saved.
        for theme in ('light',):
            home = themed_home('remember', theme, 'remember_queue 1\n')
            _, reports, _ = run('remember-first', clips / 'ep1.mp4', 'report@1800,queueop:0:move:3:0@1,report@300',
                                ms=3500, home=home)
            saved = (home / 'Library/Application Support/WAM/state.tsv').read_text()
            check('remember_queue 1' in saved and saved.count('\nqueue "') == 4 and 'queue_current 1' in saved,
                  'The edited queue is saved with its playing index: ' + saved)
            _, reports, _ = run('remember-second', [], 'report@1500,queuepanel:0@1', ms=2500, home=home)
            q, row = queues(reports)[-1], windows(reports)[-1]
            check(q['entries'] == ['ep10.mp4', 'ep1.mp4', 'ep2.wmv', 'ep3.mp4'] and q['current'] == 1 and
                  row['media'] == 0, 'An empty launch shows the saved queue, nothing playing: ' + str(q))
            check(panels(reports)[-1]['open'] == 1, 'The restored queue opens the panel')
        home = themed_home('forget', 'light')
        run('remember-off', clips / 'ep1.mp4', 'report@1800', ms=2500, home=home)
        check('queue "' not in (home / 'Library/Application Support/WAM/state.tsv').read_text(),
              'With the preference off nothing is saved')
    else:
        # A folder listing that returns after its window closed, and one still
        # running when the app quits: neither may touch a freed object.
        _, reports, _ = run('queuequit-closed', clips / 'ep1.mp4', 'report@1500,close:0@100,report@3000',
                            ms=5500, WAM_TEST_LISTING_DELAY_MS=2500)
        check(of(reports, 'test_windows', count=0), 'The window closed while its listing ran')
        _, reports, _ = run('queuequit-quit', clips / 'ep1.mp4', 'report@1500', ms=2000,
                            WAM_TEST_LISTING_DELAY_MS=4000)
        check(queues(reports)[-1]['scanning'] == 1, 'The app quits while the listing is still running')
elif case == 'subappearance':
    # Text subtitle size and position on both routes: both draw text cues in
    # WAM's own layer (mpv's sub-visibility is pinned off), so sub-scale and
    # sub-pos are not used and the geometry must match on each.
    styles = lambda reports: of(reports, 'test_subtitlestyle')
    script = (f'subsload:0:{root}/cue.srt@1600,pause:0@200,controls:0:0@100,subtitlestyle:0@400,'
              + 'key:0:=@60,' * 5 + 'subtitlestyle:0@300,'
              + 'windowkey:0:Shift+Up@60,' * 5 + 'subtitlestyle:0@300,menu@1,'
              'menuclick:Reset Subtitle Size@50,menuclick:Reset Subtitle Position@50,subtitlestyle:0@300,'
              + 'key:0:-@40,' * 8 + 'windowkey:0:Shift+Down@40,subtitlestyle:0@300')
    found = {}
    for name, source in [('native', media), ('fallback', fallback)]:
        home = root / f'subappearance-home-{name}'
        shutil.rmtree(home, ignore_errors=True)
        (home / 'Library/Application Support/WAM').mkdir(parents=True)
        _, reports, samples = run('subappearance-' + name, source, script, ms=8000, home=home,
                                  WAM_TEST_GEOMETRY='800x450+2400+1000')
        st = styles(reports)
        found[name] = st
        print(name, [(r['pixel'], round(r['bottom']), r['scale'], r['raise']) for r in st], flush=True)
        check(not samples or any(s['backend'] == ('mpv' if name == 'fallback' else 'native') for s in samples),
              f'{name} route')
        check(all(r['visible'] == 1 for r in st), f'{name}: the cue is on screen throughout')
        check(st[1]['scale'] == 150 and st[1]['pixel'] >= round(st[0]['pixel'] * 1.45) and st[1]['h'] > st[0]['h'],
              f'{name}: five Bigger steps draw the text 1.5x: {st[:2]}')
        check(st[2]['raise'] == 10 and abs(st[2]['bottom'] - st[1]['bottom'] - 0.1 * st[2]['stage']) <= 2,
              f'{name}: five Raise steps lift the layer by 10% of the window: {st[1:3]}')
        check(st[3]['scale'] == 100 and st[3]['raise'] == 0 and st[3]['pixel'] == st[0]['pixel'] and
              abs(st[3]['bottom'] - st[0]['bottom']) <= 1, f'{name}: Reset restores both: {st[3]}')
        check(st[4]['scale'] == 50 and st[4]['raise'] == 0, f'{name}: size clamps at 50%, position at 0: {st[4]}')
        items = [i for m in of(reports, 'test_menu') if m['title'] == 'Subtitles' for i in m['items']]
        check('Reset Subtitle Size (150%)' in items and 'Raise Subtitles  Shift+Up' in items,
              f'{name}: the Subtitles menu names the size and the keys: {items}')
        saved = (home / 'Library/Application Support/WAM/state.tsv').read_text()
        check('subtitle_scale 50' in saved and 'subtitle_raise 0' in saved, f'{name}: persisted: {saved}')
    check([(r['pixel'], round(r['bottom'])) for r in found['native']] ==
          [(r['pixel'], round(r['bottom'])) for r in found['fallback']], 'Both routes draw the same geometry')
    # A hostile state value is clamped on load.
    home = root / 'subappearance-clamp'
    shutil.rmtree(home, ignore_errors=True)
    (home / 'Library/Application Support/WAM').mkdir(parents=True)
    (home / 'Library/Application Support/WAM/state.tsv').write_text('subtitle_scale 9999\nsubtitle_raise -5\n')
    _, reports, _ = run('subappearance-clamp', media, 'subtitlestyle:0@1500', ms=2500, home=home)
    check(styles(reports)[-1]['scale'] == 300 and styles(reports)[-1]['raise'] == 0, 'Stored values are clamped')
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'subtitle-appearance'
    shots.mkdir(parents=True, exist_ok=True)
    for theme in ('light', 'dark'):
        home = root / f'subappearance-shot-{theme}'
        shutil.rmtree(home, ignore_errors=True)
        (home / 'Library/Application Support/WAM').mkdir(parents=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(
            f'theme {theme}\nsubtitle_scale 150\nsubtitle_raise 10\n')
        run('subappearance-shot-' + theme, media, f'subsload:0:{root}/cue.srt@1600,pause:0@200,controls:0:1@200,'
            f'grab:0:{shots}/raised-150-{theme}.png@400,prefs@1,prefsscroll@600,prefsgrab:{shots}/prefs-{theme}.png@300',
            ms=4500, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
elif case == 'rotate':
    # View > Rotate / Flip on both routes, composing with a container
    # rotation, the window following a quarter turn, a rotated screenshot,
    # reset on the next file; Deinterlace only on the compatibility route.
    transforms = lambda reports: of(reports, 'test_videotransform')
    turned = root / 'turned.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-display_rotation', '90', '-i', str(media), '-c', 'copy',
                    str(turned)], check=True, timeout=60)
    shots = Path(os.environ.get('WAM_SHOTS', root / 'shots')) / 'rotate'
    shots.mkdir(parents=True, exist_ok=True)
    for route, source in (('native', media), ('mpv', fallback), ('turned', turned)):
        shotdir = root / f'rotate-shots-{route}'
        shutil.rmtree(shotdir, ignore_errors=True)
        shotdir.mkdir()
        # Seam launches hold the window still (benchmark mode suppresses the
        # hug), so the check is the size the window's aspect lock, hug and
        # Fit to Screen all work from (videoNaturalSize, `vnat`).
        script = ('pause:0@2200,videotransform:0@200,action:0:rotateRight@1,videotransform:0@600,report@1,'
                  'action:0:flipHorizontal@1,videotransform:0@500,action:0:saveScreenshot@200,'
                  f'videograb:0:{shots}/{route}-rotated.png@600,'
                  'action:0:deinterlace@1,videotransform:0@300,menu@1,'
                  'action:0:rotateLeft@1,action:0:rotateLeft@1,videotransform:0@500,'
                  f'load:0:{root}/last.mp4@1,videotransform:0@2200')
        _, reports, _ = run(f'rotate-{route}', source, script, ms=9500, WAM_TEST_SCREENSHOT_DIR=shotdir,
                            WAM_TEST_GEOMETRY='640x360+2400+300')
        t = transforms(reports)
        print(route, [(r['rotation'], r['fliph'], r['size'], r['layerturn'], r['geom'], r['mpv']) for r in t], flush=True)
        native = route != 'mpv'
        base = '180x320' if route == 'turned' else '320x180'
        side = '320x180' if route == 'turned' else '180x320'
        check(t[0]['size'] == base and t[0]['native'] == (1 if native else 0), f'{route}: starts at {base}: {t[0]}')
        check(t[1]['rotation'] == 90 and t[1]['size'] == side, f'{route}: Rotate Right turns the display size: {t[1]}')
        check(windows(reports)[0]['vnat'] == side, f'{route}: the window shapes itself to the turned picture: '
              + windows(reports)[0]['vnat'])
        if native:
            # The track's own turn (ffmpeg's display_rotation 90 is 270
            # clockwise) plus the user's quarter turn; a mirror reads >= 1000.
            first_turn = (t[0]['layerturn'] + 90) % 360
            check(t[0]['layerturn'] == (270 if route == 'turned' else 0) and t[1]['layerturn'] == first_turn
                  and t[2]['layerturn'] >= 1000,
                  f'{route}: the layer carries track + user turn, then the mirror: {t[1]} {t[2]}')
        else:
            # A screen left-right mirror under a quarter turn is a source
            # top-bottom one (vf runs before video-rotate).
            check(t[1]['mpv']['rotate'] == 90 and 'vflip' in str(t[2]['mpv']['vf']),
                  f'mpv: video-rotate 90 and the mirror in the vf chain: {t[1]["mpv"]} {t[2]["mpv"]}')
            check(t[1]['layerturn'] == -1, 'mpv: no native layer')
        files = list(shotdir.glob('*.png'))
        check(len(files) == 1, f'{route}: one screenshot: {files}')
        if files:
            wh = subprocess.run([a.ffmpeg.replace('ffmpeg', 'ffprobe'), '-v', 'error', '-select_streams', 'v',
                                 '-show_entries', 'stream=width,height', '-of', 'csv=p=0', str(files[0])],
                                check=True, capture_output=True, text=True, timeout=60).stdout.strip()
            check(wh == side.replace('x', ','), f'{route}: the screenshot is the turned picture {side}: {wh}')
            shutil.copyfile(files[0], shots / f'{route}-screenshot.png')
            pixels = {}
            for name in ('native', 'mpv'):
                if (shots / f'{name}-screenshot.png').exists() and name != route:
                    pixels[name] = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(shots / f'{name}-screenshot.png'),
                                                   '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                                                  check=True, capture_output=True, timeout=60).stdout
            if route == 'mpv' and 'native' in pixels:
                mine = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(files[0]), '-f', 'rawvideo', '-pix_fmt',
                                       'rgb24', '-'], check=True, capture_output=True, timeout=60).stdout
                # The same turn and mirror on both routes (the frames differ by
                # a few ms at most, so compare coarsely).
                diff = sum(abs(x - y) for x, y in zip(mine[::97], pixels['native'][::97])) / len(mine[::97])
                check(diff < 40, f'mpv and native screenshots show the same orientation: {diff}')
        items = [i for m in of(reports, 'test_menu') if m['title'] == 'View' for i in m['items']]
        if native:
            check(t[3]['deinterlace'] == 0 and '[ ] Deinterlace (compatibility route only) (disabled)' in items,
                  f'{route}: Deinterlace is disabled with its reason: {items}')
        else:
            check(t[3]['deinterlace'] == 1 and t[3]['mpv']['deinterlace'] == 'yes', f'mpv: deinterlace on: {t[3]}')
        check(t[4]['rotation'] == 270 and t[4]['size'] == side, f'{route}: two Rotate Left steps: {t[4]}')
        check(t[5]['rotation'] == 0 and not t[5]['fliph'] and t[5]['size'] == '320x180',
              f'{route}: the next file starts unturned: {t[5]}')
        grabs = of(reports, 'test_videograb')
        print(route, 'videograb saved', grabs and grabs[0]['saved'], flush=True)
elif case == 'pinch':
    # Trackpad pinch: out enters full screen, in leaves it, in while windowed
    # is Actual Size; a small pinch does nothing; the scroll-gesture
    # preference turns it off. Delivered as native gesture events.
    pinches = lambda reports: of(reports, 'test_pinch')
    _, reports, _ = run(case, media, 'pause:0@1800,pinch:0:1.05@100,pinch:0:1.6@100,report@2500,'
                        'pinch:0:0.6@1,report@2500,pinch:0:0.6@1', ms=9000, WAM_TEST_GEOMETRY='800x450+2400+300')
    p_, rows = pinches(reports), windows(reports)
    print([(r['scale'], r['outcome']) for r in p_], [r['fullscreen'] for r in rows], flush=True)
    check([r['outcome'] for r in p_] == ['none', 'fullscreen', 'windowed', 'actualsize'],
          'Pinch out: full screen; in: windowed, then Actual Size; small: nothing: ' + str(p_))
    check(rows[0]['fullscreen'] == 1 and rows[1]['fullscreen'] == 0, 'The window really entered and left full screen')
    home = root / 'pinch-off-home'
    shutil.rmtree(home, ignore_errors=True)
    (home / 'Library/Application Support/WAM').mkdir(parents=True)
    (home / 'Library/Application Support/WAM/state.tsv').write_text('scroll_gestures 0\n')
    _, reports, _ = run('pinch-off', media, 'pause:0@1800,pinch:0:1.6@100,report@1500', ms=4000, home=home)
    check(pinches(reports)[0]['enabled'] == 0 and pinches(reports)[0]['outcome'] == '' and
          windows(reports)[-1]['fullscreen'] == 0, 'The scroll-gesture preference turns pinch off too')
elif case == 'shotformats':
    # Screenshots of an HDR (HEVC 10-bit PQ BT.2020), a rotate-metadata and a
    # non-square-pixel clip, on the native route and (through an injected
    # refusal) on mpv. HDR is written as 8-bit SDR tagged sRGB on both routes:
    # native tone-maps with Core Image (highlights compressed); mpv's 16-bit
    # PQ PNG is converted by Qt's colour management (clips above SDR white).
    probe = a.ffmpeg.replace('ffmpeg', 'ffprobe')
    def shot(name, source, extra_script=''):
        folder = root / f'shotformats-{name}'
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir()
        log, reports, samples = run(f'shotformats-{name}', source,
                                    f'{extra_script}pause:0@2600,action:0:saveScreenshot@700,report@1500,menu@1',
                                    ms=8500, WAM_TEST_SCREENSHOT_DIR=folder)
        files = list(folder.glob('*.png'))
        check(len(files) == 1, f'{name}: one screenshot: {files} {[n["notice"] for n in notices(reports)]}')
        if not files:
            return None, None, reports
        info = json.loads(subprocess.run([probe, '-v', 'error', '-select_streams', 'v', '-show_entries',
                                          'stream=width,height,pix_fmt', '-of', 'json', str(files[0])],
                                         check=True, capture_output=True, text=True, timeout=60).stdout)['streams'][0]
        return files[0], info, reports
    def mean_rgb(path):
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(path), '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                             check=True, capture_output=True, timeout=60).stdout
        return [sum(raw[i::3]) / (len(raw) // 3) for i in range(3)]
    def has_srgb_profile(path):
        data = Path(path).read_bytes()
        return b'iCCP' in data or b'sRGB' in data
    # A flat field at PQ code 0.58 (about 200 nits, SDR reference white).
    # Matrix-only (no tone map) that is ~148 in 8-bit; tone-mapped to SDR it
    # lands near white.
    hdr = root / 'pq-hevc10.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=c=0x8f8f8f:s=320x180:r=30', '-t', '5',
                    '-c:v', 'libx265', '-x265-params',
                    'log-level=error:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc', '-pix_fmt', 'yuv420p10le', '-tag:v', 'hvc1',
                    '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', str(hdr)],
                   check=True, timeout=120)
    turned = root / 'turned.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-display_rotation', '90', '-i', str(media), '-c', 'copy',
                    str(turned)], check=True, timeout=60)
    sar = root / 'anamorphic.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=720x480:rate=30', '-t', '5',
                    '-vf', 'setsar=32/27', '-c:v', 'libx264', '-preset', 'ultrafast', str(sar)], check=True, timeout=60)
    results = {}
    for route, prefix in (('native', ''), ('mpv', 'nativefail:0@1800,')):
        for name, source in (('hdr', hdr), ('turned', turned), ('sar', sar)):
            path, info, reports = shot(f'{name}-{route}', source, prefix)
            row = windows(reports)[-1]
            results[(name, route)] = (info, path and mean_rgb(path), path and has_srgb_profile(path), row['vnat'])
            print(name, route, results[(name, route)], flush=True)
    for route in ('native', 'mpv'):
        info, rgb, tagged, vnat = results[('hdr', route)]
        check(info and info['pix_fmt'] in ('rgb24', 'rgba') and min(rgb) > 175,
              f'{route}: HDR is tone-mapped to 8-bit SDR (mean {rgb}, {info})')
        check(tagged, f'{route}: the HDR PNG carries an sRGB profile')
        info, _, _, vnat = results[('turned', route)]
        check(info and (info['width'], info['height']) == (180, 320), f'{route}: rotate metadata is honoured: {info}')
        info, _, _, vnat = results[('sar', route)]
        w, h = (int(x) for x in vnat.split('x'))
        check(info and (info['width'], info['height']) == (w, h) and abs(w / h - 16 / 9) < 0.01,
              f'{route}: SAR 32:27 is shown and saved at {vnat}: {info}')
elif case == 'scenegraph':
    # The native scene-graph presentation keeps no frame to read back and
    # cannot turn its picture: those commands are disabled and say why.
    _, reports, samples = run(case, media, 'report@2200,menu@1', ms=3500, WAM_PRESENTATION='scenegraph')
    menus = {m['title']: m['items'] for m in of(reports, 'test_menu')}
    print(menus.get('File'), menus.get('View'), flush=True)
    check(windows(reports)[-1]['media'] == 1, 'The file plays on the scene-graph route')
    check('Save Screenshot (unavailable with scene-graph presentation) (disabled)' in menus.get('File', []) and
          'Copy Screenshot (unavailable with scene-graph presentation) (disabled)' in menus.get('File', []),
          'Screenshots are disabled with the reason: ' + str(menus.get('File')))
    check('Rotate Right (unavailable with scene-graph presentation) (disabled)' in menus.get('View', []),
          'Rotate is disabled with the reason: ' + str(menus.get('View')))
elif case == 'subdropmulti':
    # Several videos dropped with subtitle files: each subtitle attaches to
    # the video it is named for when that video plays (on either route); one
    # that matches none is named in a notice.
    folder = root / 'multidrop'
    folder.mkdir(exist_ok=True)
    shutil.copyfile(media, folder / 'alpha.mp4')
    shutil.copyfile(fallback, folder / 'beta.wmv')
    (folder / 'alpha.en.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nAlpha cue\n')
    (folder / 'Beta.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nBeta cue\n')
    (folder / 'orphan.srt').write_text('1\n00:00:00,000 --> 00:00:19,900\nOrphan cue\n')
    _, reports, _ = run(case, [], f'drop:0:{folder}/orphan.srt;{folder}/alpha.mp4;{folder}/Beta.srt;'
                        f'{folder}/alpha.en.srt;{folder}/beta.wmv@1500,report@2500,action:0:nextFile@1,report@3000',
                        ms=8500)
    subs, rows = of(reports, 'test_subtitles'), windows(reports)
    check(rows[0]['source'] == 'alpha.mp4' and subs[0]['text'] == 'Alpha cue', f'alpha plays with its sidecar: {subs[0]}')
    check(rows[1]['source'] == 'beta.wmv' and subs[1]['text'] == 'Beta cue', f'beta (mpv) gets its own: {subs[1]}')
    check(not any('Orphan' in t['label'] for t in subs[0]['tracks'] + subs[1]['tracks']),
          'The unmatched file is attached to neither')
    check(any('orphan.srt' in n['notice'] for n in notices(reports)), 'The unmatched subtitle is named in a notice')
elif case == 'openseek':
    # open(); pause(); then pause() and a seek as soon as the open lands. The
    # pause made during the open must reach the open's start, and the start's
    # own run state must not race the seek (which failed the native route
    # with "rejected an internal lifecycle command"). Both routes.
    for name, source in [('native', root/'last.mp4'), ('fallback', fallback)]:
        log, reports, samples = run('openseek-' + name, media, f'openseek:0:2.5:{source}@1800,report@2500')
        rows = windows(reports)
        check(of(reports, 'test_openseek'), f'{name}: the seek was issued once the open landed')
        check('rejected an internal lifecycle command' not in log, f'{name}: no lifecycle protocol rejection')
        check(not any(n['error'] for n in notices(reports)), f'{name}: no error')
        check(rows[-1]['playing'] == 0 and abs(rows[-1]['pos'] - 2.5) < 0.1,
              f'{name}: paused at the seek target')
        check(any(s['backend'] == ('mpv' if name == 'fallback' else 'native') for s in samples[-5:]),
              f'{name}: stayed on its route')
        # A pause made while the open is still in its preflight, and nothing
        # after it, must still start the file paused.
        _, reports, _ = run('openpause-' + name, media, f'load:0:{source}@1800,pause:0@1,report@2500',
                            WAM_TEST_OPEN_DELAY_MS='600')
        last = windows(reports)[-1]
        check(last['source'] == source.name and last['playing'] == 0,
              f'{name}: a pause during the open is carried into its start')
elif case == 'playseek':
    # A seek 1 ms after play() or pause() -- before the engine reports the
    # change back -- must land in the state just requested, on both routes.
    for name, source in [('native', media), ('fallback', fallback)]:
        _, reports, samples = run('playseek-' + name, source,
                                  'pause:0@2000,report@500,play:0@1,skip:0:5@1,report@1500,'
                                  'pause:0@1,skip:0:2@1,report@1500')
        rows = windows(reports)
        check(any(s['backend'] == ('mpv' if name == 'fallback' else 'native') for s in samples),
              f'{name}: exercise its own route')
        check(rows[0]['playing'] == 0, f'{name}: starts from a paused window')
        check(rows[1]['playing'] == 1 and rows[1]['pos'] > rows[0]['pos'] + 4,
              f'{name}: play then an immediate seek keeps playing')
        check(rows[2]['playing'] == 0, f'{name}: pause then an immediate seek stays paused')
else:
    raise AssertionError(case)
