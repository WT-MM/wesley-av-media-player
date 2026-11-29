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
else:
    raise AssertionError(case)
