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
    # The pause has to land after preflight and before playback starts; under
    # load it can miss that window, so the whole sequence is retried.
    for attempt in range(3):
        home = root / f'resume-home-{attempt}'
        shutil.rmtree(home, ignore_errors=True)
        _, reports, _ = run(f'resume-first-{attempt}', fallback, 'skip:0:9@1800,pause:0@100,report@500',
                            ms=4000, home=home)
        check(9 < windows(reports)[-1]['pos'] < 14, 'First run leaves a resume point')
        _, reports, _ = run(f'resume-second-{attempt}', fallback,
                            'pause:0@80,report@1700,skip:0:2@1,report@600,play:0@1,report@1200', home=home)
        rows = windows(reports)
        if rows[0]['playing'] == 0:
            break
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
else:
    raise AssertionError(case)
