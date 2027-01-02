#!/bin/zsh
# Makes the clips gap.py uses, about 200 MB, in <build>/gap/media.
set -e
here=${0:a:h}; m=${1:?build directory}/gap/media; mkdir -p $m; cd $m
ff() { [[ -s $@[-1] ]] || nice -n 20 ffmpeg -nostdin -v error -y -threads 2 "$@" </dev/null }
tone=(-f lavfi -i "sine=frequency=330:sample_rate=48000,pan=stereo|c0=c0|c1=c0")
pic() { print -- "testsrc2=size=${1}:rate=${2},noise=alls=12:allf=t,format=yuv420p" }
x264=(-c:v libx264 -preset veryfast -profile:v high -bf 2)
# steady play and open
ff -f lavfi -i "$(pic 1920x1080 24)" $tone -t 24 $x264 -g 48 -b:v 4M -maxrate 5M -bufsize 3M -c:a aac -b:a 160k h264-1080p24.mp4
ff -f lavfi -i "$(pic 1920x1080 24)" $tone -t 24 -c:v hevc_videotoolbox -tag:v hvc1 -g 48 -b:v 4M -c:a aac -b:a 160k hevc-1080p24.mp4
ff -f lavfi -i "$(pic 3840x2160 60)" $tone -t 14 -c:v h264_videotoolbox -g 120 -b:v 8M -c:a aac -b:a 160k h264-4k60.mp4
ff -f lavfi -i "$(pic 3840x2160 60)" $tone -t 14 -c:v hevc_videotoolbox -tag:v hvc1 -g 120 -b:v 7M -c:a aac -b:a 160k hevc-4k60.mp4
ff -i hevc-4k60.mp4 -c copy hevc-4k60.mkv
ff -i h264-1080p24.mp4 -c copy h264-1080p24.ts
ff -i h264-1080p24.mp4 -t 12 -c:v mpeg4 -q:v 6 -c:a libmp3lame -b:a 128k mpeg4-1080p24.avi
# seeks: one sync sample in two minutes, and one every half second in one
ff -f lavfi -i "$(pic 1280x720 24)" $tone -t 120 $x264 -x264-params keyint=infinite:min-keyint=1000:scenecut=0 -b:v 900k -c:a aac -b:a 96k long-gop.mp4
ff -f lavfi -i "$(pic 1280x720 24)" $tone -t 60 $x264 -g 12 -b:v 1200k -c:a aac -b:a 96k short-gop.mp4
# length without size: three hours, 259,200 pictures
ff -f lavfi -i "color=c=gray:size=64x64:rate=24" -f lavfi -i "anullsrc=r=48000:cl=stereo" -t 10800 -c:v libx264 -preset ultrafast -g 240 -c:a aac -b:a 8k three-hours.mp4
# size without length: a 6 GB hole between mdat and moov
[[ -s sparse-6g.mp4 ]] || python3 - <<'PY'
import struct
data = open('h264-1080p24.mp4', 'rb').read()
at, moov = 0, None
while at < len(data):
    size, kind = struct.unpack('>I4s', data[at:at + 8])
    if kind == b'moov': moov = at
    at += size
hole = 6 << 30
with open('sparse-6g.mp4', 'wb') as out:
    out.write(data[:moov] + struct.pack('>I4sQ', 1, b'free', hole))
    out.seek(moov + hole)
    out.write(data[moov:])
PY
# tracks: three audio, two text subtitle tracks
if [[ ! -s tracks.mkv ]]; then
  python3 - <<'PY'
def stamp(s): return '%02d:%02d:%02d,000' % (s // 3600, s // 60 % 60, s % 60)
for name, n in (('sub', 12), ('big', 20000)):
    with open(name + '.srt', 'w') as f:
        for i in range(n): f.write(f'{i+1}\n{stamp(2*i)} --> {stamp(2*i+1)}\nLine {i+1} of the film, with some words in it.\n\n')
PY
  ffmpeg -nostdin -v error -y -i sub.srt sub.ass </dev/null; ffmpeg -nostdin -v error -y -i big.srt big.ass </dev/null
  ffmpeg -nostdin -v error -y -i h264-1080p24.mp4 -i sub.srt -i sub.ass -map 0:v -map 0:a -map 0:a -map 0:a -map 1 -map 2 -t 10 -c copy -c:s:0 srt -c:s:1 ass tracks.mkv </dev/null
fi
[[ -s three-hours.mkv ]] || ffmpeg -nostdin -v error -y -i three-hours.mp4 -i big.srt -map 0 -map 1 -t 10800 -c copy -c:s srt three-hours.mkv </dev/null
[[ -s pgs-1500.mkv ]] || python3 $here/make_pgs.py h264-1080p24.mp4 pgs-1500.mkv
ff -i h264-1080p24.mp4 -c copy -movflags frag_keyframe+empty_moov frag.mp4
ff -i three-hours.mp4 -c copy -movflags frag_keyframe+empty_moov three-hours-frag.mp4
ff -i h264-1080p24.mp4 -c copy clip.flv
[[ -s broadcast.ts || ! -x ../make_ts ]] || ../make_ts broadcast.ts 30 8
du -sh .; ls -las
