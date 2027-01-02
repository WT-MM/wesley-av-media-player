#!/usr/bin/env python3
"""Build time, memory and size of cores, all in one run: median (least to most).

measure.py <folder for builds, run.sh has to have run in it> <name>=<core folder>... [runs=7]

A core folder has core.cpp and seam.cpp, or package.blood (then `blood` has to be
on the path). Runs go round all cores in turn, so that a busy Mac is busy for all.
Build times are wall clock with at most 4 jobs, as run.sh builds: C++ with cmake
and ninja in release (-O3 -DNDEBUG) and debug (-O0), Blood with --release and
--dev. Clean: empty build folder; for Blood also empty caches. The codec and the
harness are built before and do not count for C++; what Blood derives for the
same messages is part of its core, so C++ with codec.cpp is listed too. One line:
a constant in the middle of the core is changed.
"""
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
TRIAL, REPO = HERE.parent, HERE.parents[2]
OUT = pathlib.Path(sys.argv[1]).resolve() / 'measure'
CORES = [tuple(a.split('=', 1)) for a in sys.argv[2:] if not a.startswith('runs=')]
RUNS = next((int(a[5:]) for a in sys.argv[2:] if a.startswith('runs=')), 7)
MESSAGES = OUT.parent / 'messages'


def run(command, where=None, **extra):
    done = subprocess.run([str(c) for c in command], cwd=where, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                          env={**os.environ, 'BLOOD_JOBS': '4', **extra}, timeout=900)
    if done.returncode:
        sys.exit(f'{command}\n{done.stdout[-2000:]}{done.stderr[-2000:]}')
    return done.stdout


def timed(command, where=None, **extra):
    start = time.perf_counter()
    run(command, where, **extra)
    return time.perf_counter() - start


def touched(text, old, new):
    assert text.count(old) >= 1, old
    return text.replace(old, new, 1)


class Cpp:
    def __init__(self, name, folder):
        self.name, self.folder = name, pathlib.Path(folder).resolve()
        self.copy, self.build = OUT / name, OUT / f'{name}-build'

    def rows(self):
        for mode in ('Release', 'Debug'):
            shutil.rmtree(self.copy, ignore_errors=True)
            shutil.copytree(self.folder, self.copy)
            shutil.rmtree(self.build, ignore_errors=True)
            run(['cmake', '-S', TRIAL, '-B', self.build, '-G', 'Ninja', f'-DCMAKE_BUILD_TYPE={mode}', f'-DCORE={self.copy}'])
            ninja = ['ninja', '-C', self.build, '-j4']
            with_codec = timed(ninja + ['core'])
            for each in self.build.glob('CMakeFiles/core.dir/**/*.o'):
                each.unlink()
            yield f'{mode}: clean', timed(ninja + ['core'])
            yield f'{mode}: clean, with the codec', with_codec
            main = self.copy / 'core.cpp'
            # A constant that every C++ core has: a name in the new core's device.
            main.write_text(main.read_text() + '\nnamespace app_core { extern const int kChanged; const int kChanged = 1; }\n')
            yield f'{mode}: one line in core.cpp', timed(ninja + ['core'])
            header = max(self.copy.glob('*.hpp'), key=lambda p: p.stat().st_size)
            header.write_text(header.read_text() + '\nnamespace app_core { inline constexpr int kChangedToo = 1; }\n')
            yield f'{mode}: one line in the largest header', timed(ninja + ['core'])
            if mode == 'Release':
                self.library = OUT / f'{self.name}.dylib'
                shutil.copy(self.build / 'core.dylib', self.library)


class Blood:
    def __init__(self, name, folder):
        self.name, self.folder = name, pathlib.Path(folder).resolve()
        # Blood wants its caches outside of a checkout: beside the usual ones.
        self.copy, self.cache = OUT / name, pathlib.Path(os.environ['XDG_CACHE_HOME']) / f'measure-{name}'

    def rows(self):
        caches = {'XDG_CACHE_HOME': str(self.cache), 'BLOOD_OBJ_CACHE': str(self.cache / 'obj')}
        build = lambda *how: ['blood', 'build', '.', *how, '--emit', 'cdylib', '--emit-header', 'core.h', '-o', 'core.dylib']
        for what, command in (('check', ['blood', 'check']), ('Release', build('--release')), ('Debug', build('--dev'))):
            shutil.rmtree(self.copy, ignore_errors=True)
            shutil.rmtree(self.cache, ignore_errors=True)
            self.copy.mkdir(parents=True)
            self.cache.mkdir(parents=True)
            for each in [*self.folder.glob('*.blood'), MESSAGES / 'messages.blood']:
                shutil.copy(each, self.copy)
            yield f'{what}: clean', timed(command, self.copy, **caches)
            main = self.copy / 'core.blood'
            main.write_text(touched(main.read_text(), 'here() > 3.0', 'here() > 3.5'))
            yield f'{what}: one line in core.blood', timed(command, self.copy, **caches)
            deep = self.copy / 'motion.blood'
            deep.write_text(touched(deep.read_text(), 'left: 0.0', 'left: 0.5'))
            yield f'{what}: one line in motion.blood', timed(command, self.copy, **caches)
            if what == 'Release':
                self.library = OUT / f'{self.name}.dylib'
                shutil.copy(self.copy / 'core.dylib', self.library)


def middle(values, unit=''):
    return f'{statistics.median(values):.2f}{unit} ({min(values):.2f} to {max(values):.2f})'


arms = [(Blood if (pathlib.Path(f) / 'package.blood').exists() else Cpp)(n, f) for n, f in CORES]
for left in OUT, *(arm.cache for arm in arms if isinstance(arm, Blood)):
    shutil.rmtree(left, ignore_errors=True)
OUT.mkdir(parents=True)
memory = OUT / 'memory'
run(['c++', '-std=c++20', '-O2', f'-I{TRIAL}', f'-I{MESSAGES}', f'-I{REPO}/src', HERE / 'memory.cpp', OUT.parent / 'libjudge.a', OUT.parent / 'libcodec.a', '-o', memory])
times, kept = {}, {}
for turn in range(RUNS):
    for arm in arms:
        for what, seconds in arm.rows():
            times.setdefault((arm.name, what), []).append(seconds)
        for seed in (1, 2, 3):
            words = run([memory, arm.library, f'seed={seed}']).split()
            for at, what in ((0, 'KB at rest'), (4, f'KB at most, walk {seed}')):
                kept.setdefault((arm.name, what), []).append(float(words[at]))
print(f'{RUNS} runs, seconds of wall clock; load {os.getloadavg()[0]:.0f} at the end')
for (name, what), values in times.items():
    print(f'{name:8} {what:46} {middle(values, " s")}')
for (name, what), values in kept.items():
    print(f'{name:8} {what:46} {middle(values)}')
for arm in arms:
    text = next(int(line.split()[2]) for line in run(['size', '-m', arm.library]).splitlines() if 'Section __text' in line)
    stripped = OUT / 'stripped'
    run(['strip', '-x', '-o', stripped, arm.library])
    if isinstance(arm, Blood):
        shutil.rmtree(arm.cache, ignore_errors=True)
    print(f'{arm.name:8} code {text / 1024:.0f} KB, stripped library {stripped.stat().st_size / 1024:.0f} KB')
