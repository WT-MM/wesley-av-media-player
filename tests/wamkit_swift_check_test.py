"""Runs the WAMKitSwift overlay check quietly (muted, no window, no focus)."""
import argparse
import pathlib
import sys
import uuid

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402
import wamkit_http_server  # noqa: E402
import wamkit_tls  # noqa: E402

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
# Throwaway TLS material; the CA is trusted only through the identity-gated
# WAM_TEST_TRUSTED_CERTIFICATE seam of this run.
tls = wamkit_tls.make(output / 'tls')
env = wam_launch.seam_env(home, asset_sha256=wam_launch.sha256(a.media), candidate_id=wam_launch.sha256(a.check),
                          WAM_TEST_TRUSTED_CERTIFICATE=tls['ca'])
# Two loopback origins over the fixtures, started here and shut down below;
# the check plays from them and then this verifies what they were sent.
origin, partner = wamkit_http_server.start_pair(a.media.resolve().parent)
secure = {kind: wamkit_http_server.Server(a.media.resolve().parent, tls=tls[kind]).start()
          for kind in ('valid', 'expired', 'wronghost', 'untrusted')}
try:
    code, text = wam_launch.run(a.check, [a.media.resolve(), a.refused.resolve(), *(t.resolve() for t in a.tracks),
                                          origin.base, partner.base,
                                          *(secure[kind].base for kind in ('valid', 'expired', 'wronghost', 'untrusted'))],
                                env, output / 'log.txt', timeout=200)
finally:
    for server in (origin, partner, *secure.values()):
        server.shutdown()
print(text)
assert code == 0 and 'WAMKitSwift checks passed' in text, f'check exited {code}'
# URL credentials reached their own origin and never the redirect target.
sent = [auth for path, auth in origin.authorization if path == '/cross/tracks.mkv']
assert sent and all(auth and auth.startswith('Basic ') for auth in sent), origin.authorization
leaked = [entry for entry in partner.authorization if entry[1]]
assert not leaked, f'credentials forwarded cross-origin: {leaked}'
keys = [key for path, key in origin.api_keys if path == '/cross/tracks.mp4']
assert keys and all(key == 'test-key-123' for key in keys), origin.api_keys
leaked_keys = [entry for entry in partner.api_keys if entry[1]]
assert not leaked_keys, f'credential header forwarded cross-origin: {leaked_keys}'
print('credentials stayed on their origin across', len(partner.authorization), 'partner requests')
