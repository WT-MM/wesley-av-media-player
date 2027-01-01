#include "platform/macos/mpegts_preview_source.hpp"

#include "platform/macos/mpegts_media_source.hpp"
#include "platform/macos/mpegts_sample_builder.hpp"
#include "platform/macos/native_preview_source_core.hpp"

namespace wam::macos {
namespace {

struct MpegTsPreviewTraits : MpegTsSourceTraits {
  struct PreviewWorkspace {};  // the cursor's bytes go straight to the block

  [[nodiscard]] static bool previewSampleBounded(
      const CompressedSample& raw,
      const media::MediaSourceLimits& limits) noexcept {
    return !raw.bytes.empty() &&
           raw.bytes.size() <= limits.maximumVideoSampleBytes;
  }

  [[nodiscard]] static CompressedSampleBuildStatus buildPreviewSample(
      const PreparedAsset&, media::CancellationToken,
      CMFormatDescriptionRef format, const media::MediaTrackDescriptor& track,
      const CompressedSample& raw, PreviewWorkspace&,
      ScopedSampleBuffer* out, std::string* error) {
    MpegTsSampleBuildInputs inputs;
    inputs.format = format;
    inputs.codec = track.codec;
    inputs.video = true;
    return buildMpegTsCompressedSampleBuffer(inputs, raw, out, error);
  }
};

}  // namespace

std::unique_ptr<NativePreviewSource> createMpegTsPreviewSource(
    NativePreviewBinding binding) noexcept {
  return NativePreviewSourceCore<MpegTsPreviewTraits>::create(
      std::move(binding));
}

}  // namespace wam::macos
