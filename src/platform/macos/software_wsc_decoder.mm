#include "software_wsc_decoder.hpp"

#include "media/wsc_stream.hpp"
#include "native_primitives.hpp"
#include "native_video_limits.hpp"
#include "software_presentation_pool.hpp"
#include "video_toolbox_decoder.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace wam::macos {
namespace {

// One row of packed RGB/RGBA -> BGRA with opaque alpha.
void rowToBgra(std::uint8_t *out, const std::uint8_t *in, unsigned width,
               unsigned channels) noexcept {
  unsigned x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
  const uint8x16_t opaque = vdupq_n_u8(0xFF);
  if (channels == 3) {
    for (; x + 16 <= width; x += 16) {
      const uint8x16x3_t rgb = vld3q_u8(in + 3 * x);
      const uint8x16x4_t bgra{{rgb.val[2], rgb.val[1], rgb.val[0], opaque}};
      vst4q_u8(out + 4 * x, bgra);
    }
  } else {
    for (; x + 16 <= width; x += 16) {
      const uint8x16x4_t rgba = vld4q_u8(in + 4 * x);
      const uint8x16x4_t bgra{{rgba.val[2], rgba.val[1], rgba.val[0], opaque}};
      vst4q_u8(out + 4 * x, bgra);
    }
  }
#endif
  for (; x < width; ++x) {
    const std::uint8_t *p = in + channels * x;
    out[4 * x] = p[2];
    out[4 * x + 1] = p[1];
    out[4 * x + 2] = p[0];
    out[4 * x + 3] = 0xFF;
  }
}

// BT.709 video-range RGB -> NV12, 8-bit fixed point, chroma averaged over each
// 2x2 block (edge pixels repeat for odd sizes). Scalar: this runs only on the
// in-process presenters (scene-graph route, scrub preview); the default layer
// route takes the lossless BGRA path. Ceiling: one core at roughly 4K30 on an
// M-series part; vImageConvert_ARGB8888To420Yp8_CbCr8 is the upgrade.
void toNv12(std::uint8_t *luma, std::size_t lumaStride, std::uint8_t *chroma,
            std::size_t chromaStride, const std::uint8_t *in, unsigned width,
            unsigned height, unsigned channels) noexcept {
  const std::size_t inStride = std::size_t{width} * channels;
  for (unsigned y = 0; y < height; ++y) {
    const std::uint8_t *row = in + y * inStride;
    std::uint8_t *out = luma + y * lumaStride;
    for (unsigned x = 0; x < width; ++x) {
      const int r = row[channels * x], g = row[channels * x + 1], b = row[channels * x + 2];
      out[x] = static_cast<std::uint8_t>(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
    }
  }
  for (unsigned y = 0; y < (height + 1) / 2; ++y) {
    const std::uint8_t *row0 = in + (2 * y) * inStride;
    const std::uint8_t *row1 = in + std::min(2 * y + 1, height - 1) * inStride;
    std::uint8_t *out = chroma + y * chromaStride;
    for (unsigned x = 0; x < (width + 1) / 2; ++x) {
      const unsigned x0 = 2 * x * channels, x1 = std::min(2 * x + 1, width - 1) * channels;
      const int r = row0[x0] + row0[x1] + row1[x0] + row1[x1];
      const int g = row0[x0 + 1] + row0[x1 + 1] + row1[x0 + 1] + row1[x1 + 1];
      const int b = row0[x0 + 2] + row0[x1 + 2] + row1[x0 + 2] + row1[x1 + 2];
      out[2 * x] = static_cast<std::uint8_t>(128 + ((-26 * r - 87 * g + 112 * b + 512) >> 10));
      out[2 * x + 1] = static_cast<std::uint8_t>(128 + ((112 * r - 102 * g - 10 * b + 512) >> 10));
    }
  }
}

CFDictionaryRef createColorAttachments(OSType format) {
  // Screen content is sRGB; the NV12 view states the BT.709 matrix it was
  // converted with.
  if (format == kCVPixelFormatType_32BGRA) {
    const void *keys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey};
    const void *values[] = {kCVImageBufferColorPrimaries_ITU_R_709_2,
                            kCVImageBufferTransferFunction_sRGB};
    return CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
                              &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
  }
  const void *keys[] = {kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
                        kCVImageBufferTransferFunctionKey};
  const void *values[] = {kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                          kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVImageBufferTransferFunction_ITU_R_709_2};
  return CFDictionaryCreate(kCFAllocatorDefault, keys, values, 3,
                            &kCFTypeDictionaryKeyCallBacks,
                            &kCFTypeDictionaryValueCallBacks);
}

// ---------------------------------------------------------------------------
// v3 video regions through WAM's own VideoToolbox decode stage.
//
// Each region slot is an HEVC sub-stream. A slot owns one VideoToolboxDecoder
// (the playback decoder, OpenGL interop so the output is a validated,
// CPU-readable NV12/420f surface) configured from the hvcC CoreMedia builds
// from the IDR's VPS/SPS/PPS. Every access unit is decoded synchronously --
// submitted, then drained until its frame reaches the slot's sink -- and the
// region is converted to RGB(A) with the BT.709 matrix the encoder tags and
// written into the decoded WSC frame before presentation conversion, so both
// presentation routes see the composited frame. A new or resized region, and
// every WSC key frame, carries an IDR; a slot absent from a frame has ended.
// ---------------------------------------------------------------------------

struct RegionSink final : DecodedFrameSink {
  std::mutex mutex;
  std::condition_variable changed;
  std::optional<FrameLease> frame;
  FrameEnqueueResult enqueue(FrameLease lease, std::string *) override {
    {
      std::lock_guard lock(mutex);
      frame.emplace(std::move(lease));
    }
    changed.notify_all();
    return FrameEnqueueResult::Accepted;
  }
  void endOfStream(std::uint64_t) override {}
  void flush(std::uint64_t) noexcept override {
    std::lock_guard lock(mutex);
    frame.reset();
  }
  static void wake(void *context) noexcept {
    static_cast<RegionSink *>(context)->changed.notify_all();
  }
};

struct RegionSlot {
  RegionSink sink;
  std::unique_ptr<VideoToolboxDecoder> decoder;
  CMVideoFormatDescriptionRef format{nullptr};
  std::vector<std::vector<std::byte>> parameterSets;
  std::vector<std::byte> hvcC;
  CMVideoDimensions coded{0, 0};
  std::uint64_t generation{0};
  std::int64_t accessUnits{0};

