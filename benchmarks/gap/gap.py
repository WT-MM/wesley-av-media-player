#!/usr/bin/env python3
"""What WAM costs against the least it could cost.

  gap.py <build> launch|open|steady|seek|scale|subs|all [--reps N] [--only WORD]
  gap.py <build> report            min and median of everything recorded

<build> is a Release build with WAM_NATIVE_BENCHMARK_TELEMETRY=ON; run
build_refs.sh and fixtures.sh on it first. Rows go to <build>/gap/rows.jsonl.
Windows are parked at the bottom right, muted and never activated.
"""
import argparse
import json
import os
import shutil
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parents[1] / 'tests/support')]
import meter
import wam_launch

p = argparse.ArgumentParser()
p.add_argument('build', type=lambda s: Path(s).resolve())
p.add_argument('what')
p.add_argument('--reps', type=int, default=5)
p.add_argument('--only', default='')
p.add_argument('--app', type=lambda s: Path(s).resolve())
a = p.parse_args()
gap = a.build / 'gap'
media = gap / 'media'
app = (a.app or a.build / 'WAM.app') / 'Contents/MacOS/WAM'
rows = gap / 'rows.jsonl'
AV, IO = gap / 'probe-av.dylib', gap / 'probe-io.dylib'
os.environ.setdefault('WAM_TEST_GEOMETRY', '480x270+1490+945')
homes = gap / 'homes'


# GAP_PRELOAD keeps WAM's private FFmpeg loaded, which shows what its dlopen and
# dlclose at every AAC open and seek cost without changing the product.
KEEP = ':'.join(str(app.parents[1] / 'Frameworks' / n) for n in ('libavutil-wamnative.61.dylib', 'libavcodec-wamnative.63.dylib'))


def record(what, variant, **values):
    row = dict(what=what, variant=variant, load=round(os.getloadavg()[0], 1), **values)
    with rows.open('a') as f:
        f.write(json.dumps(row) + '\n')
    print(what, variant, ' '.join(f'{k}={v:.4g}' if isinstance(v, float) else f'{k}={v}' for k, v in values.items()), flush=True)


def wam(script='', quit_ms=1800, args=(), home=None, keep=False, **extra):
    """(command, environment) for one WAM launch. Each has its own HOME unless one is kept."""
    home = homes / (home or f'h{time.monotonic_ns()}')
    home.mkdir(parents=True, exist_ok=True)
    env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=quit_ms, **extra)
    if script:
        env['WAM_TEST_WINDOW_SCRIPT'] = script
    return [app, *args], env


def measure(cmd, env=None, **how):
    return meter.run(cmd, env, scratch=gap, **how)


def levels(r):
    live = [u for _, u in r.samples if u['footprint']]
    return dict(footprint_mb=live[-1]['footprint'] / 2**20, peak_mb=live[-1]['peak'] / 2**20,
                rss_mb=max(u['rss'] for u in live) / 2**20, threads=live[-1].get('threads'))


def span(r, start, end):
    """What the process was charged between two instants."""
    d = meter.delta(r.at(start), r.at(end))
    return dict(ms=(end - start) / 1e6, minstr=d['instructions'] / 1e6, cpu_ms=d['cpu_ms'])


def probe_span(r, start, end):
    def at(ns):
        before = [c for t, c in r.probes if t <= ns]
        return before[-1] if before else r.probes[0][1]
    x, y = at(start), at(end)
    return {k: y[k] - x[k] for k in ('reads', 'read_bytes', 'small_reads', 'main_reads', 'main_read_bytes', 'opens', 'stats',
                                     'decodes', 'sessions', 'readers', 'audio_starts', 'audio_stops') if k in y} | {
        k[:-3] + '_ms': (y[k] - x[k]) / 1e6 for k in ('session_ns', 'reader_ns', 'audio_start_ns', 'audio_stop_ns') if k in y}


