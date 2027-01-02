#!/usr/bin/env python3
"""Did a redesign pay? Before, after and floor for the rows of the gap table.

  check.py <WAM.app> [rows...]       e.g.  check.py ../my-build/WAM.app seek paused
  check.py --list

Rows: a name, or a group (ui seeking export subtitles matroska mp4 flv ts pgs bundle).
Without rows: everything but bundle. The app must be a build with
WAM_NATIVE_BENCHMARK_TELEMETRY=ON; rows that call WAM's core also need its static
libraries beside the app, and say so when they are missing.

Each row repeats until its two lowest results agree within 4 % (2 to 5 runs) and
keeps the lowest, because load only ever adds. --against runs the older app in turns
with the new one (3 to 6 each): the fair comparison for times and for changes under 1.2x. A count must change by 1.1x to matter,
CPU seconds by 1.35x, a time by 1.5x. Exit code: 1 when a count got worse or the job
was not done in full; a slower time alone only asks for another run on a quiet Mac.
"Before" and "floor" are stored in baseline.json (12cc7174; bundle: v0.4.50).
The probe keeps a telemetry build from starting its own display link, which would add
120 wake-ups a second that a shipping build does not have; before and after alike.
Windows are parked at the bottom right, muted and never activated.
"""
import argparse
import ctypes
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parents[1] / 'tests/support')]
import meter
import wam_launch

BASELINE = HERE / 'baseline.json'
FFMPEG = '/opt/homebrew/bin/ffmpeg'
p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('app', nargs='?', type=lambda s: Path(s).resolve())
p.add_argument('rows', nargs='*')
p.add_argument('--kit', type=lambda s: Path(s).resolve(), default=HERE.parents[2] / 'gap-build/gap',
               help='folder with the references and clips (build_refs.sh, fixtures.sh)')
p.add_argument('--core', type=Path, help='a wam_core already built for this app')
p.add_argument('--keep-core', type=Path, help='copy the wam_core built for this app into this folder, for --core or --against-core later')
p.add_argument('--against', type=lambda s: Path(s).resolve(), help='an older app to run in turns with this one, instead of the stored "before"')
p.add_argument('--against-core', type=Path, help='its wam_core')
p.add_argument('--save', choices=['before', 'floor'], help='store the results instead of judging them; a stored lower value stays')
p.add_argument('--json', type=Path, help='also write the results here: the lowest of each row, and every run with its load')
p.add_argument('--list', action='store_true')
a = p.parse_intermixed_args()
kit, media = a.kit, a.kit / 'media'
AV, IO, REF = kit / 'probe-av.dylib', kit / 'probe-io.dylib', kit / 'ref_io'
PLAYER = kit / 'ref_player'
os.environ.setdefault('WAM_TEST_GEOMETRY', '480x270+1490+945')
CLIP = media / 'h264-1080p24.mp4'


class Skip(Exception):
    pass


class Side:
    """The app whose turn it is, and its wam_core once built."""
    def __init__(self, app, core):
        self.app, self.core, self.why, self._copy = app, core and core.resolve(), None, None
        self.core_given = core is not None

    def copy(self):
        """Windows run from a copy. The same app costs 6 % more instructions to launch from its build folder
        (inside QGuiApplication's constructor), which would look like a regression."""
        if not self._copy:
            self._copy = Path(tempfile.mkdtemp(dir=tmp)) / 'WAM.app'
            subprocess.run(['/bin/cp', '-c', '-R', str(self.app), str(self._copy)], check=True)
        return self._copy


side = Side(a.app, a.core)


# ---- running things ---------------------------------------------------------
def wam(args=(), script='', quit_ms=3000, **how):
    home = Path(tempfile.mkdtemp(dir=tmp))
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=quit_ms, **({'WAM_TEST_WINDOW_SCRIPT': script} if script else {}))
    return meter.run([side.copy() / 'Contents/MacOS/WAM', *args], env, scratch=home, timeout=quit_ms / 1000 + 40, **how)


def ref(*args, **how):
    return meter.run([PLAYER, *args], scratch=tmp, timeout=60, **how)


