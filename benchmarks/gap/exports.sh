#!/bin/zsh
# exports.sh <build>: WAM's export, FFmpeg with hardware decode, and a plain copy.
# CPU seconds include every child process. Run on a quiet machine.
g=${1:?build directory}/gap; m=$g/media; o=$g/out; mkdir -p $o
core=$g/Core/Contents/MacOS/wam_core; ff=(/opt/homebrew/bin/ffmpeg -nostdin -v error -y)
t() { local name=$1; shift; print -n "$name: "; { /usr/bin/time -p "$@" </dev/null } 2>&1 | awk '/^real/{r=$2}/^user/{u=$2}/^sys/{s=$2}/^\{/{print}END{if(r)printf "wall %.2f s  cpu %.2f s\n",r,u+s}' }
for clip in h264-1080p24 h264-4k60 hevc-4k60; do
  print "== $clip"
  t "WAM H.264" $core export $m/$clip.mp4 $o/a.mp4 0
  t "WAM HEVC " $core export $m/$clip.mp4 $o/b.mp4 1
  hw=(-hwaccel videotoolbox -hwaccel_output_format videotoolbox_vld -i $m/$clip.mp4 -map 0:v -map 0:a)
  t "hardware decode, no copy to memory, H.264" $ff $hw -c:v h264_videotoolbox -q:v 65 -c:a aac -b:a 192k $o/c.mp4
  t "hardware decode, no copy to memory, HEVC " $ff $hw -c:v hevc_videotoolbox -q:v 65 -tag:v hvc1 -c:a aac -b:a 192k $o/d.mp4
  t "same, sound copied, HEVC                 " $ff $hw -c:v hevc_videotoolbox -q:v 65 -tag:v hvc1 -c:a copy $o/d.mp4
  t "WAM copy to MKV" $core export $m/$clip.mp4 $o/e.mkv 3
  t "ffmpeg -c copy " $ff -i $m/$clip.mp4 -c copy $o/f.mkv
  t "file copy      " /bin/cp -f $m/$clip.mp4 $o/copy.mp4
done
rm -rf $o
