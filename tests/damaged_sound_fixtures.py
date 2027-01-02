#!/usr/bin/env python3
"""The same sound in many codecs, next to a picture: damaged_sound_fixtures.py <ffmpeg> <directory>."""
import subprocess
import sys
from pathlib import Path

ffmpeg, root = sys.argv[1], Path(sys.argv[2])
root.mkdir(parents=True, exist_ok=True)
SOUND = ['-f', 'lavfi', '-i', 'aevalsrc=0.3*sin(2*PI*330*t)+0.01*random(0)|0.3*sin(2*PI*440*t)+0.01*random(1):s=48000:d=30:c=stereo']


def run(*args):
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', *args], check=True, stdin=subprocess.DEVNULL)


picture = str(root / 'picture.mp4')
run('-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=30,format=yuv420p', '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', picture)


def make(name, *codec):
    run('-i', picture, *SOUND, '-map', '0:v', '-map', '1:a', '-c:v', 'copy', *codec, str(root / name))


make('aac.m4a', '-c:a', 'aac', '-b:a', '160k')
make('aac.mkv', '-c:a', 'aac', '-b:a', '160k')
make('mp3.mkv', '-c:a', 'libmp3lame', '-b:a', '160k')
make('ac3.mkv', '-c:a', 'ac3', '-b:a', '192k')
make('eac3.mp4', '-c:a', 'eac3', '-b:a', '192k')
make('opus.mkv', '-c:a', 'libopus', '-b:a', '128k')
make('flac.mkv', '-c:a', 'flac')
make('pcm.mkv', '-c:a', 'pcm_s16le')
make('dts.mkv', '-c:a', 'dca', '-strict', '-2', '-b:a', '768k')
make('truehd.mkv', '-c:a', 'truehd', '-strict', '-2')
