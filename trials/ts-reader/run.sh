#!/bin/zsh
# trials/ts-reader/run.sh <tree with the code before this branch>
# Everything: the oracle and its proof, both versions against it, cost, a slow
# medium. FUZZ=<seconds> also fuzzes the unit reader under ASan and UBSan.
# Builds in <worktree>-build/trial, and needs 110 MB there for films.
set -euo pipefail
here=${0:A:h}; repo=${here:h:h}; out=${BUILD:-${repo}-build/trial}; today=${1:?a tree with the old code}
(( $(df -g $repo | awk 'NR==2 {print $4}') >= 5 )) || { print -u2 "under 5 GB free: not building"; exit 1 }
build() {  # <folder> <target>... -- <cmake arguments>...
  local folder=$1; shift
  local targets=(${@[1,${@[(i)--]}-1]}); shift ${#targets}; shift
  mkdir -p $folder
  timeout 120 cmake -S $here -B $folder -G Ninja -DTODAY=${today:A} "$@" </dev/null >$folder.log 2>&1 &&
    timeout 1800 nice -n 10 ninja -C $folder -j3 $targets </dev/null >>$folder.log 2>&1 || { tail -40 $folder.log; exit 1 }
}
build $out all -- -DCMAKE_BUILD_TYPE=Release
cd $out
# The old code differs, in the five ways of tests/mpegts_units_test.cpp.
timeout 1500 ./check ./today.dylib </dev/null || true
timeout 1500 ./check ./shipped.dylib </dev/null
timeout 900 ./bench ./film.scratch today=./today.dylib shipped=./shipped.dylib </dev/null
timeout 300 ./slow today=./today.dylib shipped=./shipped.dylib </dev/null
if [[ -n ${FUZZ:-} ]]; then
  llvm=${WAM_FUZZ_LLVM:-/opt/homebrew/opt/llvm}
  build $out/fuzz fuzz -- -DCMAKE_BUILD_TYPE= -DFUZZ=ON -DCMAKE_CXX_COMPILER=$llvm/bin/clang++ -DCMAKE_C_COMPILER=$llvm/bin/clang \
    -DCMAKE_OSX_SYSROOT=$(xcrun --show-sdk-path) "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -g -O1" \
    "-DCMAKE_EXE_LINKER_FLAGS=--ld-path=$(xcrun -f ld) -L$llvm/lib/c++ -Wl,-rpath,$llvm/lib/c++"
  mkdir -p inputs found
  ./fuzz/fuzz write=inputs </dev/null
  timeout $((FUZZ + 60)) nice -n 10 ./fuzz/fuzz -max_total_time=$FUZZ -max_len=24000 -timeout=20 -print_final_stats=1 found inputs </dev/null 2>&1 | tail -12
fi
