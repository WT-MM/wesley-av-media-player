"""Fragmented MP4s as the muxers in use write them, and a few only libavformat may read."""
import argparse, pathlib, struct, subprocess
p = argparse.ArgumentParser()
p.add_argument('--root', required=True)
p.add_argument('--ffmpeg', required=True)
a = p.parse_args()
root = pathlib.Path(a.root)
root.mkdir(parents=True, exist_ok=True)

def make(name, flags, video=('-c:v', 'libx264', '-g', '25', '-bf', '0'), audio=('-c:a', 'aac'),
         rate=48000, extra=(), before_audio=(), layout='stereo'):
    tone = f'aevalsrc=0.2*sin(2*PI*(200*t+100*t*t))|0.1*sin(880*t):s={rate}:d=4'
    if layout == '5.1':
        tone = f'aevalsrc=0.2*sin(440*t)|0.1*sin(880*t)|0|0|0|0:s={rate}:c=5.1:d=4'
    inputs = ['-f', 'lavfi', '-i', 'testsrc2=size=160x96:rate=25:duration=4', *before_audio, '-f', 'lavfi', '-i', tone]
    subprocess.run([a.ffmpeg, '-nostdin', '-v', 'error', '-y', *inputs, *video, *audio, '-movflags', flags, *extra,
                    '-fflags', '+bitexact', '-threads', '1', str(root / name)], check=True, timeout=60)

B = ('-c:v', 'libx264', '-g', '25', '-bf', '2')
make('plain.mp4', 'empty_moov+frag_keyframe')
make('moof-base.mp4', 'empty_moov+frag_keyframe+default_base_moof')
make('moof-base-one-track-a-moof.mp4', 'empty_moov+frag_keyframe+default_base_moof+separate_moof')
make('b-frames.mp4', 'empty_moov+frag_keyframe+default_base_moof', video=B)
make('negative-offsets.mp4', 'empty_moov+frag_keyframe+default_base_moof+negative_cts_offsets', video=B)
make('cmaf.mp4', 'cmaf+frag_keyframe', video=B)
make('dash.mp4', 'dash+frag_keyframe+global_sidx+default_base_moof', video=B)
make('faststart.mp4', 'empty_moov+frag_keyframe+default_base_moof+faststart', video=B)
make('half-second.mp4', 'empty_moov+default_base_moof', extra=('-frag_duration', '300000'))
make('tenth-second.mp4', 'empty_moov+default_base_moof', extra=('-frag_duration', '100000'))
make('one-moof.mp4', 'empty_moov+default_base_moof', video=B, extra=('-frag_duration', '100000000'))
make('open-gop.mp4', 'empty_moov+frag_keyframe+default_base_moof',
     video=('-c:v', 'libx264', '-x264-params', 'open-gop=1:keyint=25:bframes=3:scenecut=0'))
make('late-moov.mp4', 'delay_moov+frag_keyframe+default_base_moof', video=B)
make('late-audio.mp4', 'delay_moov+frag_keyframe+default_base_moof', before_audio=('-itsoffset', '0.5'))
make('cd-rate.mp4', 'empty_moov+frag_keyframe+default_base_moof', rate=44100)
make('surround.mp4', 'empty_moov+frag_keyframe+default_base_moof', layout='5.1')
make('hevc.mp4', 'empty_moov+frag_keyframe+default_base_moof',
     video=('-c:v', 'libx265', '-tag:v', 'hvc1', '-pix_fmt', 'yuv420p', '-x265-params', 'log-level=error:pools=1:keyint=25'))
make('mpeg4.mp4', 'empty_moov+frag_keyframe+default_base_moof', video=('-c:v', 'mpeg4', '-bf', '0', '-g', '25'))
make('sound-only.m4a', 'empty_moov+default_base_moof', video=('-vn',), extra=('-frag_duration', '1000000', '-f', 'mp4'))
make('picture-only.mp4', 'empty_moov+frag_keyframe+default_base_moof', video=B, audio=('-an',))
# Left to libavformat: packets without a duration, samples in the moov too,
# offsets that count from a skipped track, encryption, and sound other than AAC.
make('whole-no-durations.mp4', 'empty_moov+default_base_moof+frag_every_frame')
make('whole-moov-first.mp4', 'frag_keyframe')
make('whole-implicit-offset.mp4', 'empty_moov+frag_keyframe+omit_tfhd_offset')
make('whole-encrypted.mp4', 'empty_moov+frag_keyframe+default_base_moof', extra=(
    '-encryption_scheme', 'cenc-aes-ctr', '-encryption_key', '00112233445566778899aabbccddeeff',
    '-encryption_kid', '00112233445566778899aabbccddeeff'))
make('whole-opus.mp4', 'empty_moov+frag_keyframe+default_base_moof', audio=('-c:a', 'libopus', '-strict', '-2'))

# A recording cut inside its last fragment, and one without decode times.
data = (root / 'b-frames.mp4').read_bytes()
boxes, offset = [], 0
while offset < len(data):
    size, kind = struct.unpack_from('>I4s', data, offset)
    boxes.append((offset, size, kind))
    offset += size
last = [o for o, _, k in boxes if k == b'moof'][-1]
(root / 'cut-in-moof.mp4').write_bytes(data[:last + 12])
(root / 'cut-in-mdat.mp4').write_bytes(data[:next(o + s // 2 for o, s, k in boxes if o > last and k == b'mdat')])
(root / 'whole-no-tfdt.mp4').write_bytes(data.replace(b'tfdt', b'free'))