def core_binary():
    """wam_core linked with the libraries beside the app under test."""
    if not side.core and not side.why:
        try:
            side.core = build_core()
        except Skip as why:
            side.why = str(why)
    if side.why:
        raise Skip(side.why)
    return side.core


def build_core():
    build = side.app.parent
    cache, plan = build / 'CMakeCache.txt', build / 'build.ninja'
    libraries = [build / f'libwam_{n}.a' for n in ('app_core', 'macos_native_backend', 'avcodec_worker', 'macos_native_video_core', 'native_core')]
    if not cache.exists() or not plan.exists() or not all(x.exists() for x in libraries):
        raise Skip('no static libraries beside the app (ninja wam builds them)')
    source = re.search(r'CMAKE_HOME_DIRECTORY:INTERNAL=(.*)', cache.read_text())[1]
    # Defines and libraries as this branch's own test of the same sources has them.
    test = plan.read_text().partition('build tests/CMakeFiles/wam_libavformat_mixed_source_test.dir/libavformat_mixed_source_test.mm.o')[2]
    defines = re.search(r'DEFINES = (.*)', test)
    linked = re.search(r'LINK_LIBRARIES = (.*)', test)
    if not defines or not linked:
        raise Skip('configure the build with BUILD_TESTING=ON: the flags come from wam_libavformat_mixed_source_test')
    bundle = tmp / f'Core{abs(hash(str(side.app)))}'
    built = bundle / 'Contents/MacOS/wam_core'
    built.parent.mkdir(parents=True)
    (bundle / 'Contents/Frameworks').symlink_to(side.app / 'Contents/Frameworks')
    made = subprocess.run(['clang++', '-std=gnu++2a', '-O2', '-w', *defines[1].split(), str(HERE / 'wam_core.mm'), '-o', str(built), f'-I{source}/src', f'-I{build}/generated',
                           str(libraries[0]), *linked[1].split(), '-framework', 'IOKit'], capture_output=True, text=True, cwd=build)
    if made.returncode:
        raise Skip('wam_core.mm does not build against this branch: ' + next((l for l in made.stderr.splitlines() if 'error' in l or l.startswith('  "')), '?').strip()[:140])
    return built


def keep_core(folder):
    """wam_core and the FFmpeg it looks for beside itself, so that it outlives the build."""
    binary = core_binary()
    (folder / 'Contents/MacOS').mkdir(parents=True, exist_ok=True)
    shutil.copy2(binary, folder / 'Contents/MacOS/wam_core')
    shutil.copytree(side.app / 'Contents/Frameworks', folder / 'Contents/Frameworks', symlinks=True, dirs_exist_ok=True)
    print(folder / 'Contents/MacOS/wam_core')


def steps(r):
    return {name: record for name, _, record in r.events}


def core(*args):
    """The program's own steps, whole-process memory, and (second run) its reads."""
    cmd = [core_binary(), *args]
    plain, counted = meter.run(cmd, scratch=tmp, timeout=170), meter.run(cmd, scratch=tmp, dylib=IO, timeout=170)
    return steps(plain), max(u['peak'] for _, u in plain.samples) / 2**20, counted.probe['reads'], plain


def reference(*args):
    """ref_io: milliseconds and instructions of the work, without starting a process."""
    empty = 11.3  # Minstr a process costs before main, from `ref_io state` on a one-line file
    r = meter.run([REF, *args], scratch=tmp)
    found = json.loads(r.lines[0])
    return found, max(r.final['instructions'] / 1e6 - empty, 0.1)


def rates(start, begin, seconds):
    """What a process is charged per second in a steady state, and what it holds."""
    got = {}

    def arm(r, event, record):
        if event != 'start':
            return

        def work():
            time.sleep(begin)
            one, t = meter.usage(r.pid), meter.now()
            time.sleep(seconds)
            two, t = meter.usage(r.pid), (meter.now() - t) / 1e9
            if one and two:
                d = meter.delta(one, two)
                got.update(wakeups=(d['idle_wakeups'] + d['interrupt_wakeups']) / t, minstr=d['instructions'] / 1e6 / t, mb=two['footprint'] / 2**20)
        threading.Thread(target=work).start()
    r = start(arm)
    if not got:
        raise Skip('ended before it was measured: ' + ' '.join(r.lines[-2:])[:200])
    return got, r


