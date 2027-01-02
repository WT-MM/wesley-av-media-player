#!/usr/bin/env python3
"""Quiet, synthetic-only UI checks. Never activates a window or controls other PIDs."""
import argparse
import json
import os
import shutil
import socket
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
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

def run(name, source, script, ms=6500, expect=0, home=None, interval=100, **extra):
    out = root / name
    out.mkdir(exist_ok=True)
    home = home or out / ('home-' + uuid.uuid4().hex)
    home.mkdir(exist_ok=True)
    # The app appends, and a rerun must not be judged by the last run's samples.
    (out/'samples.jsonl').unlink(missing_ok=True)
    # Cocoa is required for native menus; no window is activated.
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=ms, WAM_TEST_WINDOW_SCRIPT=script,
                              WAM_TEST_NOTICE_TRACE=1, WAM_PLAYBACK_METRICS_PATH=out/'samples.jsonl',
                              WAM_PLAYBACK_METRICS_INTERVAL_MS=interval, QT_QPA_PLATFORM='cocoa', **extra)
    sources = source if isinstance(source, list) else [source]
    rc, log = wam_launch.run(a.app.resolve(), sources, env, out/'stderr.log', ms/1000 + 20)
    (out/'receipt.json').write_text(json.dumps(dict(returncode=rc, script=script, source=str(source)), indent=2))
    assert rc == expect, (rc, str(out), log[-2000:])
    reports = wam_launch.records(log)
    samples = [r for r in wam_launch.records((out/'samples.jsonl').read_text()) if r['record'] == 'playback_sample'] \
        if (out/'samples.jsonl').exists() else []
    print(name, json.dumps(of(reports, 'test_window')), 'log=' + str(out/'stderr.log'), flush=True)
    check(not of(reports, 'test_await', reached=0), f"{name} never reached {of(reports, 'test_await', reached=0)}")
    for action, condition, seconds, limit in noticed_waits(reports):
        print(f'{name}: {action} -> {condition} took {seconds:.2f} s (limit {limit} s)', flush=True)
        check(seconds < limit, f'{name}: {action} -> {condition} took {seconds:.2f} s, limit {limit} s')
    return log, reports, samples

# The longest a user should wait, on a Mac at a load average of a few hundred.
# A subtitle change needs no new session: 0.34 s at worst when these were set,
# at loads of 130 to 410. Opening a file, or opening it again for another audio
# track or output device, took up to 3.3 s. A wait on its own would allow 60.
SUBTITLE_SECONDS, REOPEN_SECONDS = 3, 10

def noticed_waits(reports):
    """(action, condition, seconds, limit) for each await a user would sit
    through: one after something they did (a key, a menu item, a subtitle file,
    an output device, a file, Go to Time), or one for the choices remembered for the file
    being opened. The app stamps both ends. An await after any other step only waits
    for the app to be ready for the next one."""
    opens = of(reports, 'event', event='open_requested')
    since = ('open', opens[0]['monotonic_ns'] / 1e6) if opens else None
    waits = []
    for r in reports:
        if r.get('record') == 'test_step':
            verb = r['step'].partition(':')[0]
            if verb in ('stagekey', 'press', 'menuclick', 'subsload', 'audiodevices', 'load', 'gototime'):
                since = r['step'], r['at']
            elif verb not in ('report', 'menu', 'layout', 'audiooutput', 'grab'):
                since = None
        elif r.get('record') == 'test_await' and since:
            (action, at), condition = since, r['condition']
            if condition.startswith(('subtitleText=', 'subtitleBitmapVisible=', 'active')) or \
                    action != 'open' and condition in ('settled', 'synced', 'playing'):
                subtitle = not action.startswith(('open', 'load')) and condition.startswith('subtitle')
                waits.append((action, condition, (r['at'] - at) / 1000, SUBTITLE_SECONDS if subtitle else REOPEN_SECONDS))
    return waits

def with_late_caption(clip):
    """Its picture as an H.264 stream with closed captions ("HI") from the 60th
    frame on. Nothing says so before: no caption source exists on the first frame."""
    import re
    raw = subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(clip), '-t', '8', '-map', '0:v',
                                   '-c:v', 'copy', '-bsf:v', 'h264_mp4toannexb,h264_metadata=aud=insert',
                                   '-f', 'h264', '-'])
    at = list(re.finditer(bytes.fromhex('00000109'), raw))[59].end() + 1
    payload = bytes.fromhex('b50031') + b'GA94' + bytes.fromhex('034300fc9420fcc849fc942fff')
    return raw[:at] + bytes.fromhex('0000010604') + bytes([len(payload)]) + payload + bytes([0x80]) + raw[at:]

def of(reports, record, **match):
    return [r for r in reports if r.get('record') == record and all(r.get(k) == v for k, v in match.items())]

def check(condition, why):
    if not a.record_only:
        assert condition, why + '; evidence: ' + str(root)

def menu_items(reports):
    return [item for menu in of(reports, 'test_menu') for item in menu['items']]

def job_tools(name):
    """A fake whisper that names the language at once, and for captions logs its
    PID and runs until it is killed. FFmpeg is the build's own, which the tool
    search ranks above the environment."""
    tools = root / name / 'tools'
    tools.mkdir(parents=True, exist_ok=True)
    pid = tools / 'whisper.pid'
    pid.unlink(missing_ok=True)
    (tools / 'whisper-cli').write_text(
        '#!/bin/sh\ncase "$*" in *-dl*) echo "auto-detected language: en" >&2; exit;; esac\n'
        f'echo $$ > "{pid}"; exec sleep 120\n')
    (tools / 'whisper-cli').chmod(0o755)
    (tools / 'model.bin').write_text('model')
    return pid, dict(WAM_FFMPEG=a.ffmpeg, WAM_WHISPER_CLI=tools/'whisper-cli',
                     WAM_WHISPER_MODEL=tools/'model.bin', WAM_TEST_CAPTION_METRICS=1,
                     WAM_TEST_CAPTION_ENGINE='whisper')

def captionable():
    """The fixture with a silent audio track for the caption job to read."""
    path = root / 'silent-audio.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=mono',
                    '-c:v', 'copy', '-c:a', 'aac', '-shortest', str(path)], check=True, timeout=60)
    return path

def job_stopped(pid):
    if not pid.exists():
        return True  # It ended while FFmpeg was still reading.
    try:
        os.kill(int(pid.read_text()), 0)
    except ProcessLookupError:
        return True
    return False

case = a.case
windows = lambda reports: of(reports, 'test_window')
notices = lambda reports: of(reports, 'notice_state')
layout = lambda reports, name: of(reports, 'test_layout', name=name)
if case == 'refusal':
    _, reports, samples = run(case, media, 'gototime:0:9@1800,report@800,nativefail:0@50,report@2200')
    before, after = windows(reports)
    check(before['native'] and before['pos'] >= 9 and after['pos'] >= before['pos'] - 0.1,
          'A same-file native failure resumes from the last presented position')
    check(any(s['backend']=='mpv' for s in samples), 'Injected refusal must really recover through mpv')
    check(not any(n['error'] or n['notice'] for n in notices(reports)), 'Recovered refusal must be quiet')
    check(windows(reports)[-1]['playing']==1, 'Recovery continues playing')
elif case == 'midfail':
    # The native route is lost while a file with sound plays: what the viewer
    # sees and hears of the change to mpv, for each kind of file. An FLV opens
    # before all of it is read, so that damage further on is met while it plays.
    import threading, time
    def recording(name, *options):
        path = root / name
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
                        '-c:v', 'copy', '-c:a', 'aac', '-shortest', *options, str(path)], check=True, timeout=60)
        return path
    movie, stream = recording('sound.mp4'), recording('sound.flv')
    data = bytearray(stream.read_bytes())
    number = lambda at: int.from_bytes(data[at:at + 3], 'big')
    at = 13
    while number(at + 4) < 4000:
        at += number(at + 1) + 15
    data[at + 11 + number(at + 1)] ^= 1  # the first byte of the size after a tag
    damaged = root / 'damaged.flv'
    damaged.write_bytes(data)
    for name, source in [('mp4', movie), ('flv', stream), ('flv-damaged', damaged)]:
        _, reports, samples = run(f'{case}-{name}', source, 'report@3500' + ('' if source == damaged else ',nativefail:0@50') + ',report@4000',
                                  ms=12000, interval=10)
        native = [s for s in samples if s['backend'] == 'native' and s['session_epoch']]
        compatible = [s for s in samples if s['backend'] == 'mpv' and s['session_epoch']]
        check(native and compatible, f'{name}: plays natively, then through mpv')
        def last_change(rows, key):
            return next(later for earlier, later in reversed(list(zip(rows, rows[1:]))) if later[key] != earlier[key])
        picture, sound = last_change(native, 'drawn_frames'), last_change(native, 'audio_rendered_frames')
        seen = next(s for s in compatible if s['drawn_frames'])
        start = next(s['media_seconds'] for s in compatible if s['media_seconds'] is not None)
        # mpv counts no sound, but its clock waits for the sound to start.
        heard = next(s for s in compatible if (s['media_seconds'] or 0) > start)
        gap = lambda after, before: (after['t_mono_ns'] - before['t_mono_ns']) / 1e9
        print(f"{name}: picture gone {gap(seen, picture):.2f} s, sound {gap(heard, sound):.2f} s; "
              f"left at {picture['media_seconds']:.2f}, back at {start:.2f}", flush=True)
        check(max(gap(seen, picture), gap(heard, sound)) < REOPEN_SECONDS, f'{name}: the change takes too long')
        check(abs(start - picture['media_seconds']) < 0.5, f'{name}: mpv goes on where the native route stopped')
        check(windows(reports)[-1]['playing'] == 1, f'{name}: it plays on without the user')
    # A recording that is still being written plays on as it grows.
    for written in (stream, recording('sound.ts')):
        name = f'{written.suffix[1:]}-grows'
        growing = root / f'growing{written.suffix}'
        growing.write_bytes(written.read_bytes())
        # The thread must not look at the samples of an earlier run.
        (root / f'{case}-{name}' / 'samples.jsonl').unlink(missing_ok=True)
        def grow():
            samples = root / f'{case}-{name}' / 'samples.jsonl'
            while not (samples.exists() and any(r.get('media_seconds') and r['media_seconds'] > 3
                                                for r in wam_launch.records(samples.read_text()))):
                time.sleep(0.05)
            with growing.open('ab') as f:
                f.write(b'x')
        threading.Thread(target=grow, daemon=True).start()
        _, _, samples = run(f'{case}-{name}', growing, 'report@5500', ms=12000, interval=10)
        check(growing.stat().st_size > written.stat().st_size, f'{name}: it grew while it played')
        check(max(s['media_seconds'] or 0 for s in samples) > 4 and not any(s['backend'] == 'mpv' for s in samples),
              f'{name}: it plays on natively')
