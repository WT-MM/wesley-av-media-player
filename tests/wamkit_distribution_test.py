"""Builds the quick-start app against the archived package (zip binary target),
proving the distributable directory alone is enough for a consumer."""
import argparse
import os
import pathlib
import shutil
import subprocess
import sys

p = argparse.ArgumentParser()
p.add_argument('--source', type=pathlib.Path, required=True)
p.add_argument('--build', type=pathlib.Path, required=True)
a = p.parse_args()
build = a.build.resolve()
dist = build / 'wamkit-dist/wamkit'
subprocess.run([sys.executable, str(a.source / 'scripts/archive_wamkit.py'),
                '--xcframework', str(build / 'wamkit-swift-package/build/WAMKit.xcframework'),
                '--output', str(dist)], check=True)
checksum = subprocess.check_output(['swift', 'package', 'compute-checksum', str(dist / 'WAMKit.xcframework.zip')], text=True).strip()
assert checksum == (dist / 'WAMKit.xcframework.zip.checksum').read_text().strip()
assert checksum in (dist / 'Package.swift').read_text()
env = {k: v for k, v in os.environ.items() if not k.startswith('WAM')}
env.update(WAMKIT_PACKAGE=str(dist), CLANG_MODULE_CACHE_PATH=str(build / 'quickstart-modules'))
scratch = build / 'quickstart-dist'
# A fresh scratch: SwiftPM keeps an extracted binary artifact across rebuilds.
shutil.rmtree(scratch, ignore_errors=True)
subprocess.run(['swift', 'build', '--package-path', str(a.source / 'examples/WAMKitQuickStart'),
                '--scratch-path', str(scratch)], env=env, check=True)
products = scratch / 'debug'
assert '@rpath/WAMKit.framework/Versions/A/WAMKit' in subprocess.check_output(['otool', '-L', str(products / 'WAMKitQuickStart')], text=True)
framework = products / 'WAMKit.framework'
assert (framework / 'Versions/Current').is_symlink(), 'archive lost the framework symlinks'
assert any((framework / 'Versions/A/Frameworks').glob('libavformat-wamnative.*.dylib')), 'decoder closure missing'
subprocess.run(['codesign', '--verify', '--deep', '--strict', str(framework)], check=True)
print('Quick start built from the archived package; checksum', checksum)
