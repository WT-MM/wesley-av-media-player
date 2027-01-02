#pragma once
#include "cancellation.hpp"
#include "media/subtitle_text.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <string>
#include <vector>

namespace wam {
enum class CaptionEngine { Whisper, Apple };
struct CaptionCapabilities {
  bool available = false;
  bool asset_ready = false;
  bool needs_download = false;
  // Apple does not publish a reliable download size.
  std::int64_t download_bytes = -1;
  std::string locale;
};
inline CaptionEngine selectCaptionEngine(CaptionCapabilities apple,
                                         bool translate = false) noexcept {
  return apple.available && apple.asset_ready && !translate
             ? CaptionEngine::Apple : CaptionEngine::Whisper;
}
struct CaptionSegment {
  double start = 0, end = 0;
  std::string text;
  bool final = false;
};
// A revision replaces overlapping volatile ranges, never stable final text.
inline void reviseCaptionSegments(std::vector<CaptionSegment>& store,
                                  CaptionSegment segment) {
  if (!std::isfinite(segment.start) || !std::isfinite(segment.end) ||
      segment.start < 0 || segment.end <= segment.start || segment.end > 1.0e7) return;
  // Half-open ranges: adjacent sentences are independent. Reject stale
  // revisions (including retry duplicates) that overlap already final text.
  if (std::any_of(store.begin(), store.end(), [&](const auto& old) {
        return old.final && old.start < segment.end && old.end > segment.start;
      })) return;
  std::erase_if(store, [&](const auto& old) {
    return !old.final && old.start < segment.end && old.end > segment.start;
  });
  if (!segment.text.empty()) store.push_back(std::move(segment));
  std::stable_sort(store.begin(), store.end(), [](const auto& a, const auto& b) {
    return a.start < b.start;
  });
}
inline media::subtitles::Cue cueFrom(const CaptionSegment& segment) {
  return {std::llround(segment.start * 1e9), std::llround(segment.end * 1e9), segment.text};
}
// False when the file could not be written to its end.
inline bool writeSubRip(const std::filesystem::path& path,
                        const std::vector<media::subtitles::Cue>& cues) {
  const auto stamp = [](std::int64_t nanoseconds) {
    const std::int64_t n = (nanoseconds + 500'000) / 1'000'000;
    char text[40];
    std::snprintf(text, sizeof text, "%02lld:%02lld:%02lld,%03lld",
                  static_cast<long long>(n / 3600000), static_cast<long long>(n / 60000 % 60),
                  static_cast<long long>(n / 1000 % 60), static_cast<long long>(n % 1000));
    return std::string(text);
  };
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  std::size_t index = 0;
  for (const auto& cue : cues)
    output << ++index << '\n' << stamp(cue.startNanoseconds) << " --> "
           << stamp(cue.endNanoseconds) << '\n' << cue.text << "\n\n";
  // The last block is only written, and can only fail, on close.
  output.close();
  return bool(output);
}
struct CaptionBackendEvents {
  std::function<void(float, const std::string&)> progress;
  std::function<void(CaptionSegment)> segment;
};
// The staging SRT is missing its end.
inline constexpr char kCaptionsCutOff[] =
    "The captions could not be written completely. Check that the disk has free space.";
struct CaptionBackendResult { bool succeeded = false; std::string error; };
// Query is worker-only (OS inventory may do IPC). Prepare/start return futures;
// events run off-main, borrowed only for the call. One operation per backend.
// cancel never waits; finish joins off-main before event owners are destroyed.
// Progress without a message only says that the backend is at work. giveUp ends
// a future whose backend does not answer even a cancel.
class CaptionBackend {
public:
  virtual ~CaptionBackend() = default;
  virtual CaptionCapabilities capabilities(const std::string& locale) = 0;
  virtual std::future<CaptionBackendResult> prepare(bool consent,
                                                    CaptionBackendEvents events) = 0;
  virtual std::future<CaptionBackendResult> start(
      const std::filesystem::path& pcm16kMonoWav,
      const std::filesystem::path& stagingSrt, CaptionBackendEvents events) = 0;
  virtual void cancel() noexcept = 0;
  virtual void giveUp() {}
  virtual void finish() = 0;
};
} // namespace wam
