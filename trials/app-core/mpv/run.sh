#!/bin/zsh
# trials/app-core/mpv/run.sh <folder>: what libmpv itself does at an end and after
# a seek, without WAM. Makes synthetic films in <folder> (12 MB) and needs about
# three minutes. Everything is silent, and no window opens.
#   end    the end of a film comes 0.1 to 0.5 s after `eof-reached`
#   slow   in a transport stream seeks land on the next key frame, unless
#          hr-seek-demuxer-offset is set
#   probe  seeks at any time, and whether each answer can be told apart
set -euo pipefail
here=${0:A:h}; out=${1:?a folder}; mkdir -p $out; cd $out
export PKG_CONFIG_PATH="$(brew --prefix libarchive)/lib/pkgconfig"
flags=(${=$(pkg-config --cflags --libs mpv)})
for each in end slow probe; do clang++ -std=c++20 -O1 -w $here/$each.cpp $flags -o $each; done
f=(ffmpeg -v error -y -nostdin); picture=(-f lavfi -i testsrc2=size=320x180:rate=30); h264=(-c:v libx264 -preset ultrafast -pix_fmt yuv420p -c:a aac)
[[ -f f.mp4 ]] || {
  $f $picture -f lavfi -i sine=440:r=48000 -t 20 -g 90 $h264 f.mp4   # a key frame every 3 s
  $f -i f.mp4 -c copy f.ts; $f -i f.mp4 -c:v wmv2 -c:a wmav2 f.wmv
  $f $picture -f lavfi -i sine=440:r=48000 -t 4.5 -c:v wmv2 -c:a wmav2 both.wmv
  $f -f lavfi -i testsrc2=size=320x180:rate=30:d=3 -f lavfi -i sine=440:r=48000:d=4.5 $h264 sound-longer.mp4
  $f -f lavfi -i testsrc2=size=320x180:rate=30:d=4 -f lavfi -i sine=440:r=48000:d=2.5 $h264 picture-longer.mp4
  $f -f lavfi -i sine=440:r=44100:d=6 -c:a libmp3lame -q:a 9 -write_xing 0 no-index.mp3
}
for each in both.wmv sound-longer.mp4 picture-longer.mp4 no-index.mp3; do timeout 20 ./end $each null </dev/null; done
print "\nTS as it is:"; timeout 40 ./slow f.ts </dev/null
print "\nTS with hr-seek-demuxer-offset=3:"; timeout 40 ./slow f.ts -hr-seek-demuxer-offset 3 </dev/null
print; for each in f.mp4 f.wmv; do for paused in 0 1; do timeout 110 ./probe $each 250 7 $paused </dev/null; done; done
