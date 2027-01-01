#!/bin/zsh
# Builds the probe and the reference programs into <build>/gap.
set -e
here=${0:a:h}; out=${1:?build directory}/gap; qt=/opt/homebrew/opt/qt
mkdir -p $out
av=(-framework AVFoundation -framework AudioToolbox -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation)
clang -dynamiclib -O2 -fobjc-arc -DGAP_AV $here/probe.m -o $out/probe-av.dylib.new $av -framework CoreGraphics
clang -dynamiclib -O2 $here/probe.m -o $out/probe-io.dylib.new -framework CoreGraphics -framework CoreVideo
for p in av io; do mv -f $out/probe-$p.dylib.new $out/probe-$p.dylib; done  # whole, for whoever is measuring right now
clang -O2 -fobjc-arc -Wno-unguarded-availability-new $here/ref_player.m -o $out/ref_player $av -framework AppKit -framework QuartzCore
frameworks=(); for m in Core Gui Qml Quick QuickControls2; do frameworks+=(-I$qt/lib/Qt$m.framework/Headers -framework Qt$m); done
clang++ -std=c++20 -O2 $here/ref_qml.cpp -o $out/ref_qml -iframework $qt/lib -F$qt/lib -I$qt/include -I$qt/include/QtQmlIntegration $frameworks -Wl,-rpath,$qt/lib
clang -O2 $here/ref_io.c -o $out/ref_io
# WAM's core without the app; needs the static libraries of a finished build.
b=${1:a}; src=$here/../../src
mkdir -p $out/Core/Contents/MacOS; ln -sfn $b/WAM.app/Contents/Frameworks $out/Core/Contents/Frameworks  # where WAM looks for its FFmpeg
[[ -f $b/libwam_macos_native_backend.a && -f $b/libwam_app_core.a ]] && clang++ -std=gnu++2a -O2 $here/wam_core.mm -o $out/Core/Contents/MacOS/wam_core -I$src -I$b/generated \
  $b/libwam_app_core.a $b/libwam_macos_native_backend.a $b/libwam_avcodec_worker.a $b/libwam_macos_native_video_core.a $b/libwam_native_core.a \
  /opt/homebrew/lib/libvpx.dylib $av -framework CoreGraphics -framework IOSurface -framework CoreAudio -framework IOKit -Wl,-rpath,$b/WAM.app/Contents/Frameworks
