"""Small generated multistream fixtures. No external media or subtitle encoder is needed."""
import struct
import subprocess


def track_fixtures(ffmpeg, folder, video):
    folder.mkdir(exist_ok=True)
    cue = folder / 'dialogue.srt'
    cue.write_text('1\n00:00:00,000 --> 00:00:18,000\nDialogue\n')
    signs = folder / 'signs.srt'
    signs.write_text(cue.read_text().replace('Dialogue', 'Signs'))
    # SUP wraps each PGS segment in a timestamp. Display a white square from
    # 1 to 18 s so tests can inspect an actual bitmap after a paused switch.
    sup = folder / 'signs.sup'
    with sup.open('wb') as stream:
        def segment(seconds, kind, payload):
            stream.write(struct.pack('>2sIIBH', b'PG', seconds * 90000, 0, kind, len(payload)))
            stream.write(payload)
        def composition(number, state, objects):
            return struct.pack('>HHBHBBBB', 320, 180, 0x10, number, state, 0, 0, len(objects)) + b''.join(objects)
        segment(1, 0x16, composition(0, 0x80, [struct.pack('>HBBHH', 0, 0, 0, 20, 20)]))
        segment(1, 0x17, struct.pack('>BBHHHH', 1, 0, 20, 20, 16, 16))
        segment(1, 0x14, bytes([0, 0, 1, 235, 128, 128, 255]))
        pixels = (bytes([1]) * 16 + bytes(2)) * 16
        segment(1, 0x15, bytes([0, 0, 0, 0xc0]) + (4 + len(pixels)).to_bytes(3, 'big')
                + struct.pack('>HH', 16, 16) + pixels)
        segment(1, 0x80, b'')
        segment(18, 0x16, composition(1, 0, []))
        segment(18, 0x80, b'')

    def mux(*args):
        subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', *map(str, args)], check=True, timeout=90)

    mkv, mp4, ts = [folder / ('tracks.' + ext) for ext in ('mkv', 'mp4', 'ts')]
    tones = []
    for hz in (440, 660, 880):
        tones.extend(['-f', 'lavfi', '-i', f'sine=frequency={hz}:sample_rate=48000'])
    mux('-i', video, *tones, '-i', cue, '-i', signs, '-f', 'sup', '-i', sup,
        *(v for i in range(7) for v in ('-map', i)), '-t', 20, '-c:v', 'copy', '-ac', 2,
        '-c:a:0', 'aac', '-c:a:1', 'ac3', '-c:a:2', 'libopus', '-c:s:0', 'srt', '-c:s:1', 'ass',
        '-c:s:2', 'copy', '-metadata:s:a:0', 'language=eng', '-metadata:s:a:1', 'language=fra',
        '-metadata:s:a:1', 'title=Commentary', '-metadata:s:a:2', 'language=deu',
        '-disposition:a:0', 'default', '-disposition:a:1', '0', '-disposition:a:2', '0',
        '-metadata:s:s:0', 'language=eng', '-metadata:s:s:1', 'language=fra',
        '-metadata:s:s:2', 'language=deu', '-disposition:s:0', 'default',
        '-disposition:s:1', 'forced', '-disposition:s:2', '0', mkv)
    mux('-i', mkv, '-map', '0:v', '-map', '0:a:0', '-map', '0:a:1', '-map', '0:s:0',
        '-c', 'copy', '-c:a:1', 'aac', '-c:s', 'mov_text', mp4)
    mux('-i', mp4, '-map', '0:v', '-map', '0:a', '-c', 'copy', ts)
    return [mkv, mp4, ts]


def many_tracks(ffmpeg, folder, source, language, route, count):
    """Every stream is default, only the last matches the system language."""
    clip = folder / f'many-{route}.mkv'
    args = ['-map', '0:v:0']
    for kind in ('a', 's'):
        for index in range(count):
            args += ['-map', f'0:{kind}:0', f'-disposition:{kind}:{index}', 'default',
                     f'-metadata:s:{kind}:{index}', 'language=' + (language if index == count - 1 else 'qaa'),
                     f'-metadata:s:{kind}:{index}', f'title=Choice {index + 1}']
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-i', str(source), *args, '-c', 'copy',
                    '-c:v', 'copy' if route == 'native' else 'wmv2', str(clip)], check=True, timeout=90)
    return clip


def long_bitmap_track(ffmpeg, folder, video, cues):
    """`video` with one PGS track of `cues` captions a millisecond apart, all showing one white square."""
    sup, mkv = folder / 'long.sup', folder / 'long.mkv'
    with sup.open('wb') as stream:
        def segment(milliseconds, kind, payload):
            stream.write(struct.pack('>2sIIBH', b'PG', milliseconds * 90, 0, kind, len(payload)) + payload)
        pixels = (bytes([1]) * 16 + bytes(2)) * 16
        for i in range(cues):
            segment(i, 0x16, struct.pack('>HHBHBBBBHBBHH', 320, 180, 0x10, i & 0xffff, 0 if i else 0x80, 0, 0, 1, 0, 0, 0, 20, 20))
            if i == 0:
                segment(i, 0x17, struct.pack('>BBHHHH', 1, 0, 20, 20, 16, 16))
                segment(i, 0x14, bytes([0, 0, 1, 235, 128, 128, 255]))
                segment(i, 0x15, bytes([0, 0, 0, 0xc0]) + (4 + len(pixels)).to_bytes(3, 'big')
                        + struct.pack('>HH', 16, 16) + pixels)
            segment(i, 0x80, b'')
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-i', video, '-f', 'sup', '-i', sup, '-map', '0:v', '-map', '1',
                    '-c', 'copy', '-disposition:s:0', 'default', mkv], check=True, timeout=90)
    return mkv
