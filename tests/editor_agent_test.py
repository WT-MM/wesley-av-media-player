"""Run the bundled client inside a real editor PTY against a synthetic project."""
import argparse
import json
import os
import re
import socket
from pathlib import Path
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import traceback
import time

sys.path.insert(0, str(Path(__file__).resolve().parent / 'support'))
import wam_launch


def call(command, args=None, *, ok=True):
    proc = subprocess.run(['wamctl', command, json.dumps(args or {})], text=True, capture_output=True, timeout=8)
    data = json.loads(proc.stdout)
    assert data['ok'] is ok and (proc.returncode == 0) == ok, (command, data, proc.returncode)
    return data['result'] if ok else data['error']['code']


def exercise():
    project = Path.cwd() / 'Assembly.wamedit'
    assert sys.stdin.isatty() and project.is_file()
    endpoint = Path(os.environ['WAM_EDITOR_SOCKET'])
    assert stat.S_ISSOCK(endpoint.stat().st_mode) and stat.S_IMODE(endpoint.stat().st_mode) == 0o600
    assert stat.S_IMODE(endpoint.parent.stat().st_mode) == 0o700
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(2)
        client.connect(str(endpoint))
        client.sendall(b'{"command":"seek","args":{"at": ')
        client.sendall(b'"invalid"}}\n')
        assert json.loads(client.makefile('rb').readline())['error']['code'] == 'invalid_arguments'
    assert not call('summary')['canUndo']
    assert 'trim-clip' in json.loads(subprocess.check_output(['wamctl','help','--json']))['commands']
    assert call('summary')['path'] == str(project)
    original = call('clips')
    assert [c['position'] for c in original] == [0, 3, 6]
    # Execute the two published recipes verbatim in the panel environment.
    guide = (Path(__file__).resolve().parents[1] / 'docs/EDITOR_AGENT.md').read_text()
    close_gaps, mark_cuts = re.findall(r"```sh\n(python3 - <<'PY'.*?\nPY)\n```", guide, re.S)
    subprocess.run(['/bin/sh','-ec',close_gaps],check=True)
    assert [c['position'] for c in call('clips')] == [0,2,4]
    for _ in range(2): subprocess.run(['/bin/sh','-ec',mark_cuts],check=True)
    assert [m['at'] for m in call('markers')] == [2,4]
    for _ in range(4): call('undo')
    assert call('clips') == original and not call('markers') and not call('summary')['canUndo']
    track = call('tracks')[0]['id']
    first, second, third = [c['id'] for c in original]
    call('seek', {'at':1})
    assert call('playhead') == 1
    call('select', {'ids':[first, second]})
    assert call('selection') == [first, second]
    call('undo')
    assert call('selection') == []
    call('undo')
    assert call('playhead') == 0
    call('redo')
    assert call('playhead') == 1
    call('redo')
    call('move-clip', {'id':second,'track':track,'at':2})
    assert call('clips')[1]['position'] == 2
    call('trim-clip', {'id':second,'edge':'end','at':3})
    assert call('clips')[1]['out'] == 1
    call('set-clip-property', {'id':first,'property':'label','value':3})
    assert call('clips')[0]['label'] == 3
    inserted = call('insert-clip', {'source':original[0]['source'],'track':track,'at':8})
    assert call('clips')[-1]['id'] == inserted
    call('delete-clip', {'id':third})
    assert third not in [c['id'] for c in call('clips')]
    before = call('clips')
    selection = call('selection')
    assert call('delete-clip', {'id':1e15}, ok=False) == 'invalid_arguments'
    assert call('select', {'ids':[first,9999]}, ok=False) == 'missing_clip'
    assert call('move-clip', {'id':second,'track':track,'at':0}, ok=False) == 'rejected'
    assert call('trim-clip', {'id':second,'edge':'end','at':-1}, ok=False) == 'invalid_arguments'
    assert call('seek', {'at':0,'extra':True}, ok=False) == 'invalid_arguments'
    assert call('clips') == before and call('selection') == selection
    for _ in range(5): call('undo')
    assert call('clips') == original
    call('add-marker', {'at':3, 'name':'Second shot','colour':4})
    assert call('add-marker', {'at':3}, ok=False) == 'occupied'
    call('add-marker', {'at':6, 'name':'Closing shot','colour':5})
    call('undo')
    assert [m['at'] for m in call('markers')] == [3]
    call('redo')
    call('save')
    assert not call('summary')['dirty'] and 'Closing' in project.read_text()
    call('undo')
    assert call('summary')['dirty'] and len(call('markers')) == 2
    call('redo')
    assert not call('summary')['dirty']
    call('export-start', {'path':str(project)}, ok=False)
    assert not call('summary')['exports']
    call('export-start', {'path':str(project.with_suffix('.mp4'))})
    assert call('summary')['exports'][-1]['state'] in ('running','done')
    call('undo')
    assert call('summary')['exports'] == []
    call('redo')
    until = time.monotonic() + 8
    while call('summary')['exports'][-1]['state'] in ('waiting','running') and time.monotonic() < until:
        time.sleep(0.05)
    assert call('summary')['exports'][-1]['state'] == 'done'
    rendered = project.with_suffix('.mp4').stat()
    call('undo')
    assert not call('summary')['exports'] and project.with_suffix('.mp4').exists()
    call('redo')
    assert call('summary')['exports'][-1]['state'] == 'done'
    assert project.with_suffix('.mp4').stat().st_mtime_ns == rendered.st_mtime_ns
    call('seek', {'at':2.5})  # Park the monitor in a real gap for the window grab.
    # Display an actual client response in the captured session.
    print('\033[2J\033[H\033[32massembly\033[0m  $ wamctl markers')
    print(subprocess.check_output(['wamctl','markers'],text=True).strip())
    print('\n\033[32massembly\033[0m  $ wamctl playhead')
    print(subprocess.check_output(['wamctl','playhead'],text=True).strip(), flush=True)
    (project.parent / 'passed').touch()


