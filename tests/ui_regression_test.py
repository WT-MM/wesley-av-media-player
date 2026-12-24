#!/usr/bin/env python3
"""Quiet, synthetic-only UI checks. Never activates a window or controls other PIDs."""
import argparse
import json
import os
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
    # Cocoa is required for native menus; no window is activated.
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=ms, WAM_TEST_WINDOW_SCRIPT=script,
                              WAM_TEST_NOTICE_TRACE=1, WAM_PLAYBACK_METRICS_PATH=out/'samples.jsonl',
                              WAM_PLAYBACK_METRICS_INTERVAL_MS=100, QT_QPA_PLATFORM='cocoa', **extra)
    sources = source if isinstance(source, list) else [source]
    rc, log = wam_launch.run(a.app.resolve(), sources, env, out/'stderr.log', ms/1000 + 20)
    (out/'receipt.json').write_text(json.dumps(dict(returncode=rc, script=script, source=str(source)), indent=2))
    assert rc == expect, (rc, str(out), log[-2000:])
    reports = wam_launch.records(log)
    samples = [r for r in wam_launch.records((out/'samples.jsonl').read_text()) if r['record'] == 'playback_sample'] \
        if (out/'samples.jsonl').exists() else []
    print(name, json.dumps(of(reports, 'test_window')), 'log=' + str(out/'stderr.log'), flush=True)
    return log, reports, samples

def of(reports, record, **match):
    return [r for r in reports if r.get('record') == record and all(r.get(k) == v for k, v in match.items())]

def check(condition, why):
    if not a.record_only:
        assert condition, why + '; evidence: ' + str(root)

def menu_items(reports):
    return [item for menu in of(reports, 'test_menu') for item in menu['items']]


# Self-describing frames for the Metal-route checks: an 11-bit frame number
# as barcodes in a top and a bottom band, a mid-band grey derived from it, a
# white top marker and a grey bottom marker (see the metalstress case).
BARCODE_GEQ = ("format=gray,geq=lum='if(lt(Y,22),255,if(lt(Y,90),if(gt(bitand(N,pow(2,trunc(X*12/W))),0),230,40),"
               "if(lt(Y,270),60+mod(N*37,160),if(lt(Y,338),if(gt(bitand(N,pow(2,trunc(X*12/W))),0),230,40),128))))',"
               "format=yuv420p")

def barcode_clips():
    clips = {'fallback': root / 'bar.wmv', 'native': root / 'bar.mp4'}
    for codec, clip in [(['-c:v', 'wmv2', '-q:v', '2'], clips['fallback']),
                        (['-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '10'], clips['native'])]:
        if not clip.exists():
            subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=black:size=640x360:rate=30:duration=40',
                            '-vf', BARCODE_GEQ, '-an'] + codec + [str(clip)], check=True, timeout=300)
    return clips

def gray(png, width=240):
    raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(png), '-vf', f'scale={width}:-2:flags=area',
                          '-f', 'rawvideo', '-pix_fmt', 'gray', '-'], check=True, capture_output=True).stdout
    return raw, width, len(raw) // width

