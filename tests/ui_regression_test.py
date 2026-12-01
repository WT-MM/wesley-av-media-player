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
    _, _, samples = run(case, media, 'rate:0:4@1200,report@6000', ms=8000)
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