# ---- the rows ---------------------------------------------------------------
# A row names the call path of the app it stands for. Rows that run a window are the app. Rows that call
# WAM's core without it say here where the app makes the same call; when a branch has moved on and that
# line is gone, the row is skipped until somebody has looked at what the app calls now.
ROUTED = ('src/platform/macos/native_media_session_system.mm', 'createRoutedMediaSource()')
CAPTIONS = ('src/qt/subtitle_sources.cpp', 'SubtitleTrackReader>(')
CALLS = {'export': ('src/qt/player_controller.cpp', 'export_job_.startExport('), 'subtitles': CAPTIONS, 'pgs': CAPTIONS,
         'matroska': ROUTED, 'mp4': ROUTED, 'flv': ROUTED, 'ts': ROUTED}
ROWS = {}


def row(name, group, judged, job, derived=()):
    """judged: metrics whose counts decide. job: what must be true for the result to count."""
    def add(f):
        ROWS[name] = dict(run=f, group=group, judged=judged, job=job, derived=derived)
        return f
    return add


@row('launch', 'ui', ['Minstr', 'peak MB'], 'the empty window draws its first frame')
def launch(floor):
    r = ref('--controls', '--quit-after=3000', period=0.001) if floor else wam(quit_ms=3000, period=0.001)
    shown = r.first('first_scene_frame')
    live = [u for _, u in r.samples if u['footprint']]
    return {'Minstr': r.at(shown)['instructions'] / 1e6, 'peak MB': live[-1]['peak'] / 2**20, 'MB': live[-40]['footprint'] / 2**20,
            'ms': (shown - r.start) / 1e6}, bool(shown)


@row('idle', 'ui', ['wakeups/s'], 'an empty window, 5 to 9 s after launch')
def idle(floor):
    got, _ = rates(lambda arm: ref('--quit-after=10000', period=0.02, on_event=arm) if floor else wam(quit_ms=10000, period=0.02, on_event=arm), 5, 4)
    return {'wakeups/s': got['wakeups'], 'Minstr/s': got['minstr'], 'MB': got['mb']}, True


def playing(script, *flags):
    def run(floor):
        how = dict(period=0.02, dylib=AV)
        got, r = rates(lambda arm: ref(CLIP, '--vt', '--quit-after=12000', *flags, on_event=arm, **how) if floor else
                       wam([CLIP], script, 12000, on_event=arm, **how), 6, 4)
        pictures = r.probe['enqueues']
        done = pictures < 110 if '--paused' in flags else pictures > 200
        return {'wakeups/s': got['wakeups'], 'Minstr/s': got['minstr'], 'MB': got['mb']}, done
    return run


row('playing', 'ui', ['wakeups/s', 'Minstr/s', 'MB'], '1080p24 plays with the controls hidden, over 200 pictures in 11 s')(playing('controls:0:0@2000'))
row('controls', 'ui', ['wakeups/s', 'Minstr/s', 'MB'], 'the same with the controls shown')(playing('controls:0:1@2000'))


@row('paused', 'seeking', ['wakeups/s', 'Minstr/s'], 'the picture stands')
def paused(floor):
    how = dict(period=0.02, dylib=AV)
    got, r = rates(lambda arm: ref(CLIP, '--paused', '--quit-after=12000', on_event=arm, **how) if floor else wam([CLIP], 'pause:0@2500', 12000, on_event=arm, **how), 6, 4)
    return {'wakeups/s': got['wakeups'], 'Minstr/s': got['minstr'], 'MB': got['mb']}, True


