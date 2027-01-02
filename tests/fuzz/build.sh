#!/bin/zsh
# Configures and builds the libFuzzer harnesses under ASan + UBSan.
#   tests/fuzz/build.sh [build-dir]      (default: <repo>-fuzz-build)
# Apple's toolchain ships no libFuzzer runtime, so this uses Homebrew LLVM,
# linked against Homebrew's own libc++: its libFuzzer is built against that
# libc++ and crashes in AddToCorpus when mixed with the system one.
# The Xcode ld is named explicitly: a conda ld64 earlier in PATH asserts.
# No CMAKE_BUILD_TYPE, so NDEBUG stays undefined and product asserts fire.
set -euo pipefail
repo=${0:A:h:h:h}
build=${1:-${repo}-fuzz-build}
llvm=${WAM_FUZZ_LLVM:-/opt/homebrew/opt/llvm}
[[ -x $llvm/bin/clang++ ]] || { print -u2 "no clang at $llvm (set WAM_FUZZ_LLVM)"; exit 1; }
flags="-fsanitize=address,undefined,fuzzer-no-link -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1"
link="--ld-path=$(xcrun -f ld) -L$llvm/lib/c++ -Wl,-rpath,$llvm/lib/c++ -lc++ -lc++abi"
cmake -S $repo -B $build -G Ninja \
  -DCMAKE_BUILD_TYPE= \
  -DCMAKE_C_COMPILER=$llvm/bin/clang -DCMAKE_CXX_COMPILER=$llvm/bin/clang++ \
  -DCMAKE_OBJCXX_COMPILER=$llvm/bin/clang++ \
  -DCMAKE_OSX_SYSROOT=$(xcrun --show-sdk-path) \
  "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" "-DCMAKE_OBJCXX_FLAGS=$flags" \
  "-DCMAKE_EXE_LINKER_FLAGS=$link" "-DCMAKE_SHARED_LINKER_FLAGS=$link" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=13.3 \
  -DWAM_BUILD_FUZZERS=ON -DBUILD_TESTING=OFF -DWAM_BUILD_APP=OFF -DWAM_BUILD_WAMKIT=OFF \
  -DWAM_ENABLE_MACOS_NATIVE_VIDEO=OFF -DWAM_ENABLE_AVFORMAT_STAGE=ON \
  -DCMAKE_PREFIX_PATH=${WAM_FUZZ_QT:-/opt/homebrew/opt/qt}
${=WAM_FUZZ_NINJA:-ninja -j4} -C $build $(cd $build && ninja -t targets all | sed -n 's/^\(wam_fuzz_[a-z0-9_]*\):.*/\1/p' | sort -u)