def decode(png):
    raw, w, h = gray(png)
    px = lambda x, y: raw[y * w + x]
    rows = [y for y in range(h) if px(w // 2, y) > 20]
    cols = [x for x in range(w) if px(x, h // 2) > 20]
    if not rows or not cols: return None
    y0, y1, x0, x1 = rows[0], rows[-1] + 1, cols[0], cols[-1] + 1
    at = lambda fx, fy: px(min(x1 - 1, x0 + int(fx * (x1 - x0))), min(y1 - 1, y0 + int(fy * (y1 - y0))))
    code = lambda fy: sum(1 << b for b in range(11) if at((b + .5) / 12, fy) > 135)
    return dict(top=at(.5, 11 / 360), bottom=at(.5, 349 / 360), ntop=code(56 / 360), nbot=code(304 / 360),
                mup=at(.5, 135 / 360), mlo=at(.5, 225 / 360))

def whole_frame(f):
    """A decoded capture is a whole, upright, untorn frame of the barcode clip."""
    return (f is not None and f['top'] > 200 and 100 < f['bottom'] < 160 and f['ntop'] == f['nbot']
            and abs(f['mup'] - f['mlo']) <= 12 and abs(f['mup'] - (60 + f['ntop'] * 37 % 160)) <= 14)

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
                        'report@800,action:0:fillScreenPadded@50,report@800')
    rows = windows(reports)
    check(rows[1]['padded']==1 and rows[1]['geom']!=rows[0]['geom'], 'A refused un-fill keeps the window filled')
    check(rows[-1]['padded']==0 and rows[-1]['geom']==rows[0]['geom'], 'The next toggle restores the pre-fill frame')
    check(rows[1]['geom'].split('+')[1:] == rows[0]['geom'].split('+')[1:],
          'A background fill keeps the parked top-left through the resize')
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
elif case == 'metal':
    # WAM_SCENEGRAPH_API=metal: libmpv draws into an IOSurface shared by its
    # private OpenGL context and the Metal texture the scene graph samples.
    # A white-over-black clip proves the fallback picture arrives, upright.
    halves = root / 'halves.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=white:size=320x180:rate=30',
                    '-vf', 'drawbox=y=ih/2:h=ih/2:color=black:t=fill', '-t', '6', '-an', '-c:v', 'wmv2',
                    str(halves)], check=True, timeout=60)
    _, _, samples = run(case, halves, f'grab:0:{root}/metal.png@2200', ms=3000, WAM_SCENEGRAPH_API='metal')
    check(any(s['backend'] == 'mpv' for s in samples), 'Fixture must use fallback')
    def luma(crop):
        return subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(root / 'metal.png'), '-vf', f'crop={crop},scale=1:1',
                               '-f', 'rawvideo', '-pix_fmt', 'gray', '-'], check=True, capture_output=True).stdout[0]
    top, bottom = luma('iw/2:ih/4:iw/4:ih/8'), luma('iw/2:ih/4:iw/4:5*ih/8')
    check(top > 200 and bottom < 50, f'Metal fallback frame must be upright (top {top}, bottom {bottom})')
    _, reports, samples = run(case + '-native', media, 'report@1800', ms=2500, WAM_SCENEGRAPH_API='metal')
    check(samples and not any(s['backend'] == 'mpv' for s in samples) and windows(reports)[-1]['playing'] == 1,
          'Native playback must stay native under Metal')
elif case == 'metalstress':
    # Fallback under stress on both scene-graph routes, judged from what the
    # window server composited. Every frame carries its number twice (11-bit
    # barcodes in a top and a bottom band), a mid-band grey derived from it,
    # a white top marker and a grey bottom marker, so one capture shows a
    # flipped frame (markers swap), a torn one (the two barcodes or the two
    # mid-band halves disagree) and, across captures, a stale one (the
    # number stops advancing while playing). Native fullscreen would take over
    # a Space on the shared desktop, so fill-screen and a large resize stand in.
    clips = barcode_clips()

    def stress(route, extra):
        steps, shots, runs_ = [], [], []
        def grab(tag, delay=10, stretch=None):
            steps.append(f'videograb:0:{root}/{route}-{tag}.png@{delay}'); shots.append((tag, stretch))
        steps.append('controls:0:0@1600')
        for i in range(3): grab(f'play{i}', 400, 'play')
        for i in range(48):
            width = 480 + 20 * (i % 24 if i < 24 else 23 - i % 24)
            steps.append(f'resize:0:{width}x{width * 9 // 16}@16')
            if i % 8 == 7: grab(f'storm{i}', 0)
        for i in range(2): grab(f'settled{i}', 300, 'settled')
        steps.append('action:0:fillScreenPadded@200'); grab('fill0', 900, 'fill'); grab('fill1', 300, 'fill')
        steps.append('action:0:fillScreenPadded@100'); grab('unfill', 900)
        steps.append('resize:0:1600x900@200'); grab('big', 400)
        steps.append('resize:0:480x270@200'); grab('small', 400)
        steps.append('skip:0:8@100'); grab('seek0', 600, 'seek'); grab('seek1', 300, 'seek')
        steps.append('skip:0:-6@100'); grab('back0', 600, 'back'); grab('back1', 300, 'back')
        # No native<->fallback switching in this window: a native session's
        # commit seek can crash in -[AVAssetReader startReading]
        # (AVFoundationMediaSource::seek, pre-existing on both scene-graph
        # routes, ~1 in 6 launches of a switch sequence on origin/main). That
        # is the native pipeline's bug, not this case's subject; ui_metalcover
        # keeps a native window beside a fallback one.
        total = sum(int(x.rsplit('@', 1)[1]) for x in steps) + 1500
        _, _, samples = run('stress-' + route, clips['fallback'], ','.join(steps), ms=total, **extra)
        check(any(x['backend'] == 'mpv' for x in samples), f'{route}: fixture must use fallback')
        frames, bad, lagged = {}, [], []
        for tag, stretch in shots:
            png = root / f'{route}-{tag}.png'
            f = decode(png) if png.exists() else None
            if f is None: bad.append((tag, 'no capture')); continue
            if 100 < f['top'] < 160 and f['bottom'] > 200: bad.append((tag, 'flipped', f)); continue
            if f['ntop'] != f['nbot'] or abs(f['mup'] - f['mlo']) > 12: bad.append((tag, 'torn', f)); continue
            if not (f['top'] > 200 and 100 < f['bottom'] < 160):
                # Mid-storm, the threaded (Metal) render loop can still be
                # showing the previous-size drawable scaled into the resized
                # window for 1-3 display frames: counted, not failed. A whole,
                # upright frame is still required everywhere else.
                if tag.startswith('storm'): lagged.append(tag); continue
                bad.append((tag, 'misframed', f)); continue
            if abs(f['mup'] - (60 + f['ntop'] * 37 % 160)) > 14: bad.append((tag, 'mid band disagrees with number', f)); continue
            frames[tag] = f['ntop']
            if stretch: runs_.append((stretch, tag, f['ntop']))
        for name in {s for s, _, _ in runs_}:
            ns = [n for s, _, n in runs_ if s == name]
            if any(b <= a for a, b in zip(ns, ns[1:])): bad.append((name, 'stale: frame number did not advance', ns))
        print(route, 'frames', json.dumps(frames), 'resize-lagged', lagged, flush=True)
        return bad
    for route, extra in [('opengl', {}), ('metal', {'WAM_SCENEGRAPH_API': 'metal'})]:
        bad = stress(route, extra)
        check(not bad, f'{route} stress: {bad}')