def seeks(clip, targets, gap=1200):
    def run(floor):
        if floor:
            r = ref(media / clip, '--gap=700', f'--quit-after={2000 + 1500 * len(targets)}', '--seek=' + ','.join(map(str, targets)), dylib=AV)
        else:
            r = wam([], ','.join([f'open:{media / clip}@1200', 'pause:0@1500'] + [f'gototime:0:{t}@{gap}' for t in targets]), 4700 + gap * (len(targets) + 1), dylib=AV)
        asked = [ns for n, ns, _ in r.events if n == 'commit_seek_submitted']
        cost, ms, decodes = [], [], []
        for i, ns in enumerate(asked):
            done = r.first('commit_frame_drawn', ns)
            if done and (i + 1 == len(asked) or done < asked[i + 1]):
                cost.append(meter.delta(r.at(ns), r.at(done + 20_000_000))['instructions'] / 1e6)
                ms.append((done - ns) / 1e6)
                after = [c for t, c in r.probes if t <= done + 20_000_000][-1]
                decodes.append(after['decodes'] - ([c for t, c in r.probes if t <= ns] or [after])[-1]['decodes'])
        if not cost:
            raise Skip('no seek finished')
        return {'Minstr': statistics.median(cost), 'decodes': statistics.median(decodes), 'ms': min(ms), 'median ms': statistics.median(ms)}, len(cost) == len(targets)
    return run


row('seek', 'seeking', ['Minstr'], '8 exact seeks while paused, a key picture every 0.5 s, all land')(seeks('short-gop.mp4', [30.02, 30.52, 31.02, 28.52, 5.02, 58.02, 15.02, 45.52]))
row('seek-long', 'seeking', ['Minstr'], '4 exact seeks, one key picture in two minutes, all land')(seeks('long-gop.mp4', [28.52, 58.02, 5.02, 45.52], 3000))


@row('open', 'seeking', ['Minstr'], 'a 1080p MP4 opened in a running window plays on')
def opened(floor):
    r = ref(CLIP, '--vt', '--open-after=1500', '--quit-after=4500', dylib=AV) if floor else wam([], f'open:{CLIP}@1500', 5000, dylib=AV)
    asked, first = r.first('open_requested'), r.probe['first_enqueue_ns']
    stand = last = 0
    seen = None
    for t, c in r.probes:  # the longest time one picture stood in the first second
        if c['enqueues'] and c['enqueues'] != seen:
            if seen is not None and t < first + 1_200_000_000:
                stand = max(stand, t - last)
            seen, last = c['enqueues'], t
    return {'Minstr': meter.delta(r.at(asked), r.at(first + 300_000_000))['instructions'] / 1e6, 'ms': (first - asked) / 1e6, 'then stands ms': stand / 1e6}, r.probe['enqueues'] > 40


def export(clip, form):
    def run(floor):
        out = tmp / ('out.mp4')
        source = media / clip
        if floor:
            codec = ['hevc_videotoolbox', '-tag:v', 'hvc1'] if form == 1 else ['h264_videotoolbox']
            timed = subprocess.run(['/usr/bin/time', '-l', FFMPEG, '-nostdin', '-v', 'error', '-y', '-hwaccel', 'videotoolbox', '-hwaccel_output_format', 'videotoolbox_vld', '-i', str(source),
                                    '-map', '0:v', '-map', '0:a', '-c:v', *codec, '-q:v', '65', '-c:a', 'aac', '-b:a', '192k', str(out)], capture_output=True, text=True, stdin=subprocess.DEVNULL).stderr
            wall, user, system = map(float, re.search(r'([\d.]+) real\s+([\d.]+) user\s+([\d.]+) sys', timed).groups())
            got = {'CPU s': user + system, 'peak MB': int(re.search(r'(\d+)\s+maximum resident', timed)[1]) / 2**20, 's': wall}
            done = True
        else:
            r = meter.run([core_binary(), 'export', source, out, form, FFMPEG], scratch=tmp, timeout=170)
            tail = json.loads(next(l for l in r.lines if '"cpu_s"' in l))
            done = 'exported' in steps(r)
            got = {'CPU s': tail['cpu_s'], 'peak MB': tail['peak_mb'], 's': steps(r).get('exported', {}).get('ms', 0) / 1000}
        same = subprocess.run([FFMPEG, '-nostdin', '-hide_banner', '-i', str(out), '-i', str(source), '-lavfi', '[0:v][1:v]ssim', '-f', 'null', '-'], capture_output=True, text=True, stdin=subprocess.DEVNULL).stderr
        score = re.search(r'All:([\d.]+)', same)
        got.update({'file MB': out.stat().st_size / 1e6, 'SSIM': float(score[1]) if score else 0})
        out.unlink()
        return got, done and got['SSIM'] > 0.9
    return run