elif case == 'damaged':
    # A recording that lost some packets plays on natively, without a word. One
    # that is damaged throughout goes to mpv, once, wherever it is seeked.
    path = root / 'whole.ts'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30,noise=alls=10:allf=t',
                    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', '20', '-pix_fmt', 'yuv420p', '-c:v', 'libx264',
                    '-preset', 'ultrafast', '-bf', '2', '-g', '30', '-c:a', 'aac', str(path)], check=True, timeout=60)
    data = path.read_bytes()
    packets = [data[i:i + 188] for i in range(0, len(data), 188)]
    pid = lambda packet: (packet[1] & 31) << 8 | packet[2]
    def without(name, lost):
        """A copy without the packets for which lost(place in the film, number, pid) is true."""
        copy = root / name
        copy.write_bytes(b''.join(p for i, p in enumerate(packets) if not lost(i / len(packets), i, pid(p))))
        return copy
    places = {len(packets) * k // 20 for k in (3, 6, 9)}  # a packet in the third, sixth and ninth second
    little = without('little.ts', lambda place, i, kind: any(0 <= i - p < 4 for p in places))
    much = without('much.ts', lambda place, i, kind: place > 0.2 and i % 40 == 0)
    log, reports, samples = run(f'{case}-little', little, 'report@12000', ms=13000)
    check(not any(s['backend'] == 'mpv' for s in samples), 'A few lost packets do not end the native player')
    check(windows(reports)[-1]['pos'] > 10 and windows(reports)[-1]['playing'] == 1, 'It plays on through them')
    check(not any(n['error'] or n['notice'] for n in notices(reports)), 'Nothing is said about damage that stays native')
    check('WAM: damaged pictures=' in log or 'WAM: damaged sound_ms=' in log, 'The log says what was missing')
    seeks = ','.join(f'gototime:0:{5 + k % 3}@400' for k in range(10))
    for name, script in [('much', 'report@12000'), ('much-seeks', f'report@800,{seeks},report@3000')]:
        log, reports, samples = run(f'{case}-{name}', much, script, ms=13000)
        backends = [s['backend'] for s in samples if s['session_epoch']]
        changes = sum(a != b for a, b in zip(backends, backends[1:]))
        check(backends[-1] == 'mpv' and changes == 1, f'{name}: one change to mpv, and it stays there: {changes}')
        check(windows(reports)[-1]['playing'] == 1, f'{name}: it plays on')
        check('is damaged for this player' in log, f'{name}: the log says why')
elif case == 'cutoff':
    # A recording that was cut off, or is still being written, ends like any
    # other file: Stop, Play Next and Loop happen. Cut within the last packet of
    # sound it stood still instead, playing, with its last pictures never due.
    import threading, time
    clips = root / 'cutoff'
    shutil.rmtree(clips, ignore_errors=True)
    clips.mkdir()
    def recording(name, sound):
        path = clips / name
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=8',
                        '-f', 'lavfi', '-i', f'anullsrc=r=48000:cl=stereo:d={sound}', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30',
                        '-pix_fmt', 'yuv420p', '-c:a', 'aac', str(path)], check=True, timeout=60)
        data = path.read_bytes()
        packets = [data[i:i + 188] for i in range(0, len(data), 188)]
        # Where each PES of sound begins.
        return path, data, [i for i, p in enumerate(packets) if (p[1] & 31) << 8 | p[2] == 257 and p[1] & 64]
    whole, data, starts = recording('whole.ts', 8)
    # Behind the first packet of a sound PES, in the middle of it, anywhere.
    cuts = {'first': (starts[len(starts) // 2] + 1) * 188, 'middle': (starts[len(starts) * 2 // 3] + 3) * 188 + 77, 'any': len(data) * 7 // 10 + 5}
    pieces = {name: data[:size] for name, size in cuts.items()}
    # And of a recording whose sound ends two seconds before its picture: in the
    # last packet of sound, which comes at the very end, and in the silence.
    _, brief, ends = recording('brief.ts', 6)
    pieces |= {'last-sound': brief[:(ends[-1] + 1) * 188], 'silence': brief[:len(brief) * 9 // 10 + 5]}
    begin = {'last-sound': 5, 'silence': 6.3}
    script = 'atend:0@1,'
    for name, piece in pieces.items():
        (clips / name).mkdir()
        (clips / name / 'a.ts').write_bytes(piece)
        shutil.copyfile(whole, clips / name / 'b.ts')
        script += f'load:0:{clips / name / "a.ts"}@1,await:0:settled@1,report@1,gototime:0:{begin.get(name, 3)}@200,play:0@1,report@4500,'
    _, reports, samples = run(f'{case}-stop', whole, 'await:0:settled@1,' + script + 'quit@1', ms=60000)
    rows = windows(reports)
    check(all(s['backend'] == 'native' for s in samples if s['session_epoch']), 'plays on the native route')
    for name, before, after in zip(pieces, rows[::2], rows[1::2]):
        check(after['source'] == 'a.ts' and after['playing'] == 0 and after['pos'] > before['dur'] - 0.2,
              f"{name}: stops at its end: {after['pos']:.2f} of {before['dur']:.2f}, playing {after['playing']}")
    first = clips / 'first' / 'a.ts'
    _, reports, _ = run(f'{case}-next', first, 'atend:1@1,await:0:settled@1,gototime:0:3@200,report@4000', ms=12000)
    check(windows(reports)[-1]['source'] == 'b.ts' and windows(reports)[-1]['playing'] == 1, f'Play Next goes on with the next file: {windows(reports)[-1]["source"]}')
    _, reports, _ = run(f'{case}-loop', first, 'atend:2@1,await:0:settled@1,gototime:0:3@200' + ',report@500' * 8, ms=12000)
    positions = [r['pos'] for r in windows(reports)]
    check(any(later < earlier for earlier, later in zip(positions, positions[1:])) and windows(reports)[-1]['playing'] == 1, f'Loop goes round: {positions}')
    # Still being written, faster than it plays. It ends where it ended when it
    # was opened; what came since is there when it is opened again.
    growing = clips / 'growing.ts'
    growing.write_bytes(data[:cuts['first']])
    writing = True
    def grow():
        with growing.open('ab') as f:
            for at in range(cuts['first'], len(data), 20_000):
                if not writing: break
                f.write(data[at:at + 20_000])
                f.flush()
                time.sleep(0.15)
    writer = threading.Thread(target=grow, daemon=True)
    writer.start()
    _, reports, samples = run(f'{case}-growing', growing, 'atend:0@1,await:0:settled@1,report@1,gototime:0:3@200,play:0@1,report@4500,'
                              f'load:0:{growing}@1,await:0:settled@1,report@1', ms=14000)
    writing = False
    writer.join()
    before, after, again = windows(reports)
    check(after['playing'] == 0 and after['pos'] > before['dur'] - 0.2, f"growing: ends where it was opened: {after['pos']:.2f} of {before['dur']:.2f}")
    check(again['dur'] > before['dur'] + 0.5, f"growing: opened again it is longer: {before['dur']:.2f}, {again['dur']:.2f}")
    check(all(s['backend'] == 'native' for s in samples if s['session_epoch']), 'growing: plays on the native route')
elif case == 'pending':
    _, reports, _ = run(case, media, f'report@100,layout:0@1,open:{media}@50,report@1,report@3000', WAM_TEST_OPEN_DELAY_MS='1500')
    rows = windows(reports)
    check(of(reports, 'test_loading', loading=True, title='fixture.mp4'), 'Pending request must expose loading/title')
    check(not of(reports, 'test_windows', count=2), 'Pending open must reuse its window')
    check(rows[0]['media']==1 and rows[-1]['playing']==1, 'Pending request owns media and starts')
    # An address without a file name, whose server never answers: the window
    # is named after the host, never by the password in it.
    with socket.create_server(('127.0.0.1', 0)) as silent:
        port = silent.getsockname()[1]
        log, reports, _ = run(case + '-address', f'rtsp://user:a.secret@localhost:{port}',
                              'await:0:mediaTitle=localhost@1,layout:0@2500,mediainfo:0@1,quit@1', ms=120000)
    check([r['title'] for r in of(reports, 'test_loading')] == ['localhost'] and 'secret' not in log,
          f"The title is the host while the address opens: {of(reports, 'test_loading')}")
    # Nothing listens there any more: the error is about the stream, and it,
    # the queue and mpv's messages in the log keep the address to its host.
    for name, address in (('rtsp', f'rtsp://user:a.secret@localhost:{port}'),
                          ('http', f'http://user:a.secret@localhost:{port}/?password=a.secret')):
        log, reports, _ = run(f'{case}-refused-{name}', address,
                              'await:0:lastError=The stream could not be opened.@1,report@1,quit@1', ms=120000)
        check(notices(reports)[-1]['file'] == 'localhost', f'The error names the host: {notices(reports)}')
        check(of(reports, 'test_queue')[-1]['entries'] == ['localhost'], f"So does the queue: {of(reports, 'test_queue')}")
        check('secret' not in log, 'No password in the log: ' + str([l for l in log.splitlines() if 'secret' in l]))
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
    check(not any(n['notice'] for n in notices(reports)), 'No resume, no resume notice')
    # A resume says where it landed and offers the way back, one Tab from the
    # picture, on both routes.
    for name, source in [('native', media), ('fallback', fallback)]:
        home = root / f'resume-notice-{name}'
        shutil.rmtree(home, ignore_errors=True)
        run(f'resume-{name}-first', source, f'openseek:0:10:{source}@100,report@2500', ms=4000, home=home)
        _, reports, _ = run(f'resume-{name}-notice', source,
                            'axon@100,axtree:0@3400,report@1,press:0:Tab@50,focusreport:0@100,press:0:Space@50,'
                            'report@900,axtree:0@1,focusreport:0@1', ms=6500, home=home,
                            WAM_TEST_FULL_KEYBOARD_ACCESS=1)
        said = [n['notice'] for n in notices(reports) if n['notice']]
        shown, gone = ({n['name'] for n in t['nodes']} for t in of(reports, 'test_axtree'))
        rows, focus = windows(reports), of(reports, 'test_focus')
        check(said in (['Resumed at 0:10'], ['Resumed at 0:11']), f'{name}: the notice names the restored time: {said}')
        check(said[0] in shown and 'Start Over' in shown, f'{name}: the notice and its action are on screen')
        check(rows[0]['pos'] > 10 and focus[0]['name'] == 'Start Over', f'{name}: the first Tab reaches it: {focus}')
        check(rows[1]['pos'] < 4 and rows[1]['playing'] == 1, f'{name}: Start Over plays from the start')
        check('Start Over' not in gone and focus[1]['objectName'] == 'videoStage',
              f'{name}: it dismisses the notice and focus returns to the picture')
elif case == 'replace_resume':
    short = root / 'short.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-t', '6', '-c', 'copy', str(short)], check=True)
    home = root / 'replace-resume'
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(f'position "{media.resolve()}" 12\n')
    _, reports, _ = run(case, [], f'drop:0:{short}|{media}@250,report@1500,action:0:nextFile@50,report@2000', home=home)
    outgoing, incoming = windows(reports)
    check(outgoing['playing'] and outgoing['source'] == short.name and 0 < outgoing['pos'] < 6,
          'Next replaces a playing short movie')
    check(incoming['source'] == media.name and incoming['pos'] >= 12,
          'Next restores the incoming bookmark against its own duration')
elif case == 'replace_audio':
    dual = root / 'dual.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(fallback), '-f', 'lavfi', '-i',
                    'anullsrc=r=48000:cl=stereo', '-map', '0:v', '-map', '1:a', '-map', '1:a',
                    '-c:v', 'copy', '-c:a', 'wmav2', '-shortest', str(dual)], check=True)
    home = root / 'replace-audio'
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(f'memory "{dual.resolve()}" 1 0 0 0 0 -1 0 ""\n')
    _, reports, _ = run(case, fallback, f'report@1500,load:0:{dual}@50,report@2000', home=home)
    before, after = of(reports, 'test_audio')
    check(before['count'] == 0 and after['count'] == 2 and after['active'] == 1,
          'Remembered audio is selected using the incoming mpv inventory')
elif case == 'm2ts_audio':
    stream = root / 'dual.ts'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-f', 'lavfi', '-i',
                    'anullsrc=r=48000:cl=stereo', '-map', '0:v', '-map', '1:a', '-map', '1:a',
                    '-metadata:s:a:0', 'language=eng', '-metadata:s:a:1', 'language=fra',
                    '-c:v', 'copy', '-c:a', 'aac', '-t', '5', str(stream)], check=True)
    m2ts = root / 'dual.m2ts'
    with stream.open('rb') as src, m2ts.open('wb') as dst:
        while packet := src.read(188):
            dst.write(bytes(4) + packet)
    _, reports, _ = run(case, m2ts, 'report@1800', ms=2500)
    labels = of(reports, 'test_audio')[0]['labels']
    check(windows(reports)[0]['native'] and len(labels) == 2 and
          'French' in labels[1] and all('Stereo' in text for text in labels),
          f'M2TS lists both audio languages and their channel counts: {labels}')
    # ffmpeg's own Blu-ray mode calls AAC private data, without a name. That
    # played natively without sound and without a word; mpv finds the sound.
    private = root / 'private.m2ts'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(stream), '-map', '0:v', '-map', '0:a:0', '-c', 'copy',
                    '-mpegts_m2ts_mode', '1', '-f', 'mpegts', str(private)], check=True, timeout=60)
    _, reports, _ = run(case + '-private', private, 'await:0:playing@1,report@300', ms=9000)
    check(not windows(reports)[0]['native'] and len(of(reports, 'test_audio')[0]['labels']) == 1 and windows(reports)[0]['playing'] == 1,
          f"AAC as private data plays in mpv, with its sound: {of(reports, 'test_audio')[0]['labels']}")
elif case == 'same_source_subdrop':
    _, reports, _ = run(case, media, f'drop:0:{media}|{root}/cue.srt@1600,report@1800,'
                        f'load:0:{fallback}@10,report@1600')
    first, second = of(reports, 'test_subtitles')
    check(first['text'] == 'A subtitle near the bottom' and second['count'] == 0,
          'Explicit subtitles on a same-file drop belong only to that open')
    # mpv's own copy goes with the file it was loaded for: opening that file
    # again keeps the choice, so it has to be shown again too.
    shown = 'await:0:settled@1,await:0:subtitleText=A subtitle near the bottom@1'
    run(case + '-again', fallback, f'await:0:settled@100,subsload:0:{root}/cue.srt@1,{shown},'
                                   f'load:0:{fallback}@1,{shown},quit@1', ms=240000)
    # mpv takes the file over partway and it is opened again: the native route
    # lists and shows its track, or the file beside it, not through what mpv had.
    lines = root / 'taken.srt'
    lines.write_text('1\n00:00:00,000 --> 00:00:09,000\nEarly\n\n2\n00:00:09,000 --> 00:00:19,900\nLate\n')
    subprocess.run([a.ffmpeg, '-nostdin', '-v', 'error', '-y', '-i', str(media), '-i', str(lines), '-c', 'copy',
                    '-c:s', 'srt', '-disposition:s:0', 'default', str(root / 'taken-embedded.mkv')], check=True, timeout=60)
    (root / 'taken.mp4').write_bytes(media.read_bytes())
    early = 'await:0:subtitleText=Early@1'
    for taken in (root / 'taken-embedded.mkv', root / 'taken.mp4'):
        run(f'{case}-{taken.stem}', taken,
            f'await:0:playing@100,{early},nativefail:0@1,await:0:nativeRoute=false@1,await:0:settled@1,{early},'
            f'load:0:{taken}@1,await:0:nativeRoute=true@1,await:0:settled@1,gototime:0:12@1,'
            'await:0:subtitleText=Late@1,quit@1', ms=300000)
    # A track with more captions than an index used to hold plays on the native
    # route, to its end, and again when the file is opened again.
    from track_fixtures import long_bitmap_track
    long = long_bitmap_track(a.ffmpeg, root, media, 65536 + 8)
    shown = 'await:0:settled@1,await:0:subtitleBitmapVisible=true@1'
    _, reports, samples = run(case + '-long', long, f'await:0:settled@100,{shown},load:0:{long}@1,{shown},quit@1500', ms=240000)
    check(all(s['backend'] in ('native', None) for s in samples), 'the long track plays on the native route')
    check(not any('too large' in n['notice'] for n in notices(reports)), f'No caption is left out: {notices(reports)}')
elif case == 'external_subtitle_memory':
    home = root / 'external-sub-home'
    shutil.rmtree(home, ignore_errors=True)
    adjacent = media.with_suffix('.srt')
    other = root / 'elsewhere' / adjacent.name
    other.parent.mkdir(exist_ok=True)
    adjacent.write_text((root / 'cue.srt').read_text())
    other.write_text(adjacent.read_text().replace('A subtitle near the bottom', 'Explicit choice'))
    default = 'await:0:subtitleText=A subtitle near the bottom@100'
    chosen = 'await:0:subtitleText=Explicit choice@1'
    _, saved, _ = run(case + '-save', media, f'{default},subsload:0:{other}@1,{chosen},report@1,quit@1', ms=240000, home=home)
    _, opened, _ = run(case + '-open', media, f'{chosen},report@1,quit@1', ms=120000, home=home)
    check(all(of(rows, 'test_subtitles')[0]['text'] == 'Explicit choice' for rows in (saved, opened)),
          'Reopening restores the chosen file even with an identically named adjacent subtitle')
    unreadable = root / 'external-sub-unreadable-home'
    shutil.rmtree(unreadable, ignore_errors=True)
    shutil.copytree(home, unreadable)
    other.write_text('no cues here')
    _, broken, _ = run(case + '-unreadable', media, f'{default},report@500,quit@1', ms=120000, home=unreadable)
    check(of(broken, 'test_subtitles')[0]['text'] == 'A subtitle near the bottom',
          "A remembered file that is no longer subtitles leaves the movie's own default")
    other.unlink()
    _, gone, _ = run(case + '-gone', media, f'{default},report@500,quit@1', ms=120000, home=home)
    check(of(gone, 'test_subtitles')[0]['text'] == 'A subtitle near the bottom',
          "A remembered file that is gone leaves the movie's own default")
elif case == 'late_cc_memory':
    clip = root / 'late.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-r', '30', '-f', 'h264', '-i', '-',
                    '-c', 'copy', str(clip)], input=with_late_caption(media), check=True)
    home = root / 'late-cc-home'
    shutil.rmtree(home, ignore_errors=True)
    # Playing comes well before the captions, which start two seconds in.
    playing, found = 'await:0:playing@1', 'await:0:subtitleTracks=1@1'
    _, saved, _ = run(case + '-save', clip, f'{found},menuclick:Closed Captions@1,await:0:subtitleText=HI@1,report@1,quit@1',
                      ms=240000, home=home)
    _, opened, _ = run(case + '-open', clip, f'{playing},report@1,{found},await:0:subtitleText=HI@1,report@1,quit@1',
                       ms=240000, home=home)
    early, late = of(opened, 'test_subtitles')
    check(of(saved, 'test_subtitles')[0]['text'] == 'HI' and early['count'] == 0 and late['count'] == 1,
          'The selected closed captions are discovered after the first frame')
    check(late['text'] == 'HI', 'The remembered closed captions are selected on discovery')
    _, cancelled, _ = run(case + '-off', clip, f'{playing},report@1,menuclick:Off@1,{found},report@500,quit@1', ms=240000, home=home)
    early, late = of(cancelled, 'test_subtitles')
    check(early['count'] == 0 and late['count'] == 1 and late['active'] == -1, 'A choice made before discovery stands')
