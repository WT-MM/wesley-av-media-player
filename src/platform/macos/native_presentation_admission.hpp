#pragma once

#include "video_quarter_turn.hpp"
#include "media/native_media_source.hpp"
#include "media/media_codec_facts.hpp"

#include <atomic>

namespace wam::macos {

// True before macOS 14, which added the display layer's sampleBufferRenderer
// and its extended-range opt-in. Tests force it, to run the macOS 13 path on a
// newer Mac.
inline std::atomic<bool> nativeLayerPredatesMacOS14ForTesting{false};
[[nodiscard]] inline bool nativeLayerPredatesMacOS14() noexcept {
  if (__builtin_available(macOS 14.0, *)) {
    return nativeLayerPredatesMacOS14ForTesting.load();
  }
  return true;
}

// Why the display layer cannot present this track, or nullptr. The system
// converts every other format, transfer, gamut and display size.
[[nodiscard]] inline const char* nativePresentationRefusal(
    const media::MediaVideoFormat& video, media::MediaCodec codec) noexcept {
  if (codec == media::MediaCodec::ProRes4444 &&
      media::mediaTransferIsHighDynamicRange(video.transferFunction))
    return "ProRes4444OpaqueRgbHdrUnsupported";
  if (!normalizedQuarterTurn(video.rotationDegrees))
    return "PresentationRotationUnsupported";
  // The layer's HDR has not been seen on macOS 13; mpv tone-maps it there.
  if (media::mediaTransferIsHighDynamicRange(video.transferFunction) &&
      nativeLayerPredatesMacOS14())
    return "HdrRequiresMacOS14";
  return nullptr;
}

}  // namespace wam::macos
