"""Runs the HTTP range reader stress check against a loopback server it starts."""
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / 'support'))
import wamkit_http_server  # noqa: E402

check, media = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]).resolve()
server = wamkit_http_server.Server(media.parent).start()
try:
    result = subprocess.run([str(check), f'{server.base}/range/{media.name}', str(media), str(2 << 20)],
                            capture_output=True, text=True, timeout=120)
finally:
    server.shutdown()
print(result.stdout, result.stderr)
assert result.returncode == 0 and 'http reader stress passed' in result.stdout, result.returncode
