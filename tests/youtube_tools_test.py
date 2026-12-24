#!/usr/bin/env python3
"""WAM's own yt-dlp and Deno, end to end against a local fake of GitHub.

Usage: python3 tests/youtube_tools_test.py build/wam.app

A loopback HTTPS server (self-signed, trusted only through CURL_CA_BUNDLE)
stands in for the release assets and their checksum files; WAM_TEST_TOOLS_URL
points WAM's downloads at it. The "yt-dlp" and "Deno" it serves are shell
scripts that log every run. Each launch uses a throwaway HOME with system
tools hidden, so nothing on the machine or the network is touched. Covers:
decline, checksum mismatch, a truncated download, a redirect to plain http,
install (Deno passed to yt-dlp by an existing path), the three-day stamp for
yt-dlp -U and for Deno, a Deno update, and update-then-retry-once after an
extractor error. Requires a telemetry build and a logged-in GUI session.
"""
import argparse
import hashlib
import http.server
import io
import json
import os
import pathlib
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument('app', type=pathlib.Path)
parser.add_argument('--ffmpeg', default='ffmpeg')
args = parser.parse_args()
app = args.app.resolve()
executable = next((app / 'Contents/MacOS').iterdir())

VIDEO = 'aaaaaaaaaaa'
YTDLP = 'yt-dlp/yt-dlp/releases/latest/download/'
DENO = 'denoland/deno/releases/latest/download/'
DENO_ZIPS = ['deno-aarch64-apple-darwin.zip', 'deno-x86_64-apple-darwin.zip']


def fake_ytdlp(version, resolve_ok, update_to=None):
    """A yt-dlp stand-in: logs "<version> <args>", answers --version, -J, -U."""
    resolve = (f'cat "$FAKE_JSON"; exit 0' if resolve_ok else
               f'echo "ERROR: [youtube] {VIDEO}: Some player change broke this" >&2; exit 1')
    update = (f'/bin/cp -f "{update_to}" "$0"; echo "Updated yt-dlp to {version}.next"; exit 0'
              if update_to else f'echo "yt-dlp is up to date ({version})"; exit 0')
    return f'''#!/bin/sh
echo "{version} $*" >> "$FAKE_LOG"
for a in "$@"; do
  case "$a" in deno:*) [ -x "${{a#deno:}}" ] && echo "{version} deno-exists ${{a#deno:}}" >> "$FAKE_LOG";; esac
done
case " $* " in
  *" --version "*) echo {version}; exit 0;;
  *" -U "*) {update};;
  *" -J "*) {resolve};;
esac
exit 1
'''.encode()