elif case == 'failed':
    _, reports, _ = run(case, root/'garbage.mp4', f'report@1800,menu@1,load:0:{media}@50,report@3000')
    rows = windows(reports)
    check(rows[0]['media']==0 and rows[0]['dur']==0, 'Failed open must empty the player')
    check([n['file'] for n in notices(reports) if n['error']] == ['garbage.mp4'], 'The error names the file that would not open')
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
    check(any('incomplete' in n['error'] and n['file'] == 'truncated.mp4' for n in notices(reports)),
          'Specific file damage must survive fallback failure')
    check(windows(reports)[-1]['media']==0, 'Damaged file must empty the player')
    # A Matroska file without its end, as a crash leaves a recording, plays to its
    # last whole Block without a word; also while its recorder is still at it.
    whole = root / 'whole.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo:d=20',
                    '-map', '0', '-map', '1', '-c:v', 'copy', '-c:a', 'aac', '-f', 'matroska', str(whole)], check=True, timeout=60)
    recorded = whole.read_bytes()
    for name, grows in (('crashed', False), ('recording', True)):
        source, at, stop = root / f'{name}.mkv', len(recorded) // 2, threading.Event()
        source.write_bytes(recorded[:at])
        def record():
            with source.open('ab', buffering=0) as out:
                for chunk in range(at, len(recorded), 20_000):
                    out.write(recorded[chunk:chunk + 20_000])
                    if stop.wait(0.05):
                        return
        writer = threading.Thread(target=record)
        if grows:
            writer.start()
        _, reports, samples = run(name, source, 'report@2400,skip:0:3@1,report@900,skip:0:999@1,report@1500')
        stop.set()
        if grows:
            writer.join()
        rows = windows(reports)
        check({r['backend'] for r in samples if r['backend']} == {'native'}, f'{name}: must play natively')
        check(not any(n['error'] or n['notice'] for n in notices(reports)), f'{name}: must not complain')
        check(rows[0]['playing'] == 1 and rows[1]['pos'] > rows[0]['pos'] + 3, f'{name}: must play and seek')
        check(5 < rows[-1]['dur'] < 19 and not rows[-1]['playing'] and rows[-1]['dur'] - rows[-1]['pos'] < 0.1,
              f'{name}: must end where the file did')
elif case == 'fill':
    # A second Fill Screen toggle during the first one's zoom animation is
    # refused; the window must then still un-fill on the next toggle.
    _, reports, _ = run(case, media, 'report@1600,action:0:fillScreenPadded@50,action:0:fillScreenPadded@20,'
                        'report@800,action:0:fillScreenPadded@50,report@800')
    rows = windows(reports)
    check(rows[1]['padded']==1 and rows[1]['geom']!=rows[0]['geom'], 'A refused un-fill keeps the window filled')
    check(rows[1]['geom'].split('+')[1:] == rows[0]['geom'].split('+')[1:], 'Fill stays parked during the test')
    check(rows[-1]['padded']==0 and rows[-1]['geom']==rows[0]['geom'], 'The next toggle restores the pre-fill frame')
    check(rows[1]['geom'].split('+')[1:] == rows[0]['geom'].split('+')[1:],
          'A background fill keeps the parked top-left through the resize')
elif case == 'chrome':
    # An empty window's chrome never fades, including when it loses focus.
    _, reports, _ = run(case, media, 'new@1600,focus:1:1@100,focus:1:0@100,report@200')
    rows = windows(reports)
    check(rows[1]['media']==0 and rows[1]['chrome']==1, 'An empty window keeps its chrome when deactivated')