elif case == 'metalcover':
    # The Metal route's other surfaces, each against the OpenGL route:
    # one native and one fallback window side by side; Picture-in-Picture
    # sizes; and 10-bit PQ fallback content (libmpv tone-maps into the 8-bit
    # target on both routes, so the composited pixels must agree).
    clips = barcode_clips()
    pq = root / 'pq10.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'smptehdbars=size=640x360:rate=30:duration=4',
                    '-vf', 'format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc',
                    '-an', '-c:v', 'ffv1', str(pq)], check=True, timeout=120)
    hdr = {}
    for route, extra in [('opengl', {}), ('metal', {'WAM_SCENEGRAPH_API': 'metal'})]:
        _, _, samples = run(f'two-{route}', clips['fallback'],
                            f'open:{clips["native"]}@1600,controls:0:0@1500,controls:1:0@10,'
                            f'videograb:0:{root}/{route}-w0.png@300,videograb:1:{root}/{route}-w1.png@10,'
                            f'resize:0:192x108@200,videograb:0:{root}/{route}-pip192.png@400,'
                            f'resize:0:128x72@200,videograb:0:{root}/{route}-pip128.png@400', ms=5500, **extra)
        backends = {x['backend'] for x in samples}
        check('mpv' in backends and len(backends) > 1, f'{route}: one fallback and one native window ({backends})')
        for shot in ('w0', 'w1', 'pip192', 'pip128'):
            png = root / f'{route}-{shot}.png'
            check(png.exists() and whole_frame(decode(png)), f'{route} {shot}: whole upright frame ({decode(png) if png.exists() else None})')
        _, _, samples = run(f'pq-{route}', pq, f'controls:0:0@1600,videograb:0:{root}/{route}-pq.png@400', ms=2600, **extra)
        check(any(x['backend'] == 'mpv' for x in samples), f'{route}: 10-bit PQ fixture must use fallback')
        hdr[route] = gray(root / f'{route}-pq.png', 96)
    (g, w, h), (m, _, mh) = hdr['opengl'], hdr['metal']
    check(h == mh, f'PQ captures differ in size ({w}x{h} vs {w}x{mh})')
    diff = sum(abs(x - y) for x, y in zip(g, m)) / len(g)
    print('pq mean abs diff', round(diff, 2), flush=True)
    check(diff < 3, f'Metal 10-bit PQ fallback must match OpenGL (mean abs diff {diff:.2f})')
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
        _, reports, _ = run(f'{case}-prefs-{theme}', [],
                            f'prefs@1200,prefsscroll:1@800,prefsgrab:{shots}/preferences-{theme}.png@400',
                            ms=3500, home=home)
        grab = of(reports, 'test_grab', idx=-1)[-1]
        _, x, y = wam_launch.seam_env(home)['WAM_TEST_GEOMETRY'].split('+')
        check((grab['x'], grab['y'], grab['active']) == (int(x), int(y), 0),
              'Preferences stays parked and inactive: ' + str(grab))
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
        script = ('report@1800,queuepanel:0@1,action:0:queuePanel@1,queuepanel:0@500,'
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
        hidden = pnl.pop(0)
        check(hidden['open'] == 0 and hidden['thumbs'] == 0, 'A hidden panel must not ask QuickLook for thumbnails: ' + str(hidden))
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