  ~RegionSlot() { close(); }
  void close() noexcept {
    if (decoder) decoder->close();
    decoder.reset();
    if (format != nullptr) CFRelease(format);
    format = nullptr;
  }
};

// BT.709 NV12/420f -> packed RGB(A) for one region rectangle.
void compositeNv12(CVPixelBufferRef surface, const media::wsc::Region &region,
                   std::uint8_t *frame, unsigned frameWidth, unsigned channels) noexcept {
  const bool full = CVPixelBufferGetPixelFormatType(surface) ==
                    kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  const auto *luma = static_cast<const std::uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(surface, 0));
  const auto *chroma = static_cast<const std::uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(surface, 1));
  const std::size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(surface, 0);
  const std::size_t chromaStride = CVPixelBufferGetBytesPerRowOfPlane(surface, 1);
  const auto clamp = [](int v) { return static_cast<std::uint8_t>(std::clamp(v, 0, 255)); };
  // Bilinear chroma, sited as HEVC's default (horizontally co-sited with the
  // even luma column, vertically between rows): nearest-sample chroma costs
  // about a dB against VideoToolbox's own conversion.
  const int chromaWidth = static_cast<int>((CVPixelBufferGetWidth(surface) + 1) / 2);
  const int chromaHeight = static_cast<int>((CVPixelBufferGetHeight(surface) + 1) / 2);
  const auto sample = [&](int cx, int cy, int c) {
    cx = std::clamp(cx, 0, chromaWidth - 1);
    cy = std::clamp(cy, 0, chromaHeight - 1);
    return int(chroma[std::size_t(cy) * chromaStride + std::size_t(cx) * 2 + c]);
  };
  // Returns 4x the interpolated sample (two taps per axis, weights in 1/4s).
  const auto interpolated = [&](unsigned x, unsigned y, int c) {
    const int cx = int(x / 2), cy = int(y / 2);
    const int ny = (y & 1U) ? cy + 1 : cy - 1;
    const auto column = [&](int at) { return 3 * sample(at, cy, c) + sample(at, ny, c); };
    return (x & 1U) ? (column(cx) + column(cx + 1)) / 2 : column(cx);
  };
  for (unsigned y = 0; y < region.height; ++y) {
    std::uint8_t *out = frame + ((std::size_t{region.y} + y) * frameWidth + region.x) * channels;
    for (unsigned x = 0; x < region.width; ++x, out += channels) {
      const int l = luma[y * lumaStride + x];
      const int cb = (interpolated(x, y, 0) + 2) / 4 - 128;
      const int cr = (interpolated(x, y, 1) + 2) / 4 - 128;
      if (full) {
        const int c = 256 * l;
        out[0] = clamp((c + 403 * cr + 128) >> 8);
        out[1] = clamp((c - 48 * cb - 120 * cr + 128) >> 8);
        out[2] = clamp((c + 475 * cb + 128) >> 8);
      } else {
        const int c = 298 * (l - 16);
        out[0] = clamp((c + 459 * cr + 128) >> 8);
        out[1] = clamp((c - 55 * cb - 136 * cr + 128) >> 8);
        out[2] = clamp((c + 541 * cb + 128) >> 8);
      }
      if (channels == 4) out[3] = 0xFF;
    }
  }
}

