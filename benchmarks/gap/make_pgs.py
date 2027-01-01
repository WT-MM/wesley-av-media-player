"""make_pgs.py <video> <out.mkv>: 1,500 full captions (800x90, runs like text) at 1080p."""
import random
import struct
import subprocess
import sys
from pathlib import Path

video, out = sys.argv[1:]
sup = Path(out).with_suffix('.sup')
random.seed(1)
W, H = 800, 90


def picture():
    rows = []
    for y in range(H):
        row, x = bytearray(), 0
        while x < W:
            gap, ink = min(random.randint(3, 40), W - x), 0
            row += bytes([0, gap]) if gap < 64 else bytes([0, 0x40 | gap >> 8, gap & 255])
            x += gap
            if x < W:
                ink = min(random.randint(2, 9), W - x)
                row += bytes([random.choice((1, 2, 3))]) * ink
                x += ink
        rows.append(bytes(row) + b'\0\0')
    return b''.join(rows)


pictures = [picture() for _ in range(20)]
with sup.open('wb') as f:
    def segment(ms, kind, body):
        f.write(struct.pack('>2sIIBH', b'PG', ms * 90, 0, kind, len(body)) + body)
    for i in range(1500):
        t, rle = 1000 + i * 3000, pictures[i % 20]
        segment(t, 0x16, struct.pack('>HHBHBBBBHBBHH', 1920, 1080, 0x10, 2 * i, 0x80, 0, 0, 1, 0, 0, 0, 510, 900))
        segment(t, 0x17, struct.pack('>BBHHHH', 1, 0, 510, 900, W, H))
        segment(t, 0x14, bytes([0, 0]) + b''.join(bytes([n, y, 128, 128, 255]) for n, y in ((1, 235), (2, 16), (3, 120))))
        body = (4 + len(rle)).to_bytes(3, 'big') + struct.pack('>HH', W, H) + rle
        parts = [body[j:j + 65000] for j in range(0, len(body), 65000)]
        for j, part in enumerate(parts):
            segment(t, 0x15, bytes([0, 0, 0, (0x80 if j == 0 else 0) | (0x40 if j == len(parts) - 1 else 0)]) + part)
        segment(t, 0x80, b'')
        segment(t + 2000, 0x16, struct.pack('>HHBHBBBB', 1920, 1080, 0x10, 2 * i + 1, 0, 0, 0, 0))
        segment(t + 2000, 0x17, struct.pack('>BBHHHH', 1, 0, 510, 900, W, H))
        segment(t + 2000, 0x80, b'')
subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', video, '-f', 'sup', '-i', sup, '-map', '0:v', '-map', '0:a', '-map', '1',
                '-c', 'copy', '-disposition:s:0', 'default', out], check=True)
sup.unlink()
