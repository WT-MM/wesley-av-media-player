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
# The same pictures, from each reader.
for name, kinds in {'h264-open': ('mkv', 'ts', 'flv'), 'hevc-cra': ('mkv', 'ts')}.items():
    for kind in kinds:
        make(f'{name}.{kind}', '-i', str(root / f'{name}.mp4'), '-c', 'copy')

# As broadcast: parameter sets before every recovery point, so that a transport
# stream can be started at each, and no IDR picture after the first.
make('h264-broadcast.ts', *SOURCE, *X264, f'{GOP}:bframes=3:ref=4:open-gop=1:repeat-headers=1')
# No IDR picture at all, in a stream that has no table of key frames either.
make('h264-no-idr.ts', '-i', str(root / 'h264-no-idr.mp4'), '-c', 'copy',
     '-bsf:v', 'h264_mp4toannexb,dump_extra=freq=keyframe')

# A recorder begins between two key pictures, and keeps the pictures that need the
# one it missed.
broadcast = (root / 'h264-broadcast.ts').read_bytes()
(root / 'h264-late-key.ts').write_bytes(broadcast[len(broadcast) // 188 // 12 * 188:])

# Two channels in one recording. The second one has other pictures, and more of them
# to lose.
make('two-channels.ts', *SOURCE, '-f', 'lavfi', '-i', 'mandelbrot=size=320x180:rate=30,format=yuv420p', '-t', '4', '-map', '0', '-map', '1',
     *X264, f'{GOP}:bframes=3:ref=4:repeat-headers=1', '-b:v:1', '4M', '-program', 'program_num=1:st=0', '-program', 'program_num=2:st=1')

# Decoders other than VideoToolbox's; the last one for FFmpeg's.
make('vp8.webm', *SOURCE, '-c:v', 'libvpx', '-g', '30', '-b:v', '2M', '-deadline', 'realtime')
make('mpeg4.avi', *SOURCE, '-c:v', 'mpeg4', '-g', '30', '-bf', '0', '-b:v', '2M', '-vtag', 'XVID')
make('mpeg4-asp.mp4', *SOURCE, '-c:v', 'mpeg4', '-profile:v', '15', '-g', '30', '-bf', '2', '-b:v', '2M')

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