class RegionCompositor {
public:
  void reset() noexcept {
    for (auto &slot : slots_) slot.reset();
  }

  // Decodes every region of the frame just decoded into `frame`.
  bool composite(const std::vector<media::wsc::Region> &regions, std::uint8_t *frame,
                 unsigned width, unsigned height, unsigned channels, std::string *error) {
    std::array<bool, kSlots> live{};
    for (const auto &region : regions) {
      if (region.slot >= kSlots || region.width == 0 || region.height == 0 ||
          region.x + region.width > width || region.y + region.height > height) {
        *error = "WSC region lies outside the frame";
        return false;
      }
      live[region.slot] = true;
      if (!decode(region, frame, width, channels, error)) return false;
    }
    for (std::size_t slot = 0; slot < kSlots; ++slot)
      if (!live[slot]) slots_[slot].reset();
    return true;
  }

private:
  static constexpr std::size_t kSlots = 8;

  bool configure(RegionSlot &slot, const media::wsc::Region &region, std::string *error) {
    slot.close();
    std::vector<const std::uint8_t *> pointers;
    std::vector<std::size_t> sizes;
    slot.parameterSets.clear();
    for (const auto set : region.parameterSets) {
      slot.parameterSets.emplace_back(set.begin(), set.end());
      pointers.push_back(reinterpret_cast<const std::uint8_t *>(set.data()));
      sizes.push_back(set.size());
    }
    if (pointers.empty() ||
        CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            kCFAllocatorDefault, pointers.size(), pointers.data(), sizes.data(), 4, nullptr,
            &slot.format) != noErr ||
        slot.format == nullptr) {
      *error = "WSC region parameter sets do not describe an HEVC stream";
      return false;
    }
    const auto atoms = static_cast<CFDictionaryRef>(CMFormatDescriptionGetExtension(
        slot.format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms));
    const auto record = atoms != nullptr
                            ? static_cast<CFDataRef>(CFDictionaryGetValue(atoms, CFSTR("hvcC")))
                            : nullptr;
    slot.coded = CMVideoFormatDescriptionGetDimensions(slot.format);
    if (record == nullptr || slot.coded.width < static_cast<std::int32_t>(region.width) ||
        slot.coded.height < static_cast<std::int32_t>(region.height)) {
      *error = "WSC region HEVC configuration is unusable";
      return false;
    }
    const auto *bytes = reinterpret_cast<const std::byte *>(CFDataGetBytePtr(record));
    slot.hvcC.assign(bytes, bytes + CFDataGetLength(record));
    slot.decoder = std::make_unique<VideoToolboxDecoder>(VideoDecoderOptions{
        .outputInterop = VideoDecoderOutputInterop::OpenGL,
        .progressHandler = {&RegionSink::wake, &slot.sink}});
    VideoStreamConfiguration configuration;
    configuration.codec = kCMVideoCodecType_HEVC;
    configuration.codedSize = slot.coded;
    configuration.codecConfiguration = slot.hvcC;
    configuration.generation = ++slot.generation;
    if (!slot.decoder->configure(configuration, slot.sink, error)) {
      slot.close();
      return false;
    }
    return true;
  }

  bool decode(const media::wsc::Region &region, std::uint8_t *frame, unsigned width,
              unsigned channels, std::string *error) {
    auto &held = slots_[region.slot];
    if (!held) held = std::make_unique<RegionSlot>();
    RegionSlot &slot = *held;
    if (region.idr) {
      bool same = slot.decoder != nullptr && slot.parameterSets.size() == region.parameterSets.size();
      for (std::size_t i = 0; same && i < region.parameterSets.size(); ++i)
        same = std::equal(region.parameterSets[i].begin(), region.parameterSets[i].end(),
                          slot.parameterSets[i].begin(), slot.parameterSets[i].end());
      if (!same && !configure(slot, region, error)) return false;
    } else if (!slot.decoder) {
      *error = "WSC region access unit precedes its IDR";
      return false;
    }
    CMSampleBufferRef sample = makeSample(slot, region);
    if (sample == nullptr) {
      *error = "WSC region access unit could not be wrapped";
      return false;
    }
    {
      std::lock_guard lock(slot.sink.mutex);
      slot.sink.frame.reset();
    }
    const auto submitted = slot.decoder->submitCMSampleBuffer(sample, slot.generation, error);
    CFRelease(sample);
    if (submitted != VideoDecodeSubmitResult::Accepted) {
      if (error != nullptr && error->empty()) *error = "WSC region access unit was not accepted";
      return false;
    }
    // Bounded: a region frame normally lands within a millisecond or two.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::unique_lock lock(slot.sink.mutex);
    while (!slot.sink.frame) {
      lock.unlock();
      const auto progress = slot.decoder->drainPresentation(slot.generation, error);
      lock.lock();
      if (slot.sink.frame) break;
      if (progress == VideoDecodeDrainProgress::Failed ||
          progress == VideoDecodeDrainProgress::StaleGeneration ||
          std::chrono::steady_clock::now() > deadline) {
        if (error != nullptr && error->empty()) *error = "WSC region frame did not decode";
        return false;
      }
      if (progress != VideoDecodeDrainProgress::Progress)
        slot.sink.changed.wait_for(lock, std::chrono::milliseconds(2));
    }
    const FrameLease lease = std::move(*slot.sink.frame);
    slot.sink.frame.reset();
    lock.unlock();
    CVPixelBufferRef surface = lease.pixelBuffer();
    const OSType format = surface ? CVPixelBufferGetPixelFormatType(surface) : 0;
    if ((format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
         format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
        CVPixelBufferGetWidth(surface) < region.width ||
        CVPixelBufferGetHeight(surface) < region.height ||
        CVPixelBufferLockBaseAddress(surface, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
      *error = "WSC region decoded to an unexpected surface";
      return false;
    }
    compositeNv12(surface, region, frame, width, channels);
    CVPixelBufferUnlockBaseAddress(surface, kCVPixelBufferLock_ReadOnly);
    return true;
  }

  static CMSampleBufferRef makeSample(RegionSlot &slot, const media::wsc::Region &region) {
    const std::size_t size = region.accessUnit.size();
    CMBlockBufferRef block = nullptr;
    if (size == 0 ||
        CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, size, kCFAllocatorDefault,
                                           nullptr, 0, size, kCMBlockBufferAssureMemoryNowFlag,
                                           &block) != kCMBlockBufferNoErr ||
        CMBlockBufferReplaceDataBytes(region.accessUnit.data(), block, 0, size) !=
            kCMBlockBufferNoErr) {
      if (block != nullptr) CFRelease(block);
      return nullptr;
    }
    // The region clock is the slot's own access-unit count; only order matters.
    CMSampleTimingInfo timing{CMTimeMake(1, 30), CMTimeMake(slot.accessUnits++, 30), kCMTimeInvalid};
    CMSampleBufferRef sample = nullptr;
    const OSStatus status = CMSampleBufferCreateReady(kCFAllocatorDefault, block, slot.format, 1, 1,
                                                      &timing, 1, &size, &sample);
    CFRelease(block);
    if (status != noErr || sample == nullptr) return nullptr;
    auto entry = static_cast<CFMutableDictionaryRef>(const_cast<void *>(
        CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(sample, true), 0)));
    CFDictionarySetValue(entry, kCMSampleAttachmentKey_NotSync,
                         region.idr ? kCFBooleanFalse : kCFBooleanTrue);
    return sample;
  }

  std::array<std::unique_ptr<RegionSlot>, kSlots> slots_;
};

} // namespace

