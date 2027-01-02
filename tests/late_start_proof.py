"""Sound or picture that starts late, in every container that WAM reads itself and
every codec it plays there: the sound of the app's own sources against ffmpeg's, sample by sample,
from the start, inside the silence, and after seeks. Each kind of file has one of the
late starts in an ordinary run, and every one with WAM_TEST_FULL=1."""
import argparse, json, os, pathlib, subprocess
from fractions import Fraction
import numpy as np
p = argparse.ArgumentParser()
for name in ('root', 'probe', 'ffmpeg', 'ffprobe'):
    p.add_argument('--' + name, required=True)
a = p.parse_args()
root = pathlib.Path(a.root)
root.mkdir(parents=True, exist_ok=True)

def run(*command):
    r = subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, (command, r.stderr[-600:])
    return r

def make(name, codec, sound=0, picture=0, rate=48000, video=('-bf', '2'), extra=()):
    tone = f'aevalsrc=0.2*sin(2*PI*(200*t+100*t*t))|0.1*sin(880*t):s={rate}:d=3'
    run(a.ffmpeg, '-nostdin', '-v', 'error', '-y', '-itsoffset', picture, '-f', 'lavfi', '-i', 'testsrc2=size=160x96:rate=30:duration=3',
        '-itsoffset', sound, '-f', 'lavfi', '-i', tone, '-map', '0', '-map', '1', '-c:v', 'libx264', '-preset', 'veryfast', '-g', '30',
        '-pix_fmt', 'yuv420p', *video, '-c:a', *codec.split(), *extra, root / name)
    return root / name

def ffmpeg_sound(path):
    """Its samples, and the time of the first on the clock that the app shows."""
    info = json.loads(run(a.ffprobe, '-v', 'error', '-select_streams', 'a:0', '-read_intervals', '%+#8', '-show_frames', '-show_streams',
                          '-of', 'json', path).stdout)
    stream, frame = info['streams'][0], info['frames'][0]
    rate, start = int(stream['sample_rate']), Fraction(frame.get('best_effort_timestamp', frame.get('pts'))) * Fraction(stream['time_base'])
    if path.suffix == '.ts':  # The reader counts from the first of its streams.
        starts = json.loads(run(a.ffprobe, '-v', 'error', '-show_entries', 'stream=start_time', '-of', 'json', path).stdout)['streams']
        start -= min(Fraction(s['start_time']) for s in starts)
    raw = run(a.ffmpeg, '-nostdin', '-v', 'error', '-y', '-i', path, '-map', '0:a:0', '-f', 'f32le', root / 'want.f32')
    return rate, max(0, int(start * rate + Fraction(1, 2))), np.fromfile(root / 'want.f32', '<f4').reshape(-1, 2)

late_starts = [(.05, 0), (.1, 0), (1.3, 0), (0, .05)]  # of the sound, and of the picture
full = 'WAM_TEST_FULL' in os.environ
checked = 0
# `after` is how far a decoder may be from a continuous decode right after a seek:
# only AAC, AC-3 and the lossless codecs are back at once.
for number, (name, codec, after, options) in enumerate([
    ('aac.mkv', 'aac', .002, {}), ('aac-44k.mkv', 'aac', .002, dict(rate=44100)), ('ac3.mkv', 'ac3', .002, {}),
    ('flac-44k.mkv', 'flac', 1e-4, dict(rate=44100)), ('pcm.mkv', 'pcm_s16le', 1e-4, {}), ('opus.mkv', 'libopus', .05, {}),
    # Written as they are made: no length and no index.
    ('opus-live.mkv', 'libopus', .05, dict(extra=('-live', '1'))), ('aac-live.mkv', 'aac', .002, dict(extra=('-live', '1'))),
    ('mp3.mkv', 'libmp3lame', .25, {}), ('aac.ts', 'aac', .002, {}), ('aac.flv', 'aac', .002, dict(video=('-bf', '0'))),
    ('aac-b-44k.flv', 'aac', .002, dict(rate=44100)),
    ('aac-fragmented.mp4', 'aac', .002, dict(extra=('-movflags', 'frag_keyframe+empty_moov+delay_moov+default_base_moof')))]):
    for sound, picture in late_starts if full else [late_starts[number % 4]]:
        path = make(f'sound-{sound}-picture-{picture}-{name}', codec, sound, picture, **options)
        rate, start, want = ffmpeg_sound(path)
        end = Fraction(start + len(want), rate)
        for target in ['0', '1/50', '9/200', str(Fraction(start + 1, rate)), '1/7', '1', '9/4', str(end - Fraction(1, 500))]:
            value = Fraction(target) * rate
            first = max(start, -(-value.numerator // value.denominator)) - start
            # Its exit code also asks that the sound fills the track's length, which
            # in a transport stream is the length of the file.
            r = subprocess.run([a.probe, path, root / 'got.f32', target], capture_output=True, text=True, timeout=60)
            assert r.stderr.rstrip().endswith('drained=1 error='), (path.name, target, r.stderr[-300:])
            got = np.fromfile(root / 'got.f32', '<f4').reshape(-1, 2)
            # A fragmented MP4's and AC-3's encoder priming is heard, or is silence, in front of ffmpeg's first sample.
            lead = len(got) - (len(want) - first)
            case = (path.name, target, f'start {start}', f'{len(got)} of {len(want) - first} samples')
            assert lead == 0 or (first == 0 and 0 < lead <= 2112), case
            difference = float(np.max(np.abs(got[max(lead, 0):] - want[first:]))) if len(got) else 0.
            continuous = first == 0 or target in ('1/50', '9/200')
            assert difference < (.002 if continuous else after), (*case, f'differs by {difference}')
            checked += 1
        path.unlink()
print(f'late starts: {checked} positions exact against ffmpeg')
