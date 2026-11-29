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
else:
    raise AssertionError(case)