bool copyWscPixels(CVPixelBufferRef destination, const std::uint8_t *pixels,
                   unsigned width, unsigned height, unsigned channels) noexcept {
  if (destination == nullptr || pixels == nullptr || (channels != 3 && channels != 4) ||
      CVPixelBufferGetWidth(destination) != width ||
      CVPixelBufferGetHeight(destination) != height) {
    return false;
  }
  const OSType format = CVPixelBufferGetPixelFormatType(destination);
  if (format != kCVPixelFormatType_32BGRA &&
      format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
    return false;
  }
  if (CVPixelBufferLockBaseAddress(destination, 0) != kCVReturnSuccess) {
    return false;
  }
  bool ok = true;
  if (format == kCVPixelFormatType_32BGRA) {
    auto *base = static_cast<std::uint8_t *>(CVPixelBufferGetBaseAddress(destination));
    const std::size_t stride = CVPixelBufferGetBytesPerRow(destination);
    ok = base != nullptr && stride >= std::size_t{width} * 4;
    for (unsigned y = 0; ok && y < height; ++y) {
      rowToBgra(base + y * stride, pixels + std::size_t{y} * width * channels, width, channels);
    }
  } else {
    auto *luma = static_cast<std::uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(destination, 0));
    auto *chroma = static_cast<std::uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(destination, 1));
    ok = luma != nullptr && chroma != nullptr;
    if (ok) {
      toNv12(luma, CVPixelBufferGetBytesPerRowOfPlane(destination, 0), chroma,
             CVPixelBufferGetBytesPerRowOfPlane(destination, 1), pixels, width, height,
             channels);
    }
  }
  CVPixelBufferUnlockBaseAddress(destination, 0);
  return ok;
}