elif case == 'interfacecost':
    # Qt Quick draws without the GPU: one pass of any kind costs 170 to 400 MB
    # for as long as the controls keep changing.
    ledger = lambda reports: of(reports, 'test_ledger')
    _, reports, _ = run(case, media, 'controls:0:1@1500,ledger@3000', ms=6000)
    last = ledger(reports)[-1]
    print(last, flush=True)
    check(last['peak'] < 200, f'The controls over a playing video cost no GPU memory: {last}')
    # Qt keeps every letter it has drawn while its font is in use: without the
    # renewals in Main.qml's subtitle layer these 4,300 cost 150 MB and more.
    (root / 'letters.srt').write_text('\n'.join(
        f"{i + 1}\n00:00:{1 + i * .08:06.3f} --> 00:00:{1.07 + i * .08:06.3f}\n".replace('.', ',')
        + ''.join(chr(0x4E00 + 4 * (36 * i + k)) for k in range(36)) + '\n' for i in range(120)))
    home = root / 'letters-home'
    (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
    (home / 'Library/Application Support/WAM/state.tsv').write_text('subtitle_scale 300\n')
    _, reports, _ = run(case + '-letters', media, f'controls:0:0@900,ledger@1,subsload:0:{root}/letters.srt@1,ledger@12000',
                        ms=16000, home=home, WAM_TEST_GEOMETRY='800x450+2400+1000')
    first, last = ledger(reports)
    print(first, last, flush=True)
    check(last['peak'] - first['footprint'] < 100, f'The letters of 120 Chinese lines are let go again: {first} {last}')
    # The edge that keeps a subtitle readable on a white shot is a point wide,
    # which is two pixels on a Retina display.
    picture = root / case / 'subtitle.png'
    _, reports, _ = run(case + '-subtitle', media, f'subsload:0:{root}/cue.srt@1600,pause:0@200,controls:0:0@100,'
                        f'grab:0:{picture}@700,report@1', ms=4500, WAM_TEST_GEOMETRY='800x450+2400+1000')
    width, height = map(int, of(reports, 'test_grab')[0]['size'].split('x'))
    scale = width // int(windows(reports)[0]['geom'].split('x')[0])
    raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(picture), '-f', 'rawvideo', '-pix_fmt', 'rgba', '-'],
                         check=True, capture_output=True, timeout=60).stdout
    edges = []
    for y in range(height * 3 // 4, height):
        row, dark = raw[y * width * 4:(y + 1) * width * 4], 0
        for x in range(width):
            r, g, b, alpha = row[x * 4:x * 4 + 4]
            if alpha > 90 and max(r, g, b) < 110:
                dark += 1
                continue
            if dark and alpha > 200 and min(r, g, b) > 60:
                edges.append(dark)
            dark = 0
    edges.sort()
    print(f'{len(edges)} edges, median {edges[len(edges) // 2] if edges else 0} px at {scale}x', flush=True)
    check(len(edges) > 200 and edges[len(edges) // 2] >= scale, f'The subtitle has a dark edge a point wide: {edges[:5]}')
elif case == 'fonts':
    # Text that asks for the system font as it is comes out heavier than the rest
    # (qml/AppText.qml). Menus and dialogs count while they are closed.
    (root / 'broken.mp4').write_text('not a movie')
    _, reports, _ = run(case, media, f'prefs@1500,action:0:queuePanel@1,edit:0@300,load:0:{root}/broken.mp4@300,fonts@2000', ms=5500)
    seen = of(reports, 'test_fonts')[-1]
    print(seen, flush=True)
    check(seen['texts'] > 100 and not seen['plain'], f'Every text has the lighter weight: {seen}')
elif case == 'mpvpace':
    # mpv hands a picture over long before it is due. The interface once waited for
    # it, and moved at the film's rate: 33 ms from one redraw to the next here.
    _, reports, _ = run(case, fallback, 'await:0:settled@1,controls:0:1@500,layout:0@300,frames:0@1,'
                        'drag:0:transport:0.01:0.1:2000@1,frames:0@2200,layout:0@1', ms=8000, WAM_TEST_GEOMETRY='800x450+2400+1000')
    check(len({bar['x'] for bar in layout(reports, 'transport')}) == 2, 'The bar follows the pointer')
    gaps = sorted(us / 1000 for us in of(reports, 'test_frames')[-1]['gap'][1:])
    print(f'{len(gaps)} redraws, {gaps[len(gaps) // 2]:.1f} ms apart', flush=True)
    check(len(gaps) > 60 and gaps[len(gaps) // 2] < 25, 'The controls move smoothly over an mpv picture')
elif case == 'idle':
    # Qt's own display link would wake the process at every refresh.
    ledger = lambda reports: of(reports, 'test_ledger')
    _, reports, _ = run(case, [], 'ledger@2500,ledger@3000', ms=6500)
    one, two = ledger(reports)
    rate = (two['wakeups'] - one['wakeups']) / ((two['ms'] - one['ms']) / 1000)
    print(f'{rate:.1f} wake-ups a second', flush=True)
    check(rate < 30, f'An empty window where nothing moves sleeps: {rate:.0f} wake-ups a second')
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
elif case == 'jobclose':
    # Closing a window with a running job asks; Return keeps it, Stop closes.
    dialogs = lambda reports: [r['visible'] for r in of(reports, 'test_dialog')]
    counts = lambda reports: [r['count'] for r in of(reports, 'test_windows')]
    source = captionable()
    pid, tools = job_tools(case)
    srt = root / 'jobclose.srt'
    srt.write_text('good old captions')
    _, reports, _ = run(case, source, f'captions:0:{srt}@1500,close:0@1500,report@500,jobdialog:0:Return@50,report@800,'
                        f'close:0@50,report@500,grab:0:{root}/jobclose.png@1,fonts@1,jobdialog:0:stop@50,report@1200',
                        ms=9000, WAM_TEST_JOB_PROMPT=1, **tools)
    check(counts(reports) == [1, 1, 1, 0], 'Only Stop closes the window')
    check(dialogs(reports) == [1, 0, 1], 'Closing asks, and Return keeps the job')
    check(job_stopped(pid) and srt.read_text() == 'good old captions', 'Stop ends the job and keeps the old captions')
    check(not of(reports, 'test_fonts')[0]['plain'], f"The question has the weights of the rest: {of(reports, 'test_fonts')}")
    # Nobody answers a scripted launch: it never asks.
    pid, tools = job_tools('jobclose-scripted')
    _, reports, _ = run('jobclose-scripted', source, f'captions:0:{root}/scripted.srt@1500,close:0@1500,report@1200',
                        ms=6000, **tools)
    check(counts(reports) == [0] and job_stopped(pid), 'A scripted launch closes without asking')
elif case == 'jobquit':
    # Quit asks before any window closes; a logout and SIGTERM never do.
    # `hidden` is the Dock's Quit after Cmd-H.
    asks = f'menuclick:Quit WAM@%d,report@800,grab:1:{root}/jobquit.png@1,jobdialog:1:stop@50'
    quits = {'menu': asks % 5000, 'hidden': 'hide@5000,report@500,' + asks % 1,
             'logout': 'sessionquit@5000', 'sigterm': 'raise:15@5000'}
    source = captionable()
    for name, script in quits.items():
        pid, tools = job_tools(name)
        _, reports, _ = run(name, [media, source],
                            f'captions:1:{root}/{name}.srt@2000,{script},report@5000',
                            ms=20000, WAM_TEST_JOB_PROMPT=1, **tools)
        rows = of(reports, 'test_windows')
        states = dict(menu=[(2, 0)], hidden=[(2, 1), (2, 0)])
        check([(r['count'], r['hidden']) for r in rows] == states.get(name, []),
              f'{name}: asks where it can be seen, and quits without a late report')
        check(not any(r['active'] for r in rows), f'{name}: a quiet launch is never activated')
        check(name not in states or [r['visible'] for r in of(reports, 'test_dialog')][-2:] == [0, 1],
              'Quit asks in the window with the job, before closing the other')
        check(job_stopped(pid), f'{name}: the job ends with the app')
elif case == 'jobcrash':
    # Force Quit during a job: the next launch stops the transcriber it left
    # running and removes its temporary files.
    source = captionable()
    pid, tools = job_tools(case)
    home = root / 'home'
    leftovers = lambda: [p.name for p in root.glob('.wam-caption-*')]
    run('jobcrash-killed', source, f'captions:0:{root}/crash.srt@2000,raise:9@6000', ms=20000, expect=-9, home=home, **tools)
    check(not job_stopped(pid) and leftovers(), 'The crash left a process and a file behind')
    # A dead WAM's record that never finishes reading, as on a drive that hangs.
    records = home / 'Library/Application Support/WAM/jobs'
    stuck = records / '2147483000-1-1'
    os.mkfifo(stuck)
    run('jobcrash-stuck', source, 'report@100', ms=3000, home=home)
    check(leftovers() and len(list(records.iterdir())) > 1, 'Quitting during the cleanup keeps what it had not done')
    stuck.unlink()
    run('jobcrash-next', source, 'report@100', ms=3000, home=home)
    check(job_stopped(pid) and not leftovers(), 'The next launch cleans up after the crash')
    check(not list(records.iterdir()), 'and keeps no records')
elif case == 'panelsubtitles':
    # An open panel covers the subtitles, never the other way round; with enough
    # picture left beside it, they are centred there and not covered at all.
    shown = 'A subtitle near the bottom'
    for panel, opens in (('quickEditSheet', 'quickedit:0:openQuickEdit'), ('queuePanel', 'action:0:queuePanel'),
                         ('mediaInfoPanel', 'action:0:mediaInfo')):
        for width, height in ((1100, 619), (640, 360), (560, 315)):
            name = f'{panel}-{width}'
            grabs = [root / f'{name}-{state}.png' for state in ('on', 'off')]
            _, reports, _ = run(name, media, f'pause:0@1800,subsload:0:{root}/cue.srt@1,await:0:subtitleText={shown}@1,'
                                f'{opens}@1,layout:0@900,grab:0:{grabs[0]}@1,menuclick:Off@1,await:0:subtitleText=@1,'
                                f'grab:0:{grabs[1]}@300,quit@1', ms=60000, WAM_TEST_GEOMETRY=f'{width}x{height}+2400+1000')
            box, line, osd = (layout(reports, n)[-1] for n in (panel, 'subtitleLayer', 'volumeOsd'))
            pixels = [int(n) for n in of(reports, 'test_grab')[0]['size'].split('x')]
            scale = pixels[0] / width
            check(box['visible'] and box['w'] > 200, f'{name}: the panel is open: {box}')
            # Between its rounded corners.
            inside = [round(v * scale) for v in (box['w'] - 32, box['h'] - 4, box['x'] + 16, box['y'] + 2)]
            crops = [subprocess.run([a.ffmpeg, '-v', 'error', '-nostdin', '-i', str(grab), '-vf',
                                     'crop=' + ':'.join(map(str, inside)), '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                                    check=True, capture_output=True, timeout=60).stdout for grab in grabs]
            check(crops[0] and crops[0] == crops[1], f'{name}: nothing of the subtitle is drawn on the panel')
            left, right = (box['x'] + box['w'], width) if panel == 'mediaInfoPanel' else (0, box['x'])
            if right - left >= 280:
                check(left <= line['x'] and line['x'] + line['w'] <= right and
                      abs(line['x'] + line['w'] / 2 - (left + right) / 2) < 20,
                      f'{name}: the subtitle is centred beside the panel: {line} in {left}..{right}')
                check(osd['x'] >= left and osd['x'] + osd['w'] <= right, f'{name}: and the readout is beside it: {osd}')
            else:
                check(abs(line['x'] + line['w'] / 2 - width / 2) < 1, f'{name}: without room it stays in the middle')
elif case == 'translate':
    # Subtitles > Translate To, with a translator that only marks the text:
    # an embedded track on both routes becomes a second track, which shows.
    talk = root / 'talk.srt'
    talk.write_text('1\n00:00:00,000 --> 00:00:10,000\nCuando llegué a la estación\n\n'
                    '2\n00:00:10,000 --> 00:00:19,900\nno había nadie.\n', 'utf-8')
    for route, video in (('native', media), ('fallback', fallback)):
        clip = root / f'translate-{route}.mkv'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(video), '-i', str(talk), '-c', 'copy', '-c:s', 'srt',
                        '-metadata:s:s:0', 'language=spa', '-disposition:s:0', '0', str(clip)], check=True, timeout=60)
        files = sorted(p.name for p in root.iterdir())
        original, translated = 'Cuando llegué a la estación', '(de) Cuando llegué a la estación'
        _, reports, _ = run(f'{case}-{route}', clip,
                            'await:0:settled@1,pause:0@1,menu@300,menuclick:Spanish@1,'
                            f'await:0:subtitleText={original}@1,menu@300,menuclick:Translate To>German@1,'
                            f'await:0:subtitleText={translated}@1,await:0:captioning=false@1,report@1,'
                            f'menuclick:Spanish@1,await:0:subtitleText={original}@1,menuclick:Translate To>German@1,'
                            f'await:0:subtitleText={translated}@1,report@1,quit@1', ms=60000, WAM_TEST_TRANSLATOR='fake')
        offered = [m['items'] for m in of(reports, 'test_menu', title='Subtitles > Translate To')]
        check(len(offered[0]) == 1 and '(disabled)' in offered[0][0], f'{route}: with no track on, it says what to do: {offered[0]}')
        check('German' in offered[1] and 'Chinese (Traditional)' in offered[1], f'{route}: then it lists the languages: {offered[1]}')
        first, again = of(reports, 'test_subtitles')
        labels = [track['label'] for track in first['tracks']]
        check(labels == ['Spanish', 'German, translated from Spanish'], f'{route}: one more track: {labels}')
        check(again['tracks'] == first['tracks'], f'{route}: asked again, nothing is made twice')
        check(windows(reports)[0]['native'] == (route == 'native'), f'{route}: the intended route plays')
        check(sorted(p.name for p in root.iterdir() if p.name != f'{case}-{route}') == [f for f in files if f != f'{case}-{route}'],
              f'{route}: no file is written')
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
    # The window's source stays the playlist; the entry's tracks are still its own.
    dual = root / 'entry.wmv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(fallback), '-f', 'lavfi', '-i',
                    'anullsrc=r=48000:cl=stereo', '-map', '0:v', '-map', '1:a', '-map', '1:a',
                    '-c:v', 'copy', '-c:a', 'wmav2', '-shortest', str(dual)], check=True, timeout=60)
    playlist.write_text('#EXTM3U\n' + str(dual) + '\n')
    playlist.with_suffix('.srt').write_text((root / 'cue.srt').read_text())
    _, reports, _ = run(case + '-tracks', playlist, 'report@3000', ms=4500)
    check(of(reports, 'test_audio')[0]['count'] == 2 and
          of(reports, 'test_subtitles')[0]['text'] == 'A subtitle near the bottom',
          "A redirected entry lists its audio tracks and the playlist's sidecar")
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
    # A long list is listed whole, and its last chapter is one click away.
    many = root / 'many.ffmeta'
    many.write_text(';FFMETADATA1\n' + ''.join(
        f'[CHAPTER]\nTIMEBASE=1/1000\nSTART={i * 900}\nEND={i * 900 + 900}\ntitle=Scene {i + 1}\n' for i in range(20)))
    scenes = root / 'scenes.mkv'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-i', str(many), '-map', '0',
                    '-map_chapters', '1', '-c', 'copy', str(scenes)], check=True, timeout=60)
    _, reports, _ = run('chapters-many', scenes, 'pause:0@2000,menuclick:Chapters>Scene 20@100,report@900,menu@1', ms=4500)
    items = [m for m in of(reports, 'test_menu') if m['title'] == 'Playback > Chapters'][-1]['items']
    check(items == ['Next Chapter', 'Previous Chapter', '-'] + [f'[ ] Scene {i}' for i in range(1, 20)] + ['[x] Scene 20'],
          f'every chapter is listed in order, the current one marked: {items}')
    check(chapters(reports)[-1]['current'] == 19, 'Choosing the last chapter goes there')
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
        check(3 - 0.1 <= loops[1]['pos'] <= 5.1, f'{name}: 3.5 s after 3.5 s playback is still between A and B')
        check(loops[3]['b'] > 0 and loops[3]['pos'] > loops[2]['pos'] > 12,
              f'{name}: a seek outside keeps the loop, plays on and does not wrap')
        check(loops[4]['a'] < 0 and loops[4]['b'] < 0, f'{name}: the third press clears the loop')
    for theme in ('light', 'dark'):
        home = root / f'home-{theme}'
        (home / 'Library/Application Support/WAM').mkdir(parents=True, exist_ok=True)
        (home / 'Library/Application Support/WAM/state.tsv').write_text(f'theme {theme}\n')
        _, reports, _ = run('abloop-shot-' + theme, media, f'pause:0@1800,menu@1,gototime:0:4@100,key:0:L@600,menu@50,'
            f'gototime:0:11@100,key:0:L@600,controls:0:1@100,grab:0:{root}/abloop-{theme}.png@400,menu@1', ms=4500, home=home,
            WAM_TEST_GEOMETRY='800x450+2400+1000')
        loops = [m['items'][2:5] for m in of(reports, 'test_menu') if m['title'] == 'Playback > Loop']
        check(loops == [['Set Loop Start  L', 'Set Loop End', 'Clear Loop (disabled)'],
                        ['Set Loop Start', 'Set Loop End  L', 'Clear Loop'],
                        ['Set Loop Start', 'Set Loop End', 'Clear Loop  L']],
              f'the menu says what L does next: {loops}')
elif case == 'loops':
    # Loops on both routes: kept with the file, at its very start and end,
    # over Loop This Video, and from a subtitle line and a chapter.
    folder = root / 'loops'
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir()
    (folder / 'chapters.txt').write_text(';FFMETADATA1\n' + ''.join(
        f'[CHAPTER]\nTIMEBASE=1/1\nSTART={s}\nEND={e}\ntitle={t}\n' for s, e, t in ((0, 6, 'One'), (6, 8, 'Two'), (8, 20, 'Three'))))
    chaptered = folder / 'chaptered.mp4'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-i', str(media), '-i', str(folder / 'chapters.txt'), '-map_metadata', '1',
                    '-c', 'copy', str(chaptered)], check=True, timeout=60)
    (folder / 'next.mp4').write_bytes(media.read_bytes())
    lines = root / 'lines.srt'
    lines.write_text('1\n00:00:02,000 --> 00:00:03,500\nFirst\n\n2\n00:00:03,500 --> 00:00:05,000\nSecond\n')
    loops = lambda reports: of(reports, 'test_abloop')
    for route, source in [('native', media), ('mpv', fallback)]:
        clip = folder / ('clip' + source.suffix)
        shutil.copyfile(source, clip)
        home = root / f'loops-home-{route}'
        shutil.rmtree(home, ignore_errors=True)
        state = home / 'Library/Application Support/WAM/state.tsv'
        state.parent.mkdir(parents=True)
        def remembered(start, end, position, at_end=1):
            state.write_text(f'at_end {at_end}\nposition "{clip}" {position}\n'
                             f'memory "{clip}" -1 0 0 0 0 -1 0 ""\nloop "{clip}" {start} {end}\n')
        def filed():
            return [l.split('" ')[1] for l in state.read_text().splitlines() if l.startswith(f'loop "{clip}" ')]

        # The end of the file: it goes round there, before the next file in the
        # folder and before Loop This Video, which both wait for that end.
        for at_end in (1, 2):
            remembered(18, 20, 0, at_end)
            _, reports, samples = run(f'{case}-{route}-end-{at_end}', clip, 'report@1500,gototime:0:18.5@1' + ',report@250' * 24,
                                      ms=8500, home=home)
            check(any(s['backend'] == route for s in samples), f'{route}: plays on the {route} route')
            last, rows = loops(reports)[-1], windows(reports)
            check(rows[0]['osdText'] == 'Loop is on: 0:18.0 – 0:20.0', f"{route}: says the loop is back: {rows[0]['osdText']}")
            check(last['a'] == 18 and last['b'] == 20, f'{route}: {last}')
            rounds = sum(later['pos'] < earlier['pos'] - 1 for earlier, later in zip(rows[1:], rows[2:]))
            check(rounds >= 2, f"{route}: a loop to the end wraps there: {[r['pos'] for r in rows]}")
            check({r['source'] for r in rows} == {clip.name} and all(r['pos'] > 17.9 for r in rows[3:]) and
                  sum(r['playing'] for r in rows[3:]) > len(rows[3:]) * 2 / 3,
                  f"{route}: and nothing else happens at the end: {[r['pos'] for r in rows]}")
        # The start of the file, L still clearing it, and a file change in it.
        remembered(0, 1.2, 0)
        _, reports, _ = run(f'{case}-{route}-start', clip, 'report@3500,key:0:L@1,report@100,'
                            f'action:0:seekToStart@1,gototime:0:1@200,action:0:loopEnd@700,report@1,load:0:{folder}/next.mp4@300,'
                            f'await:0:playing@1,report@1500,load:0:{clip}@1,await:0:settled@1,report@3500,quit@1', ms=60000, home=home)
        start, cleared, again, other, back = loops(reports)
        check(start['a'] == 0 and start['pos'] < 1.3, f'{route}: a loop from the start of the file wraps: {start}')
        check(cleared['a'] < 0, f'{route}: L clears it')
        check(again['a'] == 0 and 0.9 < again['b'] < 2.5, f'{route}: an end alone loops from the beginning: {again}')
        check(other['a'] < 0 and windows(reports)[3]['pos'] > 1.2, f'{route}: another file has no loop and plays on: {other}')
        check(back['a'] == 0 and back['b'] == again['b'] and back['pos'] < 2.6, f'{route}: its loop comes back with the file: {back}')
        check(filed() == [f"0 {again['b']}"] or abs(float(filed()[0].split()[1]) - again['b']) < 1e-3, f'{route}: saved: {filed()}')
        # Opened past its end, a remembered loop holds nobody.
        remembered(3, 5, 9)
        _, reports, _ = run(f'{case}-{route}-past', clip, 'await:0:playing@1,report@2500,gototime:0:1@1,report@1500,quit@1', ms=60000, home=home)
        past, back = windows(reports)
        check(loops(reports)[0]['b'] == 5 and past['pos'] > 10, f"{route}: a position past the loop plays on: {past['pos']}")
        check('Loop' not in past['osdText'] and back['osdText'] == 'Loop is on: 0:03.0 – 0:05.0',
              f"{route}: and the loop is said to be on only once it can catch: {past['osdText']!r} {back['osdText']!r}")
        # The subtitle line on screen, 0.5 s later than its file says.
        _, reports, _ = run(f'{case}-{route}-line', clip, f'pause:0@1800,subsload:0:{lines}@1,gototime:0:4.5@300,' + 'key:0:X@40,' * 5 +
                            'menu@700,action:0:loopSubtitle@1,report@100,gototime:0:12@1,action:0:loopSubtitle@700,menu@1,report@1', ms=7000)
        line, kept = loops(reports)
        check(abs(line['a'] - 4) < 0.01 and abs(line['b'] - 5.5) < 0.01, f'{route}: loops the line with its delay: {line}')
        check((kept['a'], kept['b']) == (line['a'], line['b']), f'{route}: nothing to loop between lines')
        items = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Playback > Loop']
        check(items[0][-1] == 'Loop Current Subtitle Line' and items[1][-1] == 'Loop Current Subtitle Line (disabled)' and
              not any('Chapter' in i for i in items[0]), f'{route}: offered only with a line on screen: {items}')
    _, reports, _ = run(f'{case}-chapter', chaptered, 'pause:0@1800,gototime:0:7@300,menu@700,action:0:loopChapter@1,report@1,'
                        'gototime:0:15@300,action:0:loopChapter@700,report@1', ms=5500)
    check([(round(l['a'], 2), round(l['b'], 2)) for l in loops(reports)] == [(6, 8), (8, 20)], f'the chapter loops: {loops(reports)}')
    check(any('Loop This Chapter' in m['items'] for m in of(reports, 'test_menu')), 'and is offered')
elif case == 'atend':
    # Stop keeps the last picture on screen, whichever of picture and sound is
    # longer, and Space plays from the start. Chosen while a file plays, Loop
    # and Stop apply to it.
    clips = root / 'atend'
    shutil.rmtree(clips, ignore_errors=True)
    clips.mkdir()
    for suffix, video, audio in (('.mp4', ['libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p'], 'aac'), ('.wmv', ['wmv2'], 'wmav2')):
        for name, seconds, sound in (('sound-longer', 3, 4.5), ('picture-longer', 4, 2.5)):
            # Green, then half a second of red.
            subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', f'color=green:size=320x180:rate=30:duration={seconds - 0.5}',
                            '-f', 'lavfi', '-i', 'color=red:size=320x180:rate=30:duration=0.5',
                            '-f', 'lavfi', '-i', f'anullsrc=r=48000:cl=stereo:d={sound}', '-filter_complex', '[0][1]concat=n=2[v]',
                            '-map', '[v]', '-map', '2', '-c:v', *video, '-c:a', audio,
                            str(clips / (name + suffix))], check=True, timeout=60)
    for route, suffix in (('native', '.mp4'), ('mpv', '.wmv')):
        for name in ('sound-longer', 'picture-longer'):
            shots = clips / f'{name}-{route}'
            shots.mkdir()
            _, reports, samples = run(f'{case}-{name}-{route}', clips / (name + suffix),
                                      'report@6500,action:0:saveScreenshot@1,windowkey:0:Space@1000,report@1000', ms=9500,
                                      WAM_TEST_SCREENSHOT_DIR=shots)
            stopped, again = windows(reports)
            check(any(s['backend'] == route for s in samples), f'{name}: plays on the {route} route')
            check(stopped['playing'] == 0 and stopped['media'] == 1 and stopped['source'] == name + suffix,
                  f'{route} {name}: stops, and the next file in the folder does not open: {stopped}')
            shot = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(next(shots.glob('*.png'))), '-vf', 'scale=1:1', '-f', 'rawvideo',
                                   '-pix_fmt', 'rgb24', '-'], check=True, capture_output=True, timeout=60).stdout
            check(shot[0] > 200 and shot[1] < 60, f'{route} {name}: the last picture is on screen: {list(shot)}')
            check(again['playing'] == 1 and 0.2 < again['pos'] < 2, f"{route} {name}: Space plays from the start: {again['pos']}")
    for route, suffix in (('native', '.mp4'), ('mpv', '.wmv')):
        _, reports, _ = run(f'{case}-change-{route}', clips / ('picture-longer' + suffix), 'report@1000,atend:2@1,report@1,menu@1' +
                            ',report@500' * 11 + ',atend:0@1,report@5500', ms=14500)
        rows, queues = windows(reports), of(reports, 'test_queue')
        check([q['repeat'] for q in queues[:2]] == [0, 1] and '[x] Loop This Video' in menu_items(reports),
              f'{route}: Loop applies to the file that plays')
        check(any(later['pos'] < earlier['pos'] for earlier, later in zip(rows, rows[1:-1])) and rows[-2]['playing'] == 1,
              f"{route}: and it goes round: {[r['pos'] for r in rows]}")
        check(rows[-1]['playing'] == 0 and queues[-1]['repeat'] == 0, f'{route}: Stop then ends it')
        check({r['source'] for r in rows} == {'picture-longer' + suffix}, f'{route}: on the file it was')