row('export-1080p', 'export', ['CPU s', 'peak MB'], 'the whole clip, H.264, SSIM above 0.9')(export('h264-1080p24.mp4', 0))
row('export-4k', 'export', ['CPU s', 'peak MB'], '4K60 HEVC to HEVC, SSIM above 0.9')(export('hevc-4k60.mp4', 1))


@row('subtitles', 'subtitles', ['Minstr', 'reads'], 'all 5,400 captions of a 3 h Matroska file')
def subtitles(floor):
    if floor:
        found, cost = reference('mkv-cues', media / 'three-hours.mkv')
        return {'Minstr': cost, 'reads': found['reads'], 'first ms': found['ms'], 'ms': found['ms']}, found['result'] == 5400
    got, _, reads, _ = core('mkv-sub', media / 'three-hours.mkv', 3)
    cues = got.get('cues', {})  # an old wam_core has all captions at the end or none
    return {'Minstr': cues.get('minstr', 0), 'reads': reads, 'first ms': got.get('first_captions', cues).get('ms', 0), 'ms': cues.get('ms', 0)}, cues.get('value') == 5400


@row('pgs', 'pgs', ['Minstr', 'peak MB'], 'all 1,500 Blu-ray pictures can be shown, and were once', derived=('peak MB',))
def pgs(floor):
    if floor:  # memory: one caption as indices and BGRA, and an index entry for each
        found, cost = reference('mkv-sub', media / 'pgs-1500.mkv')
        return {'Minstr': cost, 'peak MB': 0.42, 'ms': found['ms']}, found['result'] == 3000
    got, peak, _, _ = core('mkv-pgs', media / 'pgs-1500.mkv', 2)
    made, shown = got.get('pictures', {}), got.get('shown')
    each = {'ms a picture': shown['ms'] / 1500} if shown and shown['ms'] > 1.5 else {}  # only where showing one decodes it
    return {'Minstr': made.get('minstr', 0), 'peak MB': peak, 'first ms': got.get('first_captions', made).get('ms', 0), 'ms': made.get('ms', 0), **each}, (shown or made).get('value') == 1500


TS = media / 'broadcast.ts'  # 30 s of 8 Mbit/s H.264 with AAC, as a broadcaster writes it (make_ts.cpp)


@row('ts', 'ts', ['Minstr', 'reads'], 'all 750 pictures and 235 sound packets of a 30 s transport stream come out')
def transport_stream(floor):
    if floor:
        found, cost = reference('ts', TS)
        return {'Minstr': cost, 'reads': found['reads'], 'ms': found['ms']}, found['result'] == 750
    got, _, reads, _ = core('demux', TS)
    out = got.get('demuxed', {})
    return {'Minstr': out.get('minstr', 0), 'reads': reads, 'ms': out.get('ms', 0)}, out.get('value') == 750 + 235 + 2 and got.get('demuxed_pictures', {}).get('value', 750) == 750


@row('ts-seek', 'ts', ['Minstr'], '6 exact seeks in that stream, each to its first picture')
def transport_stream_seek(floor):
    if floor:
        raise Skip('no floor: what a seek needs depends on where the key picture is')
    _, _, _, r = core('open', TS, 3, 25, 12, 20, 7, 16)
    found = [record for name, _, record in r.events if name == 'seek' and record['value'] > 0]
    return {'Minstr': statistics.median(x['minstr'] for x in found) if found else 0, 'ms': statistics.median(x['ms'] for x in found) if found else 0}, len(found) == 6


def container(clip, mode):
    """Opening a file again in a warm process, so the frameworks' first use is not in it."""
    def run(floor):
        if floor:
            found, cost = reference(mode, media / clip)
            return {'Minstr': cost, 'ms': found['ms']}, True
        got, peak, _, _ = core('open', media / clip)
        again = got.get('reopened')
        if not again:
            return {'refused': 1}, False
        return {'Minstr': again['minstr'], 'peak MB': peak, 'ms': again['ms']}, True
    return run


