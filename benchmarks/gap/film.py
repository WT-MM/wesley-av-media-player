#!/usr/bin/env python3
"""film.py <old wam_core> <new build>/WAM.app <rows.json> [turns]: one subtitle track of a 2 GB, two-hour film.

Old and new take turns. Memory: the whole file is read first, so it is in the page cache. Disk: it is
evicted first, and the share still resident is recorded (it must be 0). Every run is kept as a row with
its load. The film (make_film.py) is made for the run and deleted after it."""
import ctypes as C
import json
import mmap
import os
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
old, app, out = Path(sys.argv[1]).resolve(), sys.argv[2], Path(sys.argv[3]).resolve()
turns = int(sys.argv[4]) if len(sys.argv) > 4 else 5
sys.argv = ['check.py', app]
sys.path.insert(0, str(HERE))
import check
import meter

lib = C.CDLL(None, use_errno=True)
lib.mmap.restype = C.c_void_p


def resident(path, evict):
    """The share of the file in the page cache, after throwing it out if asked."""
    with open(path, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        at = C.c_void_p(lib.mmap(None, C.c_size_t(size), 1, 1, f.fileno(), C.c_longlong(0)))
        if evict:
            lib.msync(at, C.c_size_t(size), 0x10 | 0x2)
        pages = (size + mmap.PAGESIZE - 1) // mmap.PAGESIZE
        seen = (C.c_ubyte * pages)()
        lib.mincore(at, C.c_size_t(size), seen)
        lib.munmap(at, C.c_size_t(size))
    return sum(x & 1 for x in seen) / pages


with tempfile.TemporaryDirectory(dir=check.kit / 'check') as folder:
    check.tmp = Path(folder)
    film = check.tmp / 'film.mkv'
    subprocess.run([sys.executable, str(HERE / 'make_film.py'), str(film), '2'], check=True)
    sides = {'old': old, 'new': check.core_binary()}
    for core in sides.values():  # first launch of a binary is checked by the system
        meter.run([core, 'state', check.tmp / 'state.tsv', 1], scratch=folder)
    rows = []
    for turn in range(turns):
        for source in ('memory', 'disk'):
            for name in (list(sides) if turn % 2 else list(sides)[::-1]):
                check.wait_for_release()
                if source == 'memory':
                    with film.open('rb') as f:
                        while f.read(8 << 20):
                            pass
                share = resident(film, source == 'disk')
                load = os.getloadavg()[0]
                r = meter.run([sides[name], 'mkv-sub', film, 3], scratch=folder, timeout=150)
                step = json.loads(r.lines[-1])
                assert step['value'] == 1400, r.lines
                first = next((json.loads(l)['ms'] for l in r.lines if '"first_captions"' in l), step['ms'])
                rows.append(dict(side=name, source=source, turn=turn, first_ms=first, ms=step['ms'], minstr=step['minstr'], load=round(load, 1), resident=round(share, 4),
                                 disk_mb=round(r.final['disk_read'] / 1e6), at=time.strftime('%F %T')))
                print(rows[-1], flush=True)
out.write_text(json.dumps(dict(film='2.00 GB, 2 h, 1,400 captions', rows=rows), indent=1) + '\n')
for source in ('memory', 'disk'):
    for name in sides:
        first = statistics.median(r['first_ms'] for r in rows if (r['side'], r['source']) == (name, source))
        ms = sorted(r['ms'] for r in rows if (r['side'], r['source']) == (name, source))
        print(f'{source:7} {name:4} first captions {first:6.0f} ms (median)  all: lowest {ms[0]:6.0f} ms  median {statistics.median(ms):6.0f} ms  highest {ms[-1]:6.0f} ms')