elif case == 'cutfilm':
    # A film cut without encoding at a key picture of an open GOP begins with
    # pictures that belong before the cut. Each container says so in its own way.
    # They are never shown, and the start can be gone back to, as Loop does.
    film = root / 'film.ts'
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=red:size=320x180:rate=30:duration=4',
                    '-f', 'lavfi', '-i', 'color=lime:size=320x180:rate=30:duration=2', '-f', 'lavfi', '-i', 'color=blue:size=320x180:rate=30:duration=6',
                    '-filter_complex', '[0][1][2]concat=n=3[v]', '-map', '[v]', '-pix_fmt', 'yuv420p', '-c:v', 'libx264', '-g', '60', '-bf', '3',
                    '-x264-params', 'open-gop=1:scenecut=0:b-adapt=0:b-pyramid=none:repeat-headers=1', str(film)], check=True, timeout=60)
    for kind, muxer in {'mkv': ['-f', 'matroska'], 'ts': ['-f', 'mpegts'], 'mp4': ['-f', 'mp4'],
                        'fragmented.mp4': ['-f', 'mp4', '-movflags', 'frag_keyframe+empty_moov+default_base_moof']}.items():
        cut, shots = root / f'cut.{kind}', root / f'cut-shots-{kind}'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-ss', '4', '-i', str(film), '-c', 'copy', *muxer, str(cut)], check=True, timeout=60)
        shutil.rmtree(shots, ignore_errors=True)
        shots.mkdir()
        _, reports, samples = run(f'{case}-{kind}', cut, 'await:0:settled@1,pause:0@1,action:0:saveScreenshot@700,gototime:0:3@700,action:0:saveScreenshot@900,'
                                  'gototime:0:0@700,action:0:saveScreenshot@900,play:0@700,report@1500', ms=12000, WAM_TEST_SCREENSHOT_DIR=shots)
        check({s['backend'] for s in samples if s['backend']} == {'native'}, f'{kind}: stays on the native route')
        seen = []
        for shot in sorted(shots.glob('*.png'), key=lambda f: f.stat().st_mtime_ns):
            colour = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(shot), '-vf', 'scale=1:1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                                    check=True, capture_output=True, timeout=60).stdout
            seen.append('red green blue'.split()[colour.index(max(colour))])
        check(seen == ['green', 'blue', 'green'], f'{kind}: shows the film from the cut on: {seen}')
        check(windows(reports)[-1]['playing'] == 1 and windows(reports)[-1]['pos'] > 0.5, f'{kind}: plays on from there')
elif case == 'pastsound':
    # Eight seconds of sound under twelve of picture (with over five seconds
    # less, mpv plays a film). All twelve can be reached and played, with a loop
    # in the silent part too, and the sound comes back.
    for kind in ('mp4', 'mkv', 'ts'):
        film = root / f'pastsound.{kind}'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=12',
                        '-f', 'lavfi', '-i', 'sine=frequency=330:sample_rate=48000:duration=8', '-c:v', 'libx264', '-preset', 'veryfast',
                        '-g', '60', '-pix_fmt', 'yuv420p', '-c:a', 'aac', str(film)], check=True, timeout=60)
        script = ('await:0:settled@1,gototime:0:7.5@300,pause:0@1300,report@1500,play:0@1,report@700,gototime:0:9@1,report@700,pause:0@1,gototime:0:10@300,report@500,play:0@1,report@700,'
                  'gototime:0:2@1,report@700,pause:0@1,gototime:0:9@300,key:0:L@300,gototime:0:10@300,action:0:setLoopPoint@300,'
                  'gototime:0:9.5@300,play:0@300,report@1700,report@900,key:0:L@1,gototime:0:11@1,report@2500,play:0@1,report@700,quit@1')
        _, reports, samples = run(f'{case}-{kind}', film, script, ms=30000)
        check(all(s['backend'] == 'native' for s in samples if s['session_epoch']), f'{kind}: plays on the native route')
        rows = [(round(r['pos'], 2), r['playing']) for r in windows(reports)]
        print(kind, rows, flush=True)
        stopped, resumed, clicked, paused, played, heard, loop, later, ended, again = rows
        check(8 < stopped[0] < resumed[0] and not stopped[1] and resumed[1], f'{kind}: after a pause in the silent part Play goes on: {stopped} {resumed}')
        check(9 < clicked[0] < 10.5 and clicked[1], f'{kind}: a click in the silent part plays on there: {clicked}')
        check(abs(paused[0] - 10) < 0.05 and not paused[1], f'{kind}: paused, a seek rests there: {paused}')
        check(10.2 < played[0] < 11.5 and played[1], f'{kind}: and Play goes on: {played}')
        check(2 < heard[0] < 3.5 and heard[1], f'{kind}: back in the sound it plays: {heard}')
        check(8.9 < loop[0] < 10.1 and 8.9 < later[0] < 10.1 and loop[1] and later[1], f'{kind}: a loop runs in the silent part: {loop} {later}')
        check(ended[0] > 11.9 and not ended[1], f'{kind}: it plays to the end of the picture: {ended}')
        check(again[0] < 1.5 and again[1], f'{kind}: after the end, Play begins at the start: {again}')
elif case == 'atendlengths':
    # Every reader, with sound shorter and longer than the picture. Played to
    # the end a file ends, with its last picture on screen. After a skip to the
    # end, paused, Space plays from the start, except with a second of sound left.
    # Lengths and containers matter here: each reader states them its own way.
    clips = root / 'lengths'
    shutil.rmtree(clips, ignore_errors=True)
    clips.mkdir()
    muxers = {'mp4': ['-f', 'mp4'], 'fragmented.mp4': ['-f', 'mp4', '-movflags', 'frag_keyframe+empty_moov+default_base_moof'],
              'mkv': ['-f', 'matroska'], 'ts': ['-f', 'mpegts']}
    def position(row):
        return round(row['pos'], 2), row['playing'], row['source']
    for kind, muxer in muxers.items():
        names, script = [], ''
        for ms in (-1000, -130, -30, 30, 130, 1000):
            clip = clips / f'{ms:+d}.{kind}'
            # Green, then half a second of red.
            subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=green:size=320x180:rate=30:duration=3.5',
                            '-f', 'lavfi', '-i', 'color=red:size=320x180:rate=30:duration=0.5',
                            '-f', 'lavfi', '-i', f'anullsrc=r=48000:cl=stereo:d={4 + ms / 1000}', '-filter_complex', '[0][1]concat=n=2[v]',
                            '-map', '[v]', '-map', '2', '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-c:a', 'aac',
                            *muxer, str(clip)], check=True, timeout=60)
            script += (f'load:0:{clip}@1,' if names else '') + ('await:0:settled@1,gototime:0:2.8@200,report@3000,action:0:saveScreenshot@1,'
                       'gototime:0:1@800,play:0@1,await:0:settled@300,pause:0@300,skip:0:999@300,report@900,windowkey:0:Space@1,report@700,pause:0@1,')
            names.append((ms, clip))
        shots = clips / ('shots-' + kind)
        shots.mkdir()
        _, reports, samples = run(f'{case}-{kind}', names[0][1], script + 'quit@1', ms=120000, WAM_TEST_SCREENSHOT_DIR=shots)
        check(all(s['backend'] == 'native' for s in samples if s['session_epoch']), f'{kind}: plays on the native route')
        rows = windows(reports)
        check(len(rows) == 3 * len(names), f'{kind}: {len(rows)} reports for {len(names)} clips')
        for n, (ms, clip) in enumerate(names):
            ended, rest, again = rows[3 * n:3 * n + 3]
            check(ended['playing'] == 0 and ended['pos'] > ended['dur'] - 0.2, f'{kind} {ms:+d} ms: plays to its end: {position(ended)} of {ended["dur"]:.2f}')
            shot = next(shots.glob(f'{clip.stem} *.png'))
            colour = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(shot), '-vf', 'scale=1:1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                                    check=True, capture_output=True, timeout=60).stdout
            check(colour[0] > 200 and colour[1] < 60, f'{kind} {ms:+d} ms: the last picture is on screen: {list(colour)}')
            check(rest['playing'] == 0 and rest['pos'] > 2.9, f'{kind} {ms:+d} ms: rests near the end: {position(rest)}')
            # With a second of sound left, a report that comes late finds it played out.
            check(again['playing'] == 1 and again['pos'] < 2 or ms == 1000 and (again['playing'] == 1 or again['pos'] > rest['pos'] + 0.5),
                  f'{kind} {ms:+d} ms: Space plays: {position(rest)} -> {position(again)}')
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
    # mpv refuses a file that is not subtitles: chosen, dropped, or dropped
    # along with its video, that is one notice naming it with a way to pick
    # another. A sidecar nobody asked for stays quiet.
    wrong = root / 'wrong.srt'
    wrong.write_bytes(b'\x00\x01\x02 not subtitles \xff\xfe' * 50)
    refused = {'notice': 'Could not load “wrong.srt” as subtitles.', 'action': 'chooseSubtitle'}
    for name, sources, script in [('chosen', fallback, f'subsload:0:{wrong}@3000'),
                                  ('dropped', fallback, f'drop:0:{wrong}@3000'),
                                  ('mixed', [], f'drop:0:{wrong};{fallback}@1500')]:
        _, reports, samples = run('subrefused-' + name, sources, script + ',report@2500', ms=6500)
        said = [{k: n[k] for k in refused} for n in notices(reports) if n['notice']]
        check(any(s['backend'] == 'mpv' for s in samples) and said == [refused], f'{name}: one notice names the file: {said}')
        check(not any(n['error'] for n in notices(reports)), f'{name}: a notice, not a dialog')
    clip = folder / 'sidecar.wmv'
    shutil.copyfile(fallback, clip)
    shutil.copyfile(wrong, folder / 'sidecar.srt')
    _, reports, _ = run('subrefused-sidecar', clip, 'report@3500', ms=4500)
    check(not any(n['notice'] or n['error'] for n in notices(reports)), 'A bad sidecar is skipped quietly')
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
        _, reports, samples = run(case, clips / 'ep1.mp4', 'atend:1@100,report@1400' + ',report@700' * 22, ms=19000)
        check(queues(reports)[-1]['entries'] == order, 'The folder is queued in natural order, media only')
        sources = [s for i, s in enumerate(seen(reports)) if i == 0 or seen(reports)[i - 1] != s]
        check(sources == order, 'Every sibling plays in order: ' + str(sources))
        check(any(s['backend'] == 'mpv' for s in samples), 'The .wmv entry plays on the fallback route')
        last = windows(reports)[-1]
        check(last['source'] == 'ep10.mp4' and last['playing'] == 0 and last['media'] == 1,
              'Repeat Off stops at the end of the last entry and keeps it open')
        check(queues(reports)[-1]['current'] == 2, 'The queue follows the playing entry')
        # Unless asked for: the end of a folder file stops there.
        _, reports, _ = run('queue-off', clips / 'ep1.mp4', 'report@1500' + ',report@700' * 6,
                            ms=8000)
        check(set(seen(reports)) == {'ep1.mp4'} and windows(reports)[-1]['playing'] == 0,
              'Play next file in folder off stops at the end')
        check(queues(reports)[-1]['count'] == 3, 'The folder is still queued for Next File')
    elif case == 'repeat':
        # Repeat One replays the last entry; Repeat All then wraps to the first.
        _, reports, _ = run(case, clips / 'ep10.mp4', 'action:0:loopVideo@1400,menu@1,report@1,'
                            + 'report@700,' * 7 + 'action:0:repeatAll@1,menu@1' + ',report@700' * 7, ms=14000)
        marks = [i for i in menu_items(reports) if 'Loop This Video' in i or 'Repeat All' in i]
        check(marks == ['[ ] Repeat All', '[x] Loop This Video', '[x] Repeat All', '[ ] Loop This Video'],
              f'Repeat All replaces Loop This Video: {marks}')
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
    check(idle['publishes'] - first['publishes'] == idle['previous'] - first['previous'],
          'Steady playback publishes nothing (the system extrapolates) but the restart threshold')
    check(published[2]['playing'] == 0, 'A remote pause reaches the player and is published')
    check(abs(published[3]['elapsed'] - 12) < 0.6, 'A remote position change seeks and republishes elapsed')
    check(published[3]['previous'] == 1, 'Past the restart threshold the first entry offers Previous')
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
    # Previous File restarts the first entry once it is under way.
    _, reports, _ = run('nowplaying-restart', np / 'a1.mp4',
                        'menu@1500,remote:position:12@1,menu@900,windowkey:0:<@1,report@600,menu@1', ms=5000)
    enabled = ['Previous File  <' in m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Playback']
    row = windows(reports)[-1]
    check(enabled == [False, True, False], f'Previous File follows the restart threshold: {enabled}')
    check(row['source'] == 'a1.mp4' and row['pos'] < 3, f'Previous File restarts the first entry: {row}')
elif case == 'queuerecalltoggle':
    home = root / 'recall-home'
    home.mkdir(exist_ok=True)
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.unlink(missing_ok=True)
    _, reports, _ = run(case, [], f'drop:0:{media.resolve()};{fallback.resolve()}@200,'
                        'pause:0@1000,queueop:0:move:0:1@1,report@300,rememberqueue:1@1',
                        ms=2200, home=home)
    queue = of(reports, 'test_queue')[-1]
    check(queue['entries'] == [fallback.name, media.name] and queue['current'] == 1,
          'The queue was arranged before enabling recall')
    saved = state.read_text()
    check('remember_queue 1' in saved and saved.count('\nqueue "') == 2 and 'queue_current 1' in saved,
          'Enabling recall checkpoints the existing order and index')
elif case == 'queuefolderreplace':
    added = root / 'added'
    added.mkdir(exist_ok=True)
    (added / 'bonus.mp4').touch()
    drop = f'drop:0:{media.resolve()};{fallback.resolve()}'
    add = f'queueop:0:addfolder:{added.resolve()}'
    _, reports, _ = run(case, [], f'{drop}@200,{add}@200,queueop:0:clear@1,report@900,'
                        f'{add}@1,{drop}@1,report@900', ms=3000, WAM_TEST_LISTING_DELAY_MS=500)
    first, second = of(reports, 'test_queue')
    check(first['entries'] == [media.name], 'Clear cancels an outstanding folder addition')
    check(second['entries'] == [media.name, fallback.name], 'Replacing the queue cancels an old folder')
elif case == 'queuefinder':
    solo = root / 'solo'
    solo.mkdir(exist_ok=True)
    opened = (solo / 'first.mp4').resolve()
    shutil.copyfile(media, opened)
    home = root / 'finder-home'
    support = home / 'Library/Application Support/WAM'
    support.mkdir(parents=True, exist_ok=True)
    (support / 'state.tsv').write_text(
        f'remember_queue 1\nqueue "{opened}"\nqueue "{fallback.resolve()}"\n')
    _, reports, _ = run(case, [], f'queuepanel:0@300,open:{opened}@1,report@1800,queuepanel:0@1',
                        ms=2700, home=home)
    panels = of(reports, 'test_queuepanel')
    check(panels[0]['open'], 'The blank launch restored the saved queue')
    queue = of(reports, 'test_queue')[-1]
    check(not panels[-1]['open'] and not queue['explicit'] and queue['entries'] == ['first.mp4'],
          'An external open claims the blank window and replaces the provisional queue')
elif case == 'nowplayingfailed':
    _, reports, _ = run(case, [media, root / 'last.mp4'],
                        f'focus:1:1@2000,nowplaying@100,load:1:{root.resolve()}/garbage.mp4@1,'
                        'report@2000,nowplaying@1,remote:pause@1', ms=5000)
    before, after = of(reports, 'test_nowplaying')
    rows = windows(reports)
    check(before['target'] == 1 and before['playing'], 'Second window owns Now Playing')
    check(rows[0]['playing'] and not rows[1]['media'], 'Only the first window still plays')
    check(after['target'] == 0 and after['active'] and of(reports, 'test_remote')[-1]['handled'],
          'Media keys return to the playing window after an open failure')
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
        check(saved[:2] == [f'Screenshot saved to {shots.name} — {n}' for n in names] and saved[2] == 'Screenshot copied',
              f'{route}: each outcome is a notice: {saved}')
        offered = [n['action'] for n in notices(reports) if n['notice'].startswith('Screenshot')]
        check(offered[:3] == ['showScreenshot', 'showScreenshot', ''], f'{route}: a saved one can be shown in Finder: {offered}')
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
    # A turn made while mpv is still writing the picture is not part of it.
    shots = root / 'shots-turned-after'
    shutil.rmtree(shots, ignore_errors=True)
    shots.mkdir()
    run(f'{case}-turned-after', fallback, 'pause:0@2200,action:0:saveScreenshot@800,action:0:rotateRight@0,report@1500',
        WAM_TEST_SCREENSHOT_DIR=shots)
    size = subprocess.run([a.ffmpeg.replace('ffmpeg', 'ffprobe'), '-v', 'error', '-select_streams', 'v',
                           '-show_entries', 'stream=width,height', '-of', 'csv=p=0', str(next(shots.glob('*.png')))],
                          check=True, capture_output=True, text=True, timeout=60).stdout.strip()
    check(size == '320,180', f'A screenshot keeps the turn it was asked for with: {size}')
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
elif case == 'bitmaptransform':
    # A PGS graphic drawn over the native layer turns and mirrors with the picture.
    from track_fixtures import track_fixtures
    clip = track_fixtures(a.ffmpeg, root / 'streams', media)[0]
    # Chosen from the menu: the S key would write the track's name, in white, over the picture.
    script = ('await:0:playing@100,pause:0@1,await:0:paused=true@1,gototime:0:6@1,await:0:settled@1,'
              'menuclick:German@1,await:0:subtitleBitmapVisible=true@1,controls:0:0@1,'
              f'report@400,grab:0:{root}/plain.png@400,action:0:flipHorizontal@1,grab:0:{root}/mirrored.png@500,'
              f'action:0:rotateRight@1,grab:0:{root}/turned.png@500,quit@1')
    _, reports, _ = run(case, clip, script, ms=240000, WAM_TEST_GEOMETRY='640x360+2400+1000')
    check(windows(reports)[0]['native'] and of(reports, 'test_subtitles')[0]['bitmap'], 'WAM draws the PGS track itself')
    def centre(name):
        rgb = subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(root / f'{name}.png'), '-vf', 'scale=640:360',
                                       '-f', 'rawvideo', '-pix_fmt', 'gray', '-'], timeout=30)
        white = [divmod(i, 640) for i, value in enumerate(rgb) if value > 230]
        check(white, f'{name}: the graphic is drawn')
        return sum(x for _, x in white) / len(white), sum(y for y, _ in white) / len(white)
    # The square's centre is (28, 28) in the 320x180 picture. A clockwise turn
    # makes that (152, 28) of 180x320, which the mirror brings back to (28, 28).
    for name, x, y in (('plain', 56, 56), ('mirrored', 640 - 56, 56),
                       ('turned', (640 - 202.5) / 2 + 28 * 360 / 320, 28 * 360 / 320)):
        cx, cy = centre(name)
        print(name, (cx, cy), 'expected', (x, y), flush=True)
        check(abs(cx - x) < 3 and abs(cy - y) < 3, f'{name}: the graphic is at {cx:.0f},{cy:.0f}, not {x:.0f},{y:.0f}')
