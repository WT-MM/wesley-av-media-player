#pragma once

#include "video_quarter_turn.hpp"
#include "media/native_media_source.hpp"
#include "media/media_codec_facts.hpp"

namespace wam::macos {

// Why the display layer cannot present this track, or nullptr. The system
// converts every other format, transfer, gamut and display size.
[[nodiscard]] inline const char* nativePresentationRefusal(
    const media::MediaVideoFormat& video, media::MediaCodec codec) noexcept {
  if (codec == media::MediaCodec::ProRes4444 &&
      media::mediaTransferIsHighDynamicRange(video.transferFunction))
    return "ProRes4444OpaqueRgbHdrUnsupported";
  if (!normalizedQuarterTurn(video.rotationDegrees))
    return "PresentationRotationUnsupported";
  return nullptr;
}

}  // namespace wam::macos