row('mp4-3h', 'mp4', ['Minstr', 'peak MB'], 'a 3 h MP4 opens')(container('three-hours.mp4', 'mp4'))
row('fragmented-3h', 'mp4', ['Minstr', 'peak MB'], 'a 3 h fragmented MP4 opens')(container('three-hours-frag.mp4', 'frag'))
row('flv', 'flv', ['Minstr', 'peak MB'], 'FLV with H.264 and AAC opens natively')(container('clip.flv', 'flv'))
row('matroska-open', 'matroska', ['Minstr', 'peak MB'], 'a 3 h Matroska file opens')(container('three-hours.mkv', 'mkv-open'))


@row('fragments-786', 'mp4', ['Minstr'], 'a fragmented MP4 of 786 fragments (6.5 min) opens natively')
def fragments(floor):
    clip = tmp / 'many.mp4'
    if not clip.exists():
        subprocess.run([FFMPEG, '-nostdin', '-v', 'error', '-y', '-stream_loop', '5', '-i', str(media / 'short-gop.mp4'), '-c', 'copy', '-movflags', 'frag_keyframe+empty_moov', str(clip)], check=True, stdin=subprocess.DEVNULL)
    return container(clip, 'frag')(floor)


@row('matroska-walk', 'matroska', ['Minstr', 'reads'], 'all 765,451 samples of a 3 h Matroska file come out')
def walk(floor):
    if floor:
        found, cost = reference('mkv-sub', media / 'three-hours.mkv')
        return {'Minstr': cost, 'reads': found['reads'], 'ms': found['ms']}, True
    got, _, reads, _ = core('demux', media / 'three-hours.mkv')
    out = got.get('demuxed', {})
    return {'Minstr': out.get('minstr', 0), 'reads': reads, 'ms': out.get('ms', 0)}, out.get('value', 0) >= 765451


@row('bundle', 'bundle', ['MB', 'download MB'], 'a release app; it is only read', derived=('MB',))
def bundle(floor):
    if floor:
        return {'MB': 11.0}, True
    zipped = tmp / 'app.zip'
    subprocess.run(['/usr/bin/ditto', '-c', '-k', '--keepParent', str(side.app), str(zipped)], check=True)
    files = [f for f in side.app.rglob('*') if f.is_file() and not f.is_symlink()]
    got = {'MB': sum(f.stat().st_size for f in files) / 1e6, 'download MB': zipped.stat().st_size / 1e6}
    zipped.unlink()
    return got, True


# ---- repeating, judging -----------------------------------------------------
TIMES = ('ms', 'first ms', 'median ms', 's', 'then stands ms')
MORE_IS_BETTER = ('SSIM',)
# How much a metric must change before it counts: load moves times most, CPU seconds some, counts hardly.
QUIET = 16  # one-minute load, on 16 cores
LIMITS = dict.fromkeys(TIMES, 1.5) | {'CPU s': 1.35}


def same_call(name):
    """Stops a row whose call the app under test no longer makes. An app away from its build is not checked."""
    where, call = CALLS.get(ROWS[name]['group'], (None, None))
    cache = side.app.parent / 'CMakeCache.txt'
    if where and not side.core_given and cache.exists():
        source = Path(re.search(r'CMAKE_HOME_DIRECTORY:INTERNAL=(.*)', cache.read_text())[1]) / where
        if not source.exists() or call not in source.read_text():
            raise Skip(f'the app no longer calls {call} in {where}: find out what it calls now, then change wam_core.mm and CALLS')


raw = []  # every run, for --json


