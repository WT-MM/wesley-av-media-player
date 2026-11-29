"""Runs the WAMKitSwift overlay check quietly (muted, no window, no focus)."""
import argparse
import pathlib
import sys
import uuid

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402

p = argparse.ArgumentParser()
p.add_argument('--check', type=pathlib.Path, required=True)
p.add_argument('--media', type=pathlib.Path, required=True)
p.add_argument('--refused', type=pathlib.Path, required=True)
p.add_argument('--tracks', type=pathlib.Path, nargs=2, required=True)
p.add_argument('--output', type=pathlib.Path, required=True)
a = p.parse_args()
output = a.output / str(uuid.uuid4())
home = output / 'home'
home.mkdir(parents=True)
env = wam_launch.seam_env(home, asset_sha256=wam_launch.sha256(a.media), candidate_id=wam_launch.sha256(a.check))
code, text = wam_launch.run(a.check, [a.media.resolve(), a.refused.resolve(), *(t.resolve() for t in a.tracks)], env, output / 'log.txt', timeout=60)
print(text)
assert code == 0 and 'WAMKitSwift checks passed' in text, f'check exited {code}'