# ---- launch -----------------------------------------------------------------
def launch():
    player, qml = gap / 'ref_player', gap / 'ref_qml'
    variants = {'appkit': lambda: ([player], None), 'appkit+controls': lambda: ([player, '--controls'], None),
                'qml': lambda: ([qml], None), 'qml+controls': lambda: ([qml, '--controls'], None),
                'qml+controls metal': lambda: ([qml, '--controls', '--metal'], None), 'qml+controls software': lambda: ([qml, '--controls', '--software'], None),
                'wam': lambda: wam(home='launch'), 'wam software': lambda: wam(home='launch', QT_QUICK_BACKEND='software')}
    for rep in range(a.reps):
        for name, make in variants.items():
            if a.only and a.only not in name:
                continue
            cmd, env = make()
            r = measure(cmd, env, period=0.0005)
            shown = r.first('first_scene_frame')
            record('launch', name, **span(r, r.start, shown), idle_minstr=r.samples[-1][1]['instructions'] / 1e6, **levels(r),
                   phases=[(n, round((ns - r.start) / 1e6, 1), round(r.at(ns)['instructions'] / 1e6)) for n, ns, _ in r.events if ns <= shown])
    for name, make in variants.items():
        cmd, env = make()
        r = measure(cmd, env, dylib=IO, allocs=True)
        record('launch-io', name, **{k: r.probe[k] for k in ('allocs', 'alloc_bytes', 'reads', 'read_bytes', 'opens', 'stats', 'main_reads')})


# ---- open a file in a running window, and at launch -------------------------
CLIPS = ['h264-1080p24.mp4', 'hevc-1080p24.mp4', 'h264-4k60.mp4', 'hevc-4k60.mkv', 'h264-1080p24.ts',
         'mpeg4-1080p24.avi', 'sparse-6g.mp4', 'three-hours.mp4', 'three-hours.mkv']


def one_open(name, clip, cmd, env, settle):
    r = measure(cmd, env, dylib=AV, timeout=90)
    asked = r.first('open_requested')
    if asked is None:
        return record('open', name, clip=clip, failed=r.lines[-3:])
    drawn = r.probe['first_enqueue_ns'] or None
    told = r.first('first_frame_drawn') or r.first('fallback_playback_restart')
    # The reference's layer mode enqueues compressed samples: its picture is the layer's readyForDisplay.
    picture = told if name == 'ref' and told else min(x for x in (drawn, told) if x) if (drawn or told) else r.end
    route = next((rec.get('route') for n, _, rec in r.events if n == 'first_frame_drawn'), None)
    fell = r.first('fallback_selected') is not None
    record('open', name, clip=clip, **span(r, asked, picture), told_ms=(told - asked) / 1e6 if told else None,
           launch_ms=(picture - r.start) / 1e6, launch_minstr=r.at(picture)['instructions'] / 1e6,
           settle_minstr=meter.delta(r.at(asked), r.at(picture + 1_000_000_000))['instructions'] / 1e6,
           route='fallback' if fell else route, **probe_span(r, asked, picture), **levels(r))


def opens():
    for rep in range(a.reps):
        for clip in CLIPS:
            if a.only and a.only not in clip:
                continue
            path = media / clip
            one_open('wam', clip, *wam(f'open:{path}@1500', 4500), 1500)
            one_open('wam-argv', clip, *wam(quit_ms=3500, args=[path]), 0)
            if clip == CLIPS[0]:
                one_open('wam, FFmpeg kept loaded', clip, *wam(f'open:{path}@1500', 4500, GAP_PRELOAD=KEEP), 1500)
            if clip.endswith('.mp4'):
                for mode in ([], ['--vt']):
                    one_open('ref' + ''.join(mode), clip, [gap / 'ref_player', path, '--open-after=1500', '--quit-after=4000', *mode], None, 1500)
                one_open('ref--vt-argv', clip, [gap / 'ref_player', path, '--vt', '--quit-after=2500'], None, 0)