elif case == 'trackmatrix':
    from track_fixtures import many_tracks, track_fixtures
    fixtures = track_fixtures(a.ffmpeg, root / 'streams', media)
    for clip in fixtures:
        mkv = clip.suffix == '.mkv'
        audio_count = 3 if mkv else 2
        sub_count = 3 if mkv else int(clip.suffix == '.mp4')
        for route in ('native', 'mpv'):
            # Every step waits for the state it needs, so a loaded machine is
            # slower here but not different.
            steps = ['await:0:playing@100']
            if route == 'mpv':
                # Inject a native refusal to run the identical bytes through mpv.
                steps += ['nativefail:0@1', 'await:0:nativeRoute=false@1', 'await:0:playing@1']
            steps += ['pause:0@1', 'await:0:paused=true@1', 'gototime:0:6@1',
                      f'await:0:audioTracks={audio_count}@1', f'await:0:subtitleTracks={sub_count}@1',
                      'await:0:settled@1']
            if sub_count:
                steps += [f"await:0:subtitleText={'Signs' if mkv else 'Dialogue'}@1"]
            steps += ['report@1', 'menu@1', 'stagekey:0:A@10', 'layout:0@1',
                      'await:0:activeAudioTrack=1@1', 'await:0:settled@1', 'report@1', 'menu@1']
            if clip.suffix == '.mp4':
                steps += ['stagekey:0:S@10', 'await:0:subtitleText=@1', 'report@1',
                          'stagekey:0:S@10', 'await:0:subtitleText=Dialogue@1', 'report@1',
                          # Off and back before mpv has said a word about it.
                          'stagekey:0:S@10', 'stagekey:0:S@0', 'await:0:subtitleText=Dialogue@100',
                          'await:0:settled@1']
            if mkv:
                # mpv says nothing when a paused picture has been redrawn with
                # its new bitmap; the grabs are the one wait left on the clock.
                steps += ['stagekey:0:S@10', 'await:0:settled@1',
                          *(['await:0:subtitleBitmapVisible=true@1'] if route == 'native' else []),
                          'report@400', f'grab:0:{root}/{route}-pgs.png@600',
                          'stagekey:0:S@10', 'await:0:settled@1', 'report@200', f'grab:0:{root}/{route}-off.png@600',
                          'stagekey:0:S@10', 'report@1', 'await:0:subtitleText=Dialogue@1', 'report@1']
            steps += ['play:0@20', 'stagekey:0:A@1', 'await:0:synced@1', 'report@1']
            steps += ['stagekey:0:S@25'] * sub_count
            steps += ['stagekey:0:A@10'] * 6 + ['await:0:synced@1', 'report@1', 'quit@1']
            _, reports, samples = run(f'{case}-{clip.suffix[1:]}-{route}', clip, ','.join(steps), ms=240000)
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
                switches = [r for r in presses if r['key'] == 'A']
                targets, drawn = [{r['generation']: r['target_seconds'] for r in of(reports, 'event', event=event)}
                                  for event in ('native_selected', 'first_frame_drawn')]
                sessions = list(targets)[1:]
                # Seek targets sit on a 1/64 s grid at or below the playhead,
                # and the frame drawn is the one on screen at the target.
                check(len(switches) == len(sessions) and
                      all(-1e-3 <= press['before'] - targets[s] <= 1 / 64 + 1e-3 and
                          (s not in drawn or -1e-3 <= targets[s] - drawn[s] <= 1.1 / 30)
                          for press, s in zip(switches, sessions)),
                      f'Every reopened native session draws its requested frame: {switches} {targets} {drawn}')
                # A switch can land and be replaced by the next before it has
                # drawn. The picture from before both must cover that too.
                check(all(press['held'] for press in switches) and sessions[-1] in drawn and
                      all(s in drawn or following['heldBefore'] for s, following in zip(sessions, switches[1:])),
                      f'No switch leaves the window without a picture: {switches} {sessions} {drawn}')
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
                check(subs[4]['active'] == 1 and rows[4]['osd'] and subs[5]['text'] == 'Dialogue',
                      'Cycle wraps to SRT and displays OSD')
            if sub_count:
                check(subs[-1]['active'] == -1, 'Subtitle cycling while playing reaches Off')
            check(rows[-2]['playing'] and rows[-2]['pos'] > rows[1]['pos'] and
                  rows[-1]['playing'] and rows[-1]['pos'] > rows[-2]['pos'], 'Playing switches keep advancing')
            check(len({r['windowId'] for r in rows}) == 1 and len({r['geom'] for r in rows}) == 1,
                  'Track switching keeps the same native window and geometry')
            check(all(abs(r['avsync']) <= 2.1 / 30 for r in rows[-2:]), 'Audio and video are back within two frames')
            check(all(r['count'] == 1 for r in of(reports, 'test_windows')), 'One window throughout')
    # The new track is named once it plays, not when it is asked for.
    _, reports, _ = run('track-osd', next(f for f in fixtures if f.suffix == '.mp4'),
                        'await:0:playing@100,pause:0@1,await:0:paused=true@1,await:0:settled@1,'
                        'stagekey:0:A@1,report@1,await:0:activeAudioTrack=1@1,await:0:settled@1,report@1,quit@1',
                        ms=240000)
    audio, rows = of(reports, 'test_audio'), windows(reports)
    pending = [row['osdText'] for row, track in zip(rows, audio) if track['switching']]
    landed = [row['osdText'] for row, track in zip(rows, audio) if track['active'] == 1]
    check(pending and not any(text.startswith('Audio:') for text in pending),
          f'No track name while the switch is pending: {pending}')
    check('Audio: ' + audio[-1]['labels'][1] in landed, f'The name follows the switch: {landed}')
    for route in ('native', 'mpv'):
        language = audio[0]['systemLanguage']
        check(bool(language), 'System UI has a language for disposition ties')
        count = 17 if route == 'native' else 66
        choice = 2 if route == 'native' else 65
        clip = many_tracks(a.ffmpeg, root / 'streams', fixtures[0], language, route, count)
        home = root / ('choice-' + route + '-' + uuid.uuid4().hex)
        landed = f'await:0:playing@100,await:0:audioTracks={count}@1,await:0:subtitleTracks={count}@1,'
        _, reports, _ = run(f'{case}-choice-{route}', clip, landed + f'await:0:activeAudioTrack={count - 1}@1,'
                            f'await:0:activeSubtitleTrack={count}@1,await:0:settled@1,report@1,menu@1,'
                            f'stagekey:0:S@50,menuclick:Track {choice}:@100,'
                            f'await:0:activeAudioTrack={choice - 1}@1,await:0:settled@1,report@1,quit@1',
                            ms=240000, home=home)
        tracks, subs = of(reports, 'test_audio'), of(reports, 'test_subtitles')
        check(windows(reports)[0]['native'] == (route == 'native'), 'Initial route for language selection')
        check(tracks[0]['active'] == count - 1 and subs[0]['active'] == count,
              f'Equally flagged streams prefer the system language: {tracks[0]} {subs[0]}')
        menus = {m['title']: m['items'] for m in of(reports, 'test_menu')}
        check(any(item.startswith(f'[x] Track {count}:') for item in menus['Audio']) and
              any(item.startswith(f'[x] Choice {count} (') for item in menus['Subtitles']),
              'Both menus show and check the final track')
        check(tracks[-1]['active'] == choice - 1 and subs[-1]['active'] == -1, 'Choose another audio track and Off')
        # Half a second more, so a default applied late over the memory shows.
        _, reports, _ = run(f'{case}-restore-{route}', clip, landed + f'await:0:activeAudioTrack={choice - 1}@1,'
                            'await:0:settled@1,report@500,quit@1', ms=240000, home=home)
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
elif case == 'trackids':
    # A track is known by its number in the file, whichever engine lists it: mpv's
    # list can hold more, and containers count in ways of their own. The chosen
    # track plays on when mpv takes over, comes back the next time on either
    # engine, and is the one FFmpeg takes for an export. Each has its own tone.
    import array
    folder = root / 'trackids'
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir()
    def make(name, order, *args, tones=(440, 880, 1320)):
        sounds = sum((['-f', 'lavfi', '-i', f'sine=frequency={f}:sample_rate=48000:duration=20'] for f in tones), [])
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=20', *sounds,
                        *sum((['-map', str(i)] for i in order), []), '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '60',
                        '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-ac', '2', *args, str(folder / name)], check=True, timeout=120)
        return folder / name
    def tone(clip, stream):
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(clip), '-map', f'0:{stream}?', '-ac', '1', '-ar', '8000', '-t', '2',
                              '-f', 's16le', '-'], check=True, capture_output=True, timeout=60).stdout
        wave = array.array('h', raw)
        return round(sum(x < 0 <= y for x, y in zip(wave, wave[1:])) / (len(wave) / 8000) / 440) * 440 if len(wave) > 8000 else 0
    ids = ['-use_stream_ids_as_track_ids', '1', '-streamid', '0:7', '-streamid', '1:3', '-streamid', '2:5']
    clips = [  # Its tracks by number, those that the native reader does not list, and who opens it.
        (make('plain.mkv', (0, 1, 2)), {2: 440, 3: 880}, [], 'native'),
        (make('sound-first.mkv', (1, 0, 2)), {1: 440, 3: 880}, [], 'native'),
        (make('odd.mp4', (1, 0, 2), *ids), {7: 440, 5: 880}, [], 'native'),
        (make('odd-fragmented.mp4', (1, 0, 2), *ids, '-movflags', 'frag_keyframe+empty_moov+default_base_moof'),
         {7: 440, 5: 880}, [], 'native'),
        # The native reader knows no SMPTE 302M, and AVFoundation no DTS.
        (make('unknown-first.ts', (0, 1, 2, 3), '-c:a:0', 's302m', '-strict', '-2', '-f', 'mpegts'),
         {257: 440, 258: 880, 259: 1320}, [257], 'native'),
        (make('dts-first.mp4', (0, 1, 2, 3), '-c:a:0', 'dca', '-strict', '-2'), {2: 440, 3: 880, 4: 1320}, [2], 'mpv'),
        (make('programs.ts', (0, 1, 2, 0, 3), '-program', 'title=One:st=0:st=1:st=2', '-program', 'title=Two:st=3:st=4',
              '-streamid', '0:256', '-streamid', '1:400', '-streamid', '2:300', '-streamid', '3:512', '-streamid', '4:700'),
         {400: 440, 300: 880, 700: 1320}, [700], 'native'),
        (make('sound-first.avi', (1, 0, 2), '-c:v', 'mpeg4', '-c:a', 'mp3'), {1: 440, 3: 880}, [], None),
        (make('plain.wmv', (0, 1, 2), '-c:v', 'wmv2', '-c:a', 'wmav2'), {2: 440, 3: 880}, [], 'mpv'),
        (make('plain.mpg', (0, 1, 2), '-c:v', 'mpeg2video', '-c:a', 'mp2'), {448: 440, 449: 880}, [], None)]
    # Cover art has no number, nor have the closed captions that mpv lists when it
    # meets the first. Neither says anything about the other tracks.
    subprocess.run([a.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=red:size=64x64', '-frames:v', '1', str(folder / 'cover.png')],
                   check=True, timeout=60)
    for name, source, maps in (('cover.mp4', ['-i', str(folder / 'cover.png')], ['-map', '1:0', '-map', '1:1', '-map', '1:2', '-map', '0', '-disposition:v:1', 'attached_pic']),
                               ('captions.mp4', ['-r', '30', '-f', 'h264', '-i', '-'], ['-map', '1:0', '-map', '0', '-map', '1:2'])):
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', *source, '-t', '8', '-i', str(folder / 'odd.mp4'), *maps, '-c', 'copy', *ids, str(folder / name)],
                       input=with_late_caption(folder / 'odd.mp4'), check=True, timeout=60)
        clips.append((folder / name, {7: 440, 5: 880}, [], 'native'))
    # FFmpeg cannot write a cover into a fragmented MP4; other tools put it in moov.
    def box(data, name, start=0):
        at = data.index(name, start) - 4
        return at, at + int.from_bytes(data[at:at + 4], 'big')
    covered, plain = (folder / 'cover.mp4').read_bytes(), (folder / 'odd-fragmented.mp4').read_bytes()
    udta, moov = covered[slice(*box(covered, b'udta', box(covered, b'moov')[0]))], box(plain, b'moov')
    (folder / 'cover-fragmented.mp4').write_bytes(plain[:moov[0]] + (moov[1] - moov[0] + len(udta)).to_bytes(4, 'big') +
                                                  plain[moov[0] + 4:moov[1]] + udta + plain[moov[1]:])
    clips.append((folder / 'cover-fragmented.mp4', {7: 440, 5: 880}, [], 'native'))
    for clip, tones, left_out, opens in clips:
        home = root / f'trackids-home-{clip.name}'
        shutil.rmtree(home, ignore_errors=True)
        home.mkdir()
        name, heard = clip.name, set()
        opened = 'await:0:playing@1,await:0:settled@1,'
        take = 'nativefail:0@1,await:0:nativeRoute=false@1,await:0:playing@1,await:0:settled@1,'
        if name == 'captions.mp4':
            take += 'await:0:subtitleTracks=1@1,'
        def numbers(what, script):
            """The track that plays at each report. Every list must name tracks as this file does."""
            _, reports, _ = run(f'{case}-{name}-{what}', clip, script + 'quit@1', ms=240000, home=home)
            rows = of(reports, 'test_audio')
            for row, window in zip(rows, windows(reports)):
                known = set(tones) - set(left_out if window['native'] else ())
                check(len(row['ids']) == row['count'] and (set(row['ids']) == known if window['native'] else set(row['ids']) <= known),
                      f"{name}: the {'native' if window['native'] else 'mpv'} list has the file's own numbers: {row['ids']}")
                heard.update(zip(row['ids'], row['streams']))
            return rows, [row['ids'][row['active']] for row in rows], ['native' if w['native'] else 'mpv' for w in windows(reports)]
        rows, played, routes = numbers('chosen', opened + 'report@300,stagekey:0:A@1,await:0:activeAudioTrack=1@1,await:0:settled@1,report@300,' + take + 'report@500,')
        check(opens in (None, routes[0]), f'{name}: opens on the {opens} route: {routes}')
        check(played[0] != played[1] == played[2] and routes[2] == 'mpv', f'{name}: the chosen track plays on in mpv: {played} {routes}')
        rows, again, _ = numbers('again', opened + 'report@500,' + take + 'report@500,')
        check(again == [played[1]] * 2, f'{name}: and comes back the next time, on both engines: {again}')
        # One that only mpv lists is remembered from there, and finds mpv again.
        for hidden in set(left_out) & set(rows[1]['ids']):
            to = rows[1]['ids'].index(hidden)
            presses = (to - rows[1]['active']) % rows[1]['count']
            _, chosen, _ = numbers('hidden', opened + take + 'stagekey:0:A@1,await:0:settled@300,' * presses + f'await:0:activeAudioTrack={to}@1,report@300,')
            _, again, _ = numbers('hidden-again', opened + 'report@500,')
            check(chosen == again == [hidden], f'{name}: track {hidden} comes back: {chosen} {again}')
        for number, stream in heard:
            check(tone(clip, stream) == tones[number], f'{name}: FFmpeg takes {stream} for track {number}, {tone(clip, stream)} Hz')
        print(f'{name}: opens in {routes[0]}, for FFmpeg {sorted(heard)}', flush=True)
