// MPEG-TS / M2TS demuxer, driven the way a file open drives it: prepare
// (framing detection, PAT/PMT, program grading, the PES/PTS index scan,
// codec configuration capture) -> planGeneration at several targets in both
// seek modes -> video and audio cursors read to the end (bounded) -> every
// sample's access unit gathered out of the transport packets.
#include "fuzz_support.hpp"

#include "media/mpegts_demuxer.hpp"

#include <memory>
#include <variant>

namespace {

using namespace wam::media;
using namespace wam::media::mpegts;

constexpr int kMaximumReads = 400;

void drain(const MpegTsPreparedAsset& asset, std::unique_ptr<MpegTsCursor> cursor,
           std::uint64_t fileSize, std::vector<std::byte>& scratch) {
  if (!cursor) return;
  for (int read = 0; read < kMaximumReads; ++read) {
    auto result = cursor->readNext();
    const auto* sample = std::get_if<MpegTsCompressedSample>(&result);
    if (sample == nullptr) {
      if (wam::fuzz::verbose()) std::fprintf(stderr, "  cursor: %d samples\n", read);
      return;
    }
    WAM_FUZZ_CHECK(sample->firstPacketOffset < fileSize);
    WAM_FUZZ_CHECK(sample->payloadBytes <= MediaSourceLimits::kHardMaximumVideoSampleBytes);
    scratch.resize(sample->payloadBytes);
    static_cast<void>(asset.copyAccessUnit(*sample, scratch));
  }
}

void drive(std::span<const std::uint8_t> bytes, bool requireVideo) {
  auto reader = std::make_shared<wam::fuzz::MemoryReader>(bytes);
  MediaSourceOpenOptions options{};
  options.selection.requireVideo = requireVideo;
  options.selection.requireAudio = false;
  const auto outcome = prepareMpegTs(reader, "fuzz.ts", options);
  if (wam::fuzz::verbose()) {
    std::fprintf(stderr, "%s prepare(requireVideo=%d): %s %s\n", "mpegts", requireVideo,
                 outcome.status == MediaSourceOpenStatus::Ready ? "ready" : "refused",
                 outcome.message.c_str());
  }
  if (outcome.status != MediaSourceOpenStatus::Ready || !outcome.asset) return;
  const auto& asset = *outcome.asset;
  const auto& descriptor = asset.descriptor();
  WAM_FUZZ_CHECK(descriptor != nullptr);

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

WAM_FUZZ_TARGET(mpegts) {
  const std::span<const std::uint8_t> bytes(data, size);
  drive(bytes, /*requireVideo=*/false);
  drive(bytes, /*requireVideo=*/true);
  return 0;
}