# ---- steady play ------------------------------------------------------------
def window(name, clip, cmd, env, begin, seconds, mark='first_frame_drawn'):
    """Rates over a window that begins `begin` s after `mark`."""
    import threading
    got = {}

    def arm(r, event, rec):
        if event != mark or got:
            return
        got['t'] = True

        def work():
            time.sleep(begin)
            pids = [r.pid, *meter.helpers(r.pid)]
            one = {q: meter.usage(q) for q in pids}
            t = meter.now()
            probe = r.probes[-1][1] if r.probes else {}
            time.sleep(seconds)
            two = {q: meter.usage(q) for q in pids}
            got.update(t=(meter.now() - t) / 1e9, d=[meter.delta(one[q], two[q]) for q in pids if one[q] and two[q]],
                       probe={k: v - probe[k] for k, v in (r.probes[-1][1] if r.probes else {}).items()})
        got['w'] = threading.Thread(target=work)
        got['w'].start()
    r = measure(cmd, env, dylib=AV, period=0.02, timeout=90, on_event=arm)
    if 'w' in got:
        got['w'].join()
    if not got.get('d'):
        return record('steady', name, clip=clip, failed=r.lines[-3:])
    t, d = got['t'], got['d']
    service = d[1:]
    rate = lambda key, of=d[:1]: sum(x.get(key, 0) for x in of) / t
    record('steady', name, clip=clip, cpu_pct=rate('cpu_ms') / 10, minstr_s=rate('instructions') / 1e6, switches_s=rate('switches'),
           wakeups_s=rate('idle_wakeups') + rate('interrupt_wakeups'), mw=rate('energy_nj') / 1e6, unix_s=rate('unix_calls'), mach_s=rate('mach_calls'),
           footprint_mb=d[0]['footprint'] / 2**20, rss_mb=d[0]['rss'] / 2**20, threads=d[0].get('threads'),
           service_cpu_pct=rate('cpu_ms', service) / 10, service_minstr_s=rate('instructions', service) / 1e6, service_mw=rate('energy_nj', service) / 1e6,
           service_mb=sum(x['footprint'] for x in service) / 2**20, services=len(service),
           frames_s=got['probe'].get('enqueues', 0) / t, fallback=r.first('fallback_selected') is not None)


def steady():
    ref = gap / 'ref_player'
    for rep in range(a.reps):
        if not a.only or a.only in 'idle':
            window('wam-idle', '-', *wam(quit_ms=11000), 5, 5, 'start')
            window('wam-idle-software', '-', *wam(quit_ms=11000, QT_QUICK_BACKEND='software'), 5, 5, 'start')
            window('ref-idle', '-', [ref, '--quit-after=11000'], None, 5, 5, 'start')
        for clip in CLIPS[:6] + ['hevc-4k60.mp4']:
            if a.only and a.only not in clip:
                continue
            path = media / clip
            slow = clip.endswith('.avi')
            begin, length = (5, 6) if slow else (4, 6)
            window('wam', clip, *wam(quit_ms=14000, args=[path]), begin, length, 'start' if slow else 'first_frame_drawn')
            if clip.endswith('.mp4'):
                window('ref', clip, [ref, path, '--quit-after=12000'], None, begin, length)
                window('ref--vt', clip, [ref, path, '--quit-after=12000', '--vt'], None, begin, length)
        if not a.only or a.only in 'software':
            window('wam-software', CLIPS[0], *wam('controls:0:1@2000', 14000, [media / CLIPS[0]], QT_QUICK_BACKEND='software'), 5, 6)
        for state, script in {'paused': 'pause:0@2500', 'controls': 'controls:0:1@2000', 'nocontrols': 'controls:0:0@2000'}.items():
            if a.only and a.only not in state:
                continue
            clip = 'h264-1080p24.mp4'
            window('wam-' + state, clip, *wam(script, 14000, [media / clip]), 5, 6)
        if not a.only or a.only in 'paused':
            window('ref-paused', 'h264-1080p24.mp4', [ref, media / 'h264-1080p24.mp4', '--quit-after=12000', '--paused'], None, 5, 5)


# ---- seeks ------------------------------------------------------------------
def seek():
    near = [30.02, 30.52, 31.02, 28.52]
    far = [5.02, 58.02, 15.02, 45.52]
    for rep in range(a.reps):
        for clip in ('long-gop.mp4', 'short-gop.mp4'):
            if a.only and a.only not in clip:
                continue
            path = media / clip
            targets = near + far
            script = ','.join([f'open:{path}@1200', 'pause:0@1500'] + [f'gototime:0:{t}@1200' for t in targets])
            for name, extra in (('wam', {}), ('wam, FFmpeg kept loaded', {'GAP_PRELOAD': KEEP})):
                r = measure(*wam(script, 1200 + 1500 + 1200 * (len(targets) + 1), **extra), dylib=AV, timeout=60)
                seeks_of(name, clip, r, targets)
            if clip.endswith('.mp4'):
                r = measure([gap / 'ref_player', path, '--gap=700', '--quit-after=12000', '--seek=' + ','.join(map(str, targets))], dylib=AV, timeout=60)
                seeks_of('ref', clip, r, targets)