elif case == 'righttrack':
    # FFmpeg and mpv count audio tracks that the native list leaves out. An
    # export, captions and mpv when it takes over get the one that plays: each
    # track has its own tone, and the whisper here keeps what it was given. So
    # with the pictures of a recording of several channels: red, then blue.
    import array
    folder = root / 'righttrack'
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir()
    def make(name, order, *args):
        tones = sum((['-f', 'lavfi', '-i', f'sine=frequency={f}:sample_rate=48000:duration=20'] for f in (440, 880, 1320)), [])
        red, blue = (['-f', 'lavfi', '-i', f'color={name}:size=320x180:rate=30:duration=20'] for name in ('red', 'blue'))
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', *red, *tones, *blue,
                        *sum((['-map', str(i)] for i in order), []), '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '30',
                        '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-ac', '2', *args, str(folder / name)], check=True, timeout=120)
        return folder / name
    def tone(path):
        raw = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(path), '-vn', '-ac', '1', '-ar', '8000', '-t', '2', '-f', 's16le', '-'],
                             check=True, capture_output=True, timeout=60).stdout
        wave = array.array('h', raw)
        return round(sum(x < 0 <= y for x, y in zip(wave, wave[1:])) / (len(wave) / 8000) / 440) * 440
    def picture(path):
        red, _, blue = subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(path), '-vf', 'scale=1:1', '-frames:v', '1', '-f', 'rawvideo',
                                       '-pix_fmt', 'rgb24', '-'], check=True, capture_output=True, timeout=60).stdout
        return 'red' if red > blue else 'blue'
    dts = ['-c:a:0', 'dca', '-strict', '-2']
    off = make('disabled-first.mkv', (0, 1, 2, 3), '-write_crc32', '0')
    # Its FlagLacing (0x9C) of 0, which FFmpeg writes for each track, becomes FlagEnabled (0xB9).
    head, sound, rest = off.read_bytes().partition(b'A_AAC')
    before, flag, after = head.rpartition(b'\x9c\x81\x00')
    off.write_bytes(before + b'\xb9\x81\x00' + after + sound + rest)
    channels = '-program', 'title=First:st=0:st=1', '-program', 'title=Second:st=2:st=3:st=4'
    late = make('first-is-late.ts', (0, 1, 4, 2, 3), *channels)
    # Recorded from where the second channel's table comes before the first's.
    packets = [late.read_bytes()[at:at + 188] for at in range(0, late.stat().st_size, 188)]
    del packets[next(at for at, packet in enumerate(packets) if packet[1] & 31 == 0x10 and packet[2] == 0)]
    late.write_bytes(b''.join(packets))
    clips = [  # The tones of the tracks the native list has.
        (make('dts-first.m2ts', (0, 1, 2), *dts, '-c:a:1', 'ac3', '-f', 'mpegts', '-mpegts_m2ts_mode', '1'), [880]),
        # AVFoundation leaves the DTS track out.
        (make('dts-first.mp4', (0, 1, 2, 3), *dts, '-disposition:a:1', 'default'), [880, 1320]),
        (off, [880, 1320]),
        (make('radio-first.ts', (1, 0, 2), '-program', 'title=Radio:st=0', '-program', 'title=TV:st=1:st=2'), [880]),
        # The native engine does not know the first channel's sound.
        (make('second-channel.ts', (0, 1, 4, 2, 3), *dts, *channels), [880, 1320]), (late, [440]),
        (make('sound-first.mkv', (1, 0, 2)), [440, 880]),
        (make('odd-numbers.mp4', (0, 1, 2), '-use_stream_ids_as_track_ids', '1', '-streamid', '0:7', '-streamid', '1:3',
              '-streamid', '2:5', '-movflags', 'frag_keyframe+empty_moov+default_base_moof'), [440, 880])]
    for clip, tones in clips:
        out = folder / (clip.name + '-out')
        home = out / 'home'
        home.mkdir(parents=True)
        (out / 'whisper-cli').write_text(
            '#!/bin/sh\ncase "$*" in *-dl*) echo "auto-detected language: en" >&2; exit;; esac\n'
            f'while [ $# -gt 0 ]; do case "$1" in -f) cp "$2" "{out}/heard.wav";;\n'
            '-of) printf "1\\n00:00:00,000 --> 00:00:05,000\\nTone\\n" > "$2.srt";; esac; shift; done\n')
        (out / 'whisper-cli').chmod(0o755)
        (out / 'model.bin').write_text('model')
        # On the last of its tracks; paused, as the clip is short.
        choose = 'stagekey:0:A@1,await:0:activeAudioTrack=1@1,await:0:settled@1,' if len(tones) > 1 else ''
        take = 'nativefail:0@1,await:0:nativeRoute=false@1,await:0:settled@1,report@500,'
        (out / 'shots').mkdir()
        _, reports, samples = run(f'{case}-{clip.name}', clip, 'await:0:playing@1,await:0:settled@1,' + choose + 'await:0:playing@1500,'
                                  f'pause:0@1,report@300,action:0:saveScreenshot@1,export:0:{out}/native.mp4@1,await:0:exporting=false@300,captions:0:{out}/heard.srt@1,'
                                  f'await:0:captioning=false@300,{take}action:0:saveScreenshot@1,export:0:{out}/mpv.mp4@1,await:0:exporting=false@300,quit@1',
                                  ms=240000, home=home, WAM_FFMPEG=a.ffmpeg, WAM_WHISPER_CLI=out / 'whisper-cli', WAM_WHISPER_MODEL=out / 'model.bin',
                                  WAM_TEST_SCREENSHOT_DIR=out / 'shots', WAM_TEST_CAPTION_METRICS=1, WAM_TEST_CAPTION_ENGINE='whisper')
        listed, after = of(reports, 'test_audio')
        shown = 'blue' if clip.name == 'second-channel.ts' else 'red'
        seen = {use: picture(file) for use, file in (('export', out / 'native.mp4'), ('export on mpv', out / 'mpv.mp4'),
                                                     *zip(('screen', 'screen on mpv'), sorted((out / 'shots').glob('*.png'), key=lambda f: f.stat().st_mtime_ns)))}
        print(f'{clip.name}: shows {shown}; {seen}', flush=True)
        heard = {use: tone(out / file) for use, file in (('export', 'native.mp4'), ('captions', 'heard.wav'), ('export on mpv', 'mpv.mp4'))}
        print(f"{clip.name}: on {tones[-1]} Hz, track {listed['active'] + 1} of {listed['labels']}; then mpv's {after['active'] + 1} of "
              f"{after['labels']}; {heard}", flush=True)
        check(listed['count'] == len(tones) and listed['active'] == len(tones) - 1, f'{clip.name}: the native list and choice: {listed}')
        check(len(seen) == 4 and set(seen.values()) == {shown}, f'{clip.name}: shows {shown}: {seen}')
        check(set(heard.values()) == {tones[-1]}, f'{clip.name}: plays {tones[-1]} Hz: {heard}')
        number = listed['ids'][listed['active']]
        check(number and after['ids'][after['active']] == number, f'{clip.name}: mpv goes on with track {number}: {after}')
        drawn = [s['drawn_frames'] for s in samples if s['backend'] == 'native' and s['drawn_frames'] is not None][-1]
        check(drawn > 10, f'{clip.name}: pictures go on after the choice: {drawn}')
        # The next time, on either engine: remembered from mpv's list.
        if len(tones) > 1:
            _, reports, _ = run(f'{case}-{clip.name}-again', clip, 'await:0:playing@1,await:0:settled@1,report@500,' + take + 'quit@1',
                                ms=240000, home=home)
            again = [r['ids'][r['active']] for r in of(reports, 'test_audio')]
            check(again == [number, number], f'{clip.name}: track {number} comes back: {again}')
