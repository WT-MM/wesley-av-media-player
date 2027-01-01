#!/usr/bin/env python3
"""bundle.py <WAM.app> <scratch directory>: what the app is made of and how small it gets.

Works on a copy, which is deleted at the end. It never runs the app. Steps are
cumulative: one architecture, the Qt closure of what qml/ imports, symbols."""
import collections
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

app, scratch = Path(sys.argv[1]), Path(sys.argv[2]) / 'bundle'
shutil.rmtree(scratch, ignore_errors=True)
subprocess.run(['/usr/bin/ditto', app, scratch / 'WAM.app'], check=True)
root = scratch / 'WAM.app/Contents'
run = lambda *cmd: subprocess.run([str(c) for c in cmd], capture_output=True, text=True).stdout


def files():
    return [p for p in root.rglob('*') if p.is_file() and not p.is_symlink()]


def macho(p):
    with p.open('rb') as f:
        return f.read(4) in (b'\xca\xfe\xba\xbe', b'\xcf\xfa\xed\xfe')


def size():
    return sum(p.stat().st_size for p in files()) / 1e6


def zipped():
    out = scratch / 'a.zip'
    subprocess.run(['/usr/bin/ditto', '-c', '-k', '--keepParent', scratch / 'WAM.app', out], check=True)
    mb = out.stat().st_size / 1e6
    out.unlink()
    return mb


def say(step, before):
    print(f'{step:58} {size():7.1f} MB  saved {before - size():6.1f}   download {zipped():6.1f} MB', flush=True)
    return size()


def name(p):
    return next((part for part in p.parts if part.endswith('.framework')), p.name)


now = say('as released', size())
by = collections.defaultdict(list)
for p in files():
    by[hashlib.sha256(p.read_bytes()).hexdigest()].append(p)
twins = [(v[0].stat().st_size * (len(v) - 1), [str(x.relative_to(root)) for x in v]) for v in by.values() if len(v) > 1]
print('   duplicates:', f'{sum(s for s, _ in twins) / 1e6:.2f} MB', sorted(twins, reverse=True)[:3])

for p in files():
    if macho(p) and len(run('lipo', '-archs', p).split()) > 1:
        subprocess.run(['lipo', '-thin', 'arm64', p, '-output', p], check=True, stderr=subprocess.DEVNULL)
now = say('arm64 only', now)

# The plugins WAM's own imports name (qml/*.qml: QtQuick, Controls, Dialogs,
# Layouts, Window, Qt.labs.platform; main.cpp selects the Basic style).
keep = ('qtquick2', 'qml', 'models', 'workerscript', 'quickwindow', 'qtquickcontrols2', 'qtquickcontrols2impl', 'qtquickcontrols2basicstyle',
        'qtquickcontrols2basicstyleimpl', 'qtquicktemplates2', 'qquicklayouts', 'qtquickdialogs', 'labsplatform')
seeds = [root / 'MacOS/WAM', root / 'PlugIns/platforms/libqcocoa.dylib', *(root / 'PlugIns/imageformats').glob('*jpeg*'),
         *(root / f'PlugIns/lib{k}plugin.dylib' for k in keep)]
seen, todo = {}, [s for s in seeds if s.exists()]
missing = [s.name for s in seeds if not s.exists()]
frameworks = {name(p) if '.framework' in str(p) else p.name: p for p in files() if 'Frameworks' in p.parts and macho(p)}
while todo:
    p = todo.pop()
    if p in seen:
        continue
    seen[p] = True
    for line in run('otool', '-L', p).splitlines()[1:]:
        ref = line.split(' (')[0].strip()
        hit = re.search(r'([^/]+\.framework)/', ref)
        target = frameworks.get(hit.group(1) if hit else os.path.basename(ref))
        if target and target not in seen:
            todo.append(target)
gone = collections.Counter()
for p in files():
    qt = re.match(r'(Qt\w+\.framework|lib.*plugin\.dylib|libq\w+\.dylib)$', name(p))
    if qt and p not in seen and (macho(p) or '.framework' in str(p)) and not any(name(s) == name(p) for s in seen):
        gone[name(p)] += p.stat().st_size
        p.unlink()
now = say('without Qt parts outside that closure', now)
print('   removed:', ', '.join(f'{k} {v / 1e6:.1f}' for k, v in gone.most_common()))
print('   kept Qt:', ', '.join(sorted({name(s) for s in seen if 'Qt' in name(s) or 'plugin' in name(s) or name(s).startswith('libq')})), 'missing', missing)

for p in files():
    if macho(p):
        subprocess.run(['strip', '-x', p], stderr=subprocess.DEVNULL)
now = say('local symbols stripped', now)
(root / 'Resources/models/ggml-base.en.bin').unlink(missing_ok=True)
now = say('caption model fetched on first use', now)
rest = collections.Counter()
for p in files():
    k = name(p)
    rest['Qt' if k.startswith('Qt') or 'plugin' in k or k.startswith('libq') else 'player (WAM, its FFmpeg, its codecs)' if k in ('WAM', 'WAMThumbnail') or 'wam' in k or 'libvpx' in k
         else 'mpv, FFmpeg tool and their libraries' if k.startswith('lib') or k in ('WAMMpvFallback.dylib', 'ffmpeg') else 'whisper' if 'whisper' in k else 'other'] += p.stat().st_size
print('   left:', ', '.join(f'{k} {v / 1e6:.1f} MB' for k, v in rest.most_common()))
shutil.rmtree(scratch)
