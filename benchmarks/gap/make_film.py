"""make_film.py <out.mkv> <GB> [hours]: a film's block layout without its pictures.

24 pictures/s with a key picture every 2 s (ten times an ordinary one), 640 kb/s
AC-3 and 1,400 captions in two hours, 5 s clusters, Cues for the key pictures and
for every caption (as mkvmerge writes them). Payloads are holes: the file is
sparse wherever a payload spans whole 16 KB blocks."""
import os
import struct
import sys

out, gigabytes, hours = sys.argv[1], float(sys.argv[2]), float(sys.argv[3]) if len(sys.argv) > 3 else 2.0
seconds = int(hours * 3600)
AC3, CAPTIONS = 2560, int(700 * hours)
video = gigabytes * 1e9 - seconds / 0.032 * AC3
unit = int(video / (seconds / 2) / (10 + 47))  # one ordinary picture; the key picture is ten


def size(n, width=0):
    width = width or next(w for w in range(1, 9) if n < (1 << 7 * w) - 1)
    return (n | 1 << 7 * width).to_bytes(width, 'big')


def el(ident, body):
    return bytes.fromhex(ident) + size(len(body)) + body


def num(n):
    return n.to_bytes(max(1, (n.bit_length() + 7) // 8), 'big')


def track(n, kind, codec, more=b''):
    return el('AE', el('D7', num(n)) + el('73C5', num(n)) + el('83', num(kind)) + el('9C', b'\0') + el('86', codec) + more)


tracks = el('1654AE6B', track(1, 1, b'V_MPEG4/ISO/AVC', el('E0', el('B0', num(1920)) + el('BA', num(1080)))) +
            track(2, 2, b'A_AC3', el('E1', el('B5', struct.pack('>d', 48000)) + el('9F', num(2)))) + track(3, 17, b'S_TEXT/UTF8'))
info = el('1549A966', el('2AD7B1', num(1000000)) + el('4489', struct.pack('>d', seconds * 1000.0)) + el('4D80', b'gap') + el('5741', b'gap'))
captions = [int((i + 0.5) * seconds * 1000 / CAPTIONS) for i in range(CAPTIONS)]
with open(out, 'wb', buffering=1 << 20) as f:
    f.write(el('1A45DFA3', el('4286', b'\1') + el('42F7', b'\1') + el('42F2', b'\4') + el('42F3', b'\x08') + el('4282', b'matroska') + el('4287', b'\4') + el('4285', b'\2')))
    f.write(bytes.fromhex('18538067'))
    segment_size_at = f.tell()
    f.write(size(0, 8))
    segment = f.tell()
    seek_at = f.tell()
    f.write(el('EC', bytes(60)))
    f.write(info + tracks)
    cues, at, caption = [], f.tell(), 0
    for start in range(0, seconds, 5):
        blocks = [(start * 1000 + i * 1000 // 24, 0, unit * (10 if (start * 24 + i) % 48 == 0 else 1)) for i in range(120)]
        first = (start * 1000 + 31) // 32
        blocks += [(i * 32, 1, AC3) for i in range(first, ((start + 5) * 1000 + 31) // 32)]
        while caption < CAPTIONS and captions[caption] < (start + 5) * 1000:
            blocks.append((captions[caption], 2, 0))
            caption += 1
        blocks.sort()
        head = el('E7', num(start * 1000))
        parts, length = [], len(head)
        for ms, kind, n in blocks:
            stamp = struct.pack('>h', ms - start * 1000)
            if kind == 2:
                body = el('A1', b'\x83' + stamp + b'\0' + b'A line of the film, with some words in it.') + el('9B', num(2000))
                lead, n = bytes.fromhex('A0') + size(len(body)) + body, 0
            else:
                lead = b'\xA3' + size(n + 4) + bytes([0x81 + kind]) + stamp + (b'\x80' if kind or n > unit else b'\0')
            if kind == 2 or n > unit and kind == 0:
                cues.append((ms, kind + 1, at - segment, length))
            parts.append((length, lead))
            length += len(lead) + n
        header = bytes.fromhex('1F43B675') + size(length, 8)
        f.write(header + head)
        for offset, lead in parts:
            f.seek(at + len(header) + offset)
            f.write(lead)
        at += len(header) + length
        f.seek(at)
    cue_at = at
    f.write(el('1C53BB6B', b''.join(el('BB', el('B3', num(ms)) + el('B7', el('F7', num(t)) + el('F1', num(cluster)) + el('F0', num(relative)))) for ms, t, cluster, relative in cues)))
    end = f.tell()
    f.seek(segment_size_at)
    f.write(size(end - segment, 8))
    f.seek(seek_at)
    entry = el('114D9B74', el('4DBB', el('53AB', bytes.fromhex('1C53BB6B')) + el('53AC', num(cue_at - segment))))
    f.write(entry + el('EC', bytes(62 - len(entry) - 2)))
print(f'{os.path.getsize(out) / 1e9:.2f} GB, on disk {os.stat(out).st_blocks * 512 / 1e9:.2f} GB, ordinary picture {unit} bytes, captions {CAPTIONS}')
