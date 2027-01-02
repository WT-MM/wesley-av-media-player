#!/usr/bin/env python3
"""quit.py <WAM binary with test seams> <work folder> [case]...

What WAM does while something it waits for has stopped, and when it is told to
quit then. Each case plays a film, makes one thing stop (hang.cpp), and prints
what the window showed, how long the process was still there after Quit, what was
saved, and new crash reports. A WAM that is still there after 30 s is killed.

The work folder gets the films (300 MB) and the double. It opens windows: only
with codex/GUI_LOCK. The window is muted, in the background and off screen.
FILM=film.mp4 plays a film that Apple's reader opens instead of WAM's own."""
import json, os, pathlib, re, subprocess, sys, time, uuid
REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tests/support'))
import wam_launch
WAM, HERE = (pathlib.Path(a).resolve() for a in sys.argv[1:3])
HERE.mkdir(parents=True, exist_ok=True)
run = lambda *command: subprocess.run([str(c) for c in command], stdin=subprocess.DEVNULL, check=True)
if not (HERE / 'hang.dylib').exists():
    frameworks = [a for name in ('AudioToolbox', 'VideoToolbox', 'CoreMedia', 'CoreVideo', 'CoreFoundation') for a in ('-framework', name)]
    run('clang++', '-std=c++20', '-O1', '-w', '-dynamiclib', pathlib.Path(__file__).with_name('hang.cpp'), *frameworks, '-o', HERE / 'hang.dylib')
if not (HERE / 'film.mkv').exists():
    ffmpeg = ('ffmpeg', '-v', 'error', '-y', '-nostdin')
    run(*ffmpeg, '-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=30,noise=alls=20:allf=t', '-f', 'lavfi', '-i', 'sine=440:r=48000', '-t', 60,
        '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-b:v', '12M', '-c:a', 'aac', HERE / 'film.mkv')
    run(*ffmpeg, '-i', HERE / 'film.mkv', '-c', 'copy', HERE / 'film.mp4')
    run(*ffmpeg, '-i', HERE / 'film.mkv', '-t', 30, '-c', 'copy', HERE / 'other.mkv')
FILM = HERE / os.environ.get('FILM', 'film.mkv')
# name: what stops, after how many seconds, the script
CASES = {
    'healthy': ('none', 0, 'report@9000,quit@10'),
    'read': ('read', 6, 'report@9000,quit@10'),
    'video': ('video', 6, 'report@9000,quit@10'),
    'audio': ('audio', 6, 'report@9000,quit@10'),
    'opening': ('read', 0, 'report@4000,quit@10'),
    'opening-late': ('read', 0, 'report@13000,quit@10'),  # after the 10 s limit
    'opening-kept': ('read', 0, 'report@4000,quit@10'),
    'close-quit': ('read', 6, 'report@9000,close:0@10,quit@2000'),
    'menu': ('read', 6, 'report@9000'),
    'session': ('read', 6, 'report@9000,sessionquit@10'),
    'close-open': ('read', 6, f'report@9000,close:0@10,open:{HERE}/other.mkv@1000,report@5000,quit@10'),
    'export': ('read', 6, f'report@9000,crop:0:0.1:0.1:0.5:0.5@10,export:0:{HERE}/quit/out.mp4@200,report@700,quit@10'),
    'error': ('error', 6, 'report@12000,quit@10'),
    'slow': ('slow', 6, ','.join(['report@5000'] + ['report@1000'] * 24 + ['quit@10'])),
    'takeover': ('read', 0, ','.join(['report@4000'] * 9 + ['quit@10'])),
    'pulled': ('error', 6, ','.join(['report@4000'] * 6 + ['quit@10'])),
}
reports = pathlib.Path.home() / 'Library/Logs/DiagnosticReports'
crashes = lambda: {p.name for p in reports.glob('WAM*')} if reports.exists() else set()
for name in sys.argv[3:] or CASES:
    what, after, script = CASES[name]
    out = HERE / 'quit' / (name + FILM.suffix); out.mkdir(parents=True, exist_ok=True)
    home = out / ('home-' + uuid.uuid4().hex); home.mkdir()
    if name == 'opening-kept':  # it was left at some place before
        old = next(HERE.glob(f'quit/read{FILM.suffix}/home-*/Library/Application Support/WAM/state.tsv'))
        new = home / 'Library/Application Support/WAM'; new.mkdir(parents=True); text = old.read_text()
        (new / 'state.tsv').write_text(re.sub(r'(film\.mkv" )[0-9.]+', r'\g<1>40.000', text))
    env = wam_launch.seam_env(home, WAM_TEST_WINDOW_SCRIPT=script, QT_QPA_PLATFORM='cocoa',
                              **({'WAM_TEST_QUIT_AFTER_MS': 9500, 'WAM_TEST_QUIT_MODE': 'menu'} if name == 'menu' else {}))
    env.update(DYLD_INSERT_LIBRARIES=str(HERE / 'hang.dylib'), HANG=what, HANG_AFTER=str(after))
    before, log = crashes(), out / 'stderr.log'
    with log.open('w') as sink:
        began = time.monotonic()
        child = subprocess.Popen([str(WAM), str(FILM)], env=env, stdin=subprocess.DEVNULL, stdout=sink, stderr=sink)
        quit_at, code = began + 9.7 if name == 'menu' else None, None
        while time.monotonic() - began < 75:
            code = child.poll()
            if quit_at is None and re.search(r'"step":"(session)?quit', log.read_text(errors='replace')): quit_at, files = time.monotonic(), sorted(p.name for p in (HERE / 'quit').iterdir() if p.is_file())
            if code is not None or (quit_at and time.monotonic() - quit_at > 30): break
            time.sleep(0.02)
        ended = time.monotonic()
        if code is None: child.kill(); child.wait(); code = 'KILLED after 30 s'
    text = log.read_text(errors='replace')
    shown = [(r['pos'], r['dur'], r['playing']) for r in wam_launch.records(text) if r.get('record') == 'test_window']
    if name == 'slow':
        steps = [r['at'] for r in wam_launch.records(text) if r.get('record') == 'test_step' and r['step'] == 'report']; shown = [(round((a - steps[0]) / 1000, 1), s[0]) for a, s in zip(steps, shown)]
    state = next(home.glob('Library/Application Support/WAM/state.tsv'), None)
    saved = [l for l in state.read_text().splitlines() if 'film' in l and l.split('\t')[0] in ('position', 'resume', 'P')] if state else []
    saved = saved or ([l[:110] for l in state.read_text().splitlines() if FILM.name in l][:2] if state else 'no state file')
    told = [l for l in text.splitlines() if l.startswith('WAM: ')]
    time.sleep(1)
    print(f'{name:13} exit {code} {ended - (quit_at or began):5.2f} s after quit; shown {shown}; saved {[re.sub(r"[^\t]*/", "", s) for s in saved] if isinstance(saved, list) else saved}; {told}; new crash reports {sorted(crashes() - before)}; load {os.getloadavg()[0]:.0f}', flush=True)
    if name == 'export': print('   beside the export when it quit:', files, 'afterwards:', sorted(p.name for p in (HERE / 'quit').iterdir() if p.is_file()), 'children:', subprocess.run(['pgrep', '-fl', str(HERE / 'quit/out')], capture_output=True, text=True).stdout.strip()[:200] or 'none')
