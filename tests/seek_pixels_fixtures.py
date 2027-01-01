#!/usr/bin/env python3
"""Clips whose sync samples do not all clear the decoder: seek_pixels_fixtures.py <ffmpeg> <directory>."""
import struct
import subprocess
import sys
from pathlib import Path

ffmpeg, root = sys.argv[1], Path(sys.argv[2])
root.mkdir(parents=True, exist_ok=True)
SOURCE = ['-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=4,noise=alls=10:allf=t,format=yuv420p']
X264 = ['-c:v', 'libx264', '-preset', 'veryfast', '-x264-params']
X265 = ['-c:v', 'libx265', '-preset', 'ultrafast', '-tag:v', 'hvc1', '-x265-params']
GOP = 'keyint=30:min-keyint=30:scenecut=0'


def make(name, *args):
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', *args, str(root / name)], check=True,
                   stdin=subprocess.DEVNULL)


make('h264-closed.mp4', *SOURCE, *X264, f'{GOP}:bframes=3:ref=4')
make('h264-open.mp4', *SOURCE, *X264, f'{GOP}:bframes=3:ref=4:open-gop=1')
# Begins at a recovery point: no IDR picture anywhere.
make('h264-no-idr.mp4', '-ss', '1.5', '-i', str(root / 'h264-open.mp4'), '-c', 'copy')
make('hevc-cra.mp4', *SOURCE, *X265, f'{GOP}:bframes=3:open-gop=1:log-level=none')
make('hevc-idr10.mp4', *SOURCE, '-pix_fmt', 'yuv420p10le', *X265, f'{GOP}:bframes=3:open-gop=0:log-level=none')

# A transport stream has no table of key frames: the pictures themselves must say
# where a seek can start. All but the first here start at no IDR picture.
make('h264-open.ts', *SOURCE, *X264, f'{GOP}:bframes=3:ref=4:open-gop=1')
make('h264-no-idr.ts', '-ss', '0.5', '-i', str(root / 'h264-open.ts'), '-c', 'copy')
make('hevc-cra.ts', *SOURCE, '-c:v', 'libx265', '-preset', 'ultrafast', '-x265-params', f'{GOP}:bframes=3:open-gop=1:log-level=none')
make('h264-open.mkv', '-i', str(root / 'h264-open.mp4'), '-c', 'copy')

# Decoders other than VideoToolbox's.
make('vp8.webm', *SOURCE, '-c:v', 'libvpx', '-g', '30', '-b:v', '2M', '-deadline', 'realtime')
make('mpeg4.avi', *SOURCE, '-c:v', 'mpeg4', '-g', '30', '-bf', '0', '-b:v', '2M', '-vtag', 'XVID')

# No encoder writes BLA pictures. They are what a splice makes of CRA pictures,
# with the same slice header, so only the unit type changes. Without B pictures
# there are no leading ones, which a splice leaves without their references.
# One track, so mdat is a plain run of units with four-byte lengths.
spliced = root / 'hevc-bla.mp4'
make(spliced.name, *SOURCE, *X265, f'{GOP}:bframes=0:open-gop=1:log-level=none')
data = bytearray(spliced.read_bytes())
at = 0
while data[at + 4:at + 8] != b'mdat':
    at += struct.unpack('>I', data[at:at + 4])[0]
end, unit, changed = at + struct.unpack('>I', data[at:at + 4])[0], at + 8, 0
while unit < end:
    if data[unit + 4] >> 1 & 63 == 21:  # CRA_NUT
        data[unit + 4] = data[unit + 4] & 0x81 | 18 << 1  # BLA_N_LP
        changed += 1
    unit += 4 + struct.unpack('>I', data[unit:unit + 4])[0]
assert unit == end and changed >= 3, (unit, end, changed)
spliced.write_bytes(data)