struct SoftwareWscDecoder::Impl {
  explicit Impl(VideoDecoderOptions opts) : options(opts) {}

  VideoDecoderOptions options;
  std::unique_ptr<media::wsc::Decoder> codec;
  RegionCompositor regions;
  DecodedFrameSink *sink{nullptr};
  SoftwarePresentationPool pool;
  OSType pixelFormat{0};
  CFDictionaryRef colorAttachments{nullptr};
  std::optional<FrameLease> pending;
  std::optional<std::string> lastError;
  // Reused staging: a non-contiguous CMBlockBuffer, and the decoded frame.
  std::vector<std::uint8_t> contiguous;
  std::vector<std::uint8_t> pixels;

  std::int32_t width{0};
  std::int32_t height{0};
  std::uint64_t generation{0};
  bool configured{false};
  bool awaitingKeyFrame{true};
  enum class EndOfStream : std::uint8_t { Streaming, Begun, SinkNotified };
  EndOfStream endOfStream{EndOfStream::Streaming};
  std::optional<VideoDecoderRetirement> retirement;

  std::uint64_t submittedFrames{0};
  std::uint64_t deliveredFrames{0};
  std::uint64_t droppedFrames{0};
  std::uint64_t backpressuredSubmissions{0};
  std::uint64_t surfaceBudgetRejections{0};
  std::uint64_t directSubmissions{0};
  std::uint64_t directBytes{0};
  std::uint64_t peakCompressedBytes{0};

  void latch(const std::string &message, std::string *error) {
    assignError(error, message.c_str());
    if (!lastError.has_value()) {
      try {
        lastError.emplace(message);
      } catch (...) {
      }
    }
  }

  void releasePool() noexcept {
    pool.close();
    if (colorAttachments != nullptr) {
      CFRelease(colorAttachments);
      colorAttachments = nullptr;
    }
  }

  void shutDown(std::uint64_t next) noexcept {
    pending.reset();
    if (sink != nullptr) {
      sink->flush(next);
      sink = nullptr;
    }
    generation = next;
    codec.reset();
    regions.reset();
    releasePool();
    configured = false;
    awaitingKeyFrame = true;
    endOfStream = EndOfStream::Streaming;
  }

  ~Impl() { releasePool(); }
};

SoftwareWscDecoder::SoftwareWscDecoder(VideoDecoderOptions options)
    : impl_(std::make_unique<Impl>(options)) {}

SoftwareWscDecoder::~SoftwareWscDecoder() = default;

