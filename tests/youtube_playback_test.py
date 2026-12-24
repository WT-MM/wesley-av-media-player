#!/usr/bin/env python3
"""YouTube links through the cache folder and the play queue, on loopback only.

Usage: python3 tests/youtube_playback_test.py build/wam.app

WAM_YT_DLP names a shell script that answers from local JSON files and copies
a generated clip as its "download"; streams come from a loopback HTTP server.
Every launch has a throwaway HOME, whose cache folder is the only one WAM can
touch. Requires a telemetry build and a logged-in GUI session.
"""
import argparse
import http.server
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent / 'support'))
import wam_launch  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument('app', type=pathlib.Path)
parser.add_argument('--ffmpeg', default='ffmpeg')
args = parser.parse_args()
executable = next((args.app.resolve() / 'Contents/MacOS').iterdir())

FAKE_YTDLP = '''#!/bin/sh
echo "$*" >> "$FAKE_DIR/log"
for last; do :; done
case " $* " in
  *" --version "*) echo fake;;
  *" --load-info-json "*)
    while [ "$1" != "-o" ]; do shift; done
    file="${2%.*}.mkv"
    /bin/cp "$FAKE_DIR/clip.mkv" "$file" && echo "$file";;
  *" -J "*)
    id="${last##*v=}"
    [ -f "$FAKE_DIR/$id.json" ] || { echo "ERROR: [youtube] $id: Video unavailable" >&2; exit 1; }
    /bin/cat "$FAKE_DIR/$id.json";;
esac
'''
MINE = b'the user made this'

failures = []


def check(condition, message):
    print(('ok   ' if condition else 'FAIL ') + message)
    if not condition:
        failures.append(message)


def video(letter):
    return letter * 11


def watch(letter, start=None):
    return f'https://www.youtube.com/watch?v={video(letter)}' + (f'&t={start}' if start else '')


def rows(log, kind):
    return [r for r in wam_launch.records(log) if r.get('record') == 'test_' + kind]


def errors(log):
    return ' | '.join(r['error'] for r in wam_launch.records(log) if r.get('record') == 'notice_state' and r['error'])


class Media(http.server.BaseHTTPRequestHandler):
    clip = b''

    def do_GET(self):
        # Seekable, as YouTube's own servers are.
        first = int((self.headers.get('Range') or 'bytes=0-').split('=')[1].split('-')[0])
        self.send_response(206)
        self.send_header('Content-Range', f'bytes {first}-{len(Media.clip) - 1}/{len(Media.clip)}')
        self.send_header('Content-Length', str(len(Media.clip) - first))
        self.end_headers()
        try:
            self.wfile.write(Media.clip[first:])
        except OSError:
            pass  # the player closed the stream

    def log_message(self, *_):
        pass


