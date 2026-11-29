// Shared scaffolding for the fuzz harnesses in tests/fuzz/.
//
// Every harness is written once, as a WAM_FUZZ_TARGET body, and built two
// ways:
//   * WAM_BUILD_FUZZERS=ON: one libFuzzer executable per harness
//     (fuzz_libfuzzer_main.cpp supplies LLVMFuzzerTestOneInput).
//   * always: all harnesses linked into wam_fuzz_replay, which the
//     fuzz_regression ctest runs over the committed corpus with no fuzzer
//     runtime (fuzz_replay_main.cpp).
#pragma once

#include "media/byte_source.hpp"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wam::fuzz {

using Entry = int (*)(const std::uint8_t*, std::size_t);

struct Target {
  const char* name;
  Entry entry;
};

inline std::vector<Target>& registry() {
  static std::vector<Target> targets;
  return targets;
}

struct Registration {
  Registration(const char* name, Entry entry) {
    registry().push_back({name, entry});
  }
};

// A harness-level invariant. Aborts so libFuzzer records the input.
[[noreturn]] inline void fail(const char* what, const char* file, int line) {
  std::fprintf(stderr, "fuzz invariant failed: %s (%s:%d)\n", what, file, line);
  std::abort();
}

// Memory-backed reader with the StableFileReader contract: a read that would
// cross EOF fails without writing. It also bounds read amplification: a parser
// that re-reads a small input without end is the I/O face of a hang, and
// QuickLook runs it against files the user never opened.
class MemoryReader final : public media::SeekableByteReader {
 public:
  explicit MemoryReader(std::span<const std::uint8_t> bytes) noexcept
      : bytes_(bytes) {}

  [[nodiscard]] std::uint64_t size() const noexcept override {
    return bytes_.size();
  }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (offset > bytes_.size() || destination.size() > bytes_.size() - offset) {
      return false;
    }
    bytesRead_ += destination.size();
    ++reads_;
    // 64 MiB plus 4096 passes over the input. Generous on purpose: this is
    // a tripwire for unbounded rescans, not a performance budget.
    if (bytesRead_ > (64ULL << 20) + 4096ULL * bytes_.size()) {
      fail("read amplification", __FILE__, __LINE__);
    }
    if (!destination.empty()) {
      std::memcpy(destination.data(), bytes_.data() + offset, destination.size());
    }
    return true;
  }
  [[nodiscard]] std::uint64_t reads() const noexcept { return reads_; }

 private:
  std::span<const std::uint8_t> bytes_;
  std::uint64_t bytesRead_{0};
  std::uint64_t reads_{0};
};

// Splits the input into pieces at a delimiter that is unlikely in real media,
// so one input can drive several byte-level arguments (e.g. a config record
// and the packets that follow it) while staying mutation-friendly.
inline std::vector<std::span<const std::uint8_t>> splitInput(
    std::span<const std::uint8_t> input, std::size_t maximumPieces) {
  static constexpr std::uint8_t kDelimiter[] = {'F', 'U', 'Z', 'Z'};
  std::vector<std::span<const std::uint8_t>> pieces;
  std::size_t begin = 0;
  for (std::size_t at = 0; at + sizeof kDelimiter <= input.size() &&
                           pieces.size() + 1 < maximumPieces;) {
    if (std::memcmp(input.data() + at, kDelimiter, sizeof kDelimiter) == 0) {
      pieces.push_back(input.subspan(begin, at - begin));
      at += sizeof kDelimiter;
      begin = at;
    } else {
      ++at;
    }
  }
  pieces.push_back(input.subspan(begin));
  return pieces;
}

// For the loaders that only take a path: writes the input to a per-process
// file in the working directory (the build tree; never a system temp
// directory) and returns its path. The caller removes it.
inline std::filesystem::path stage(const char* stem, std::span<const std::uint8_t> bytes) {
#if defined(_WIN32)
  const auto pid = _getpid();
#else
  const auto pid = getpid();
#endif
  auto path = std::filesystem::current_path() / (std::string(stem) + "-" + std::to_string(pid));
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  return path;
}

// WAM_FUZZ_VERBOSE=1 makes harnesses say how deep each input got, which is
// how a seed set is checked for actually reaching the code it is meant for.
inline bool verbose() {
  static const bool on = std::getenv("WAM_FUZZ_VERBOSE") != nullptr;
  return on;
}

inline std::string_view asText(std::span<const std::uint8_t> bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

inline std::span<const std::byte> asBytes(std::span<const std::uint8_t> bytes) {
  return std::as_bytes(bytes);
}

}  // namespace wam::fuzz

#define WAM_FUZZ_CHECK(condition)                                  \
  do {                                                             \
    if (!(condition)) ::wam::fuzz::fail(#condition, __FILE__, __LINE__); \
  } while (false)

#define WAM_FUZZ_TARGET(name)                                              \
  static int wamFuzzBody_##name(const std::uint8_t* data, std::size_t size); \
  static const ::wam::fuzz::Registration wamFuzzRegistration_##name{       \
      #name, &wamFuzzBody_##name};                                         \
  static int wamFuzzBody_##name(const std::uint8_t* data, std::size_t size)
