"""Runs the README's Swift quick start as written and checks what it built.

The shell block runs from the checkout root with BUILD set to this build tree;
only its final line (launching the GUI) is skipped. The Swift block must be the
sample's source byte for byte, so the README cannot drift from what compiles."""
import argparse
import os
import pathlib
import re
import subprocess

p = argparse.ArgumentParser()
p.add_argument('--source', type=pathlib.Path, required=True)
p.add_argument('--build', type=pathlib.Path, required=True)
a = p.parse_args()
readme = (a.source / 'docs/wamkit/README.md').read_text()


def block(marker):
    match = re.search(r'<!-- quickstart:' + marker + r' -->\n```\w+\n(.*?)```', readme, re.S)
    assert match, 'README quick-start block missing: ' + marker
    return match.group(1)


swift = re.search(r'<!-- quickstart:swift (\S+) -->', readme)
assert swift, 'README quick-start Swift marker missing'
assert block(r'swift \S+') == (a.source / swift.group(1)).read_text(), \
    f'README Swift quick start differs from {swift.group(1)}'

lines = block('shell').splitlines()
assert lines[0].startswith('BUILD=') and 'quickstart/debug/WAMKitQuickStart' in lines[-1], lines
script = '\n'.join(['set -eu', f'BUILD={a.build.resolve()}', *lines[1:-1]])
env = {k: v for k, v in os.environ.items() if not k.startswith('WAM')}
env['CLANG_MODULE_CACHE_PATH'] = str(a.build.resolve() / 'quickstart-modules')
subprocess.run(['/bin/sh', '-c', script], cwd=a.source, env=env, check=True)

products = a.build.resolve() / 'quickstart/debug'
executable = products / 'WAMKitQuickStart'
links = subprocess.check_output(['otool', '-L', str(executable)], text=True)
assert '@rpath/WAMKit.framework/Versions/A/WAMKit' in links, links
symbols = subprocess.check_output(['nm', '-u', str(executable)], text=True)
assert '_wam_player_create' in symbols, 'quick start does not reach the C ABI'
framework = products / 'WAMKit.framework'
assert (framework / 'Versions/A/WAMKit').is_file(), 'framework not placed beside the app'
assert any((framework / 'Versions/A/Frameworks').glob('libavformat-wamnative.*.dylib')), \
    'framework decoder closure missing beside the app'
print('README quick start ran; WAMKitQuickStart links WAMKit through WAMKitSwift')