def settle(name, floor, sides):
    """For each side (lowest results, runs, done). Two sides take turns, so both meet the same load.
    A run that did not do the job is tried again: two in a row fail the row."""
    global side
    entry, out = ROWS[name], [dict(runs=[], failed=[]) for _ in sides]
    least, most = (3, 6) if len(sides) > 1 else (2, 5)

    def finished(o):
        runs = o['runs']
        return (len(runs) + len(o['failed']) >= most or len(o['failed']) >= 2 or any('refused' in r for r in o['failed']) or name == 'bundle' and runs
                or len(runs) >= least and all(agree([r[k] for r in runs if k in r]) for k in entry['judged']))
    turn = 0
    while not all(finished(o) for o in out):
        for i in (range(len(sides)) if turn % 2 == 0 else reversed(range(len(sides)))):
            if len(sides) > 1 or not finished(out[i]):
                if out[i]['failed'] and finished(out[i]):
                    continue
                side = sides[i]
                if not floor:
                    same_call(name)
                load = os.getloadavg()[0]
                got, ok = entry['run'](floor)
                raw.append(dict(row=name, side='floor' if floor else ('after', 'before')[i], app=str(side.app), done=ok, load=round(max(load, os.getloadavg()[0]), 1),
                                display='asleep' if display_asleep() else 'on', at=time.strftime('%F %T'), **got))
                out[i]['runs' if ok else 'failed'].append(got)
        turn += 1
    answers = []
    for o in out:
        kept = o['runs'] or o['failed']
        answers.append(({k: (max if k in MORE_IS_BETTER else min)(r[k] for r in kept if k in r) for k in kept[0]}, len(o['runs']) + len(o['failed']), bool(o['runs'])))
    return answers


def wait_for_release():
    """The release run has the machine while codex/DECEMBER_RUNNING is fresh (codex/RULES.md)."""
    marker, told = a.kit.parents[1] / 'codex/DECEMBER_RUNNING', False
    while marker.exists() and time.time() - marker.stat().st_mtime < 7200:
        if not told:
            print('waiting: codex/DECEMBER_RUNNING', flush=True)
            told = True
        time.sleep(15)


def display_asleep():
    return bool(ctypes.CDLL('/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics').CGDisplayIsAsleep(1))


def agree(values):
    low = sorted(values)[:2]
    return len(low) < 2 or low[1] - low[0] <= max(0.04 * low[0], 1.5 if low[0] < 40 else 0)


def number(x):
    return '-' if x is None else f'{x:,.0f}' if abs(x) >= 100 else f'{x:.1f}' if abs(x) >= 10 else f'{x:.3g}'