elif case == 'filememory':
    # Per-file memory: a file opened again gets its audio track, subtitle
    # choice and subtitle delay back on both routes (embedded and sidecar
    # subtitles) and its A-B loop; volume and speed only with their preferences
    # on.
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
        first, chosen = subs(reports)[-1], of(reports, 'test_abloop')[-1]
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
        loop = of(reports, 'test_abloop')[-1]
        check(chosen['b'] > chosen['a'] > 0 and abs(loop['a'] - chosen['a']) < 2e-3 and abs(loop['b'] - chosen['b']) < 2e-3,
              f'{route}: the A-B loop comes back: {chosen} {loop}')
        # Opened again before its choice is back, and again once it is: the
        # choice stands both times, and a later one is still remembered.
        shown = 'await:0:settled@1,await:0:subtitleText=' + ('German line' if route == 'native' else 'French sidecar') + '@1,'
        run(f'{case}-{route}-same', clip, f'load:0:{clip}@1,{shown}load:0:{clip}@1,{shown}menuclick:Off@1,quit@100',
            ms=300000, home=home)
        filed = [l for l in (state_dir / 'state.tsv').read_text().splitlines() if l.startswith(f'memory "{clip}" ')]
        check(len(filed) == 1 and filed[0].removeprefix(f'memory "{clip}" ').split()[2] == '1',
              f'{route}: subtitles turned off after re-opening the file are remembered: {filed}')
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
                              'await:0:playing@100,audiodevices:spk=Studio Speakers;hp=Headphones@1,audiooutput@300,'
                              'menuclick:Output Device>Headphones@100,audiooutput@500,menu@1,'
                              'audiodevices:spk=Studio Speakers@200,audiooutput@500,menu@1,'
                              'audiodevices:spk=Studio Speakers;hp=Headphones@200,audiooutput@500,report@1,quit@1',
                              ms=120000, home=home)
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
          not any('Headphones' in n['notice'] for n in notices(reports)), 'a saved device absent at launch is followed quietly')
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
    # More changes while the re-open for the first is under way: it takes them
    # up, or another re-open follows it. The file still plays, on the device
    # chosen last.
    log, reports, _ = run(case + '-twice', native_clip,
                          f'await:0:playing@100,audiodevices:{real}=Real Default;x=Fake@1,'
                          'menuclick:Output Device>Real Default@1,menuclick:Output Device>Fake@1,'
                          'menuclick:Output Device>Real Default@1,await:0:playing@1000,audiooutput@1,report@1,quit@1',
                          ms=240000)
    opens = log.count('"event":"open_requested"')
    check(opens in (2, 3) and windows(reports)[-1]['playing'] == 1 and outputs(reports)[-1]['native'] != 0,
          f'one or two re-opens, still playing, on the device: {opens} {windows(reports)[-1]} {outputs(reports)[-1]}')
    # Nothing loaded, so nothing has listed the devices: opening the menu does.
    _, reports, _ = run(case + '-first-open', [], 'audiodevices:spk=Studio Speakers;hp=Headphones@1500,menu@1,'
                        'menuclick:Output Device>Headphones@1,menu@1,quit@1', ms=60000)
    before, after = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Audio > Output Device']
    check(before == ['[x] System Default', '-'] and '[x] Headphones' in after and '[ ] Studio Speakers' in after,
          f'the menu fills the first time it opens: {before} {after}')
    # System Default moves while a file plays and the menu was never opened:
    # the session follows it. Opening the menu then changes nothing.
    log, reports, _ = run(case + '-default', native_clip,
                          f'await:0:playing@100,audiodevices:{real}=Real Default@1,'
                          'await:0:synced@1,menu@1,report@1,menuclick:Output Device>System Default@1,'
                          'await:0:synced@500,report@1,quit@1', ms=240000)
    menus = [m['items'] for m in of(reports, 'test_menu') if m['title'] == 'Audio > Output Device']
    check(menus and menus[0][0] == '[x] System Default (Real Default)', f'the new default is known: {menus}')
    opens = log.count('"event":"open_requested"')
    check(opens == 2, f'one open and one re-open on the new default, not {opens}')
    # Choosing the device System Default already plays through pins every
    # window to it, the second one too (it opened knowing which device that
    # is); the system's default then moves without them.
    log, reports, samples = run(case + '-pin', [],
                                f'audiodevices:{real}=Real Default;x=Fake@1,load:0:{native_clip}@1,await:0:playing@1,'
                                f'new@1,load:1:{native_clip}@500,await:1:playing@1,'
                                'menuclick:Output Device>Real Default@1,await:0:synced@500,await:1:synced@1,'
                                f'audiodevices:x=Fake;{real}=Real Default@1,await:0:synced@500,await:1:synced@1,'
                                'audiooutput@1,report@1,quit@1', ms=300000)
    row = outputs(reports)[-1]
    check(row['selected'] == real and len(row['windows']) == 2 and all(w != 'auto' for w in row['windows']),
          f'both windows are told the device: {row}')
    opens = log.count('"event":"open_requested"')
    check(opens == 4, f'two opens, and each window re-opened once to be pinned, not {opens}')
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
        # Shift-Up/Down raise and lower the subtitles even with the list focused.
        _, reports, _ = run('queuepanel-shift', clips / 'ep1.mp4',
                            'action:0:queuePanel@1800,queueop:0:key:Down@500,subtitlestyle:0@1,'
                            'windowkey:0:Shift+Up@1,windowkey:0:Shift+Up@1,windowkey:0:Shift+Down@1,'
                            'subtitlestyle:0@1,queuepanel:0@1', ms=4000)
        raises = [r['raise'] for r in of(reports, 'test_subtitlestyle')]
        panel = panels(reports)[-1]
        check(raises[1] > raises[0] and panel['selected'] == 1 and panel['focus'] == 1,
              f'Shift-Up/Down reach the subtitle commands past the focused list: {raises} {panel}')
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
            _, reports, _ = run('remember-second', [], 'axon@1000,report@500,queuepanel:0@1,axtree:0@1', ms=2500, home=home,
                                WAM_TEST_GEOMETRY='640x640+2400+300')
            q, row = queues(reports)[-1], windows(reports)[-1]
            check(q['entries'] == ['ep10.mp4', 'ep1.mp4', 'ep2.wmv', 'ep3.mp4'] and q['current'] == 1 and
                  row['media'] == 0, 'An empty launch shows the saved queue, nothing playing: ' + str(q))
            check(panels(reports)[-1]['open'] == 1, 'The restored queue opens the panel')
            named = [n['name'] for n in of(reports, 'test_axtree')[-1]['nodes'] if n['name'].endswith('ep1.mp4')]
            check('ep1.mp4' in named and not any(n.startswith(('Playing', 'Paused')) for n in named),
                  'Nothing in it is called playing before playback starts: ' + str(named))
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
elif case == 'rotationmemory':
    # A file opens upright, opened again in the same window too. With the
    # preference on it opens as it was left, and everything that works from the
    # picture finds it turned as if it had been turned by hand: the layer or
    # mpv, the window, a screenshot, the crop and what an export would do.
    turns = lambda reports: of(reports, 'test_videotransform')
    def orientation(row):
        return row['rotation'], row['fliph'], row['flipv'], row['size'], row['layerturn'], row['mpv'].get('rotate'), row['mpv'].get('vf')
    def picture(path):
        return subprocess.run([a.ffmpeg, '-v', 'error', '-i', str(path), '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                              check=True, capture_output=True, timeout=60).stdout
    look = 'gototime:0:5@1,await:0:settled@300,videotransform:0@300,report@1,action:0:saveScreenshot@1,quickedit:0@900,'
    for route, source in (('native', media), ('mpv', fallback)):
        home = root / f'rotation-home-{route}'
        shutil.rmtree(home, ignore_errors=True)
        state = home / 'Library/Application Support/WAM/state.tsv'
        state.parent.mkdir(parents=True)
        clip = root / ('turnme' + source.suffix)
        shutil.copyfile(source, clip)
        opened = f'load:0:{clip}@1,await:0:settled@1,videotransform:0@300,'
        def go(name, script, preference=None):
            if preference is not None:
                lines = [l for l in state.read_text().splitlines() if 'remember_rotation' not in l] if state.exists() else []
                state.write_text('\n'.join([l for l in lines if l != 'end-state' and l != 'wam-state 1'] + [f'remember_rotation {preference}', '']))
            shots = root / f'rotation-{route}-{name}-shots'
            shutil.rmtree(shots, ignore_errors=True)
            shots.mkdir()
            _, reports, _ = run(f'{case}-{route}-{name}', clip, 'await:0:settled@1,pause:0@200,' + script + 'quit@1', ms=120000, home=home,
                                WAM_TEST_SCREENSHOT_DIR=shots)
            check(all(t['native'] == (route == 'native') for t in turns(reports)), f'{route}: plays there')
            return reports, sorted(shots.glob('*.png'))
        # Preference off: opened again it is upright.
        again = turns(go('again', 'action:0:rotateRight@1,action:0:flipHorizontal@1,' + opened, 0)[0])[0]
        check((again['rotation'], again['fliph'], again['size']) == (0, 0, '320x180'), f'{route}: opened again it is upright: {again}')
        by_hand, shot = go('by-hand', 'videotransform:0@1,action:0:rotateRight@1,action:0:flipHorizontal@1,' + look)
        fresh, turned = turns(by_hand)
        check(fresh['rotation'] == 0 and fresh['fliph'] == 0, f'{route}: and so it is in a new launch: {fresh}')
        check(turned['rotation'] == 90 and turned['fliph'] == 1 and turned['size'] == '180x320', f'{route}: turned by hand: {turned}')
        filed = [l for l in state.read_text().splitlines() if l.startswith('rotation ')]
        check(filed == [f'rotation "{clip}" 90 1 0'], f'{route}: how it was turned is filed all the same: {filed}')
        # Preference on: a new launch finds it turned.
        back, shot_back = go('back', look + opened + 'action:0:resetTransform@1,' + opened, 1)
        restored, same_window, upright = turns(back)
        check(orientation(restored) == orientation(turned) == orientation(same_window),
              f'{route}: comes back as it was turned: {orientation(turned)} {orientation(restored)} {orientation(same_window)}')
        check(windows(back)[0]['vnat'] == windows(by_hand)[0]['vnat'] == '180x320', f'{route}: the window takes its shape')
        edits = [{k: v for k, v in of(r, 'test_quickedit')[0].items() if k != 'pos'} for r in (by_hand, back)]
        check(edits[0] == edits[1], f'{route}: crop and export work from the same picture: {edits}')
        ours, theirs = picture(shot_back[0]), picture(shot[0])
        check(len(ours) == len(theirs) and sum(abs(x - y) for x, y in zip(ours[::97], theirs[::97])) / len(ours[::97]) < 12,
              f'{route}: a screenshot shows the same picture')
        check(upright['rotation'] == 0 and upright['fliph'] == 0, f'{route}: turned back upright is kept too: {upright}')
        last, _ = go('upright', 'videotransform:0@300,')
        check(turns(last)[0]['rotation'] == 0 and turns(last)[0]['fliph'] == 0, f'{route}: also in the next launch')
elif case == 'quickedit':
    # Opening Adjust Crop and leaving it, by Done, Escape or closing the sheet,
    # is not a crop; a rectangle that was moved stays.
    _, reports, _ = run(case, media, 'pause:0@1800,quickedit:0:openQuickEdit@600,quickedit:0:setCropMode:1@200,'
                        'quickedit:0:setCropMode:0@200,quickedit:0:setCropMode:1@200,quickedit:0:closeQuickEdit@200,'
                        'quickedit:0:openQuickEdit@200,quickedit:0:setCropMode:1@200,crop:0:0.2:0.1:0.8:0.8@200,'
                        'quickedit:0:setCropMode:0@200,quickedit:0:setCropMode:1@200,quickedit:0:closeQuickEdit@200', ms=6500)
    rows = of(reports, 'test_quickedit')
    print([(r['open'], r['cropping'], r['crop'], r['cropx']) for r in rows], flush=True)
    check([r['cropping'] for r in rows] == [0, 1, 0, 1, 0, 0, 1, 0, 1, 0], 'crop mode opens and closes')
    check([r['crop'] for r in rows] == [0, 1, 0, 1, 0, 0, 1, 1, 1, 1],
          'the starting rectangle goes with crop mode, a moved one stays')
    check(abs(rows[-1]['cropx'] - 0.2) < 1e-6, 'the moved rectangle is kept as it was')
    # A refused export says why in the error dialog; one that runs holds the window.
    (root / 'saved.mp4').unlink(missing_ok=True)
    _, reports, _ = run('quickedit-export', media, f'await:0:settled@1,export:0:{root}/wrong.mkv@1,report@400,'
                        f'press:0:Escape@50,export:0:{root}/saved.mp4@400,close:0@1,report@300,jobdialog:0:keep@50,'
                        'await:0:exporting=false@1,close:0@500,report@500,quit@1', ms=90000, WAM_TEST_JOB_PROMPT=1)
    errors = [n['error'] for n in notices(reports)]
    check(any('ending in .mp4' in error for error in errors), f'the wrong ending is refused: {errors}')
    check([r['visible'] for r in of(reports, 'test_dialog')][0] == 1, 'the refusal is shown')
    check([r['count'] for r in of(reports, 'test_windows')] == [1, 1, 0], 'closing waits for the export, then closes')
    check((root / 'saved.mp4').stat().st_size > 0 and not (root / 'wrong.mkv').exists(), 'only the right name is saved')
elif case == 'stagekeys':
    # The one-letter keys and Escape belong to the picture. A click on the
    # timeline takes focus into the transport, which is disabled as it fades.
    click = 'controls:0:1@400,click:0:timeline@400,focusreport:0@1,'
    _, reports, _ = run(case, media, 'await:0:playing@100,focus:0:1@1,pause:0@1,await:0:paused=true@1,'
                        # Faded, then the keys.
                        + click + 'controls:0:0@1,focusreport:0@1500,press:0:M@1,await:0:muted=true@1,'
                        # Another app in front, and back.
                        + click + 'focus:0:0@1,focus:0:1@1500,focusreport:0@500,press:0:M@1,await:0:muted=false@1,'
                        # Go to Time open: Escape closes it wherever the focus is.
                        'action:0:goToTime@300,layout:0@100,' + click + 'press:0:Escape@1,press:0:Escape@300,layout:0@300,'
                        'press:0:M@1,await:0:muted=true@1,quit@1', ms=240000, WAM_TEST_GEOMETRY='900x506+2400+1000')
    focus = of(reports, 'test_focus')
    check([f['objectName'] for f in focus] == ['timeline', 'videoStage', 'timeline', 'videoStage', 'timeline'],
          f'focus goes back to the picture: {[{k: f[k] for k in ("objectName", "type", "chrome", "transportOpacity")} for f in focus]}')
    sheet = [r['visible'] for r in layout(reports, 'goToTimeSheet')]
    check(sheet == [1, 0], f'Escape closes Go to Time: {sheet}')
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
elif case == 'macos13':
    # The layer output through the calls macOS 13 has composites the same
    # picture after a seek and after another file as the macOS 14 renderer.
    grabs = {}
    for name in ('14', '13'):
        pictures = [root / f'macos{name}-{step}.png' for step in ('seek', 'reopen')]
        script = ''.join(f'await:0:playing@100,pause:0@1,await:0:paused=true@1,gototime:0:{seconds}@1,'
                         f'await:0:settled@1,controls:0:0@1,report@1,videograb:0:{picture}@600,{then}'
                         for seconds, picture, then in ((9, pictures[0], f'load:0:{root}/last.mp4@1,'),
                                                        (4, pictures[1], 'quit@1')))
        _, reports, _ = run(f'macos{name}', media, script, ms=60000, WAM_TEST_MACOS13=int(name == '13'),
                            WAM_TEST_GEOMETRY='640x360+2400+1000')
        check(all(row['native'] for row in windows(reports)), f'macOS {name}: both files play natively')
        grabs[name] = [subprocess.check_output([a.ffmpeg, '-v', 'error', '-i', str(picture), '-vf', 'scale=160:90',
                                                '-f', 'rawvideo', '-pix_fmt', 'gray', '-'], timeout=30)
                       for picture, saved in zip(pictures, of(reports, 'test_videograb')) if saved['saved']]
    print('compared', [len(g) for g in grabs.values()], flush=True)  # None with the screen locked.
    for new, old in zip(grabs['14'], grabs['13']):
        difference = sum(abs(x - y) for x, y in zip(new, old)) / len(new)
        check(sum(new) / len(new) > 40 and difference < 3, f'The same picture either way: {difference}')
    # HDR there stays with mpv; SDR the layer converts (4:2:2, turned, anamorphic) does not.
    def clip(name, *options, source=('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30')):
        path = root / f'{name}.mov'
        subprocess.run([a.ffmpeg, '-v', 'error', '-y', *source, '-t', '4', '-an', *options, str(path)],
                       check=True, timeout=60)
        return path
    hdr = lambda transfer: ('-vf', f'setparams=color_primaries=bt2020:color_trc={transfer}:colorspace=bt2020nc',
                            '-c:v', 'libx264', '-preset', 'ultrafast')
    turned = ['-display_rotation', '90', '-i', str(media)]
    for source, native in ((clip('pq', *hdr('smpte2084')), False), (clip('hlg', *hdr('arib-std-b67')), False),
                           (clip('prores422', '-c:v', 'prores_ks', '-pix_fmt', 'yuv422p10le'), True),
                           (clip('turned', '-c', 'copy', source=turned), True),
                           (clip('anamorphic', '-vf', 'setsar=4/3', '-c:v', 'libx264', '-preset', 'ultrafast'), True)):
        for name in ('14', '13'):
            log, reports, _ = run(f'{source.stem}-{name}', source, 'await:0:playing@100,report@300,quit@1', ms=60000,
                                  WAM_TEST_MACOS13=int(name == '13'))
            expected = native or name == '14'
            check(windows(reports)[-1]['native'] == expected, f'{source.stem} on macOS {name}: native={expected}')
            check(('HdrRequiresMacOS14' in log) != expected, f'{source.stem} on macOS {name}: the refusal is named')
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
