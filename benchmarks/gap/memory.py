#!/usr/bin/env python3
"""memory.py <build>: where the footprint is, by kernel category, for WAM and the references.

Idle window, then the 1080p clip playing. `footprint` and `vmmap` read only the process started here."""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parents[1] / 'tests/support')]
import wam_launch

build = Path(sys.argv[1]).resolve()
gap = build / 'gap'
os.environ.setdefault('WAM_TEST_GEOMETRY', '480x270+1490+945')
clip = gap / 'media/h264-1080p24.mp4'
home = gap / 'memory-home'
home.mkdir(exist_ok=True)
env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=14000)
cases = {'appkit': [gap / 'ref_player', '--quit-after=14000'], 'ref playing': [gap / 'ref_player', clip, '--quit-after=14000'],
         'wam': [build / 'WAM.app/Contents/MacOS/WAM'], 'wam playing': [build / 'WAM.app/Contents/MacOS/WAM', clip]}
for name, cmd in cases.items():
    if len(sys.argv) > 2 and sys.argv[2] not in name:
        continue
    child = subprocess.Popen([str(c) for c in cmd], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(6)
    text = subprocess.run(['/usr/bin/footprint', '-p', str(child.pid)], capture_output=True, text=True).stdout
    print(f'\n== {name}')
    print('\n'.join(l for l in text.splitlines() if re.search(r'Footprint:|phys_footprint|^\s+\d+ (MB|KB)', l))[:2600], flush=True)
    regions = subprocess.run(['/usr/bin/vmmap', '--summary', str(child.pid)], capture_output=True, text=True).stdout
    (gap / f'vmmap-{name.replace(" ", "-")}.txt').write_text(regions)
    libraries = subprocess.run(['/usr/bin/vmmap', str(child.pid)], capture_output=True, text=True).stdout
    (gap / f'images-{name.replace(" ", "-")}.txt').write_text('\n'.join(sorted(set(re.findall(r'(/\S+\.dylib|/\S+\.framework/\S+)', libraries)))))
    child.terminate()
    child.wait()
