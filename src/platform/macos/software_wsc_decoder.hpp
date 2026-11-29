#pragma once

#include "video_decoder_contract.hpp"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace wam::macos {

// WSC has no CoreMedia codec type and no Apple decoder. 'wscv' is WAM's own
// code (media_codec_facts.hpp); VideoToolbox refuses it, so a WSC stream never
// reaches a decompression session.
inline constexpr CMVideoCodecType kWamVideoCodecTypeWsc =
    static_cast<CMVideoCodecType>('wscv');

// Software WSC decode stage, one implementation of the backend contract in
// video_decoder_contract.hpp behind VideoDecodeLane. Built only with
// WAM_ENABLE_WSC (docs/wsc/PLAYBACK.md).
//
// The codec is the vendored Rust crate third_party/wsc, linked statically
// through its C ABI (it is MIT and std-only, so unlike the LGPL WMV3 library it
// needs no dlopen boundary, and available() is a constant). Like the VP8 and
// WMV3 stages it decodes synchronously on the calling dispatcher worker (the
// codec fans slices out to a few scoped threads inside that call) and owns at
// most one converted frame waiting for drainPresentation(), so it draws from
// the shared SoftwarePresentationPool at the depth VP8 established.
//
// OUTPUT. WSC is lossless 8-bit RGB/RGBA. For a presenter that hands surfaces
// straight to a display layer (the default layer route) the stage emits
// 32BGRA, so what is shown is bit-exact with what was encoded (alpha is forced
// opaque). Every other presenter samples NV12 in process (the scene-graph
// route, the preview lane), so there the stage converts to BT.709 video-range
// NV12 -- a lossy 4:2:0 view of the same frame, which is what those presenters
// can draw.
class SoftwareWscDecoder final {
public:
  explicit SoftwareWscDecoder(VideoDecoderOptions options = {});
  ~SoftwareWscDecoder();

  SoftwareWscDecoder(const SoftwareWscDecoder &) = delete;
  SoftwareWscDecoder &operator=(const SoftwareWscDecoder &) = delete;
  SoftwareWscDecoder(SoftwareWscDecoder &&) = delete;
  SoftwareWscDecoder &operator=(SoftwareWscDecoder &&) = delete;

  [[nodiscard]] bool configure(const VideoStreamConfiguration &configuration,
                               DecodedFrameSink &sink, std::string *error);
  [[nodiscard]] VideoDecodeSubmitResult
  submitCMSampleBuffer(CMSampleBufferRef sample, std::uint64_t generation,
                       std::string *error);

  [[nodiscard]] VideoDecodeDrainProgress
  beginEndOfStream(std::uint64_t generation, std::string *error);
  [[nodiscard]] VideoDecodeDrainProgress
  drainPresentation(std::uint64_t generation, std::string *error);
  [[nodiscard]] VideoDecodeDrainProgress
  drainEndOfStream(std::uint64_t generation, std::string *error);
  void flush(std::uint64_t nextGeneration) noexcept;
  [[nodiscard]] VideoDecoderRetireProgress
  retire(std::uint64_t retiredGeneration,
         std::uint64_t invalidationGeneration) noexcept;
  void close() noexcept;

  [[nodiscard]] VideoDecoderStats stats() const noexcept;
  [[nodiscard]] VideoDecoderMemoryFacts memoryFacts() const noexcept;
  [[nodiscard]] std::optional<std::string> takeLastError();

  [[nodiscard]] static constexpr bool available() noexcept { return true; }

  // The surface format this stage emits for `interop` (see OUTPUT above).
  [[nodiscard]] static constexpr OSType
  outputPixelFormat(VideoDecoderOutputInterop interop) noexcept {
    return interop == VideoDecoderOutputInterop::DisplayLayer
               ? kCVPixelFormatType_32BGRA
               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  }

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Packed RGB (3 channels) or RGBA (4) -> a locked 32BGRA or NV12 surface of
// the same size. Alpha is forced to 255. Exposed for the tests.
[[nodiscard]] bool copyWscPixels(CVPixelBufferRef destination,
                                 const std::uint8_t *pixels, unsigned width,
                                 unsigned height, unsigned channels) noexcept;

} // namespace wam::macos
