#!/bin/zsh
# blood/model/run.sh [blood test's options]: explores the core with a toy engine (pkg/verify).
# Apart from the core, whose package needs no other. BUILD as for ../../run.sh, which has to have run once.
set -euo pipefail
here=${0:A:h}; out=${BUILD:?the folder of run.sh}
mkdir -p $out/model && /bin/cp -f $here/../*.blood $out/messages/messages.blood $here/*.blood $here/package.lock $out/model/
cd $out/model && timeout 600 nice -n 10 blood test --engine native --release --timeout 500 "$@" </dev/null
