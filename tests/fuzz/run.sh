#!/bin/zsh
# Runs one harness for a wall-clock budget, one fuzzing process at a time.
#   tests/fuzz/run.sh <harness> <seconds> [build-dir]
# <seconds> 0 replays the committed corpus once instead of fuzzing. Most
# harnesses have none (docs/FUZZING.md, "Seeds and corpus").
# Corpus:    <build>/corpus/<harness>   (seeded from <build>/seeds/<harness>
#                                        and the committed tests/fuzz/corpus)
# Findings:  <build>/artifacts/<harness>/{crash,timeout,oom,leak}-*
# Log:       <build>/logs/<harness>.log  (the final "stat::" lines are the
#                                         exec count and coverage reached)
# -fork=1 with -ignore_* keeps one child fuzzing after a finding, so a long
# run collects every distinct crash instead of stopping at the first.
set -euo pipefail
here=${0:A:h}
harness=$1
seconds=$2
build=${3:-${here:h:h}-fuzz-build}
binary=$build/tests/fuzz/wam_fuzz_$harness
if [[ $seconds == 0 && ! -d $here/corpus/$harness ]]; then
  print "$harness has no committed corpus; nothing to replay"
  exit 0
fi
[[ -x $binary ]] || { print -u2 "missing $binary (run tests/fuzz/build.sh)"; exit 1; }
corpus=$build/corpus/$harness
artifacts=$build/artifacts/$harness
mkdir -p $corpus $artifacts $build/logs
dicts=()
case $harness in
  matroska|matroska_subtitles|quicklook) dicts=(matroska) ;;
  mpegts|ts_packet)                      dicts=(mpegts) ;;
  mp4_subtitles|fragmented_mp4)          dicts=(mp4) ;;
  chapters)                              dicts=(matroska mp4) ;;
  track_inventory)                       dicts=(matroska mpegts mp4) ;;
  text_subtitles|vobsub|sidecar_subtitles) dicts=(subtitles) ;;
esac
dict=()
if (( $#dicts )); then   # libFuzzer takes one dictionary
  cat $here/dict/${^dicts}.dict > $build/logs/$harness.dict
  dict=(-dict=$build/logs/$harness.dict)
fi
case $harness in
  matroska|mpegts|quicklook|matroska_subtitles|mp4_subtitles|fragmented_mp4|flv_tags|chapters|track_inventory) max_len=262144 ;;
  *) max_len=16384 ;;
esac
# Harnesses that parse the same container read each other's corpora (inputs
# only; new finds land in this harness's own corpus).
case $harness in
  matroska|quicklook|matroska_subtitles) siblings=(matroska quicklook matroska_subtitles) ;;
  mpegts) siblings=(quicklook) ;;
  chapters) siblings=(matroska_subtitles mp4_subtitles) ;;
  track_inventory) siblings=(mpegts matroska_subtitles mp4_subtitles) ;;
  *) siblings=() ;;
esac
typeset -U extra=()
for name in $harness $siblings; do
  for directory in $build/seeds/$name $here/corpus/$name $build/corpus/$name; do
    [[ -d $directory && $directory != $corpus ]] && extra+=($directory)
  done
done
(( $#extra )) || { print -u2 "no seeds for $harness (run tests/fuzz/make_seeds.py)"; exit 1; }
cd $build   # the path-only loaders stage inputs in the working directory
# halt_on_error/abort_on_error make UBSan and ASan reports fatal (a recorded
# crash). Leak detection is off: libxpc initializers leak at every launch on
# macOS, and memory growth is caught by -rss_limit_mb/-malloc_limit_mb instead.
export ASAN_OPTIONS=${ASAN_OPTIONS:-abort_on_error=1:detect_leaks=0:allocator_may_return_null=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}
if [[ $seconds == 0 ]]; then
  exec $binary -runs=0 -timeout=10 -rss_limit_mb=2048 -malloc_limit_mb=1024 -detect_leaks=0 $here/corpus/$harness
fi
exec $binary $corpus $extra $dict -fork=1 -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1 \
  -max_total_time=$seconds -timeout=10 -rss_limit_mb=2048 -malloc_limit_mb=1024 \
  -max_len=$max_len -use_value_profile=1 -artifact_prefix=$artifacts/ -print_final_stats=1 -detect_leaks=0 \
  > $build/logs/$harness.log 2>&1