bool SoftwareWscDecoder::configure(const VideoStreamConfiguration &configuration,
                                   DecodedFrameSink &sink, std::string *error) {
  Impl &impl = *impl_;
  if (impl.retirement || impl.configured) {
    impl.latch("software WSC decoder is already configured", error);
    return false;
  }
  if (configuration.codec != kWamVideoCodecTypeWsc || configuration.generation == 0 ||
      configuration.codedSize.width <= 0 || configuration.codedSize.height <= 0 ||
      !native_video_limits::acceptsVideoCodecConfigurationSize(
          configuration.codecConfiguration.size())) {
    impl.latch("software WSC configuration is outside the stage contract", error);
    return false;
  }
  try {
    impl.codec = std::make_unique<media::wsc::Decoder>();
    if (!impl.codec->open(configuration.codecConfiguration)) {
      impl.latch(std::string("WSC stream header refused: ") + impl.codec->error(), error);
      impl.codec.reset();
      return false;
    }
    const auto &info = impl.codec->info();
    if (info.width != static_cast<std::uint32_t>(configuration.codedSize.width) ||
        info.height != static_cast<std::uint32_t>(configuration.codedSize.height)) {
      impl.latch("WSC stream header disagrees with the track geometry", error);
      impl.codec.reset();
      return false;
    }
    impl.pixels.assign(info.frameBytes(), 0);
  } catch (...) {
    impl.codec.reset();
    impl.latch("software WSC decoder could not allocate its frame", error);
    return false;
  }
  impl.pixelFormat = outputPixelFormat(impl.options.outputInterop);
  if (!impl.pool.configure(configuration.codedSize.width, configuration.codedSize.height,
                           impl.pixelFormat)) {
    impl.codec.reset();
    impl.latch("software WSC surface pool could not be created", error);
    return false;
  }
  impl.colorAttachments = createColorAttachments(impl.pixelFormat);
  if (impl.colorAttachments == nullptr) {
    impl.codec.reset();
    impl.releasePool();
    impl.latch("software WSC colour attachments could not be built", error);
    return false;
  }
  impl.sink = &sink;
  impl.width = configuration.codedSize.width;
  impl.height = configuration.codedSize.height;
  impl.generation = configuration.generation;
  impl.configured = true;
  impl.awaitingKeyFrame = true;
  impl.endOfStream = Impl::EndOfStream::Streaming;
  impl.lastError.reset();
  sink.flush(configuration.generation);
  return true;
}