def seeks_of(name, clip, r, targets):
    asked = [ns for n, ns, _ in r.events if n == 'commit_seek_submitted']
    for i, ns in enumerate(asked):
        limit = asked[i + 1] if i + 1 < len(asked) else r.end
        done = r.first('commit_frame_drawn', ns)
        if done is None or done > limit:
            record('seek', name, clip=clip, i=i, failed=True)
            continue
        target = targets[i] if len(asked) == len(targets) else None
        record('seek', name, clip=clip, target=target, **span(r, ns, done), **probe_span(r, ns, done + 5_000_000))


# Scrubbing: the app's own test drag (three previews 120 ms apart, then the exact seek).
def scrub():
    for rep in range(a.reps):
        for clip in ('short-gop.mp4', 'long-gop.mp4'):
            if a.only and a.only not in clip:
                continue
            env = dict(WAM_TEST_SEEK_SCRIPT='30.02@1,15.02@32')
            r = measure(*wam(quit_ms=9000, args=[media / clip], **env), dylib=AV, timeout=60)
            at = lambda name: [ns for n, ns, _ in r.events if n == name]
            for ns in at('preview_demanded'):
                done = next((d for d in at('preview_frame_drawn') if d > ns), None)
                if done:
                    record('scrub', 'wam', clip=clip, **span(r, ns, done), **probe_span(r, ns, done + 2_000_000))


# ---- subtitles, folders, history --------------------------------------------
def subs():
    clip = media / 'h264-1080p24.mp4'
    made = gap / 'many'
    if not made.exists():
        made.mkdir()
        for i in range(10000):
            os.link(clip, made / f'Episode {i:05d}.mp4')
    def history(home, n):
        state = homes / home / 'Library/Application Support/WAM/state.tsv'
        return state
    cases = {
        'plain': (clip, ''), 'srt-20000': (clip, f'subsload:0:{media}/big.srt@1500'), 'ass-20000': (clip, f'subsload:0:{media}/big.ass@1500'),
        'pgs-1500': (media / 'pgs-1500.mkv', ''), 'tracks': (media / 'tracks.mkv', ''), 'folder-10000': (made / 'Episode 05000.mp4', '')}
    for rep in range(a.reps):
        for name, (path, script) in cases.items():
            if (a.only and a.only not in name) or not Path(path).exists():
                continue
            r = measure(*wam(script, 7000, [path]), dylib=AV, timeout=90)
            shown = r.probe['first_enqueue_ns'] or r.end
            total = r.samples[-1][1]
            record('subs', name, launch_ms=(shown - r.start) / 1e6, total_minstr=total['instructions'] / 1e6, total_cpu_ms=total['cpu_ms'],
                   **{k: r.probe[k] for k in ('reads', 'read_bytes', 'small_reads', 'stats', 'opens', 'main_reads', 'main_stats')}, **levels(r))


def report():
    import collections
    groups = collections.defaultdict(list)
    for line in rows.read_text().splitlines():
        row = json.loads(line)
        groups[row.pop('what'), row.pop('variant'), row.pop('clip', ''), row.pop('target', '')].append(row)
    for key, found in groups.items():
        good = [r for r in found if 'failed' not in r]
        print('\n' + ' '.join(str(k) for k in key if k != ''), f'n={len(good)}' + (f' failed={len(found) - len(good)}' if len(good) < len(found) else ''))
        for field in good[0] if good else ():
            values = sorted(r[field] for r in good if isinstance(r.get(field), (int, float)) and not isinstance(r.get(field), bool))
            if values:
                print(f'   {field:18} min {values[0]:12.5g}  median {values[len(values) // 2]:12.5g}')


if __name__ == '__main__':
    homes.mkdir(parents=True, exist_ok=True)
    steps = dict(launch=launch, open=opens, steady=steady, seek=seek, scrub=scrub, subs=subs, report=report)
    try:
        for name in (['launch', 'open', 'steady', 'seek', 'scrub', 'subs'] if a.what == 'all' else a.what.split(',')):
            steps[name]()
    finally:
        shutil.rmtree(homes, ignore_errors=True)
