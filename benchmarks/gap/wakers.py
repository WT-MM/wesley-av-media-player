#!/usr/bin/env python3
"""wakers.py <build> idle|paused|playing: which threads run, and how often, over four seconds.

Counts a thread's own context switches as the changes of its run count (proc_pidinfo), names it from `sample`."""
import ctypes as C
import os
import re
import struct
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parents[1] / 'tests/support')]
import meter
import wam_launch

gap = Path(sys.argv[1]).resolve() / 'gap'
state = sys.argv[2]
os.environ.setdefault('WAM_TEST_GEOMETRY', '480x270+1490+945')
home = gap / 'wakers-home'
home.mkdir(exist_ok=True)
script = {'WAM_TEST_WINDOW_SCRIPT': 'pause:0@2500'} if state == 'paused' else {}
env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=20000, **script)
cmd = [gap.parent / 'WAM.app/Contents/MacOS/WAM'] + ([] if state == 'idle' else [gap / 'media/h264-1080p24.mp4'])
child = subprocess.Popen([str(c) for c in cmd], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(6)
proc = meter.proc


def threads():
    ids = (C.c_uint64 * 256)()
    n = proc.proc_pidinfo(child.pid, 28, 0, C.byref(ids), C.sizeof(ids)) // 8  # PROC_PIDLISTTHREADIDS
    out = {}
    for t in ids[:n]:
        raw = (C.c_byte * 112)()
        if proc.proc_pidinfo(child.pid, 15, C.c_uint64(t), C.byref(raw), 112) == 112:  # PROC_PIDTHREADID64INFO
            user, system = struct.unpack_from('<QQ', bytes(raw))
            name = bytes(raw)[48:112].split(b'\0')[0].decode()
            out[t] = ((user + system) / 1e6, name)
    return out


a, ua = threads(), meter.usage(child.pid)
time.sleep(4)
b, ub = threads(), meter.usage(child.pid)
d = meter.delta(ua, ub)
print(state, 'wakeups/s', (d['idle_wakeups'] + d['interrupt_wakeups']) / 4, 'switches/s', d['switches'] / 4, 'Minstr/s', d['instructions'] / 4e6)
for t, (ms, name) in sorted(b.items(), key=lambda kv: -(kv[1][0] - a.get(kv[0], (0, ''))[0])):
    spent = ms - a.get(t, (0, ''))[0]
    if spent > 0.05:
        print(f'  {spent / 4:7.3f} ms/s  thread {t}  {name}')
subprocess.run(['/usr/bin/sample', str(child.pid), '3', '1', '-file', str(gap / f'sample-{state}.txt')], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
text = (gap / f'sample-{state}.txt').read_text()
for line in text.splitlines():
    if re.match(r'^ {4}\d+ Thread_', line):
        print('   ', line.strip()[:110])
child.terminate()
child.wait()
