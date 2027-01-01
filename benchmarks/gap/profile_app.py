#!/usr/bin/env python3
"""profile_app.py <build> <out> <begin s> <seconds> <script> [file] [KEY=VALUE...]: `sample` WAM while a window script runs.

Prints, per thread, the busiest branches: a frame is listed when it holds at least 6 % of its thread's running samples."""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parents[1] / 'tests/support')]
import wam_launch

build, out, begin, seconds, script, *rest = sys.argv[1:]
gap = Path(build).resolve() / 'gap'
os.environ.setdefault('WAM_TEST_GEOMETRY', '480x270+1490+945')
home = gap / f'profile-{time.monotonic_ns()}'
home.mkdir()
extra = dict(r.split('=', 1) for r in rest if re.match(r'[A-Z_]+=', r))
files = [r for r in rest if not re.match(r'[A-Z_]+=', r)]
env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=int((float(begin) + float(seconds) + 4) * 1000), WAM_TEST_WINDOW_SCRIPT=script, **extra)
child = subprocess.Popen([str(gap.parent / 'WAM.app/Contents/MacOS/WAM'), *files], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=(gap / 'profile.log').open('w'))
time.sleep(float(begin))
subprocess.run(['/usr/bin/sample', str(child.pid), seconds, '1', '-mayDie', '-file', out], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
child.terminate()
child.wait()
WAITS = re.compile(r'mach_msg2_trap|__psynch|semaphore_|kevent|__workq_kernreturn|__ulock_wait|poll$|__select|read_nocancel|start_wqthread')
text = Path(out).read_text(errors='replace').split('Total number in stack')[0]
threads, current = [], None
for line in text.splitlines():
    m = re.match(r'^ {4}(\d+) (Thread_.*)', line)
    if m:
        current = dict(name=m[2], total=int(m[1]), rows=[])
        threads.append(current)
        continue
    m = re.match(r'^ {4}([ +!:|]+)(\d+) (.*?)  \(in ([^)]*)\)', line)
    if m and current:
        current['rows'].append([len(m[1]), int(m[2]), m[3], m[4], False])
for t in threads:
    rows, waiting = t['rows'], 0
    for i, r in enumerate(rows):
        leaf = i + 1 == len(rows) or rows[i + 1][0] <= r[0]
        if leaf and WAITS.search(r[2]):
            waiting += r[1]
            depth = r[0]
            for p in reversed(rows[:i]):  # take the waiting out of every caller
                if p[0] < depth:
                    p[1] -= r[1]
                    depth = p[0]
            r[1] = 0
    busy = t['total'] - waiting
    if busy < 0.01 * t['total'] + 3:
        continue
    print(f'\n{t["name"][:90]}: running in {busy} of {t["total"]} samples')
    shown = None
    for depth, n, name, image, _ in rows:
        if n >= max(3, 0.06 * busy) and (image == 'WAM' or n != shown):
            print(f'  {100 * n / busy:5.1f}% {" " * (depth // 2)}{name[:140]} [{image}]')
            shown = n
