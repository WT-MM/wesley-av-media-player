// The QuickLook thumbnail path (packaging/quicklook/wam_thumbnail_frame.mm),
// which Finder runs against files the user never opened: prepare with a
// required video track -> the 10 %-in plan -> the first keyframe ->
// createVideoFormatDescription (avcC/hvcC/vpcC/av1C into CoreMedia) -> the
// compressed sample buffer build (Annex B -> AVCC for TS). Everything except
// the final VideoToolbox decode, which is system code and not ours to fuzz.
#include "fuzz_support.hpp"

#include "media/matroska_demuxer.hpp"
#include "media/mpegts_demuxer.hpp"
#include "platform/macos/core_media_carriage.hpp"
#include "platform/macos/matroska_sample_builder.hpp"
#include "platform/macos/mpegts_sample_builder.hpp"
#include "platform/macos/software_vp8_decoder.hpp"
#include "platform/macos/software_wmv3_decoder.hpp"

#include <CoreMedia/CoreMedia.h>

#include <algorithm>
#include <memory>
#include <string>
#include <variant>

// The appex's own configuration: no VP8 or WMV3 library inside it.
namespace wam::macos {
bool SoftwareVp8Decoder::available() noexcept { return false; }
bool SoftwareWmv3Decoder::available() noexcept { return false; }
}  // namespace wam::macos

namespace {

using namespace wam::media;

// Same arithmetic as wam_thumbnail_frame.mm's PreferredTarget.
MediaTime preferredTarget(MediaTime duration) noexcept {
  if (!duration.valid() || duration.value <= 0) return MediaTime{0, 1};
  std::int64_t ticks = duration.value / 10;
  ticks = std::min(ticks, 120 * static_cast<std::int64_t>(duration.timescale));
  ticks = std::min(ticks, duration.value - 1);
  return MediaTime{std::max<std::int64_t>(ticks, 0), duration.timescale};
}

const MediaTrackDescriptor* selectedVideo(const MediaSourceDescriptor& descriptor) {
  for (const auto& track : descriptor.tracks) {
    if (descriptor.selectedVideo && track.id == *descriptor.selectedVideo) return &track;
  }
  for (const auto& track : descriptor.tracks) {
    if (track.kind == MediaTrackKind::Video) return &track;
  }
  return nullptr;
}

bool admits(const MediaTrackDescriptor& track) {
  return track.video && track.video->codedWidth != 0 && track.video->codedHeight != 0 &&
         track.video->codedWidth <= 4096 && track.video->codedHeight <= 4096;
}

bool thumbnailMatroska(std::span<const std::uint8_t> bytes) {
  namespace mkv = wam::media::matroska;
  MediaSourceOpenOptions options{};
  options.selection.requireVideo = true;
  auto outcome = mkv::prepareMatroska(std::make_shared<wam::fuzz::MemoryReader>(bytes),
                                      "fuzz.mkv", options);
  if (outcome.status != MediaSourceOpenStatus::Ready || !outcome.asset) return false;
  const auto& asset = *outcome.asset;
  const MediaTrackDescriptor* track = selectedVideo(*asset.descriptor());
  if (track == nullptr || !admits(*track)) return false;
  auto planned = asset.planGeneration(preferredTarget(asset.descriptor()->duration),
                                      MediaSeekMode::Accurate);
  if (!planned.plan) return false;
  auto cursor = asset.makeVideoCursor(*planned.plan);
  if (!cursor) return false;
  mkv::MatroskaCompressedSample keyframe{};
  bool found = false;
  for (int attempt = 0; attempt < 4 && !found; ++attempt) {
    auto read = cursor->readNext();
    auto* sample = std::get_if<mkv::MatroskaCompressedSample>(&read);
    if (sample == nullptr) break;
    if (sample->keyFrame) {
      keyframe = *sample;
      found = true;
    }
  }
  if (!found) return false;
  CMVideoFormatDescriptionRef format = wam::macos::createVideoFormatDescription(*track);
  if (wam::fuzz::verbose()) std::fprintf(stderr, "matroska keyframe, format %p\n", static_cast<const void*>(format));
  if (format == nullptr) return false;
  wam::macos::MatroskaSampleBuildInputs inputs{};
  inputs.asset = &asset;
  inputs.format = format;
  inputs.video = true;
  wam::macos::ScopedSampleBuffer built;
  std::string error;
  const auto status = wam::macos::buildMatroskaCompressedSampleBuffer(inputs, keyframe,
                                                                     &built, &error);
  if (wam::fuzz::verbose()) std::fprintf(stderr, "  built=%d %s\n", int(status), error.c_str());
  CFRelease(format);
  return true;
}

bool thumbnailMpegTs(std::span<const std::uint8_t> bytes) {
  namespace ts = wam::media::mpegts;
  MediaSourceOpenOptions options{};
  options.selection.requireVideo = true;
  auto outcome =
      ts::prepareMpegTs(std::make_shared<wam::fuzz::MemoryReader>(bytes), "fuzz.ts", options);
  if (outcome.status != MediaSourceOpenStatus::Ready || !outcome.asset) return false;
  const auto& asset = *outcome.asset;
  const MediaTrackDescriptor* track = selectedVideo(*asset.descriptor());
  if (track == nullptr || !admits(*track)) return false;
  auto planned = asset.planGeneration(preferredTarget(asset.descriptor()->duration),
                                      MediaSeekMode::Accurate);
  if (!planned.plan) return false;
  auto cursor = asset.makeVideoCursor(*planned.plan);
  if (!cursor) return false;
  ts::MpegTsCompressedSample keyframe{};
  bool found = false;
  for (int attempt = 0; attempt < 16 && !found; ++attempt) {
    auto read = cursor->readNext();
    auto* sample = std::get_if<ts::MpegTsCompressedSample>(&read);
    if (sample == nullptr) break;
    if (sample->keyFrame && sample->decodableFromCold) {
      keyframe = *sample;
      found = true;
    }
  }
  if (!found) return false;
  CMVideoFormatDescriptionRef format = wam::macos::createVideoFormatDescription(*track);
  if (wam::fuzz::verbose()) std::fprintf(stderr, "mpegts keyframe, format %p\n", static_cast<const void*>(format));
  if (format == nullptr) return false;
  std::vector<std::byte> workspace;
  wam::macos::MpegTsSampleBuildInputs inputs{};
  inputs.asset = &asset;
  inputs.format = format;
  inputs.codec = track->codec;
  inputs.video = true;
  inputs.workspace = &workspace;
  wam::macos::ScopedSampleBuffer built;
  std::string error;
  const auto status =
      wam::macos::buildMpegTsCompressedSampleBuffer(inputs, keyframe, &built, &error);
  if (wam::fuzz::verbose()) std::fprintf(stderr, "  built=%d %s\n", int(status), error.c_str());
  CFRelease(format);
  return true;
}

}  // namespace

WAM_FUZZ_TARGET(quicklook) {
  @autoreleasepool {
    const std::span<const std::uint8_t> bytes(data, size);
    // copyKeyframeImage's fallback order for an unrouted extension.
    if (!thumbnailMatroska(bytes)) static_cast<void>(thumbnailMpegTs(bytes));
  }
  return 0;
}