def deno_zip(version):
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, 'w') as archive:
        info = zipfile.ZipInfo('deno')
        info.external_attr = 0o755 << 16
        archive.writestr(info, f'#!/bin/sh\necho "deno {version}"\n')
    return buffer.getvalue()


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Fake(http.server.BaseHTTPRequestHandler):
    """Serves `routes`: path -> bytes, ('redirect', url) or ('truncate', bytes)."""
    routes = {}
    hits = []

    def do_GET(self):
        path = self.path.lstrip('/')
        Fake.hits.append(path)
        route = Fake.routes.get(path)
        if route is None:
            self.send_error(404)
        elif isinstance(route, tuple) and route[0] == 'redirect':
            self.send_response(302)
            self.send_header('Location', route[1])
            self.end_headers()
        elif isinstance(route, tuple) and route[0] == 'truncate':
            self.send_response(200)
            self.send_header('Content-Length', str(len(route[1])))
            self.end_headers()
            self.wfile.write(route[1][:len(route[1]) // 2])
            self.wfile.flush()
            self.close_connection = True
        else:
            self.send_response(200)
            self.send_header('Content-Length', str(len(route)))
            self.end_headers()
            self.wfile.write(route)

    def log_message(self, *_):
        pass


failures = []


def check(condition, message):
    print(('ok   ' if condition else 'FAIL ') + message)
    if not condition:
        failures.append(message)


with tempfile.TemporaryDirectory(prefix='wam-youtube-tools-') as root:
    root = pathlib.Path(root)
    cert, key = root / 'cert.pem', root / 'key.pem'
    subprocess.run(['/usr/bin/openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-keyout', str(key), '-out', str(cert), '-subj', '/CN=127.0.0.1',
                    '-addext', 'subjectAltName=IP:127.0.0.1'], check=True, capture_output=True, timeout=60)
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Fake)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    base = f'https://127.0.0.1:{server.server_address[1]}/'
    threading.Thread(target=server.serve_forever, daemon=True).start()

    info = root / 'info.json'
    info.write_text(json.dumps({'id': VIDEO, 'title': 'Fake video', 'duration': 5, 'formats': [
        {'format_id': '18', 'protocol': 'https', 'url': 'https://127.0.0.1:1/none.mp4',
         'vcodec': 'avc1.42001E', 'acodec': 'mp4a.40.2', 'height': 360}]}))
    scripts = root / 'scripts'
    scripts.mkdir()
    good_v2 = scripts / 'v2-good'
    good_v2.write_bytes(fake_ytdlp('v2', True))
    broken_v2 = scripts / 'v2-broken'
    broken_v2.write_bytes(fake_ytdlp('v2', False))

    def serve(ytdlp, deno=deno_zip('1'), ytdlp_sum=None, ytdlp_route=None, sums_route=None):
        Fake.routes = {YTDLP + 'yt-dlp_macos': ytdlp_route or ytdlp,
                       YTDLP + 'SHA2-256SUMS': sums_route or
                       f'{"0" * 64}  yt-dlp\n{ytdlp_sum or sha(ytdlp)}  yt-dlp_macos\n'.encode()}
        for name in DENO_ZIPS:
            Fake.routes[DENO + name] = deno
            Fake.routes[DENO + name + '.sha256sum'] = f'{sha(deno)}  {name}\n'.encode()
        Fake.hits = []

    def launch(name, consent='accept', quit_ms=9000, sources=None, **extra):
        home = root / name
        home.mkdir(exist_ok=True)
        Fake.hits = []
        log = home / 'fake.log'
        env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=quit_ms, WAM_TEST_NOTICE_TRACE=1,
                                  WAM_TEST_NO_SYSTEM_TOOLS=1, WAM_TEST_DOWNLOAD_CONSENT=consent, QT_QPA_PLATFORM='cocoa',
                                  WAM_TEST_TOOLS_URL=base, CURL_CA_BUNDLE=str(cert),
                                  FAKE_LOG=str(log), FAKE_JSON=str(info), **extra)
        if sources is None:
            sources = [f'https://www.youtube.com/watch?v={VIDEO}']
        code, text = wam_launch.run(executable, sources, env,
                                    home / 'stderr.log', quit_ms / 1000 + 30)
        check(code == 0, f'{name}: WAM exits cleanly ({code})')
        errors = [r.get('error', '') for r in wam_launch.records(text) if r.get('record') == 'notice_state']
        runs = log.read_text().splitlines() if log.exists() else []
        return home, text, ' | '.join(e for e in errors if e), runs

    def tools(home):
        return home / 'Library/Application Support/WAM/Tools'

    def aged(path, hours):
        stamp = time.time() - hours * 3600
        os.utime(path, (stamp, stamp))

    v1_good = fake_ytdlp('v1', True)

    # Decline: nothing is fetched, nothing installed, the open says why.
    serve(v1_good)
    home, text, errors, runs = launch('decline', consent='decline')
    check(not Fake.hits, f'decline: nothing requested ({Fake.hits})')
    check('need yt-dlp' in errors, f'decline: the open explains ({errors!r})')
    check(not (tools(home) / 'yt-dlp').exists() and not runs, 'decline: nothing installed or run')
    # Declining the yt-dlp-and-Deno sheet is not a no to Deno: opening the
    # link again in the same launch and accepting installs both.
    home, text, errors, runs = launch('decline-then-accept', consent='decline,accept',
                                      WAM_TEST_WINDOW_SCRIPT=f'load:0:https://www.youtube.com/watch?v={VIDEO}@3000')
    check((tools(home) / 'yt-dlp').exists() and (tools(home) / 'deno').exists(),
          'decline then accept: yt-dlp and Deno both installed')

    # Checksum mismatch: downloaded, refused, deleted, never executed.
    serve(v1_good, ytdlp_sum=sha(b'something else'))
    home, text, errors, runs = launch('mismatch')
    check(YTDLP + 'yt-dlp_macos' in Fake.hits, 'mismatch: the file was downloaded')
    check('did not match its published checksum and was deleted' in errors, f'mismatch: clear error ({errors!r})')
    leftovers = sorted(p.name for p in tools(home).iterdir()) if tools(home).exists() else []
    check(leftovers == [], f'mismatch: Tools dir left empty ({leftovers})')
    check(not runs, f'mismatch: nothing executed ({runs})')

    # A truncated download (connection closed early) is an error and leaves nothing.
    serve(v1_good, ytdlp_route=('truncate', v1_good))
    home, text, errors, runs = launch('truncated')
    leftovers = sorted(p.name for p in tools(home).iterdir()) if tools(home).exists() else []
    check('Could not download yt-dlp' in errors, f'truncated: error ({errors!r})')
    check(leftovers == [] and not runs, f'truncated: nothing installed or run ({leftovers}, {runs})')

    # A redirect to plain http is refused (curl --proto-redir =https).
    serve(v1_good, sums_route=('redirect', f'http://127.0.0.1:{server.server_address[1]}/plain'))
    home, text, errors, runs = launch('http-redirect')
    check('no published checksum' in errors, f'http redirect: refused ({errors!r})')
    check(YTDLP + 'yt-dlp_macos' not in Fake.hits and not runs, 'http redirect: binary never fetched or run')

    # Install, through an https redirect as GitHub's CDN does. Startup also
    # clears earlier partial work, removing symlinks without following them.
    serve(v1_good, ytdlp_route=('redirect', base + 'cdn/yt-dlp_macos'))
    Fake.routes['cdn/yt-dlp_macos'] = v1_good
    outside = root / 'outside'
    outside.mkdir()
    (outside / 'keep').write_text('keep')
    home = root / 'install'
    tools(home).mkdir(parents=True)
    (tools(home) / '.download-yt-dlp_macos').write_text('partial')
    (tools(home) / '.unpack-deno').mkdir()
    (tools(home) / '.unpack-x').symlink_to(outside)
    cache = home / 'Library/Caches/Wesley Maa/WAM/YouTube'
    cache.mkdir(parents=True)
    (cache / '.part-zzzzzzzzzzz').symlink_to(outside)
    home, text, errors, runs = launch('install')
    managed_deno = tools(home) / 'deno'
    check((tools(home) / 'yt-dlp').exists() and managed_deno.exists(), 'install: yt-dlp and Deno installed')
    check(os.access(tools(home) / 'yt-dlp', os.X_OK) and os.access(managed_deno, os.X_OK), 'install: executable')
    resolve = [r for r in runs if ' -J ' in f' {r} ']
    check(len(resolve) == 1 and f'--js-runtimes deno:{managed_deno}' in resolve[0],
          f'install: yt-dlp -J got --js-runtimes deno:<WAM Deno> ({resolve})')
    check(f'v1 deno-exists {managed_deno}' in runs, 'install: the Deno path given to yt-dlp exists')
    check(not any(' -U' in r for r in runs), 'install: fresh copy, no -U')
    names = {p.name for p in tools(home).iterdir()}
    check({'.update-checked', '.deno-checked', '.deno.sha256'} <= names, f'install: stamps written ({names})')
    check(not names & {'.download-yt-dlp_macos', '.unpack-deno', '.unpack-x'}, 'install: stale partial work cleared')
    check(not (cache / '.part-zzzzzzzzzzz').is_symlink() and (outside / 'keep').exists(),
          'install: a symlinked stale work dir is unlinked, its target untouched')
    check(f'into {cache}' in text or 'caching format' not in text,
          'install: the cache lives under the test HOME, not the real one')

    # The three-day stamps: 71 h old, nothing runs; 73 h old, both check.
    for stamp in ('.update-checked', '.deno-checked'):
        aged(tools(home) / stamp, 71)
    (home / 'fake.log').unlink()
    _, text, errors, runs = launch('install')
    check(not any(' -U' in r for r in runs), 'stamp 71 h: no yt-dlp -U')
    check(not any(h.endswith('.sha256sum') for h in Fake.hits), 'stamp 71 h: no Deno check')

    for stamp in ('.update-checked', '.deno-checked'):
        aged(tools(home) / stamp, 73)
    (home / 'fake.log').unlink()
    _, text, errors, runs = launch('install')
    check(any(r.startswith('v1 --ignore-config -U') for r in runs), f'stamp 73 h: yt-dlp -U ran ({runs})')
    check(time.time() - (tools(home) / '.update-checked').stat().st_mtime < 120, 'stamp 73 h: stamp renewed')
    check(any(h.endswith('.sha256sum') for h in Fake.hits) and 'Deno update not needed' in text,
          'stamp 73 h: Deno checked, same checksum, not downloaded')
    check(not any(h.endswith('.zip') for h in Fake.hits), 'stamp 73 h: no Deno zip fetched')

    # A newer Deno is published: the next due check installs it.
    serve(v1_good, deno=deno_zip('2'))
    aged(tools(home) / '.deno-checked', 73)
    _, text, errors, runs = launch('install')
    check('Deno update installed' in text and b'deno 2' in managed_deno.read_bytes(),
          'Deno update: the new published build is installed')
    check((tools(home) / '.deno.sha256').read_text() == sha(deno_zip('2')), 'Deno update: record renewed')

    # Extractor error: update WAM's copy (older fake -> newer fake), retry once.
    serve(fake_ytdlp('v1', False, update_to=good_v2))
    home, text, errors, runs = launch('retry')
    order = [r.split()[0] + (' -U' if ' -U' in r else ' -J' if ' -J ' in f' {r} ' else '') for r in runs
             if ' -U' in r or ' -J ' in f' {r} ']
    check(order == ['v1 -J', 'v1 -U', 'v2 -J'], f'retry: -J fails, -U installs v2, v2 -J ({order})')
    check(b'v2' in (tools(home) / 'yt-dlp').read_bytes(), 'retry: the newer copy is installed')
    # (The fake stream URL itself does not play; only the open must succeed.)
    check('Could not open this YouTube video' not in errors, f'retry: the open succeeds ({errors!r})')

    # ...but only once: a still-broken newer copy shows the error.
    serve(fake_ytdlp('v1', False, update_to=broken_v2))
    home, text, errors, runs = launch('retry-once')
    order = [r.split()[0] + (' -U' if ' -U' in r else ' -J') for r in runs if ' -U' in r or ' -J ' in f' {r} ']
    check(order == ['v1 -J', 'v1 -U', 'v2 -J'], f'retry once: no second update ({order})')
    check('Could not open this YouTube video' in errors, f'retry once: the error is shown ({errors!r})')

    # Play the extractor's answer from a plain HTTP loopback media server.
    # The second launch reopens the very same watch URL via a cached file.
    watch = f'https://www.youtube.com/watch?v={VIDEO}'
    serve(v1_good)
    clip = root / 'next.mkv'
    subtitle = root / 'caption.srt'
    subtitle.write_text('1\n00:00:00,000 --> 00:00:19,900\nLocal caption\n')
    subprocess.run([args.ffmpeg, '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
                    'color=black:size=160x90:rate=12', '-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=mono',
                    '-i', str(subtitle), '-t', '20', '-map', '0:v', '-map', '1:a', '-map', '1:a',
                    '-map', '2:s', '-c:v', 'libx264', '-c:a', 'pcm_s16le', '-c:s', 'srt',
                    '-metadata:s:s:0', 'language=eng', str(clip)], check=True, timeout=60)
    Fake.routes['video.mkv'] = clip.read_bytes()
    media_server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Fake)
    threading.Thread(target=media_server.serve_forever, daemon=True).start()
    metadata = json.loads(info.read_text())
    metadata.update(duration=20, chapters=[{'start_time': 0, 'title': 'Opening'},
                                           {'start_time': 8, 'title': 'Second chapter'}])
    metadata['formats'][0]['url'] = f'http://127.0.0.1:{media_server.server_port}/video.mkv'
    info.write_text(json.dumps(metadata))

    def rows(log, kind):
        return [r for r in wam_launch.records(log) if r.get('record') == 'test_' + kind]

    home = root / 'playback'
    state_dir = home / 'Library/Application Support/WAM'
    state_dir.mkdir(parents=True)
    state = state_dir / 'state.tsv'
    state.write_text('youtube_cache 0\nremember_queue 1\n')
    _, text, _, runs = launch('playback', quit_ms=10000, sources=[watch + '&t=8'],
                              WAM_TEST_WINDOW_SCRIPT='pause:0@4500,nowplaying@500,menu@1,'
                                                     'action:0:subtitleDelayLater@1,report@500')
    first = rows(text, 'window')
    check(first and 8 <= first[-1]['pos'] < 15, 'the stream honors its link offset')
    check(any(r['title'] == 'Fake video' for r in rows(text, 'nowplaying')), 'stream title in Now Playing')
    check(any(r['titles'] == ['Opening', 'Second chapter'] for r in rows(text, 'chapters')),
          'the stream exposes the extractor chapters')
    check(any(r['title'] == 'File > Open Recent' and 'Fake video' in r['items'] for r in rows(text, 'menu')),
          'Open Recent shows the resolved title')
    saved = state.read_text()
    check(all(f'{record} "{watch}"' in saved for record in ('queue', 'memory', 'position')) and '.edl' not in saved,
          'queue, memory and resume use the watch URL')
    check(not any('--cookies' in run for run in runs), 'no cookie arguments in a default open')
    media_server.shutdown()
    media_server.server_close()

    cache = home / 'Library/Caches/Wesley Maa/WAM/YouTube'
    cache.mkdir(parents=True, exist_ok=True)
    (cache / f'{VIDEO}.mkv').write_bytes(clip.read_bytes())
    (cache / f'{VIDEO}.mkv.wam-cache').write_text(f'{clip.stat().st_size}\nFake video')
    # Cache eviction is enabled on launch; enable keeping the staged copy.
    state.write_text(state.read_text().replace('youtube_cache 0', 'youtube_cache 1'))
    _, text, _, _ = launch('playback', quit_ms=12500, sources=[],
                           WAM_TEST_WINDOW_SCRIPT='menu@600,menuclick:Open Recent>Fake video@1,'
                               'pip:0@1700,pause:0@1,report@400,nowplaying@1,menu@1,'
                               'menuclick:Track 2@10,menuclick:English@1400,report@600,'
                               f'drop:0:{watch};{clip}@1,gototime:0:18@2000,play:0@200,report@3500,nowplaying@1')
    windows = rows(text, 'window')
    check(len(windows) == 3 and windows[0]['pip'] and 7 <= windows[0]['pos'] < 18,
          'Open Recent reopens the cached video in PiP at the stream resume point')
    check(any(abs(r['delay'] - 0.1) < 0.001 for r in rows(text, 'subtitles')),
          'subtitle delay follows the video from the stream to its cached copy')
    check(len(rows(text, 'audio')) >= 2 and rows(text, 'audio')[1]['active'] == 1 and
          rows(text, 'subtitles')[1]['active'] != -1, 'audio and subtitle menu selections work in PiP')
    check(windows and windows[-1]['pip'] and windows[-1]['source'] == clip.name and
          rows(text, 'queue')[-1]['current'] == 1, 'EOF advances the mixed queue inside the same PiP window')
    check([r['title'] for r in rows(text, 'nowplaying')] == ['Fake video', clip.name],
          'Now Playing follows the cached video and its successor')

    server.shutdown()

if failures:
    print(f'{len(failures)} failure(s)')
    sys.exit(1)
print('youtube tools: all checks passed')