def main():
    if a.list or not a.app:
        for name, entry in ROWS.items():
            where, call = CALLS.get(entry['group'], ('', 'the release app, read only' if name == 'bundle' else 'the app itself'))
            print(f'{name:16} {entry["group"]:10} {entry["job"]}\n{"":27} stands for: {call}' + (f' in {where}' if where else ''))
        return 0
    if a.keep_core:
        keep_core(a.keep_core)
        return 0
    names = [n for n, e in ROWS.items() if (n in a.rows or e['group'] in a.rows) or (not a.rows and n != 'bundle')]
    unknown = [x for x in a.rows if x not in ROWS and all(e['group'] != x for e in ROWS.values())]
    if unknown:
        sys.exit(f'no such row: {" ".join(unknown)} (see --list)')
    apps = [x / 'Contents/MacOS/WAM' for x in (a.app, a.against) if x]
    if a.save != 'floor' and names != ['bundle'] and not all(b'WAM_TEST_GEOMETRY' in x.read_bytes() for x in apps):
        sys.exit('this app has no test seams, so its window could not be parked: build it with -DWAM_NATIVE_BENCHMARK_TELEMETRY=ON')
    stored = json.loads(BASELINE.read_text()) if BASELINE.exists() else {}
    asleep = display_asleep()
    print(f'load {os.getloadavg()[0]:.0f}, display {"asleep" if asleep else "on"}. Times: q from a quiet Mac (load under {QUIET}), L from a loaded one.\n')
    print(f'{"":16} {"":15} {"before":>10} {"after":>10} {"floor":>10}   {"change":14} over the floor')
    bad, results = [], {}
    sides = [side] + ([Side(a.against, a.against_core)] if a.against else [])
    for name in names:
        wait_for_release()
        entry, old, busy = ROWS[name], stored.setdefault(name, {}), os.getloadavg()[0]
        try:
            (got, runs, done), *older = settle(name, a.save == 'floor', [Side(a.app, None)] if a.save == 'floor' else sides)
        except Skip as why:
            print(f'{name:16} skipped: {why}')
            continue
        if a.save and not done and 'refused' not in got:
            print(f'{name:16} not stored, the job was not done: {entry["job"]}')
            continue
        busy = max(busy, os.getloadavg()[0])
        now_at = ('quiet' if busy < QUIET else 'loaded') + (', display asleep' if asleep else ', display on')
        at = {who: old.get(who + ' times', '') for who in ('before', 'floor')}
        if a.save:
            # The baseline is one fixed app: counts may only go down, and a time from a quiet Mac replaces one from a loaded one.
            known, calmer = old.get(a.save, {}), now_at.startswith('quiet') and not at[a.save].startswith('quiet')
            noisier = at[a.save].startswith('quiet') and not now_at.startswith('quiet')
            old[a.save] = {k: known[k] if k in known and k in TIMES and noisier else round(v, 4) if k not in known or k in TIMES and calmer else
                           round((max if k in MORE_IS_BETTER else min)(v, known[k]), 4) for k, v in got.items()}
            if not noisier:
                old[a.save + ' times'] = at[a.save] = now_at
            old.pop('taken', None)
            BASELINE.write_text(json.dumps(stored, indent=1) + '\n')
        results[name] = dict(after=got, times=now_at, runs=runs, done=done)
        mark = lambda k, where: '' if k not in TIMES or not where else 'q' if where.startswith('quiet') else 'L'
        before, floor = old.get('before', {}), old.get('floor', {})
        if older:
            before, at['before'] = older[0][0], now_at
            results[name]['before'] = before
        better, worse = [], []
        for i, (k, v) in enumerate((k, got.get(k)) for k in dict.fromkeys([*got, *before]) if k != 'refused'):
            b, f = before.get(k), floor.get(k)
            gain = (v / b if k in MORE_IS_BETTER else b / v) if b and v else None
            limit = LIMITS.get(k, 1.1)
            if gain and k in entry['judged'] + [t for t in TIMES if t in got]:
                (better if gain >= limit else worse if gain <= 1 / limit else []).append(k)
            change = '' if not gain else 'same' if 0.95 < gain < 1.05 else f'{gain:.3g}x better' if gain > 1 else f'{1 / gain:.3g}x worse'
            print(f'{name if i == 0 else "":16} {k:15} {number(b) + mark(k, at["before"] if b else ""):>10} {number(v) + mark(k, now_at if v else ""):>10} {number(f) + ("*" if k in entry["derived"] and f else mark(k, at["floor"] if f else "")):>10}   {change:14} '
                  + (f'{v / f:.3g}x' if v and f and k not in MORE_IS_BETTER else ''))
        if 'refused' in got:
            print(f'{name:16} WAM refuses this file, mpv would play it')
        counts_worse = [k for k in worse if k not in TIMES]
        was_refused, verdict = 'refused' in before, ''
        if a.save:
            verdict = 'stored' + ('' if done else ', though the job was not done')
        elif not done:
            verdict = 'JOB NOT DONE' + (' (nor before)' if was_refused else '')
            if not was_refused:
                bad.append(name)
        elif counts_worse:
            verdict = 'WORSE in ' + ', '.join(counts_worse) + (f'; better in {", ".join(better)}' if better else '')
            bad.append(name)
        elif was_refused:
            verdict = 'PAID: refused before, opens now'
        else:
            verdict = ('PAID in ' + ', '.join(better) if better else 'no change') + (f'; slower in {", ".join(worse)}, look again on a quiet Mac' if worse else '')
        if a.json:  # after every row, so that a run cut short keeps what it has
            a.json.write_text(json.dumps(dict(lowest=results, runs=raw), indent=1) + '\n')
        print(f'{"":16} -> {verdict}   [{entry["job"]}; {runs} run{"s" * (runs > 1)}]\n', flush=True)
    if any(ROWS[n]['derived'] for n in names):
        print('* derived, not measured')
    return 1 if bad else 0


if __name__ == '__main__':
    (a.kit / 'check').mkdir(exist_ok=True) if a.app else None
    with tempfile.TemporaryDirectory(dir=a.kit / 'check' if a.app else None) as folder:  # its own folder, removed at the end
        tmp = Path(folder)
        sys.exit(main())
