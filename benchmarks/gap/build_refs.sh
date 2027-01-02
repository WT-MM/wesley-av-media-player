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
# The generator of the TS clip needs the packet code of a finished build. (wam_core is built by check.py.)
b=${1:a}; src=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' $b/CMakeCache.txt)/src
[[ ! -f $b/libwam_native_core.a ]] || clang++ -std=gnu++2a -O2 $here/make_ts.cpp -o $out/make_ts -I$src -I$b/generated $b/libwam_native_core.a -framework CoreFoundation