with tempfile.TemporaryDirectory(prefix='wam-youtube-playback-') as root:
    root = pathlib.Path(root)
    fake = root / 'fake'
    fake.mkdir()
    ytdlp, deno = fake / 'yt-dlp', fake / 'deno'
    ytdlp.write_text(FAKE_YTDLP)
    deno.write_text('#!/bin/sh\n')
    ytdlp.chmod(0o755)
    deno.chmod(0o755)
    subprocess.run([args.ffmpeg, '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'color=black:size=160x90:rate=12',
                    '-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=mono', '-t', '60', '-c:v', 'libx264', '-g', '12',
                    '-c:a', 'pcm_s16le', str(fake / 'clip.mkv')], check=True, timeout=60)
    Media.clip = (fake / 'clip.mkv').read_bytes()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Media)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def publish(letter, title, size=None):
        """Makes the fake yt-dlp resolve `letter`; any other id is unavailable."""
        (fake / f'{video(letter)}.json').write_text(json.dumps(
            {'id': video(letter), 'title': title, 'duration': 60, 'formats': [
                {'format_id': '18', 'protocol': 'https', 'vcodec': 'avc1.42001E', 'acodec': 'mp4a.40.2', 'height': 360,
                 'url': f'http://127.0.0.1:{server.server_port}/{letter}.mkv',
                 'filesize': size or len(Media.clip)}]}))

    def new_home(name, state=''):
        home = root / name
        cache = home / 'Library/Caches/Wesley Maa/WAM/YouTube'
        support = home / 'Library/Application Support/WAM'
        cache.mkdir(parents=True)
        support.mkdir(parents=True)
        (support / 'state.tsv').write_text(state)
        return home, cache

    def aged(path, days):
        stamp = time.time() - days * 86400
        os.utime(path, (stamp, stamp))

    def cached(cache, letter, title, days=0.0):
        """A download as WAM leaves it: the file and WAM's record of it."""
        path = cache / f'{video(letter)}.mkv'
        path.write_bytes(Media.clip)
        (cache / f'{path.name}.wam-cache').write_text(f'{len(Media.clip)}\n{title}')
        aged(path, days)
        return path

    def launch(home, sources, script, quit_ms):
        log = fake / 'log'
        log.unlink(missing_ok=True)
        env = wam_launch.seam_env(home, WAM_TEST_QUIT_AFTER_MS=quit_ms, WAM_TEST_NOTICE_TRACE=1,
                                  WAM_TEST_NO_SYSTEM_TOOLS=1, QT_QPA_PLATFORM='cocoa', WAM_TEST_WINDOW_SCRIPT=script,
                                  WAM_YT_DLP=ytdlp, WAM_DENO=deno, FAKE_DIR=fake)
        code, text = wam_launch.run(executable, sources, env, home / 'stderr.log', quit_ms / 1000 + 30)
        check(code == 0, f'{home.name}: WAM exits cleanly ({code})')
        runs = log.read_text().splitlines() if log.exists() else []
        return text, ['version' if '--version' in run else 'download' if '--load-info-json' in run
                      else 'resolve ' + run[-11:] for run in runs]

    # The cache folder can hold the user's files. WAM plays, replaces and
    # deletes only what it recorded there, and suggests saving elsewhere.
    home, cache = new_home('cache')
    playing = cached(cache, 'a', 'A/B: the "title"')
    expired = cached(cache, 'b', 'Expired', days=10)
    cleared = cached(cache, 'c', 'Cleared')
    replaced = cached(cache, 'e', 'Saved over', days=10)
    replaced.write_bytes(MINE)
    publish('d', 'Downloaded')
    users = [cache / f'{video("a")}-wam.mp4', cache / f'{video("a")}.srt', cache / 'holiday.mp4',
             cache / f'{video("d")}.srt', cache / f'{video("d")}.mkv', replaced]
    for path in users:
        path.write_bytes(MINE)
        aged(path, 10)
    text, runs = launch(home, [watch('a')],
                        f'outputs:0@3000,clearcache@200,load:0:{watch("d")}@200,report@3500', 8500)
    kept = [path.name for path in users if path.exists() and path.read_bytes() == MINE]
    check(len(kept) == len(users), f'cache: every user file survives expiry, Clear Cache and a download ({kept})')
    check(not expired.exists() and not cleared.exists(), 'cache: recorded files still expire and clear')
    check(playing.exists(), 'cache: Clear Cache leaves the open video')
    outputs = rows(text, 'outputs')
    movies = [pathlib.Path(outputs[0][key]) for key in ('export', 'captions')] if outputs else []
    check([p.name for p in movies] == ['A-B- the "title"-wam.mp4', 'A-B- the "title".srt'] and
          all(p.parent.name == 'Movies' for p in movies),
          f'cache: Export and Save Captions suggest Movies and the title ({outputs})')
    check(f'resolve {video("d")}' in runs and rows(text, 'window')[-1]['source'] == f'{video("d")}.edl',
          f'cache: a file WAM did not record is not played as the cached video ({runs})')

    # A download is recorded, so the next open of the link plays it.
    home, cache = new_home('download')
    text, runs = launch(home, [watch('d')], f'load:0:{watch("d")}@3500,report@2500,'
                                             f'load:0:{cache}/{video("d")}.mkv@1,outputs:0@1500,prefs@1', 9500)
    record = cache / f'{video("d")}.mkv.wam-cache'
    check((cache / f'{video("d")}.mkv').exists() and record.exists() and
          record.read_text().splitlines()[1:] == ['Downloaded'],
          'download: the finished file is recorded with its title')
    check(runs.count(f'resolve {video("d")}') == 1 and rows(text, 'window')[-1]['source'] == f'{video("d")}.mkv',
          f'download: the second open plays the cached file ({runs})')
    check([pathlib.Path(r['captions']).parent.name for r in rows(text, 'outputs')] == ['Movies'],
          'download: a cached file opened by its path still suggests Movies')
    check(runs.count('version') == 1, f'download: Preferences, and only it, asks yt-dlp for its version ({runs})')

    # A video that cannot fit the limit is not downloaded, and what is cached stays.
    home, cache = new_home('limit', 'youtube_cache_mb 500\n')
    small = cached(cache, 'a', 'Small')
    publish('g', 'Huge', size=600_000_000)
    text, runs = launch(home, [watch('g')], 'report@6000', 7500)
    check(rows(text, 'window')[-1]['pos'] > 0, 'limit: the large video streams')
    check('download' not in runs and small.exists(),
          f'limit: it is not downloaded and nothing is evicted for it ({runs})')

    # A queue of links: t= offsets, a failed entry, and what a stream refuses.
    home, cache = new_home('queue', 'youtube_cache 0\n')
    publish('f', 'First')
    publish('h', 'Second')
    publish('i', 'Added')
    saved = root / 'saved'
    saved.mkdir()
    text, runs = launch(home, [], f'drop:0:{watch("f", 8)};{watch("h", 20)};{watch("x")}@1000,'
                                  f'report@5000,outputs:0@1,captions:0:{saved}/a.srt@1,export:0:{saved}/a.mp4@300,'
                                  'action:0:nextFile@300,report@5000,'
                                  'queueop:0:jump:2@1,queueop:0:jump:2@2000,report@3000,'
                                  f'queueop:0:add:{watch("i", 40)}@1,queueop:0:jump:3@1,report@5000', 23500)
    at = [r['pos'] for r in rows(text, 'window')]
    check(runs.count(f'resolve {video("x")}') == 2, f'queue: clicking a failed entry again retries it ({runs})')
    check(len(at) == 4 and 8 <= at[0] < 20 and 20 <= at[1] < 35 and 40 <= at[3] < 55,
          f'queue: each dropped or added link starts at its t= ({at})')
    check(len(at) == 4 and at[2] > at[1], f'queue: the video still playing is not restarted by that click ({at})')
    check('Save network media locally before generating captions.' in errors(text) and
          'Save network media locally before exporting an edited copy.' in errors(text) and not list(saved.iterdir()),
          f'stream: Export and Generate Captions ask for a local copy ({errors(text)!r})')
    check([r['finder'] for r in rows(text, 'outputs')] == [0], 'stream: Show in Finder is not offered')
    check('version' not in runs, f'queue: opening a link starts yt-dlp only to resolve it ({runs})')

    server.shutdown()

if failures:
    print(f'{len(failures)} failure(s)')
    sys.exit(1)
print('youtube playback: all checks passed')
