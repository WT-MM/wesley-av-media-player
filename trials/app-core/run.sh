#!/bin/zsh
# trials/app-core/run.sh <core> [check's options]
# <core> is a library, a folder with core.cpp and seam.cpp, or one with
# package.blood (then `blood` has to be on the path). Builds the harness and the
# core; then scenes, walks, every order of events in a small world, the
# recordings of the app in tapes/, and cost.
# BUILD=<folder> says where, TODAY=<today.dylib> also measures today's code.
set -euo pipefail
here=${0:A:h}; repo=${here:h:h}; out=${BUILD:-${repo}-build/trial}; core=${1:?a core}; shift
(( $(df -g $repo | awk 'NR==2 {print $4}') >= 5 )) || { print -u2 "under 5 GB free: not building"; exit 1 }
mkdir -p $out
timeout 120 cmake -S $here -B $out -G Ninja -DCMAKE_BUILD_TYPE=Release -DCORE=$([[ -f $core/core.cpp ]] && print -- ${core:A}) </dev/null >$out/build.log 2>&1 &&
  timeout 1800 nice -n 10 ninja -C $out -j3 </dev/null >>$out/build.log 2>&1 || { tail -40 $out/build.log; exit 1 }
if [[ -f $core/package.blood ]]; then
  mkdir -p $out/blood && /bin/cp -f ${core:A}/*.blood $out/messages/messages.blood $out/blood/
  (cd $out/blood && timeout 900 nice -n 10 blood build . --release --emit cdylib --emit-header core.h -o core.dylib </dev/null)
  core=$out/blood/core.dylib
elif [[ -d $core ]]; then
  core=$out/core.dylib
fi
timeout 1500 $out/check ${core:A} "$@" </dev/null
timeout 600 $out/explore ${core:A} </dev/null
timeout 60 $out/check ${core:A} tape=${^$(print -l $here/tapes/*.tape)} </dev/null
timeout 300 $out/cost ${TODAY:+today=$TODAY} core=${core:A} </dev/null
