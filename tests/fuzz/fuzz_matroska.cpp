// Matroska/WebM demuxer, driven the way a file open drives it: prepare
// (EBML header, SeekHead, Info, Tracks, Cues or a Cluster scan, CodecPrivate
// admission for every track) -> planGeneration at several targets in both
// seek modes -> video and audio cursors read to the end (bounded) -> every
// sample's ranges copied out of the asset.
#include "fuzz_support.hpp"

#include "media/matroska_demuxer.hpp"
#include "media/matroska_file.hpp"

#include <memory>
#include <variant>

namespace {

using namespace wam::media;
using namespace wam::media::matroska;

// Reads per cursor. Bounds the harness, not the product: a cursor that never
// ends is still caught, because it keeps a seed busy past -timeout.
constexpr int kMaximumReads = 400;

void drain(const MatroskaPreparedAsset& asset, std::unique_ptr<MatroskaCursor> cursor,
           std::uint64_t fileSize, std::vector<std::byte>& scratch) {
  if (!cursor) return;
  for (int read = 0; read < kMaximumReads; ++read) {
    auto result = cursor->readNext();
    const auto* sample = std::get_if<MatroskaCompressedSample>(&result);
    if (sample == nullptr) {
      if (wam::fuzz::verbose()) std::fprintf(stderr, "  cursor: %d samples\n", read);
      return;
    }
    WAM_FUZZ_CHECK(sample->frameCount >= 1 &&
                   sample->frameCount <= sample->frames.size());
    std::size_t total = 0;
    for (std::size_t i = 0; i < sample->frameCount; ++i) {
      const auto range = sample->frames[i].bytes;
      WAM_FUZZ_CHECK(range.offset <= fileSize && range.size <= fileSize - range.offset);
      total += range.size;
    }
    WAM_FUZZ_CHECK(total == sample->aggregateBytes);
    WAM_FUZZ_CHECK(sample->aggregateBytes <= MediaSourceLimits::kHardMaximumVideoSampleBytes);
    scratch.resize(total);
    static_cast<void>(asset.copyRanges(
        std::span<const FrameRange>(sample->frames.data(), sample->frameCount), scratch));
  }
}

void drive(std::span<const std::uint8_t> bytes, bool requireVideo) {
  auto reader = std::make_shared<wam::fuzz::MemoryReader>(bytes);
  MediaSourceOpenOptions options{};
  options.selection.requireVideo = requireVideo;
  options.selection.requireAudio = false;
  // As a file is opened: only as far as it is whole.
  const auto part = wholePart(reader, {});
  WAM_FUZZ_CHECK(part.reader != nullptr && part.reader->size() <= bytes.size());
  const auto outcome = prepareMatroska(part.reader, "fuzz.mkv", options);
  if (wam::fuzz::verbose()) {
    std::fprintf(stderr, "%s prepare(requireVideo=%d): %s %s\n", "matroska", requireVideo,
                 outcome.status == MediaSourceOpenStatus::Ready ? "ready" : "refused",
                 outcome.message.c_str());
  }
  if (outcome.status != MediaSourceOpenStatus::Ready || !outcome.asset) return;
  const auto& asset = *outcome.asset;
  const auto& descriptor = asset.descriptor();
  WAM_FUZZ_CHECK(descriptor != nullptr);
  WAM_FUZZ_CHECK(descriptor->tracks.size() <= MediaSourceLimits::kHardMaximumTracks);

  const MediaTime duration = descriptor->duration;
  std::vector<MediaTime> targets{MediaTime{0, 1}};
  if (duration.valid() && duration.value > 0) {
    targets.push_back({duration.value / 10, duration.timescale});
    targets.push_back({duration.value - 1, duration.timescale});
    targets.push_back({duration.value, duration.timescale});
  }
  targets.push_back({INT64_MAX / 2, 1'000'000'000});
  targets.push_back({-1, 1000});

  std::vector<std::byte> scratch;
  bool first = true;
  for (const auto target : targets) {
    for (const auto mode : {MediaSeekMode::Accurate, MediaSeekMode::KeyFrame}) {
      const auto planned = asset.planGeneration(target, mode);
      if (!planned.plan) continue;
      // Full reads only from the first landed plan; later plans prove the
      // planner and the cursors' start-up, which is where seeks differ.
      if (first) {
        drain(asset, asset.makeVideoCursor(*planned.plan), bytes.size(), scratch);
        drain(asset, asset.makeAudioCursor(*planned.plan), bytes.size(), scratch);
        first = false;
      } else {
        if (auto video = asset.makeVideoCursor(*planned.plan)) {
          static_cast<void>(video->readNext());
        }
        if (auto audio = asset.makeAudioCursor(*planned.plan)) {
          static_cast<void>(audio->readNext());
        }
      }
    }
  }
}

}  // namespace

WAM_FUZZ_TARGET(matroska) {
  const std::span<const std::uint8_t> bytes(data, size);
  drive(bytes, /*requireVideo=*/false);
  drive(bytes, /*requireVideo=*/true);
  return 0;
}