VideoDecodeSubmitResult SoftwareWscDecoder::submitCMSampleBuffer(CMSampleBufferRef sample,
                                                                std::uint64_t generation,
                                                                std::string *error) {
  Impl &impl = *impl_;
  if (!impl.configured || sample == nullptr) {
    impl.latch("software WSC decoder cannot accept a sample", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  if (generation != impl.generation) {
    assignError(error, "software WSC submission is stale");
    return VideoDecodeSubmitResult::Rejected;
  }
  if (impl.endOfStream != Impl::EndOfStream::Streaming) {
    impl.latch("software WSC decoder already began end of stream", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  if (impl.pending) {
    ++impl.backpressuredSubmissions;
    return VideoDecodeSubmitResult::Backpressure;
  }
  const bool keyFrame = sampleIsSyncSample(sample);
  if (impl.awaitingKeyFrame && !keyFrame) {
    impl.latch("decoder requires a key frame after configure or flush", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
  if (block == nullptr) {
    impl.latch("software WSC sample carries no block buffer", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  const std::size_t total = CMBlockBufferGetDataLength(block);
  if (!native_video_limits::acceptsCompressedVideoAccessUnitSize(total)) {
    impl.latch("software WSC access unit is outside its size bound", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  std::size_t lengthAtOffset = 0;
  char *pointer = nullptr;
  const std::uint8_t *bytes = nullptr;
  if (CMBlockBufferGetDataPointer(block, 0, &lengthAtOffset, nullptr, &pointer) ==
          kCMBlockBufferNoErr &&
      pointer != nullptr && lengthAtOffset >= total) {
    bytes = reinterpret_cast<const std::uint8_t *>(pointer);
  } else {
    try {
      if (impl.contiguous.size() < total) {
        impl.contiguous.resize(total);
      }
    } catch (...) {
      impl.latch("software WSC staging buffer could not grow", error);
      return VideoDecodeSubmitResult::Rejected;
    }
    if (CMBlockBufferCopyDataBytes(block, 0, total, impl.contiguous.data()) !=
        kCMBlockBufferNoErr) {
      impl.latch("software WSC access unit could not be made contiguous", error);
      return VideoDecodeSubmitResult::Rejected;
    }
    bytes = impl.contiguous.data();
  }

  // The surface is taken before decoding: a decode advances the reference
  // frame, so exhaustion must be a side-effect-free backpressure edge.
  CVPixelBufferRef destination = impl.pool.acquire();
  if (destination == nullptr) {
    ++impl.backpressuredSubmissions;
    return VideoDecodeSubmitResult::Backpressure;
  }
  // A sync sample must be a key record: the codec states it in the record
  // header, and anything else would decode against a retired timeline.
  const auto record = std::as_bytes(std::span(bytes, total));
  const auto header = media::wsc::parseFrameHeader(record.first(
      std::min(total, media::wsc::kFrameHeaderBytes)));
  if (!header || (keyFrame && !header->keyFrame)) {
    CVPixelBufferRelease(destination);
    impl.awaitingKeyFrame = true;
    impl.latch("WSC sample is not a frame record of its stated kind", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  if (keyFrame) {
    impl.codec->reset();
  }
  if (!impl.codec->decode(record, impl.pixels)) {
    CVPixelBufferRelease(destination);
    // The codec dropped its reference; only a key record resumes.
    impl.awaitingKeyFrame = true;
    impl.latch(std::string("WSC decoder rejected a frame record: ") + impl.codec->error(),
               error);
    return VideoDecodeSubmitResult::Rejected;
  }
  // v3: the region pixels are grey until WAM's VideoToolbox stage fills them.
  std::string regionError;
  if (const auto regions = impl.codec->regions();
      !regions.empty() &&
      !impl.regions.composite(regions, impl.pixels.data(), static_cast<unsigned>(impl.width),
                              static_cast<unsigned>(impl.height), impl.codec->info().channels,
                              &regionError)) {
    CVPixelBufferRelease(destination);
    // The WSC reference is intact, but a region needs its next IDR, which
    // only a key frame guarantees.
    impl.regions.reset();
    impl.awaitingKeyFrame = true;
    impl.latch("WSC video region could not be decoded: " + regionError, error);
    return VideoDecodeSubmitResult::Rejected;
  }
  ++impl.submittedFrames;
  ++impl.directSubmissions;
  impl.directBytes += total;
  impl.peakCompressedBytes = std::max<std::uint64_t>(impl.peakCompressedBytes, total);
  impl.awaitingKeyFrame = false;

  if (!copyWscPixels(destination, impl.pixels.data(), static_cast<unsigned>(impl.width),
                     static_cast<unsigned>(impl.height), impl.codec->info().channels)) {
    CVPixelBufferRelease(destination);
    impl.latch("software WSC frame could not be converted for presentation", error);
    return VideoDecodeSubmitResult::Rejected;
  }
  CVBufferSetAttachments(destination, impl.colorAttachments, kCVAttachmentMode_ShouldPropagate);
  FrameTiming timing{};
  timing.presentationTime = CMSampleBufferGetPresentationTimeStamp(sample);
  timing.duration = CMSampleBufferGetDuration(sample);
  timing.generation = generation;
  timing.keyFrame = keyFrame;
  FrameLease lease(destination, timing);
  CVPixelBufferRelease(destination);
  if (!lease) {
    // A refused NativeSurfaceBudget admission: an ordered no-frame completion.
    ++impl.surfaceBudgetRejections;
    ++impl.droppedFrames;
    return VideoDecodeSubmitResult::Accepted;
  }
  impl.pending.emplace(std::move(lease));
  return VideoDecodeSubmitResult::Accepted;
}

VideoDecodeDrainProgress SoftwareWscDecoder::beginEndOfStream(std::uint64_t generation,
                                                             std::string *error) {
  Impl &impl = *impl_;
  if (!impl.configured) {
    impl.latch("software WSC decoder cannot begin end of stream", error);
    return VideoDecodeDrainProgress::Failed;
  }
  if (generation != impl.generation) {
    return VideoDecodeDrainProgress::StaleGeneration;
  }
  const bool first = impl.endOfStream == Impl::EndOfStream::Streaming;
  if (first) {
    impl.endOfStream = Impl::EndOfStream::Begun;
  }
  // Every frame is produced by the decode that consumed its record, so an EOS
  // with no pending frame is already finished.
  if (!impl.pending) {
    return drainEndOfStream(generation, error);
  }
  return first ? VideoDecodeDrainProgress::Progress : VideoDecodeDrainProgress::Quiescing;
}

VideoDecodeDrainProgress SoftwareWscDecoder::drainPresentation(std::uint64_t generation,
                                                              std::string *error) {
  Impl &impl = *impl_;
  if (!impl.configured) {
    impl.latch("software WSC decoder cannot drain", error);
    return VideoDecodeDrainProgress::Failed;
  }
  if (generation != impl.generation) {
    return VideoDecodeDrainProgress::StaleGeneration;
  }
  if (!impl.pending) {
    return VideoDecodeDrainProgress::Quiescing;
  }
  switch (impl.sink->enqueue(*impl.pending, error)) {
  case FrameEnqueueResult::Accepted:
    impl.pending.reset();
    ++impl.deliveredFrames;
    return VideoDecodeDrainProgress::Progress;
  case FrameEnqueueResult::Backpressure:
    return VideoDecodeDrainProgress::Quiescing;
  case FrameEnqueueResult::Rejected:
    break;
  }
  impl.latch("decoded WSC frame was rejected by the sink", error);
  return VideoDecodeDrainProgress::Failed;
}

VideoDecodeDrainProgress SoftwareWscDecoder::drainEndOfStream(std::uint64_t generation,
                                                             std::string *error) {
  Impl &impl = *impl_;
  if (!impl.configured) {
    impl.latch("software WSC decoder cannot drain end of stream", error);
    return VideoDecodeDrainProgress::Failed;
  }
  if (generation != impl.generation) {
    return VideoDecodeDrainProgress::StaleGeneration;
  }
  if (impl.endOfStream == Impl::EndOfStream::Streaming) {
    impl.latch("software WSC end-of-stream drain before it began", error);
    return VideoDecodeDrainProgress::Failed;
  }
  if (impl.pending) {
    return drainPresentation(generation, error);
  }
  if (impl.endOfStream != Impl::EndOfStream::SinkNotified) {
    impl.sink->endOfStream(generation);
    impl.endOfStream = Impl::EndOfStream::SinkNotified;
  }
  return VideoDecodeDrainProgress::Done;
}

void SoftwareWscDecoder::flush(std::uint64_t nextGeneration) noexcept {
  Impl &impl = *impl_;
  if (impl.retirement) {
    return;
  }
  impl.pending.reset();
  impl.generation = nextGeneration;
  impl.awaitingKeyFrame = true;
  impl.endOfStream = Impl::EndOfStream::Streaming;
  impl.lastError.reset();
  if (impl.codec) {
    impl.codec->reset();
  }
  impl.regions.reset();
  if (impl.sink != nullptr) {
    impl.sink->flush(nextGeneration);
  }
}

VideoDecoderRetireProgress SoftwareWscDecoder::retire(std::uint64_t retiredGeneration,
                                                     std::uint64_t invalidationGeneration) noexcept {
  Impl &impl = *impl_;
  if (impl.retirement) {
    return impl.retirement->replay(retiredGeneration, invalidationGeneration);
  }
  if (retiredGeneration != impl.generation) {
    return VideoDecoderRetireProgress::StaleGeneration;
  }
  if (invalidationGeneration <= retiredGeneration) {
    return VideoDecoderRetireProgress::Failed;
  }
  impl.retirement = VideoDecoderRetirement{retiredGeneration, invalidationGeneration};
  impl.shutDown(invalidationGeneration);
  return VideoDecoderRetireProgress::Done;
}

void SoftwareWscDecoder::close() noexcept {
  Impl &impl = *impl_;
  if (impl.retirement || (!impl.configured && !impl.pool.configured() && !impl.codec)) {
    return;
  }
  impl.shutDown(impl.generation + 1);
}

VideoDecoderStats SoftwareWscDecoder::stats() const noexcept {
  const Impl &impl = *impl_;
  VideoDecoderStats result;
  result.configured = impl.configured;
  result.usingHardwareAcceleratedDecoder = false;
  result.awaitingKeyFrame = impl.awaitingKeyFrame;
  result.maxInFlightFrames = impl.options.maxInFlightFrames;
  result.retainedPresentationFrames = impl.pending ? 1U : 0U;
  result.acceptsCompressedSample =
      impl.configured && impl.endOfStream == Impl::EndOfStream::Streaming && !impl.pending;
  result.codecReorderFrames = 0;
  result.generation = impl.generation;
  result.submittedFrames = impl.submittedFrames;
  result.directSampleBufferSubmissions = impl.directSubmissions;
  result.directSampleBufferBytes = impl.directBytes;
  result.deliveredFrames = impl.deliveredFrames;
  result.droppedFrames = impl.droppedFrames;
  result.backpressuredSubmissions = impl.backpressuredSubmissions;
  result.surfaceBudgetRejections = impl.surfaceBudgetRejections;
  result.pendingPresentationFrames = impl.pending ? 1U : 0U;
  result.peakPendingPresentationFrames = impl.pending ? 1U : 0U;
  result.outputInterop = impl.options.outputInterop;
  result.requestedOutputPixelFormat = outputPixelFormat(impl.options.outputInterop);
  result.actualOutputPixelFormat = impl.configured ? impl.pixelFormat : 0;
  return result;
}

VideoDecoderMemoryFacts SoftwareWscDecoder::memoryFacts() const noexcept {
  const Impl &impl = *impl_;
  VideoDecoderMemoryFacts result;
  result.presentationFrames = impl.pending ? 1U : 0U;
  result.peakDirectCompressedBytes = impl.peakCompressedBytes;
  result.peakCompressedBytes = impl.peakCompressedBytes;
  return result;
}

std::optional<std::string> SoftwareWscDecoder::takeLastError() {
  return std::exchange(impl_->lastError, std::nullopt);
}

} // namespace wam::macos
