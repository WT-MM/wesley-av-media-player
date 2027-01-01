#!/usr/bin/env python3
"""WAM's own code without the app, beside the least that does the same job.

  core.py <build>        every row once: no window, counts do not depend on load
"""
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import meter

gap = Path(sys.argv[1]).resolve() / 'gap'
media = gap / 'media'
CORE, IO = gap / 'Core/Contents/MacOS/wam_core', gap / 'ref_io'


def show(name, cmd):
    """Instructions and time without the probe, then calls and allocations with it."""
    plain = meter.run(cmd, scratch=gap)
    counted = meter.run(cmd, dylib=gap / 'probe-io.dylib', allocs=True, scratch=gap)
    steps = [json.loads(x) for x in plain.lines if x.startswith('{')]
    print(f'\n{name}  total: {plain.final["instructions"] / 1e6:.1f} Minstr  {plain.final["cpu_ms"]:.1f} ms CPU  '
          f'peak {max(u["peak"] for _, u in plain.samples) / 2**20:.1f} MB  reads {counted.probe["reads"]}  '
          f'{counted.probe["read_bytes"] / 2**20:.2f} MB  of 64 bytes or less {counted.probe["small_reads"]}  '
          f'allocations {counted.probe["allocs"]}')
    for s in steps:
        print('    ', ' '.join(f'{k}={v}' for k, v in s.items() if k not in ('record', 'monotonic_ns')))


for clip in ('h264-1080p24.mp4', 'sparse-6g.mp4', 'three-hours.mp4'):
    show('open ' + clip, [CORE, 'open', media / clip, '10', '20'])
    show('floor: moov and sample tables of ' + clip, [IO, 'mp4', media / clip])
for clip in ('three-hours.mkv', 'hevc-4k60.mkv'):
    show('open ' + clip, [CORE, 'open', media / clip, '5', '10'])
    show('floor: head of ' + clip, [IO, 'mkv-open', media / clip])
for clip in ('h264-1080p24.ts', 'frag.mp4'):
    show('open ' + clip, [CORE, 'open', media / clip, '5', '10'])
for clip, track in (('tracks.mkv', 5), ('three-hours.mkv', 3)):
    show('subtitle track of ' + clip, [CORE, 'mkv-sub', media / clip, track])
    show('floor: same blocks of ' + clip, [IO, 'mkv-sub', media / clip])
if (media / 'pgs-1500.mkv').exists():
    show('PGS track, 1500 pictures', [CORE, 'mkv-pgs', media / 'pgs-1500.mkv', 3])
    show('floor: same blocks', [IO, 'mkv-sub', media / 'pgs-1500.mkv'])
for name in ('big.srt', 'big.ass'):
    show('sidecar ' + name, [CORE, 'text', media / name])
    show('floor: read and split ' + name, [IO, 'state', media / name])
show('history of 200', [CORE, 'state', gap / 'state.tsv', 200])
show('floor: read and split state.tsv', [IO, 'state', gap / 'state.tsv'])
if (gap / 'many').exists():
    show('folder of 10,000', [CORE, 'siblings', next((gap / 'many').iterdir())])
