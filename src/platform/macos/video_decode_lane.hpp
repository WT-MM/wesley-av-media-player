#pragma once

#include "core_media_codec_facts.hpp"
#include "native_video_color.hpp"
#include "software_vp8_decoder.hpp"
#include "software_wmv3_decoder.hpp"
#include "video_toolbox_decoder.hpp"
#if defined(WAM_ENABLE_AVCODEC_STAGE)
#include "software_avcodec_video_decoder.hpp"
#include "native_video_decode_plan.hpp"
#endif

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace wam::macos {

// The one decoder configuration for a selected video track, shared by main
// playback and the preview lane so both decode with the same colour.
// The hardware REQUIREMENT comes from the codec facts: requiring hardware
// where the platform's only decoder is software fails
// VTDecompressionSessionCreate with kVTCouldNotFindVideoDecoderErr (-12906) on
// a stream that demonstrably decodes. Every codec still PREFERS hardware. An
// HDR transfer forces a 10-bit output surface (see
// VideoStreamConfiguration::highDynamicRangeTransfer), and the colour
// extensions are stated here so a synthesized description carries them.
[[nodiscard]] inline VideoStreamConfiguration videoStreamConfigurationFor(
    const media::MediaTrackDescriptor &track, std::uint64_t generation) {
  const media::MediaVideoFormat &video = *track.video;
  return {coreMediaCodecType(track.codec),
          {static_cast<std::int32_t>(video.codedWidth),
           static_cast<std::int32_t>(video.codedHeight)},
          track.codecConfiguration,
          true,
          media::mediaCodecFacts(track.codec).requiresHardwareDecode,
          generation,
          media::mediaTransferIsHighDynamicRange(video.transferFunction),
          colorPrimariesExtension(video.colorPrimaries),
          transferFunctionExtension(video.transferFunction),
          ycbcrMatrixExtension(video.matrixCoefficients),
          video.fullRangeVideo};
}

// Random access into an open-GOP stream begins on a picture whose *leading*
// pictures follow it in decode order but present before it. HEVC calls them
// RASL/RADL; x265 emits them at every CRA, while closed-GOP H.264 streams
// never produce the shape. When the
// random-access point itself starts the decode, VideoToolbox has none of the
// pictures those leading pictures reference and answers
// kVTVideoDecoderReferenceMissingErr, which the decoder correctly reports as a
// hard callback failure. The stream is not broken: HEVC states that leading
// pictures associated with a random-access point that begins the bitstream are
// not output and need not be decodable, and no later picture may reference
// them. They also present strictly before that random-access point, which the
// source located at or before the generation's presentation floor, so they can
// never become a visible frame. Recognize them from timing alone and drop them
// as compressed preroll rather than submitting an undecodable access unit.
[[nodiscard]] inline bool leadingPictureBeforeGenerationStart(
    media::MediaTime presentation, bool keyFrame,
    const std::optional<media::MediaTime>& generationStart) noexcept {
  if (keyFrame || !generationStart) {
    return false;
  }
  const auto order = media::compareMediaTime(presentation, *generationStart);
  return order && *order == media::MediaTimeOrder::Less;
}

// The one decode backend NativeVideoConsumer owns, selected once per open.
//
// Every method here is the same method the consumer already called on
// VideoToolboxDecoder, with the same signature and the same result type, so
// the consumer's state machine, its stats proofs and its EOS/flush/retire
// lifecycle are the same for every backend (VideoToolbox, libvpx VP8, the
// WMV3 library, and libavcodec when WAM_ENABLE_AVCODEC_STAGE is defined). A
// backend that changed the seam would have to re-prove all of it.
//
// SELECTION HAPPENS ONCE, IN configure(). With the libavcodec stage built it
// walks nativeVideoDecodePlan()'s candidates in order, and each VideoToolbox
// candidate overwrites requireHardwareDecode/preferHardwareDecode with its own
// hardware/software choice; otherwise it keys on the CoreMedia codec type
// (VP8 to libvpx, everything else to VideoToolbox). After that the only
// per-call cost is one predictable variant dispatch that never changes for
// the life of a generation -- not a lookup, not a virtual call, and nothing
// that runs per pixel or per sample. See
// docs/AGENT_PERFORMANCE_PRINCIPLES.md, "Dispatch at the top, not in the
// loop".
//
// A software backend is constructed only when selected, and becomes the
// active backend only once it has configured.
class VideoDecodeLane final {
private:
  template <typename Self, typename Function>
  static decltype(auto) withBackend(Self &self, Function &&function) {
    return std::visit(
        [&](const auto &backend) -> decltype(auto) {
          return function(*backend);
        },
        self.active_);
  }
  template <typename Function> decltype(auto) with(Function &&function) {
    return withBackend(*this, std::forward<Function>(function));
  }
  template <typename Function>
  decltype(auto) with(Function &&function) const {
    return withBackend(*this, std::forward<Function>(function));
  }

public:
  explicit VideoDecodeLane(VideoDecoderOptions options = {})
      : options_(options), videoToolbox_(options) {}
  // What the numbers in media::DamageCredit can be tuned by.
  ~VideoDecodeLane() {
    const VideoDecoderStats last = stats();
    if (last.damagedFrames != 0) {
      std::fprintf(stderr, "WAM: damaged pictures=%llu stills_ms=%.0f\n",
                   static_cast<unsigned long long>(last.damagedFrames),
                   last.stillSeconds * 1000);
    }
  }

  VideoDecodeLane(const VideoDecodeLane &) = delete;
  VideoDecodeLane &operator=(const VideoDecodeLane &) = delete;
  VideoDecodeLane(VideoDecodeLane &&) = delete;
  VideoDecodeLane &operator=(VideoDecodeLane &&) = delete;

  [[nodiscard]] bool configure(const VideoStreamConfiguration &configuration,
                               DecodedFrameSink &sink, std::string *error) {
    // WMV3 has exactly one decoder on every build: no Apple codec and no
    // libavcodec adapter decodes it.
    if (configuration.codec == kWamVideoCodecTypeWmv3) {
      close();
      active_ = &videoToolbox_;
      auto wmv3 = std::make_unique<SoftwareWmv3Decoder>(options_);
      if (!wmv3->configure(configuration, sink, error)) {
        return false;
      }
      active_ = std::move(wmv3);
      return true;
    }
#if defined(WAM_ENABLE_AVCODEC_STAGE)
    close();
    active_ = &videoToolbox_;
    const auto plan = nativeVideoDecodePlan(configuration, SoftwareVp8Decoder::available());
    for (const auto& candidate : plan.candidates) {
      if (candidate.refusal != media::DecodeRefusal::None) continue;
      auto configured = configuration;
      switch (candidate.implementation) {
      case media::DecodeImplementation::VideoToolboxHardware:
      case media::DecodeImplementation::VideoToolboxSoftware:
        configured.requireHardwareDecode = candidate.implementation == media::DecodeImplementation::VideoToolboxHardware;
        configured.preferHardwareDecode = configured.requireHardwareDecode;
        if (videoToolbox_.configure(configured, sink, error)) {
          std::fprintf(stderr, "WAM: native decoder stage=%s codec=%08x\n",
              videoToolbox_.stats().usingHardwareAcceleratedDecoder ? "VideoToolboxHardware" : "VideoToolboxSoftware", configuration.codec);
          if (error) error->clear();
          return true;
        }
        videoToolbox_.close();
        break;
      case media::DecodeImplementation::Libavcodec: {
        auto avcodec = std::make_unique<SoftwareAvcodecVideoDecoder>(options_);
        if (!avcodec->configure(configured, sink, error)) return false;
        active_ = std::move(avcodec);
        std::fprintf(stderr, "WAM: native decoder stage=Libavcodec codec=%08x\n", configuration.codec);
        if (error) error->clear();
        return true;
      }
      case media::DecodeImplementation::Libvpx: {
        auto vp8 = std::make_unique<SoftwareVp8Decoder>(options_);
        if (!vp8->configure(configured, sink, error)) return false;
        active_ = std::move(vp8);
        std::fprintf(stderr, "WAM: native decoder stage=Libvpx codec=%08x\n", configuration.codec);
        if (error) error->clear();
        return true;
      }
      default: break;
      }
    }
    if (error) *error = "NativeDecodePlanExhausted";
    return false;
#else
    if (configuration.codec == kWamVideoCodecTypeVp8) {
      if (!SoftwareVp8Decoder::available()) {
        if (error != nullptr) {
          *error = "this build has no software VP8 decoder";
        }
        return false;
      }
      // A closed VP8 decoder is reused (the preview lane reconfigures one
      // per scrub epoch).
      auto *current = std::get_if<std::unique_ptr<SoftwareVp8Decoder>>(&active_);
      std::unique_ptr<SoftwareVp8Decoder> vp8 =
          current != nullptr ? std::move(*current)
                             : std::make_unique<SoftwareVp8Decoder>(options_);
      active_ = &videoToolbox_;
      if (!vp8->configure(configuration, sink, error)) {
        return false;
      }
      active_ = std::move(vp8);
      return true;
    }
    active_ = &videoToolbox_;
    return videoToolbox_.configure(configuration, sink, error);
#endif
  }

  [[nodiscard]] VideoDecodeSubmitResult
  submitCMSampleBuffer(CMSampleBufferRef sample, std::uint64_t generation,
                       std::string *error, bool neverShown = false,
                       bool referenceMissing = false) {
    return with([&](auto &decoder) {
      // The software decoders output every picture; the consumer retires it.
      // They also make do with what they have when a reference is missing.
      if constexpr (requires {
                      decoder.submitCMSampleBuffer(sample, generation, error, neverShown, referenceMissing);
                    }) {
        return decoder.submitCMSampleBuffer(sample, generation, error, neverShown, referenceMissing);
      } else {
        return decoder.submitCMSampleBuffer(sample, generation, error);
      }
    });
  }

  [[nodiscard]] VideoDecodeDrainProgress
  beginEndOfStream(std::uint64_t generation, std::string *error) {
    return with([&](auto &decoder) {
      return decoder.beginEndOfStream(generation, error);
    });
  }

  [[nodiscard]] VideoDecodeDrainProgress
  drainPresentation(std::uint64_t generation, std::string *error) {
    return with([&](auto &decoder) {
      return decoder.drainPresentation(generation, error);
    });
  }

  [[nodiscard]] VideoDecodeDrainProgress
  drainEndOfStream(std::uint64_t generation, std::string *error) {
    return with([&](auto &decoder) {
      return decoder.drainEndOfStream(generation, error);
    });
  }

  // Handoff releases a software worker reservation instead of immediately
  // reopening an idle playback decoder that would starve its own preview; a
  // backend with nothing to release simply flushes.
  void suspendForPreview(std::uint64_t generation) noexcept {
    with([&](auto &decoder) {
      if constexpr (requires { decoder.suspendForPreview(generation); }) {
        decoder.suspendForPreview(generation);
      } else {
        decoder.flush(generation);
      }
    });
  }

  void flush(std::uint64_t nextGeneration) noexcept {
    with([&](auto &decoder) { decoder.flush(nextGeneration); });
  }

  [[nodiscard]] VideoDecoderRetireProgress
  retire(std::uint64_t retiredGeneration,
         std::uint64_t invalidationGeneration) noexcept {
    return with([&](auto &decoder) {
      return decoder.retire(retiredGeneration, invalidationGeneration);
    });
  }

  void close() noexcept {
    with([](auto &decoder) { decoder.close(); });
  }

  [[nodiscard]] VideoDecoderStats stats() const noexcept {
    return with([](const auto &decoder) { return decoder.stats(); });
  }

  [[nodiscard]] VideoDecoderMemoryFacts memoryFacts() const noexcept {
    return with([](const auto &decoder) { return decoder.memoryFacts(); });
  }

  [[nodiscard]] std::optional<std::string> takeLastError() {
    return with([](auto &decoder) { return decoder.takeLastError(); });
  }

private:
  const VideoDecoderOptions options_;
  VideoToolboxDecoder videoToolbox_;
  // The configured backend; VideoToolbox until a software backend configures.
  std::variant<VideoToolboxDecoder *, std::unique_ptr<SoftwareVp8Decoder>,
               std::unique_ptr<SoftwareWmv3Decoder>
#if defined(WAM_ENABLE_AVCODEC_STAGE)
               ,
               std::unique_ptr<SoftwareAvcodecVideoDecoder>
#endif
               >
      active_{&videoToolbox_};
};

} // namespace wam::macos
