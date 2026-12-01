#!/usr/bin/env python3
"""Benchmark WAM's timeline through its background telemetry seam (macOS)."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests/support'))
import wam_launch

TICKS = 705600000


def escape_path(path):
    return ''.join(chr(b) if 32 < b < 127 and b != 37 else f'%{b:02X}' for b in bytes(path))


def write_project(path, media, clips, tracks, sources):
    body = []
    assets = []
    for n in range(sources):
        asset = media if n == 0 else path.parent / f'source-{n}.mp4'
        if n and not asset.exists():
            asset.hardlink_to(media)
        assets.append(f'media {n+1} {6*TICKS} 1 0 320 180 {escape_path(asset)}')
    ident = sources + 1
    for track in range(tracks):
        body.append(f'track video {ident} -')
        ident += 1
        for i in range(clips // tracks + (track < clips % tracks)):
            body.append(f'clip {ident} {1 + (track+i) % sources} 0 {4*TICKS} {i*5*TICKS}')
            ident += 1
    lines = ['wam-timeline 7', 'rate 30 1', 'size 1920 1080', f'next {ident}',
             *assets, *body, 'end']
    path.write_text('\n'.join(lines) + '\n')


def benchmark_env(home, theme, **extra):
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(f'editor_theme {theme}\n')
    return wam_launch.seam_env(home, QT_QPA_PLATFORM='cocoa', **extra)


def probe_budget(options, media):
    root = options.output / 'probe-budget'
    root.mkdir(exist_ok=True)
    sources = []
    for i in range(12):
        alias = root / f'asset-{i}.mp4'
        if not alias.exists():
            alias.hardlink_to(media)
        sources.append(f'media {i+1} {6*TICKS} 1 0 320 180 {escape_path(alias)}')
    project = root / 'many-sources.wamedit'
    project.write_text('\n'.join(['wam-timeline 7', 'rate 30 1', 'size 1920 1080', 'next 15',
                                  *sources, 'track video 13 -', f'clip 14 1 0 {TICKS} 0', 'end']) + '\n')
    env = benchmark_env(root, options.theme, WAM_TEST_WINDOW_SCRIPT=f'action:0:openEditor@450,editorperf:open:{project}@500,editorperf:delegates@800',
                              WAM_TEST_QUIT_AFTER_MS=3000)
    rc, log = wam_launch.run(options.app, [], env, root / 'run.log', 30)
    ops = {r['what']: r for r in wam_launch.records(log) if r.get('record') == 'test_editor_perf'}
    assert rc == 0, f'app exit status {rc}, see {root / "run.log"}'
    op = ops['open']
    assert ops['delegates']['clip_delegates'] == ops['delegates']['rows'] == 1, ops['delegates']
    assert op['ok'] and op['dark'] == (options.theme == 'dark'), op
    assert 0 < op['probe_processes'] <= 2, op


def cold_video(app, root, project, existing, theme):
    home = root if existing else Path(tempfile.mkdtemp(prefix='cold-home-', dir=root))
    script = (f'action:0:openEditor@500,editorperf:open:{project}@600,editoraction:playPause@1,'
              'editorperf:cold_sample@1000,editorplayhead:4.5@100,editorperf:gap_sample@1200')
    env = None if existing else benchmark_env(home, theme, WAM_TEST_WINDOW_SCRIPT=script, WAM_TEST_QUIT_AFTER_MS=5000)
    log_path = root / 'cold-video.log'
    rc, log = (0, log_path.read_text()) if existing else wam_launch.run(app, [], env, log_path, 40)
    assert rc == 0, f'app exit status {rc}, see {log_path}'
    reports = wam_launch.records(log)
    opened = next(r for r in reports if r.get('what') == 'open' and r.get('record') == 'test_editor_perf')
    assert opened['ok'], root
    if not existing:
        assert opened['dark'] == (theme == 'dark'), opened
    draws = [r['monotonic_ns'] for r in reports if r.get('event') == 'first_frame_drawn'
             and r['monotonic_ns'] >= opened['start_ns']]
    first_ms = (min(draws) - opened['start_ns']) / 1e6 if draws else None
    samples = {r['what']: r.get('video_decoders') for r in reports if r.get('record') == 'test_editor_perf'}
    return first_ms, samples.get('cold_sample'), samples.get('gap_sample')


def measure(options, clips, tracks, media):
    root = options.output / f'{clips}-{tracks}'
    root.mkdir(exist_ok=True)
    project = root / 'input.wamedit'
    saved = root / 'saved.wamedit'
    if not options.analyze_existing:
        write_project(project, media, clips, tracks, options.sources)
    steps = [('action:0:openEditor', 500), (f'editorperf:open:{project}', 600),
             ('editorperf:idle0', 2500), ('editorperf:idle1', 2000),
             ('editorperf:scrub:1', 100), ('editorperf:scrub:2', 750),
             ('editorbench:2300', 800), ('editorbench:2300:refresh', 2600), ('editorperf:trim', 2600), ('editorperf:undo', 1000),
             ('editorperf:ripple', 700), ('editorperf:insert', 700), (f'editorperf:save:{saved}', 700)]
    if options.budget:
        steps.append(('editorperf:delegates', 500))
    if options.soak:
        steps += [(f'editorperf:soak:{options.soak+30}', 500), ('editorperf:warm', 30000)]
        seconds = options.soak
        while seconds:
            sample = min(60, seconds)
            steps.append(('editorperf:growth', sample * 1000))
            seconds -= sample
    duration = sum(delay for _, delay in steps) + 2000
    home = root if options.analyze_existing else Path(tempfile.mkdtemp(prefix='home-', dir=root))
    env = None if options.analyze_existing else benchmark_env(home, options.theme, WAM_TEST_WINDOW_SCRIPT=','.join(f'{s}@{d}' for s, d in steps),
                              WAM_TEST_QUIT_AFTER_MS=duration)
    log_path = root / 'run.log'
    rc, log = (0, log_path.read_text()) if options.analyze_existing else wam_launch.run(
        options.app, [], env, log_path, duration / 1000 + 40)
    assert rc == 0, f'app exit status {rc}, see {log_path}'
    reports = wam_launch.records(log)
    measurements = [r for r in reports if r.get('record') == 'test_editor_perf']
    ops = {r['what']: r for r in measurements}
    assert ops['open']['clips'] == clips and all(r['ok'] for r in measurements), (root, ops)
    assert saved.exists() and ops['save']['clips'] == clips + 1, root
    bench = next(r for r in reports if r.get('record') == 'test_editor_bench')
    refresh = next(r for r in reports if r.get('record') == 'test_editor_refresh')
    first = next((r['ms'] for r in reports if r.get('record') == 'test_editor_first_swap'), None)
    assert bench['ticks'] >= 2, (root, bench)
    a, b = ops['idle0'], ops['idle1']
    cpu = (b['cpu_us'] - a['cpu_us']) * 100000 / (b['start_ns'] - a['start_ns'])
    scrubs = [r for r in measurements if r['what'] == 'scrub']
    def draw_ms(start, end):
        times = [r['monotonic_ns'] for r in reports if r.get('event') in
                 ('first_frame_drawn', 'commit_frame_drawn', 'preview_frame_drawn')
                 and start <= r['monotonic_ns'] < end]
        return (min(times) - start) / 1e6 if times else None
    idle = next((r["swaps"] for r in reports if r.get("record") == "test_editor_idle"), None)
    video, active_decoders, gap_decoders = cold_video(options.app, root, project, options.analyze_existing, options.theme)
    if not options.analyze_existing:
        assert ops['open']['dark'] == (options.theme == 'dark'), ops['open']
    actual_theme = ('dark' if ops['open']['dark'] else 'light') if 'dark' in ops['open'] else None
    result = dict(theme=actual_theme, sync_render_p99_ms=refresh.get('sync_render_p99_ms'),
                  ruler_origins=refresh.get('ruler_origins'), scrolls=refresh.get('scrolls'), sources=options.sources, display_hz=refresh['display_hz'], refresh_frames=refresh['frames'], refresh_hz=refresh.get('observed_hz'),
                  refresh_p50_ms=refresh['p50_ms'] if refresh['frames'] >= 2 else None,
                  refresh_p99_ms=refresh['p99_ms'] if refresh['frames'] >= 2 else None,
                  first_video_ms=video, active_decoders=active_decoders, gap_decoders=gap_decoders, idle_swaps=idle, clips=clips, tracks=tracks, open_ms=ops['open']['ms'], first_swap_ms=first,
                  first_cue_ms=draw_ms(scrubs[0]['start_ns'], scrubs[1]['start_ns']),
                  scrub_draw_ms=draw_ms(scrubs[1]['start_ns'], scrubs[1]['start_ns'] + 750000000),
                  scrub_dispatch_ms=statistics.median(r['ms'] for r in scrubs),
                  p50_ms=bench['p50_ms'] if bench['frames'] >= 2 else None,
                  p99_ms=bench['p99_ms'] if bench['frames'] >= 2 else None, swaps=bench['frames'],
                  idle_cpu=cpu, idle_mib=b['rss_mb'], peak_mib=max(r['peak_mb'] for r in measurements),
                  rows=b['rows'], **{k+'_ms': ops[k]['ms'] for k in ['trim', 'ripple', 'insert', 'undo', 'save']})
    if options.soak:
        values = [r['rss_mb'] for r in measurements if r['what'] in ('warm', 'growth')]
        result['scrub_rss_mib'] = values
        scrubs = next(r['scrubs'] for r in reports if r.get('record') == 'test_editor_soak')
        result['scrubs'] = scrubs
        warm_ns = ops['warm']['start_ns']
        result['scrub_draws'] = len({(r['attempt'], r['serial'], r['draw_sequence']) for r in reports
                                     if r.get('event') in ('first_frame_drawn', 'commit_frame_drawn', 'preview_frame_drawn')
                                     and r.get('monotonic_ns', 0) >= warm_ns})
    print(json.dumps(result), flush=True)
    (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    if options.soak:
        assert len(values) == 1 + (options.soak + 59) // 60, result
        assert scrubs >= options.soak * 5 and result['scrub_draws'] >= options.soak, result
        assert max(values[1:]) - values[0] < 32, result
    if options.budget:
        visible = ops['delegates']
        assert visible['clip_delegates'] == visible['rows'], visible
        assert video is not None and result['scrub_draw_ms'] is not None, result
        assert 0 < active_decoders <= 1 and gap_decoders == 0, result
        assert idle is not None and idle < 10, result
        assert all(r['max_lane_rows'] <= 64 for r in measurements), result
        if clips >= 20000:
            assert refresh['scrolls'] > 0 and refresh['ruler_origins'] < refresh['scrolls'] / 2, refresh
            assert max(ops['open']['rows'], b['rows']) < 100, result
        assert b['rss_mb'] < 360 and ops['open']['ms'] < 2000, result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--size', nargs=2, type=int, action='append', metavar=('CLIPS', 'TRACKS'))
    parser.add_argument('--sources', type=int, default=1, help='distinct source paths in the generated project')
    parser.add_argument('--soak', type=int, default=0, help='scrub seconds following 30 s warmup')
    parser.add_argument('--analyze-existing', action='store_true', help='recompute metrics from completed app logs')
    parser.add_argument('--budget', action='store_true')
    parser.add_argument('--theme', choices=('dark', 'light'), default='dark')
    opts = parser.parse_args()
    if not 1 <= opts.sources <= 1000 or opts.soak < 0:
        parser.error('use 1–1000 sources and a nonnegative soak duration')
    if any(not (1 <= clips < 32768 and 1 <= tracks <= 64) for clips, tracks in opts.size or []):
        parser.error('use 1–32767 clips and 1–64 tracks (the benchmark inserts one clip)')
    opts.output = opts.output.resolve()
    opts.output.mkdir(parents=True, exist_ok=True)
    media = opts.output / 'generated.mp4'
    if not opts.analyze_existing:
        subprocess.run([opts.ffmpeg, '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-t', '6', '-an', '-c:v', 'libx264', '-g', '30', '-preset', 'ultrafast', str(media)], check=True)
    if opts.budget and not opts.analyze_existing:
        probe_budget(opts, media)
    matrix = [(count, lanes) for count in (10, 1000, 20000) for lanes in (4, 16, 64)]
    for count, lanes in opts.size or matrix:
        measure(opts, count, lanes, media)
