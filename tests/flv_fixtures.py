"""FLVs as FFmpeg writes them, and a few only libavformat may read."""
import argparse, pathlib, subprocess
p = argparse.ArgumentParser()
p.add_argument('--root', required=True)
p.add_argument('--ffmpeg', required=True)
a = p.parse_args()
root = pathlib.Path(a.root)
root.mkdir(parents=True, exist_ok=True)
NO_B, B = ('-c:v', 'libx264', '-g', '25', '-bf', '0'), ('-c:v', 'libx264', '-g', '25', '-bf', '2')

def make(name, video=NO_B, audio=('-c:a', 'aac'), rate=48000, fps='25', extra=()):
    tone = f'aevalsrc=0.2*sin(2*PI*(200*t+100*t*t))|0.1*sin(880*t):s={rate}:d=4'
    subprocess.run([a.ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', f'testsrc2=size=160x96:rate={fps}:duration=4',
                    '-f', 'lavfi', '-i', tone, *video, *audio, *extra, '-fflags', '+bitexact', '-threads', '1',
                    str(root / name)], check=True, timeout=60)

make('plain.flv')
make('b-frames.flv', B)
make('cd-rate.flv', rate=44100)
make('ntsc.flv', B, fps='30000/1001')
make('picture-only.flv', B, ('-an',))
make('sound-only.flv', ('-vn',))
make('keyframe-index.flv', extra=('-flvflags', 'add_keyframe_index'))
make('no-duration.flv', extra=('-flvflags', 'no_duration_filesize'))
make('open-gop.flv', ('-c:v', 'libx264', '-x264-params', 'open-gop=1:keyint=25:bframes=3:scenecut=0'))
make('whole-hevc.flv', ('-c:v', 'libx265', '-x265-params', 'log-level=error:pools=1'))
make('whole-h263.flv', ('-c:v', 'flv1'))
make('whole-mp3.flv', audio=('-c:a', 'libmp3lame'), rate=44100)
data = (root / 'plain.flv').read_bytes()
(root / 'whole-cut.flv').write_bytes(data[:len(data) * 2 // 3])
