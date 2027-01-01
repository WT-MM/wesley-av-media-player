#!/bin/zsh
# trials/mkv-walk/run.sh [arm]...      everything: equivalence, breaks, cost, lines
#   a C++ arm    <name>:<file.cpp>[,<file.cpp>...]   built here, with everyone's flags
#   another one  <name>=<library.dylib>              built elsewhere (Blood)
# FUZZ=<seconds> also fuzzes, after the same checks under ASan and UBSan.
# Builds in <worktree>-build. Exit status 0: every arm equals the oracle and
# keeps the budgets of CONTRACT.md.
set -euo pipefail
here=${0:A:h}; repo=${here:h:h}; build=${BUILD:-${repo}-build}; corpus_commit=f4421e81
failed=0
say() { print -- "\n== $1" }
(( $(df -g $repo | awk 'NR==2 {print $4}') >= 5 )) || { print -u2 "under 5 GB free: not building"; exit 1 }

arms=() lines=() checked=() measured=()
for arm in "$@"; do
  if [[ $arm == *=* ]]; then
    checked+=(${arm#*=}); measured+=($arm)
  else
    name=${arm%%:*}; files=(${(s:,:)${arm#*:}}); files=(${files:A})
    arms+=("$name:${(j:,:)files}"); lines+=("$name=${(j:,:)files}")
    checked+=($build/$name.dylib); measured+=("$name=$build/$name.dylib")
  fi
done

compile() {  # <build dir> <cmake arguments>...
  local out=$1; shift
  timeout 120 cmake -S $here -B $out -G Ninja "-DARMS=${(j:;:)arms}" "$@" </dev/null >$out.log 2>&1 &&
    timeout 1200 nice -n 10 ninja -C $out -j4 </dev/null >>$out.log 2>&1 || { tail -40 $out.log; exit 1 }
}
mkdir -p $build
compile $build -DCMAKE_BUILD_TYPE=Release
seeds=()
if git -C $repo cat-file -e $corpus_commit 2>/dev/null; then
  mkdir -p $build/seeds
  git -C $repo archive $corpus_commit tests/fuzz/corpus/{matroska,matroska_subtitles,chapters,quicklook} | tar -x -C $build/seeds
  seeds=(seeds=$build/seeds)
fi

say "same events as the oracle"
timeout 900 $build/check $build/oracle.dylib $build/control.dylib $seeds $checked </dev/null || failed=1
say "cost"
timeout 1200 nice -n 5 $build/bench $build/oracle.dylib $build/noop.dylib $build/scratch.bin today=$build/control.dylib $measured </dev/null || failed=1
say "lines and tokens (rules: trials/harness/count_lines.py)"
(cd $here && timeout 120 python3 ../harness/count_lines.py today=@today.lines $lines </dev/null)

if [[ -n ${FUZZ:-} ]]; then
  say "ASan, UBSan and $FUZZ s of fuzzing"
  llvm=${WAM_FUZZ_LLVM:-/opt/homebrew/opt/llvm}
  flags="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -g -O1"
  link="--ld-path=$(xcrun -f ld) -L$llvm/lib/c++ -Wl,-rpath,$llvm/lib/c++"
  mkdir -p $build/sanitized
  compile $build/sanitized -DCMAKE_BUILD_TYPE= -DFUZZ=ON -DCMAKE_CXX_COMPILER=$llvm/bin/clang++ \
    -DCMAKE_OSX_SYSROOT=$(xcrun --show-sdk-path) "-DCMAKE_CXX_FLAGS=$flags" \
    "-DCMAKE_EXE_LINKER_FLAGS=$link" "-DCMAKE_SHARED_LINKER_FLAGS=$link"
  for library in $checked; do [[ -e $build/sanitized/${library:t} ]] && checked[${checked[(i)$library]}]=$build/sanitized/${library:t}; done
  timeout 1800 $build/sanitized/check $build/sanitized/oracle.dylib $build/sanitized/control.dylib $seeds $checked </dev/null || failed=1
  $build/check write=$build/fuzz-corpus </dev/null
  (cd $build && MKW_ORACLE=$build/sanitized/oracle.dylib MKW_IMPLEMENTATIONS=${(j.:.)${checked:-$build/sanitized/oracle.dylib}} \
    timeout $((FUZZ + 60)) $build/sanitized/fuzz -max_total_time=$FUZZ -max_len=600 -timeout=10 -print_final_stats=1 \
    $build/fuzz-corpus </dev/null 2>&1 | tail -12) || failed=1
fi
exit $failed