def run(opts):
    opts.output.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix='session-', dir=opts.output)).resolve()
    root = root / 'Assembly'
    root.mkdir()
    home = root / 'home'
    state = home / 'Library/Application Support/WAM/state.tsv'
    state.parent.mkdir(parents=True)
    state.write_text(f'editor_theme {opts.theme}\n')
    media = root / 'Bars.mp4'
    subprocess.run([opts.ffmpeg,'-v','error','-f','lavfi','-i','smptebars=size=320x180:rate=30',
                    '-t','2','-c:v','libx264','-threads','1',str(media)], check=True)
    project = root / 'Assembly.wamedit'
    ticks = 705600000
    project.write_text('\n'.join(['wam-timeline 7', 'rate 30 1', 'size 320 180', 'next 7',
                        f'media 1 {2*ticks} 1 0 320 180 {str(media).replace("%","%25")}',
                        'track video 2 -', *[f'clip {3+i} 1 0 {2*ticks} {3*i*ticks}' for i in range(3)],
                        'track audio 6 -','end','']))
    shell = root / 'fixture-shell'
    shell.write_text('#!/bin/sh\n[ "$1" = -l ] || exit 5\necho started >> starts\n' +
                     shlex.join([sys.executable,str(Path(__file__).resolve()),'--inside']) +
                     '\nPS1="$ " exec /bin/sh -i\n')
    shell.chmod(0o700)
    script = ','.join(['editor@300',f'editoropen:{project}@150','editorfocus:1@100','editorcommands@1',
                       'editorterminal@1','editoraction:terminal@50','editorterminal@150',
                       f'editorgrab:{root}/panel.png@5000','editorperf:idle0@1000','editorperf:idle1@1800','editoraction:terminal@1',
                       'editorterminal@100','editoraction:terminal@20','editorterminal@50',
                       'editorterminal:float@1','editorterminal:float@100','editorterminal@100'])
    env = wam_launch.seam_env(home, SHELL=shell, WAM_TEST_WINDOW_SCRIPT=script, QT_QPA_PLATFORM='cocoa',
                              WAM_TEST_QUIT_AFTER_MS=10500, WAM_TEST_GEOMETRY='1440x900+1499+955',
                              WAM_TEST_ALL_WINDOW_GEOMETRY=1, QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM=1)
    rc, log = wam_launch.run(opts.app.resolve(), [], env, root/'run.log', 25)
    assert rc == 0, (rc, root)
    assert (root/'passed').exists(), (root, (root/'failure').read_text() if (root/'failure').exists() else log[-2500:])
    records = wam_launch.records(log)
    states = [(r['created'],r['shown'],r['focused']) for r in records if r['record']=='test_editor_terminal']
    assert states[:4] == [(0,0,0),(1,1,1),(1,0,0),(1,1,1)], (states, root)
    assert states[-1][:2] == (1,1)
    snapshots = [r for r in records if r['record']=='test_editor_terminal']
    assert [r['maximizeEnabled'] for r in snapshots[:4]] == [1,0,1,0], snapshots
    assert all(r['toggleEnabled'] for r in snapshots[:4])
    assert snapshots[2]['openerRestored'], snapshots[2]
    assert [r['floating'] for r in records if r['record']=='test_editor_terminal'][-3:] == [1,0,0]
    keyed = next(r['commands'] for r in records if r['record']=='test_editor_commands')
    assert {c['key']: c['text'] for c in keyed if c['key'] in ('`','Meta+`')} == {
        '`':'Maximise Panel Under Pointer','Meta+`':'Terminal'}
    assert [r['swaps'] for r in records if r['record']=='test_editor_idle'] == [0], root
    assert (root/'Assembly.mp4').stat().st_size > 0
    assert (root/'starts').read_text().splitlines() == ['started']
    samples = {r['what']: r for r in records if r['record']=='test_editor_perf'}
    a, b = samples['idle0'], samples['idle1']
    cpu = (b['cpu_us'] - a['cpu_us']) * 100000 / (b['start_ns'] - a['start_ns'])
    print(f'Settled editor with terminal open: {cpu:.2f}% CPU, zero frame swaps')
    # Sample the terminal body below the header. Rendered default ink must
    # contrast with its background in both palettes.
    pixels = subprocess.check_output([opts.ffmpeg,'-v','error','-i',str(root/'panel.png'),
                                      '-vf','crop=iw/2:ih/8:24:ih*0.78','-pix_fmt','gray','-f','rawvideo','-'])
    ink = sum(v > 206 if opts.theme == 'dark' else v < 75 for v in pixels)
    assert ink > 150, (opts.theme, ink, root)
    assert 'Unable to assign' not in log and 'EditorTerminalDock.qml:' not in log, root
    shutil.copyfile(root/'panel.png',opts.output/f'terminal-{opts.theme}.png')
    print(f'{opts.theme} dock, focus, idle frames, socket mode and command/undo checks passed ({root})')


if __name__ == '__main__':
    if sys.argv[1:] == ['--inside']:
        try:
            exercise()
        except Exception:
            Path('failure').write_text(traceback.format_exc())
            raise
    else:
        parser = argparse.ArgumentParser()
        parser.add_argument('--app',required=True,type=Path)
        parser.add_argument('--ffmpeg',required=True)
        parser.add_argument('--output',required=True,type=Path)
        parser.add_argument('--theme',choices=['dark','light'],default='dark')
        run(parser.parse_args())
