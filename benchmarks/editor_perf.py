#!/usr/bin/env python3
"""Benchmark WAM's timeline through its background telemetry seam (macOS)."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests/support'))
import wam_launch

TICKS = 705600000


def write_project(path, media, clips, tracks):
    body = []
    ident = 2
    for track in range(tracks):
        body.append(f'track video {ident} -')
        ident += 1
        for i in range(clips // tracks + (track < clips % tracks)):
            body.append(f'clip {ident} 1 0 {4*TICKS} {i*5*TICKS}')
            ident += 1
    escaped = ''.join(chr(b) if 32 < b < 127 and b != 37 else f'%{b:02X}' for b in bytes(media))
    lines = ['wam-timeline 7', 'rate 30 1', 'size 1920 1080', f'next {ident}',
             f'media 1 {6*TICKS} 1 0 320 180 {escaped}', *body, 'end']
    path.write_text('\n'.join(lines) + '\n')


def measure(options, clips, tracks, media):
    root = options.output / f'{clips}-{tracks}'
    root.mkdir(exist_ok=True)
    project = root / 'input.wamedit'
    saved = root / 'saved.wamedit'
    write_project(project, media, clips, tracks)
    steps = [('action:0:openEditor', 500), (f'editorperf:open:{project}', 600),
             ('editorperf:idle0', 2500), ('editorperf:idle1', 2000),
             ('editorperf:scrub:1', 100), ('editorperf:scrub:2', 750),
             ('editorbench:2300', 800), ('editorperf:trim', 3000), ('editorperf:undo', 1000),
             ('editorperf:ripple', 700), ('editorperf:insert', 700), (f'editorperf:save:{saved}', 700)]
    if options.soak:
        steps += [(f'editorperf:soak:{options.soak+30}', 500), ('editorperf:warm', 30000)]
        seconds = options.soak
        while seconds:
            sample = min(60, seconds)
            steps.append(('editorperf:growth', sample * 1000))
            seconds -= sample
    duration = sum(delay for _, delay in steps) + 2000
    home = root / 'home'
    home.mkdir(exist_ok=True)
    env = wam_launch.seam_env(home, WAM_TEST_WINDOW_SCRIPT=','.join(f'{s}@{d}' for s, d in steps),
                              WAM_TEST_QUIT_AFTER_MS=duration)
    rc, log = wam_launch.run(options.app, [], env, root / 'run.log', duration / 1000 + 40)
    reports = wam_launch.records(log)
    measurements = [r for r in reports if r.get('record') == 'test_editor_perf']
    ops = {r['what']: r for r in measurements}
    assert rc == 0 and ops['open']['clips'] == clips and all(r['ok'] for r in measurements), (root, ops)
    assert saved.exists() and ops['save']['clips'] == clips + 1, root
    bench = next(r for r in reports if r.get('record') == 'test_editor_bench')
    first = next(r for r in reports if r.get('record') == 'test_editor_first_swap')
    assert bench['frames'] >= 2, (root, bench)
    a, b = ops['idle0'], ops['idle1']
    cpu = (b['cpu_us'] - a['cpu_us']) * 100000 / (b['start_ns'] - a['start_ns'])
    scrubs = [r for r in measurements if r['what'] == 'scrub']
    def draw_ms(start, end):
        times = [r['monotonic_ns'] for r in reports if r.get('event') in
                 ('first_frame_drawn', 'commit_frame_drawn', 'preview_frame_drawn')
                 and start <= r['monotonic_ns'] < end]
        return (min(times) - start) / 1e6 if times else None
    idle = next(r for r in reports if r.get("record") == "test_editor_idle")
    result = dict(idle_swaps=idle["swaps"], clips=clips, tracks=tracks, open_ms=ops['open']['ms'], first_swap_ms=first['ms'],
                  first_cue_ms=draw_ms(scrubs[0]['start_ns'], scrubs[1]['start_ns']),
                  scrub_draw_ms=draw_ms(scrubs[1]['start_ns'], scrubs[1]['start_ns'] + 750000000),
                  scrub_dispatch_ms=statistics.median(r['ms'] for r in scrubs),
                  p50_ms=bench['p50_ms'], p99_ms=bench['p99_ms'], swaps=bench['frames'],
                  idle_cpu=cpu, idle_mib=b['rss_mb'], peak_mib=max(r['peak_mb'] for r in measurements),
                  rows=b['rows'], **{k+'_ms': ops[k]['ms'] for k in ['trim', 'ripple', 'insert', 'undo', 'save']})
    if options.soak:
        values = [r['rss_mb'] for r in measurements if r['what'] in ('warm', 'growth')]
        result['scrub_rss_mib'] = values
        scrubs = next(r['scrubs'] for r in reports if r.get('record') == 'test_editor_soak')
        result['scrubs'] = scrubs
        assert scrubs >= options.soak * 5 and max(values[1:]) - values[0] < 32, (root, values, scrubs)
    print(json.dumps(result), flush=True)
    (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    if options.budget:
        assert idle['swaps'] < 10 and ops['open']['rows'] < 100 and b['rows'] < 100 and b['rss_mb'] < 360 and ops['open']['ms'] < 2000, result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--size', nargs=2, type=int, action='append', metavar=('CLIPS', 'TRACKS'))
    parser.add_argument('--soak', type=int, default=0, help='scrub seconds following 30 s warmup')
    parser.add_argument('--budget', action='store_true')
    opts = parser.parse_args()
    opts.output = opts.output.resolve()
    opts.output.mkdir(parents=True, exist_ok=True)
    media = opts.output / 'generated.mp4'
    subprocess.run([opts.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-t', '6', '-an', '-c:v', 'libx264', '-g', '30', '-preset', 'ultrafast', str(media)], check=True)
    for count, lanes in opts.size or [(10, 4), (1000, 16), (20000, 64)]:
        measure(opts, count, lanes, media)
