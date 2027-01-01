#include "support/expect.hpp"
#include "metal_frame_mapper.hpp"
#include "bounded_frame_queue.hpp"
#include "platform/macos/core_media_carriage.hpp"
#include "platform/macos/video_toolbox_decoder.hpp"
#include "platform/macos/native_video_limits.hpp"

#import <AVFoundation/AVFoundation.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#import <VideoToolbox/VideoToolbox.h>

#include <mach/mach.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

// Valid Main-profile hvcC containing VPS/SPS/PPS. Keeping this metadata in the
// binary makes the limits-only gate independent of external or cloud-backed
// media fixtures.
constexpr std::uint8_t kFixtureFreeHvcC[] = {
    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x96, 0xf0, 0x00, 0xfc, 0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0,
    0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x96, 0x95, 0x98, 0x09, 0xa1, 0x00, 0x01, 0x00, 0x2f, 0x42, 0x01, 0x01,
    0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00,
    0x03, 0x00, 0x96, 0xa0, 0x01, 0xe0, 0x20, 0x02, 0x1c, 0x59, 0x65, 0x66,
    0x92, 0x4c, 0xaf, 0xff, 0x04, 0x38, 0x03, 0x59, 0x01, 0x00, 0x00, 0x03,
    0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x18, 0x08, 0xa2, 0x00, 0x01, 0x00,
    0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40};

// Valid Main 4:2:2 10 hvcC (64x64, one VPS/SPS/PPS).
constexpr std::uint8_t kHevcMain422TenHvcC[] = {
    0x01, 0x04, 0x08, 0x00, 0x00, 0x00, 0x9d, 0x08, 0x00, 0x00, 0x00, 0x00,
    0x1e, 0xf0, 0x00, 0xfc, 0xfe, 0xfa, 0xfa, 0x00, 0x00, 0x0f, 0x03, 0xa0,
    0x00, 0x01, 0x00, 0x17, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x04, 0x08,
    0x00, 0x00, 0x03, 0x00, 0x9d, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00, 0x1e,
    0x95, 0x98, 0x09, 0xa1, 0x00, 0x01, 0x00, 0x29, 0x42, 0x01, 0x01, 0x04,
    0x08, 0x00, 0x00, 0x03, 0x00, 0x9d, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00,
    0x1e, 0xb0, 0x20, 0x81, 0x04, 0xd9, 0x65, 0x66, 0x92, 0x4c, 0xaf, 0x01,
    0x68, 0x08, 0x00, 0x00, 0x03, 0x00, 0x08, 0x00, 0x00, 0x03, 0x00, 0x08,
    0x40, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22,
    0x40};

void testSharedLimitBoundaries() {
  using namespace wam::macos::native_video_limits;
  static_assert(kMaximumCompressedVideoAccessUnitBytes ==
                8ULL * 1024ULL * 1024ULL);
  static_assert(kMaximumVideoCodecConfigurationBytes ==
                256ULL * 1024ULL);
  static_assert(acceptsCompressedVideoAccessUnitSize(
      kMaximumCompressedVideoAccessUnitBytes));
  static_assert(!acceptsCompressedVideoAccessUnitSize(
      kMaximumCompressedVideoAccessUnitBytes + 1));
  static_assert(acceptsVideoCodecConfigurationSize(
      kMaximumVideoCodecConfigurationBytes));
  static_assert(!acceptsVideoCodecConfigurationSize(
      kMaximumVideoCodecConfigurationBytes + 1));

  REQUIRE(acceptsCompressedVideoAccessUnitSize(
      kMaximumCompressedVideoAccessUnitBytes));
  REQUIRE(!acceptsCompressedVideoAccessUnitSize(
      kMaximumCompressedVideoAccessUnitBytes + 1));
  REQUIRE(acceptsVideoCodecConfigurationSize(
      kMaximumVideoCodecConfigurationBytes));
  REQUIRE(!acceptsVideoCodecConfigurationSize(
      kMaximumVideoCodecConfigurationBytes + 1));
}

// One access unit re-carried the way the demuxing backends carry theirs:
// its payload copied into a carriage block and wrapped by the shared
// CoreMedia sample builder, then submitted through the production ingress.
struct OwnedPacket {
  wam::macos::ScopedSampleBuffer sample;
  CMTime presentationTime{kCMTimeInvalid};
  bool keyFrame{false};
};

struct DemuxedVideo {
  CMVideoCodecType codec{0};
  CMVideoDimensions dimensions{0, 0};
  std::vector<std::byte> configuration;
  std::vector<OwnedPacket> packets;
};

struct TestInputs {
  const char *h264Path{nullptr};
  const char *main10Path{nullptr};
  bool requireHardware{false};
  bool callbackAllocationOnly{false};
  bool directSampleOnly{false};
};

class ScopedCMSampleBuffer final {
public:
  explicit ScopedCMSampleBuffer(CMSampleBufferRef sample = nullptr) noexcept
      : sample_(sample) {}
  ScopedCMSampleBuffer(const ScopedCMSampleBuffer &) = delete;
  ScopedCMSampleBuffer &operator=(const ScopedCMSampleBuffer &) = delete;
  ScopedCMSampleBuffer(ScopedCMSampleBuffer &&other) noexcept
      : sample_(std::exchange(other.sample_, nullptr)) {}
  ScopedCMSampleBuffer &operator=(ScopedCMSampleBuffer &&) = delete;
  ~ScopedCMSampleBuffer() {
    if (sample_ != nullptr) {
      CFRelease(sample_);
    }
  }

  [[nodiscard]] CMSampleBufferRef get() const noexcept { return sample_; }
  [[nodiscard]] explicit operator bool() const noexcept {
    return sample_ != nullptr;
  }
  void reset() noexcept {
    if (sample_ != nullptr) {
      CFRelease(sample_);
      sample_ = nullptr;
    }
  }

private:
  CMSampleBufferRef sample_{nullptr};
};

ScopedCMSampleBuffer makeGuardedCompressedSample(
    void *inaccessibleBytes, std::size_t byteCount,
    CMVideoFormatDescriptionRef format) {
  REQUIRE(inaccessibleBytes != nullptr);
  REQUIRE(byteCount != 0);
  REQUIRE(format != nullptr);

  CMBlockBufferRef block = nullptr;
  const OSStatus blockStatus = CMBlockBufferCreateWithMemoryBlock(
      kCFAllocatorDefault, inaccessibleBytes, byteCount, kCFAllocatorNull,
      nullptr, 0, byteCount, 0, &block);
  REQUIRE(blockStatus == noErr);
  REQUIRE(block != nullptr);

  const CMSampleTimingInfo timing{CMTimeMake(1, 30), kCMTimeZero,
                                  kCMTimeInvalid};
  CMSampleBufferRef sample = nullptr;
  const OSStatus sampleStatus = CMSampleBufferCreateReady(
      kCFAllocatorDefault, block, format, 1, 1, &timing, 1, &byteCount,
      &sample);
  CFRelease(block);
  REQUIRE(sampleStatus == noErr);
  REQUIRE(sample != nullptr);
  return ScopedCMSampleBuffer(sample);
}

wam::macos::VideoStreamConfiguration fixtureFreeStreamConfiguration(
    std::uint64_t generation) {
  wam::macos::VideoStreamConfiguration configuration;
  configuration.codec = kCMVideoCodecType_HEVC;
  configuration.codedSize = {3840, 2160};
  configuration.codecConfiguration = std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(kFixtureFreeHvcC),
      sizeof(kFixtureFreeHvcC));
  configuration.preferHardwareDecode = false;
  configuration.requireHardwareDecode = false;
  configuration.generation = generation;
  return configuration;
}

// ---------------------------------------------------------------------------
// Presentation-reorder depth: declared vs inferred.
//
// Every record below is the avcC a real muxer wrote, copied byte for byte out
// of a real MP4, so these assertions are about what encoders actually emit
// rather than about a synthesized bitstream.
//
// The two Apple-encoder records carry a VUI with NO bitstream_restriction
// section, so they state no max_num_reorder_frames at all and ISO/IEC 14496-10
// E.2.1 infers MaxDpbFrames in its place. That inference is a ceiling derived
// from the level and the picture size -- and it GROWS as the picture shrinks,
// which is why the 640x360 record infers MORE than the 2804x1658 one. Refusing
// on it sent ordinary screen recordings to compatibility playback.
// ---------------------------------------------------------------------------

// From a real macOS screen recording, 2804x1658 (176x104 MBs), High profile,
// level 5.0, max_num_ref_frames = 1, no B pictures, and no ctts box at all --
// its true presentation-reorder depth is zero. bitstream_restriction_flag = 0,
// so E.2.1 infers MaxDpbFrames = min(16, 110400 / 18304) = 6.
// A remux of this same track alongside an AAC audio track produces a
// byte-identical avcC, which is what makes audio presence provably irrelevant
// to this derivation.
constexpr std::uint8_t kScreenRecordingAvcC[] = {
    0x01, 0x64, 0x00, 0x32, 0xff, 0xe1, 0x00, 0x11, 0x27, 0x64, 0x00, 0x32,
    0xac, 0x56, 0x80, 0x2c, 0x00, 0xd1, 0xe7, 0x92, 0x6a, 0x02, 0x02, 0x02,
    0x04, 0x01, 0x00, 0x04, 0x28, 0xee, 0x3c, 0xb0, 0xfd, 0xf8, 0xf8, 0x00};

// h264_videotoolbox at the same 2804x1658 and level 5.0 but CONSTANT frame
// rate. Same inference, 6, which is what makes variable frame rate provably
// irrelevant to this derivation.
constexpr std::uint8_t kScreenRecordingConstantRateAvcC[] = {
    0x01, 0x64, 0x00, 0x32, 0xff, 0xe1, 0x00, 0x0d, 0x27, 0x64, 0x00, 0x32,
    0xac, 0x56, 0x70, 0x0b, 0x00, 0x34, 0x79, 0xe4, 0x40, 0x01, 0x00, 0x04,
    0x28, 0xee, 0x3c, 0xb0, 0xfd, 0xf8, 0xf8, 0x00};

// h264_videotoolbox at 640x360 (40x23 MBs), level 3.0. MaxDpbFrames =
// min(16, 8100 / 920) = 8: an ordinary small picture infers MORE reorder
// capacity than the large one above, which is the clearest proof that the
// inference describes the level's DPB and not the stream's content.
constexpr std::uint8_t kSmallPictureAvcC[] = {
    0x01, 0x64, 0x00, 0x1e, 0xff, 0xe1, 0x00, 0x0b, 0x27, 0x64, 0x00, 0x1e,
    0xac, 0x56, 0x24, 0x0a, 0x02, 0xff, 0x95, 0x01, 0x00, 0x04, 0x28, 0xee,
    0x3c, 0xb0, 0xfd, 0xf8, 0xf8, 0x00};

// x264 re-encode of the same 2804x1658 source. x264 always writes the
// bitstream-restriction section, so this record DECLARES max_num_reorder_frames
// = 2 at the identical geometry and level. It is the control that isolates the
// trait to the missing declaration rather than to the geometry.
constexpr std::uint8_t kDeclaredSameGeometryAvcC[] = {
    0x01, 0x64, 0x00, 0x32, 0xff, 0xe1, 0x00, 0x1d, 0x67, 0x64, 0x00, 0x32,
    0xac, 0xd9, 0x40, 0x2c, 0x00, 0xd1, 0xe7, 0x92, 0x6a, 0x02, 0x02, 0x02,
    0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x1e, 0x07, 0x8c, 0x18,
    0xcb, 0x01, 0x00, 0x04, 0x68, 0xef, 0x8f, 0xcb, 0xfd, 0xf8, 0xf8, 0x00};

// test-media/sample-h264.mp4, the corpus fixture: x264, level 3.1, declares 2.
// Every clip in this project's corpus is x264 output shaped exactly like this,
// which is why no fixture ever exercised the inference arm.
constexpr std::uint8_t kCorpusFixtureAvcC[] = {
    0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x1a, 0x67, 0x64, 0x00, 0x1f,
    0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00,
    0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83, 0x19, 0x60, 0x01, 0x00,
    0x04, 0x68, 0xef, 0x8f, 0xcb, 0xfd, 0xf8, 0xf8, 0x00};

wam::macos::VideoStreamConfiguration h264RecordConfiguration(
    std::span<const std::uint8_t> record, std::int32_t width,
    std::int32_t height, std::uint64_t generation) {
  wam::macos::VideoStreamConfiguration configuration;
  configuration.codec = kCMVideoCodecType_H264;
  configuration.codedSize = {width, height};
  configuration.codecConfiguration = std::span<const std::byte>(
      reinterpret_cast<const std::byte *>(record.data()), record.size());
  configuration.preferHardwareDecode = true;
  configuration.requireHardwareDecode = false;
  configuration.generation = generation;
  return configuration;
}

void testCodecReorderDepthCarriesItsAuthority() {
  using wam::macos::CodecReorderDepth;
  using wam::macos::CodecReorderDepthOrigin;
  using wam::macos::VideoToolboxDecoderTestAccess;
  constexpr std::uint64_t generation = 77;

  struct RecordExpectation {
    std::span<const std::uint8_t> record;
    std::int32_t width;
    std::int32_t height;
    std::size_t frames;
    CodecReorderDepthOrigin origin;
  };
  const RecordExpectation expectations[] = {
      {kScreenRecordingAvcC, 2804, 1658, 6, CodecReorderDepthOrigin::Inferred},
      {kScreenRecordingConstantRateAvcC, 2804, 1658, 6,
       CodecReorderDepthOrigin::Inferred},
      {kSmallPictureAvcC, 640, 360, 8, CodecReorderDepthOrigin::Inferred},
      {kDeclaredSameGeometryAvcC, 2804, 1658, 2,
       CodecReorderDepthOrigin::Declared},
      {kCorpusFixtureAvcC, 1280, 720, 2, CodecReorderDepthOrigin::Declared},
  };
  for (const RecordExpectation &expectation : expectations) {
    const auto depth = VideoToolboxDecoderTestAccess::codecReorderDepth(
        h264RecordConfiguration(expectation.record, expectation.width,
                                expectation.height, generation));
    REQUIRE(depth.has_value());
    REQUIRE(depth->frames == expectation.frames);
    REQUIRE(depth->origin == expectation.origin);
  }
}

void testInferredReorderDepthIsClampedAndDeclaredIsRefused() {
  using wam::macos::CodecReorderDepthOrigin;
  constexpr std::uint64_t generation = 78;

  // An inferred depth above the bound is admitted at the bound. This is the
  // exact case the real screen recording hits on the playback route, whose
  // kMaximumPresentationReorderFrames is 4.
  {
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 4;
    wam::macos::VideoToolboxDecoder decoder(options);
    wam::test::BoundedFrameQueue queue(2, generation);
    std::string error;
    REQUIRE_DETAIL(
        decoder.configure(h264RecordConfiguration(kScreenRecordingAvcC, 2804,
                                                  1658, generation),
                          queue, &error),
        error);
    REQUIRE(decoder.stats().codecReorderFrames == 4);
    decoder.close();
  }

  // The clamp is to the bound, not to any particular number: a record whose
  // inference is 8 lands on the same 4.
  {
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 4;
    wam::macos::VideoToolboxDecoder decoder(options);
    wam::test::BoundedFrameQueue queue(2, generation);
    std::string error;
    REQUIRE_DETAIL(
        decoder.configure(
            h264RecordConfiguration(kSmallPictureAvcC, 640, 360, generation),
            queue, &error),
        error);
    REQUIRE(decoder.stats().codecReorderFrames == 4);
    decoder.close();
  }

  // The clamp only ever lowers. A bound wide enough for the whole inference
  // keeps the inferred depth intact rather than snapping it to the bound.
  {
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 8;
    wam::macos::VideoToolboxDecoder decoder(options);
    wam::test::BoundedFrameQueue queue(2, generation);
    std::string error;
    REQUIRE_DETAIL(
        decoder.configure(h264RecordConfiguration(kScreenRecordingAvcC, 2804,
                                                  1658, generation),
                          queue, &error),
        error);
    REQUIRE(decoder.stats().codecReorderFrames == 6);
    decoder.close();
  }

  // A declared depth is never clamped, in either direction: it is honoured
  // exactly when it fits.
  {
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 4;
    wam::macos::VideoToolboxDecoder decoder(options);
    wam::test::BoundedFrameQueue queue(2, generation);
    std::string error;
    REQUIRE_DETAIL(
        decoder.configure(h264RecordConfiguration(kDeclaredSameGeometryAvcC,
                                                  2804, 1658, generation),
                          queue, &error),
        error);
    REQUIRE(decoder.stats().codecReorderFrames == 2);
    decoder.close();
  }

  // ...and a declared depth ABOVE the bound is still refused at configure(),
  // with the message unchanged. Identical geometry and level to the clamped
  // record above, so only the declaration separates the two outcomes.
  {
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 1;
    wam::macos::VideoToolboxDecoder decoder(options);
    wam::test::BoundedFrameQueue queue(2, generation);
    std::string error;
    REQUIRE(!decoder.configure(
        h264RecordConfiguration(kDeclaredSameGeometryAvcC, 2804, 1658,
                                generation),
        queue, &error));
    REQUIRE(error.find("exceeding the configured bound") !=
              std::string::npos);
    REQUIRE(!decoder.stats().configured);
  }
}

void testFixtureFreeProductionLimitAdmission() {
  using wam::macos::VideoToolboxDecoderTestAccess;
  using namespace wam::macos::native_video_limits;
  constexpr std::uint64_t generation = 61;

  std::string error;
  CMVideoFormatDescriptionRef format = nullptr;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::copyFormatDescription(
                       fixtureFreeStreamConfiguration(generation), &format,
                       &error),
                   error);
  REQUIRE(format != nullptr);
  CMVideoFormatDescriptionRef equivalentFormat = nullptr;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::copyFormatDescription(
                       fixtureFreeStreamConfiguration(generation),
                       &equivalentFormat, &error),
                   error);
  REQUIRE(equivalentFormat != nullptr);
  REQUIRE_DETAIL(
      VideoToolboxDecoderTestAccess::equivalentFormatConfigurations(
          format, equivalentFormat, &error),
      error);

  // Synthetic optional hints must never survive the production format builder.
  auto hinted = h264RecordConfiguration(kCorpusFixtureAvcC, 1280, 720, generation);
  std::vector<std::byte> hintedBytes(hinted.codecConfiguration.begin(),
                                      hinted.codecConfiguration.end() - 4);
  const auto coreSize = hintedBytes.size();
  hintedBytes.insert(hintedBytes.end(),
      {std::byte{0xFC}, std::byte{0xFF}, std::byte{0xFA}, std::byte{0}});
  hinted.codecConfiguration = hintedBytes;
  CMVideoFormatDescriptionRef repaired = nullptr;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::copyFormatDescription(
      hinted, &repaired, &error), error);
  if (repaired) {
    auto atoms = static_cast<CFDictionaryRef>(CMFormatDescriptionGetExtension(
        repaired, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms));
    auto avc = static_cast<CFDataRef>(CFDictionaryGetValue(atoms, CFSTR("avcC")));
    REQUIRE(avc && CFDataGetLength(avc) == static_cast<CFIndex>(coreSize));
    REQUIRE(avc && std::memcmp(CFDataGetBytePtr(avc),
        hinted.codecConfiguration.data(), coreSize) == 0);
    const auto rawFormat = [&](const std::vector<std::byte> &bytes) {
      CFDataRef data = CFDataCreate(kCFAllocatorDefault,
          reinterpret_cast<const UInt8 *>(bytes.data()), bytes.size());
      const void *keys[] = {CFSTR("avcC")};
      const void *values[] = {data};
      CFDictionaryRef rawAtoms = CFDictionaryCreate(kCFAllocatorDefault,
          keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
          &kCFTypeDictionaryValueCallBacks);
      const void *extensionKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
      const void *extensionValues[] = {rawAtoms};
      CFDictionaryRef extensions = CFDictionaryCreate(kCFAllocatorDefault,
          extensionKeys, extensionValues, 1, &kCFTypeDictionaryKeyCallBacks,
          &kCFTypeDictionaryValueCallBacks);
      CMVideoFormatDescriptionRef result = nullptr;
      REQUIRE(CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
          kCMVideoCodecType_H264, 1280, 720, extensions, &result) == noErr);
      CFRelease(extensions); CFRelease(rawAtoms); CFRelease(data);
      return result;
    };
    auto raw = rawFormat(hintedBytes);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::equivalentFormatConfigurations(
        repaired, raw, &error), error);
    CFRelease(raw);
    auto changedSps = hintedBytes;
    changedSps[12] ^= std::byte{1};
    raw = rawFormat(changedSps);
    REQUIRE(!VideoToolboxDecoderTestAccess::equivalentFormatConfigurations(
        repaired, raw, &error));
    CFRelease(raw);
    CFRelease(repaired);
  }

  // Exercise the exact production selector used on a direct sample's
  // format-description extensions. The atom bytes remain PROT_NONE: the
  // boundary decision must use only CFData metadata, and cap+1 must reject
  // before byte equality or codec parsing can touch the guarded address.
  constexpr std::size_t guardedConfigurationBytes =
      kMaximumVideoCodecConfigurationBytes + 1;
  void *guardedConfiguration =
      mmap(nullptr, guardedConfigurationBytes, PROT_NONE,
           MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(guardedConfiguration != MAP_FAILED);
  const auto exerciseDirectConfiguration =
      [&](std::size_t byteCount, bool expectedAdmission) {
        CFDataRef atom = CFDataCreateWithBytesNoCopy(
            kCFAllocatorDefault,
            static_cast<const UInt8 *>(guardedConfiguration),
            static_cast<CFIndex>(byteCount), kCFAllocatorNull);
        REQUIRE(atom != nullptr);
        const void *atomKeys[] = {CFSTR("hvcC")};
        const void *atomValues[] = {atom};
        CFDictionaryRef atoms = CFDictionaryCreate(
            kCFAllocatorDefault, atomKeys, atomValues, 1,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        REQUIRE(atoms != nullptr);
        const void *extensionKeys[] = {
            kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
        const void *extensionValues[] = {atoms};
        CFDictionaryRef extensions = CFDictionaryCreate(
            kCFAllocatorDefault, extensionKeys, extensionValues, 1,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        REQUIRE(extensions != nullptr);

        std::size_t admittedBytes = 0;
        const bool admitted =
            VideoToolboxDecoderTestAccess::inspectDirectConfigurationExtensions(
                kCMVideoCodecType_HEVC, extensions, &admittedBytes, &error);
        REQUIRE(admitted == expectedAdmission);
        if (expectedAdmission) {
          REQUIRE(error.empty());
          REQUIRE(admittedBytes == byteCount);
        } else {
          REQUIRE(error.find("256 KiB") != std::string::npos);
          REQUIRE(admittedBytes == 0);
        }
        CFRelease(extensions);
        CFRelease(atoms);
        CFRelease(atom);
      };
  exerciseDirectConfiguration(kMaximumVideoCodecConfigurationBytes, true);
  exerciseDirectConfiguration(kMaximumVideoCodecConfigurationBytes + 1,
                              false);
  REQUIRE(munmap(guardedConfiguration, guardedConfigurationBytes) == 0);

  // The production metadata gate admits the exact boundary without touching
  // it. The full production builder must reject cap+1 before CFDataCreate can
  // touch the media-controlled address.
  constexpr std::size_t oversizedConfigurationBytes =
      kMaximumVideoCodecConfigurationBytes + 1;
  void *inaccessibleConfiguration =
      mmap(nullptr, oversizedConfigurationBytes, PROT_NONE,
           MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(inaccessibleConfiguration != MAP_FAILED);
  auto boundaryConfiguration = fixtureFreeStreamConfiguration(generation);
  boundaryConfiguration.codecConfiguration = std::span<const std::byte>(
      static_cast<const std::byte *>(inaccessibleConfiguration),
      kMaximumVideoCodecConfigurationBytes);
  REQUIRE(VideoToolboxDecoderTestAccess::admitsConfigurationMetadata(
      boundaryConfiguration));
  auto oversizedConfiguration = fixtureFreeStreamConfiguration(generation);
  oversizedConfiguration.codecConfiguration = std::span<const std::byte>(
      static_cast<const std::byte *>(inaccessibleConfiguration),
      oversizedConfigurationBytes);
  REQUIRE(!VideoToolboxDecoderTestAccess::admitsConfigurationMetadata(
      oversizedConfiguration));
  CMVideoFormatDescriptionRef rejectedFormat = nullptr;
  REQUIRE(!VideoToolboxDecoderTestAccess::copyFormatDescription(
      oversizedConfiguration, &rejectedFormat, &error));
  REQUIRE(rejectedFormat == nullptr);
  REQUIRE(munmap(inaccessibleConfiguration,
                   oversizedConfigurationBytes) == 0);

  const auto exerciseDirectMetadata =
      [&](std::size_t byteCount, bool expectedAdmission) {
        void *inaccessibleBytes =
            mmap(nullptr, byteCount, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        REQUIRE(inaccessibleBytes != MAP_FAILED);
        {
          ScopedCMSampleBuffer sample = makeGuardedCompressedSample(
              inaccessibleBytes, byteCount, format);
          std::size_t admittedBytes = 0;
          std::size_t admittedConfigurationBytes = 0;
          const bool admitted =
              VideoToolboxDecoderTestAccess::inspectDirectSampleMetadata(
                  sample.get(), &admittedBytes,
                  &admittedConfigurationBytes, &error);
          REQUIRE(admitted == expectedAdmission);
          if (expectedAdmission) {
            REQUIRE(error.empty());
            REQUIRE(admittedBytes == byteCount);
            REQUIRE(admittedConfigurationBytes ==
                      sizeof(kFixtureFreeHvcC));
          } else {
            REQUIRE(error.find("8 MiB") != std::string::npos);
            REQUIRE(admittedBytes == 0);
            REQUIRE(admittedConfigurationBytes == 0);
          }
        }
        REQUIRE(munmap(inaccessibleBytes, byteCount) == 0);
      };

  // Both calls traverse the real direct-CMSampleBuffer metadata validator.
  // PROT_NONE makes any accidental flatten/copy/payload read deterministic.
  exerciseDirectMetadata(kMaximumCompressedVideoAccessUnitBytes, true);
  exerciseDirectMetadata(kMaximumCompressedVideoAccessUnitBytes + 1, false);
  CFRelease(equivalentFormat);
  CFRelease(format);
}

TestInputs parseTestInputs(int argc, char **argv) {
  TestInputs result;
  std::vector<const char *> mediaPaths;
  mediaPaths.reserve(2);
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument == "--require-hardware") {
      REQUIRE_DETAIL(!result.requireHardware,
                       "--require-hardware was supplied more than once");
      result.requireHardware = true;
    } else if (argument == "--callback-allocation-only") {
      REQUIRE_DETAIL(!result.callbackAllocationOnly,
                       "--callback-allocation-only was supplied more than once");
      result.callbackAllocationOnly = true;
    } else if (argument == "--direct-sample-only") {
      REQUIRE_DETAIL(!result.directSampleOnly,
                       "--direct-sample-only was supplied more than once");
      result.directSampleOnly = true;
    } else {
      REQUIRE_DETAIL(!argument.starts_with("--"),
                       "unknown VideoToolbox test option");
      mediaPaths.push_back(argv[index]);
    }
  }

  REQUIRE_DETAIL(mediaPaths.size() == 1 || mediaPaths.size() == 2,
                   "usage: wam_video_toolbox_decoder_test "
                   "[--require-hardware] [--callback-allocation-only | "
                   "--direct-sample-only] "
                   "sample-h264.mp4 "
                   "[sample-main10-hevc.mp4]");
  REQUIRE_DETAIL(!(result.callbackAllocationOnly && result.directSampleOnly),
                   "isolated decoder test modes are mutually exclusive");
  REQUIRE_DETAIL(!result.requireHardware || mediaPaths.size() == 2,
                   "--require-hardware requires both H.264 and Main 10 HEVC "
                   "fixtures");
  result.h264Path = mediaPaths[0];
  result.main10Path = mediaPaths.size() == 2 ? mediaPaths[1] : nullptr;
  return result;
}

bool sampleIsKeyFrame(CMSampleBufferRef sample) {
  CFArrayRef attachments =
      CMSampleBufferGetSampleAttachmentsArray(sample, false);
  if (attachments == nullptr || CFArrayGetCount(attachments) == 0) {
    return true;
  }
  auto attachment =
      static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
  auto notSync = static_cast<CFBooleanRef>(
      CFDictionaryGetValue(attachment, kCMSampleAttachmentKey_NotSync));
  return notSync == nullptr || !CFBooleanGetValue(notSync);
}

DemuxedVideo readCompressedVideo(const char *path,
                                 CMVideoCodecType expectedCodec,
                                 std::size_t minimumPackets,
                                 std::size_t maximumPackets) {
  REQUIRE(maximumPackets >= minimumPackets);
  NSString *filePath = [NSString stringWithUTF8String:path];
  NSURL *url = [NSURL fileURLWithPath:filePath];
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray<AVAssetTrack *> *tracks =
      [asset tracksWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
  REQUIRE(tracks.count > 0);
  AVAssetTrack *track = tracks.firstObject;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray *formatDescriptions = track.formatDescriptions;
#pragma clang diagnostic pop
  REQUIRE(formatDescriptions.count > 0);
  CMVideoFormatDescriptionRef sourceFormat =
      (__bridge CMVideoFormatDescriptionRef)formatDescriptions.firstObject;
  REQUIRE(sourceFormat != nullptr);

  DemuxedVideo video;
  video.codec = CMFormatDescriptionGetMediaSubType(sourceFormat);
  video.dimensions = CMVideoFormatDescriptionGetDimensions(sourceFormat);
  CFDictionaryRef extensions = CMFormatDescriptionGetExtensions(sourceFormat);
  auto atoms = static_cast<CFDictionaryRef>(CFDictionaryGetValue(
      extensions,
      kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms));
  const CFStringRef atomName =
      video.codec == kCMVideoCodecType_H264   ? CFSTR("avcC")
      : video.codec == kCMVideoCodecType_HEVC ? CFSTR("hvcC")
                                               : nullptr;
  REQUIRE(atomName != nullptr);
  auto atom = static_cast<CFDataRef>(CFDictionaryGetValue(atoms, atomName));
  REQUIRE(atom != nullptr);
  const CFIndex configurationLength = CFDataGetLength(atom);
  video.configuration.resize(static_cast<std::size_t>(configurationLength));
  std::memcpy(video.configuration.data(), CFDataGetBytePtr(atom),
              video.configuration.size());

  NSError *readerError = nil;
  AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset
                                                         error:&readerError];
  REQUIRE_DETAIL(
      reader != nil,
      readerError == nil
          ? std::string("unknown AVAssetReader error")
          : std::string(readerError.localizedDescription.UTF8String));
  AVAssetReaderTrackOutput *output =
      [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  REQUIRE([reader canAddOutput:output]);
  [reader addOutput:output];
  REQUIRE([reader startReading]);

  for (std::size_t readAttempt = 0;
       readAttempt < maximumPackets + 60 && video.packets.size() < maximumPackets;
       ++readAttempt) {
    CMSampleBufferRef sample = [output copyNextSampleBuffer];
    if (sample == nullptr) {
      break;
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    // AVAssetReader may emit format/discontinuity samples without media data.
    if (block == nullptr || CMBlockBufferGetDataLength(block) == 0) {
      CFRelease(sample);
      continue;
    }
    OwnedPacket packet;
    packet.presentationTime = CMSampleBufferGetPresentationTimeStamp(sample);
    packet.keyFrame = sampleIsKeyFrame(sample);
    const std::size_t bytes = CMBlockBufferGetDataLength(block);
    CMBlockBufferRef carriage = nullptr;
    std::span<std::byte> destination;
    std::string carriageError;
    REQUIRE_DETAIL(wam::macos::allocateSampleBlock(bytes, "test", &carriage,
                                                     &destination,
                                                     &carriageError),
                     carriageError);
    REQUIRE(CMBlockBufferCopyDataBytes(block, 0, bytes,
                                         destination.data()) == noErr);
    wam::macos::CompressedSampleShape shape;
    shape.timing = {CMSampleBufferGetDuration(sample), packet.presentationTime,
                    CMSampleBufferGetDecodeTimeStamp(sample)};
    shape.sizes = &bytes;
    shape.videoKeyFrame = packet.keyFrame;
    REQUIRE_DETAIL(wam::macos::buildCompressedSampleBuffer(
                         carriage, CMSampleBufferGetFormatDescription(sample),
                         shape, "test", &packet.sample, &carriageError),
                     carriageError);
    video.packets.push_back(std::move(packet));
    CFRelease(sample);
  }

  REQUIRE(reader.status == AVAssetReaderStatusReading ||
            reader.status == AVAssetReaderStatusCompleted);
  REQUIRE(video.codec == expectedCodec);
  REQUIRE(video.dimensions.width > 0 && video.dimensions.height > 0);
  REQUIRE(!video.configuration.empty());
  REQUIRE(video.packets.size() >= minimumPackets);
  return video;
}

ScopedCMSampleBuffer copyFirstCompressedKeySample(
    const char *path, CMVideoCodecType expectedCodec) {
  NSString *filePath = [NSString stringWithUTF8String:path];
  NSURL *url = [NSURL fileURLWithPath:filePath];
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray<AVAssetTrack *> *tracks =
      [asset tracksWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
  REQUIRE(tracks.count > 0);
  AVAssetTrack *track = tracks.firstObject;

  NSError *readerError = nil;
  AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset
                                                         error:&readerError];
  REQUIRE_DETAIL(
      reader != nil,
      readerError == nil
          ? std::string("unknown AVAssetReader error")
          : std::string(readerError.localizedDescription.UTF8String));
  AVAssetReaderTrackOutput *output =
      [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  REQUIRE([reader canAddOutput:output]);
  [reader addOutput:output];
  REQUIRE([reader startReading]);

  for (std::size_t readAttempt = 0; readAttempt < 64; ++readAttempt) {
    CMSampleBufferRef sample = [output copyNextSampleBuffer];
    if (sample == nullptr) {
      break;
    }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    CMFormatDescriptionRef format =
        CMSampleBufferGetFormatDescription(sample);
    const bool usable =
        block != nullptr && CMBlockBufferGetDataLength(block) != 0 &&
        CMSampleBufferGetNumSamples(sample) == 1 && format != nullptr &&
        CMFormatDescriptionGetMediaSubType(format) == expectedCodec &&
        sampleIsKeyFrame(sample);
    if (usable) {
      [reader cancelReading];
      return ScopedCMSampleBuffer(sample);
    }
    CFRelease(sample);
  }
  const std::string diagnostic =
      reader.error == nil
          ? std::string("AVAssetReader did not yield a compressed key sample")
          : std::string(reader.error.localizedDescription.UTF8String);
  [reader cancelReading];
  REQUIRE_DETAIL(false, diagnostic);
  return ScopedCMSampleBuffer();
}

wam::macos::VideoStreamConfiguration
streamConfiguration(const DemuxedVideo &video, std::uint64_t generation,
                    bool requireHardware) {
  return {video.codec,
          video.dimensions,
          std::span<const std::byte>(video.configuration),
          true,
          requireHardware,
          generation};
}

wam::macos::VideoDecodeSubmitResult submitPacket(
    wam::macos::VideoToolboxDecoder &decoder, const OwnedPacket &packet,
    std::uint64_t generation, std::string *error) {
  return decoder.submitCMSampleBuffer(packet.sample.get(), generation, error);
}

CMVideoFormatDescriptionRef packetFormat(const OwnedPacket &packet) {
  return CMSampleBufferGetFormatDescription(packet.sample.get());
}

// End of stream is a bounded owner drain: while a real decode is still in
// flight drainEndOfStream() answers Progress or Quiescing and is retried.
wam::macos::VideoDecodeDrainProgress drainToEndOfStream(
    wam::macos::VideoToolboxDecoder &decoder, std::uint64_t generation,
    std::string *error) {
  using wam::macos::VideoDecodeDrainProgress;
  VideoDecodeDrainProgress progress =
      decoder.beginEndOfStream(generation, error);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while ((progress == VideoDecodeDrainProgress::Progress ||
          progress == VideoDecodeDrainProgress::Quiescing) &&
         std::chrono::steady_clock::now() < deadline) {
    progress = decoder.drainEndOfStream(generation, error);
    if (progress == VideoDecodeDrainProgress::Quiescing) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  return progress;
}

std::size_t firstKeyFrame(const DemuxedVideo &video) {
  for (std::size_t index = 0; index < video.packets.size(); ++index) {
    if (video.packets[index].keyFrame) {
      return index;
    }
  }
  return video.packets.size();
}

bool earlier(CMTime left, CMTime right) {
  return CMTIME_IS_VALID(left) && CMTIME_IS_VALID(right) &&
         CMTimeCompare(left, right) < 0;
}

CVPixelBufferRef createIOSurfacePixelBuffer(OSType format,
                                             std::size_t width,
                                             std::size_t height,
                                             wam::macos::VideoDecoderOutputInterop
                                                 outputInterop = wam::macos::
                                                     VideoDecoderOutputInterop::
                                                         Metal) {
  CFMutableDictionaryRef attributes = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFDictionaryRef empty = CFDictionaryCreate(
      kCFAllocatorDefault, nullptr, nullptr, 0,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, empty);
  CFDictionarySetValue(attributes, kCVPixelBufferMetalCompatibilityKey,
                       kCFBooleanTrue);
  if (outputInterop == wam::macos::VideoDecoderOutputInterop::OpenGL) {
    CFDictionarySetValue(
        attributes, kCVPixelBufferIOSurfaceOpenGLTextureCompatibilityKey,
        kCFBooleanTrue);
  }
  CVPixelBufferRef result = nullptr;
  const CVReturn status = CVPixelBufferCreate(
      kCFAllocatorDefault, width, height, format, attributes, &result);
  CFRelease(empty);
  CFRelease(attributes);
  REQUIRE(status == kCVReturnSuccess);
  REQUIRE(result != nullptr);
  return result;
}

class CGLInteropContext final {
public:
  explicit CGLInteropContext(bool forceCoreProfileFallback = false) {
    const CGLPixelFormatAttribute acceleratedAttributes[] = {
        kCGLPFAAccelerated,
        kCGLPFAOpenGLProfile,
        static_cast<CGLPixelFormatAttribute>(kCGLOGLPVersion_3_2_Core),
        static_cast<CGLPixelFormatAttribute>(0)};
    const CGLPixelFormatAttribute coreProfileAttributes[] = {
        kCGLPFAOpenGLProfile,
        static_cast<CGLPixelFormatAttribute>(kCGLOGLPVersion_3_2_Core),
        static_cast<CGLPixelFormatAttribute>(0)};

    if (!forceCoreProfileFallback &&
        choosePixelFormat(acceleratedAttributes, &pixelFormat_)) {
      usedCoreProfileFallback_ = false;
    } else {
      usedCoreProfileFallback_ = true;
      REQUIRE_DETAIL(choosePixelFormat(coreProfileAttributes, &pixelFormat_),
                       "no OpenGL 3.2 core CGL pixel format is available");
    }

    GLint profile = 0;
    const CGLError profileStatus = CGLDescribePixelFormat(
        pixelFormat_, 0, kCGLPFAOpenGLProfile, &profile);
    REQUIRE_DETAIL(profileStatus == kCGLNoError,
                     CGLErrorString(profileStatus));
    REQUIRE_DETAIL(
        profile == static_cast<GLint>(kCGLOGLPVersion_3_2_Core),
        "CGL selected a pixel format outside the OpenGL 3.2 core contract");
    GLint accelerated = 0;
    const CGLError describeStatus = CGLDescribePixelFormat(
        pixelFormat_, 0, kCGLPFAAccelerated, &accelerated);
    REQUIRE_DETAIL(describeStatus == kCGLNoError,
                     CGLErrorString(describeStatus));
    accelerated_ = accelerated != 0;
    REQUIRE_DETAIL(usedCoreProfileFallback_ || accelerated_,
                     "the acceleration-constrained CGL selection was not "
                     "accelerated");
    const CGLError createStatus =
        CGLCreateContext(pixelFormat_, nullptr, &context_);
    REQUIRE_DETAIL(createStatus == kCGLNoError,
                     CGLErrorString(createStatus));
    REQUIRE(context_ != nullptr);
  }

  CGLInteropContext(const CGLInteropContext &) = delete;
  CGLInteropContext &operator=(const CGLInteropContext &) = delete;

  ~CGLInteropContext() {
    if (CGLGetCurrentContext() == context_) {
      CGLSetCurrentContext(nullptr);
    }
    if (context_ != nullptr) {
      CGLDestroyContext(context_);
    }
    if (pixelFormat_ != nullptr) {
      CGLDestroyPixelFormat(pixelFormat_);
    }
  }

  [[nodiscard]] CGLContextObj get() const noexcept { return context_; }
  [[nodiscard]] bool accelerated() const noexcept { return accelerated_; }
  [[nodiscard]] bool usedCoreProfileFallback() const noexcept {
    return usedCoreProfileFallback_;
  }

private:
  static bool choosePixelFormat(const CGLPixelFormatAttribute *attributes,
                                CGLPixelFormatObj *pixelFormat) {
    CGLPixelFormatObj candidate = nullptr;
    GLint count = 0;
    const CGLError status =
        CGLChoosePixelFormat(attributes, &candidate, &count);
    if (status != kCGLNoError || candidate == nullptr || count <= 0) {
      if (candidate != nullptr) {
        CGLDestroyPixelFormat(candidate);
      }
      return false;
    }
    *pixelFormat = candidate;
    return true;
  }

  CGLPixelFormatObj pixelFormat_{nullptr};
  CGLContextObj context_{nullptr};
  bool accelerated_{false};
  bool usedCoreProfileFallback_{false};
};

void bindIOSurfacePlanesWithCGL(CGLContextObj context,
                                CVPixelBufferRef pixelBuffer) {
  REQUIRE(context != nullptr);
  REQUIRE(pixelBuffer != nullptr);
  IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixelBuffer);
  REQUIRE(surface != nullptr);
  REQUIRE(CGLSetCurrentContext(context) == kCGLNoError);

  const OSType format = CVPixelBufferGetPixelFormatType(pixelBuffer);
  const bool tenBit =
      format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
      format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
  REQUIRE(tenBit ||
            format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
  const std::array<GLenum, 2> internalFormats{
      static_cast<GLenum>(tenBit ? GL_R16 : GL_R8),
      static_cast<GLenum>(tenBit ? GL_RG16 : GL_RG8)};
  const std::array<GLenum, 2> externalFormats{GL_RED, GL_RG};
  const GLenum type = tenBit ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;

  std::array<GLuint, 2> textures{};
  glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
  REQUIRE(textures[0] != 0);
  REQUIRE(textures[1] != 0);
  for (std::size_t plane = 0; plane < textures.size(); ++plane) {
    glBindTexture(GL_TEXTURE_RECTANGLE, textures[plane]);
    const CGLError importStatus = CGLTexImageIOSurface2D(
        context, GL_TEXTURE_RECTANGLE, internalFormats[plane],
        static_cast<GLsizei>(CVPixelBufferGetWidthOfPlane(pixelBuffer, plane)),
        static_cast<GLsizei>(
            CVPixelBufferGetHeightOfPlane(pixelBuffer, plane)),
        externalFormats[plane], type, surface, static_cast<GLuint>(plane));
    REQUIRE_DETAIL(importStatus == kCGLNoError,
                     CGLErrorString(importStatus));
    REQUIRE(glGetError() == GL_NO_ERROR);
  }
  glBindTexture(GL_TEXTURE_RECTANGLE, 0);
  glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
  REQUIRE(glGetError() == GL_NO_ERROR);
}

void testForcedCGLCoreProfileFallback() {
  CGLInteropContext fallbackContext(true);
  REQUIRE(fallbackContext.usedCoreProfileFallback());
  CVPixelBufferRef nv12 = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 128, 64,
      wam::macos::VideoDecoderOutputInterop::OpenGL);
  bindIOSurfacePlanesWithCGL(fallbackContext.get(), nv12);
  CVPixelBufferRelease(nv12);
  std::cout << "Forced CGL 3.2-core fallback import passed ("
            << (fallbackContext.accelerated() ? "accelerated"
                                              : "non-accelerated")
            << " renderer)\n";
}

void testFiniteAdmissionNeverEnablesTemporalProcessing() {
  wam::macos::VideoToolboxDecoder asynchronous;
  REQUIRE(asynchronous.stats().outputInterop ==
            wam::macos::VideoDecoderOutputInterop::Metal);
  const std::uint32_t asynchronousFlags =
      wam::macos::VideoToolboxDecoderTestAccess::decodeFlags(asynchronous);
  REQUIRE((asynchronousFlags &
             kVTDecodeFrame_EnableAsynchronousDecompression) != 0);
  REQUIRE((asynchronousFlags & kVTDecodeFrame_EnableTemporalProcessing) == 0);

  wam::macos::VideoToolboxDecoder synchronous;
  wam::macos::VideoToolboxDecoderTestAccess::setAsynchronousDecompression(
      synchronous, false);
  const std::uint32_t synchronousFlags =
      wam::macos::VideoToolboxDecoderTestAccess::decodeFlags(synchronous);
  REQUIRE((synchronousFlags &
             kVTDecodeFrame_EnableAsynchronousDecompression) == 0);
  REQUIRE((synchronousFlags & kVTDecodeFrame_EnableTemporalProcessing) == 0);

  wam::macos::VideoDecoderOptions openGLOptions;
  openGLOptions.outputInterop =
      wam::macos::VideoDecoderOutputInterop::OpenGL;
  wam::macos::VideoToolboxDecoder openGL(openGLOptions);
  REQUIRE(openGL.stats().outputInterop ==
            wam::macos::VideoDecoderOutputInterop::OpenGL);
}

void testPersistentFrameRefConSlotLifecycle() {
  using wam::test::BoundedFrameQueue;
  using wam::macos::FrameTiming;
  using wam::macos::VideoDecodeSubmitResult;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;

  constexpr std::uint64_t firstGeneration = 301;
  constexpr std::uint64_t secondGeneration = 302;
  constexpr std::size_t capacity = 3;
  wam::test::BoundedFrameQueue firstSink(capacity, firstGeneration);
  VideoDecoderOptions options;
  options.maxInFlightFrames = capacity;
  options.maxPendingPresentationFrames = 1;
  VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, firstSink, firstGeneration, &error),
                   error);

  auto slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.capacity == capacity);
  REQUIRE(slots.available == capacity);
  REQUIRE(slots.submitted == 0);
  REQUIRE(slots.callbackComplete == 0);
  REQUIRE(slots.inFlight == 0);

  std::array<std::uint64_t, capacity> sequences{};
  constexpr std::array<std::size_t, capacity> compressedBytes{11, 17, 19};
  for (std::size_t index = 0; index < capacity; ++index) {
    const FrameTiming timing{CMTimeMake(static_cast<std::int64_t>(index), 30),
                             CMTimeMake(1, 30), firstGeneration, index == 0};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                         decoder, timing, &sequences[index], &error,
                         compressedBytes[index]) ==
                         VideoDecodeSubmitResult::Accepted,
                     error);
    REQUIRE(sequences[index] == index);
  }
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.available == 0);
  REQUIRE(slots.submitted == capacity);
  REQUIRE(slots.inFlight == capacity);
  auto memory = decoder.memoryFacts();
  REQUIRE(memory.inFlightFrames == capacity);
  REQUIRE(memory.presentationFrames == 0);
  REQUIRE(memory.currentDirectCompressedBytes == 47);
  REQUIRE(memory.peakDirectCompressedBytes == 47);
  REQUIRE(memory.currentCompressedBytes == 47);
  REQUIRE(memory.peakCompressedBytes == 47);
  std::uint64_t rejectedSequence = 0;
  REQUIRE(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                decoder,
                FrameTiming{CMTimeMake(3, 30), CMTimeMake(1, 30),
                            firstGeneration, false},
                &rejectedSequence, &error) ==
            VideoDecodeSubmitResult::Backpressure);

  // The later persistent callback becomes CallbackComplete but cannot free
  // its slot or admission credit before the missing earlier sequence.
  const FrameTiming secondTiming{CMTimeMake(1, 30), CMTimeMake(1, 30),
                                 firstGeneration, false};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                       decoder, sequences[1], nullptr, secondTiming, noErr,
                       kVTDecodeInfo_FrameDropped, &error),
                   error);
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.submitted == capacity - 1);
  REQUIRE(slots.callbackComplete == 1);
  REQUIRE(slots.available == 0);
  REQUIRE(slots.inFlight == capacity);
  memory = decoder.memoryFacts();
  REQUIRE(memory.inFlightFrames == capacity);
  REQUIRE(memory.currentDirectCompressedBytes == 47);
  REQUIRE(memory.currentCompressedBytes == 47);

  // An immediate DecodeFrame API rejection is guaranteed not to receive a
  // callback. Its synthetic tombstone owns and retires the same slot exactly
  // once, but remains ordered behind sequence zero.
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::rejectInjectedSubmission(
                       decoder, sequences[2], paramErr, &error),
                   error);
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.submitted == 1);
  REQUIRE(slots.callbackComplete == 2);
  REQUIRE(slots.inFlight == capacity);
  memory = decoder.memoryFacts();
  REQUIRE(memory.inFlightFrames == capacity);
  REQUIRE(memory.currentDirectCompressedBytes == 47);
  REQUIRE(memory.currentCompressedBytes == 47);

  const FrameTiming firstTiming{CMTimeMake(0, 30), CMTimeMake(1, 30),
                                firstGeneration, true};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                       decoder, sequences[0], nullptr, firstTiming, noErr,
                       kVTDecodeInfo_FrameDropped, &error),
                   error);
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.available == capacity);
  REQUIRE(slots.submitted == 0);
  REQUIRE(slots.callbackComplete == 0);
  REQUIRE(slots.inFlight == 0);
  REQUIRE(slots.activeCallbacks == 0);
  memory = decoder.memoryFacts();
  REQUIRE(memory.inFlightFrames == 0);
  REQUIRE(memory.currentDirectCompressedBytes == 0);
  REQUIRE(memory.currentCompressedBytes == 0);
  REQUIRE(memory.peakDirectCompressedBytes == 47);
  REQUIRE(memory.peakCompressedBytes == 47);
  REQUIRE(decoder.takeLastError().has_value());

  // Reconfiguration is a generation barrier and reuses, rather than grows,
  // the same fixed slot pool. Closing returns with every slot available.
  wam::test::BoundedFrameQueue secondSink(capacity, secondGeneration);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, secondSink, secondGeneration, &error),
                   error);
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.capacity == capacity);
  REQUIRE(slots.available == capacity);
  REQUIRE(slots.generation == secondGeneration);
  memory = decoder.memoryFacts();
  REQUIRE(memory.inFlightFrames == 0);
  REQUIRE(memory.presentationFrames == 0);
  REQUIRE(memory.currentCompressedBytes == 0);
  REQUIRE(memory.peakCompressedBytes == 0);
  std::uint64_t oldSequence = 0;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                       decoder,
                       FrameTiming{CMTimeMake(0, 1), CMTimeMake(1, 30),
                                   firstGeneration, true},
                       &oldSequence, &error) ==
                       VideoDecodeSubmitResult::Accepted,
                   error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                       decoder, oldSequence, nullptr,
                       FrameTiming{CMTimeMake(0, 1), CMTimeMake(1, 30),
                                   firstGeneration, true},
                       noErr, kVTDecodeInfo_FrameDropped, &error),
                   error);
  REQUIRE(decoder.stats().droppedFrames >= 1);
  decoder.close();
  slots = VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(slots.available == capacity);
  REQUIRE(slots.submitted == 0);
  REQUIRE(slots.callbackComplete == 0);
  REQUIRE(slots.inFlight == 0);
  REQUIRE(slots.activeCallbacks == 0);
}

class BlockingProgressProbe final {
public:
  [[nodiscard]] wam::macos::VideoDecoderProgressHandler
  handler() noexcept {
    return {&BlockingProgressProbe::notify, this};
  }

  bool waitUntilEntered() {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5),
                               [this] { return entered_; });
  }

  void release() {
    std::lock_guard lock(mutex_);
    released_ = true;
    condition_.notify_all();
  }

private:
  static void notify(void *context) noexcept {
    // Deliberately blocking test-only handler: production handlers obey the
    // nonblocking contract. Only the first notification -- the callback's --
    // blocks: this gate makes the post-notification callback tail observable,
    // while close()'s own notifications pass, so close() can only be held
    // back by its wait for the callback to return.
    auto &probe = *static_cast<BlockingProgressProbe *>(context);
    std::unique_lock lock(probe.mutex_);
    if (probe.entered_) {
      return;
    }
    probe.entered_ = true;
    probe.condition_.notify_all();
    probe.condition_.wait(lock, [&probe] { return probe.released_; });
  }

  std::mutex mutex_;
  std::condition_variable condition_;
  bool entered_{false};
  bool released_{false};
};

void testPersistentCallbackTailBlocksClose() {
  constexpr std::uint64_t generation = 311;
  BlockingProgressProbe probe;
  wam::test::BoundedFrameQueue sink(1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 1;
  options.progressHandler = probe.handler();
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
          decoder, sink, generation, &error),
      error);
  std::uint64_t sequence = 0;
  const wam::macos::FrameTiming timing{
      CMTimeMake(0, 1), CMTimeMake(1, 30), generation, true};
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
          decoder, timing, &sequence, &error) ==
          wam::macos::VideoDecodeSubmitResult::Accepted,
      error);

  std::atomic<bool> callbackReturned{false};
  std::atomic<bool> closeReturned{false};
  std::thread callback([&] {
    std::string callbackError;
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
            decoder, sequence, nullptr, timing, noErr,
            kVTDecodeInfo_FrameDropped, &callbackError),
        callbackError);
    callbackReturned.store(true, std::memory_order_release);
  });
  REQUIRE_DETAIL(probe.waitUntilEntered(),
                   "persistent callback did not reach progress tail");
  auto active =
      wam::macos::VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(active.inFlight == 0);
  REQUIRE(active.activeCallbacks == 1);
  REQUIRE(active.available == 1);

  // close() must not return while the callback is still inside its tail. The
  // probe is released only once close() has either returned (the bug) or
  // parked its thread in the kernel waiting for the tail -- an event, not a
  // timeout -- so a close() that skips the wait is caught on every run.
  std::thread closer([&] {
    decoder.close();
    closeReturned.store(true, std::memory_order_release);
  });
  const thread_act_t closerThread =
      pthread_mach_thread_np(closer.native_handle());
  auto closerIsWaiting = [&] {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    return thread_info(closerThread, THREAD_BASIC_INFO,
                       reinterpret_cast<thread_info_t>(&info),
                       &count) == KERN_SUCCESS &&
           info.run_state == TH_STATE_WAITING;
  };
  while (!closeReturned.load(std::memory_order_acquire) && !closerIsWaiting()) {
    std::this_thread::yield();
  }
  REQUIRE_DETAIL(!closeReturned.load(std::memory_order_acquire),
                   "close() returned while a callback was still running");
  probe.release();
  callback.join();
  closer.join();
  REQUIRE(callbackReturned.load(std::memory_order_acquire));
  REQUIRE(closeReturned.load(std::memory_order_acquire));
  const auto closed =
      wam::macos::VideoToolboxDecoderTestAccess::frameRefConSlotStats(decoder);
  REQUIRE(closed.available == 1);
  REQUIRE(closed.inFlight == 0);
  REQUIRE(closed.activeCallbacks == 0);
}

class SurfaceBudgetTrackingSink final : public wam::macos::DecodedFrameSink {
public:
  wam::macos::FrameEnqueueResult enqueue(wam::macos::FrameLease frame,
                                         std::string *error) override {
    if (error != nullptr) {
      error->clear();
    }
    ++enqueueCalls;
    heldFrame = std::move(frame);
    return wam::macos::FrameEnqueueResult::Accepted;
  }

  void endOfStream(std::uint64_t) override {}

  void flush(std::uint64_t nextGeneration) noexcept override {
    ++flushCalls;
    lastFlushGeneration = nextGeneration;
    if (!heldFrame) {
      return;
    }
    surfaceCountAtHeldFlush =
        wam::macos::NativeSurfaceBudget::stats().currentSurfaces;
    bufferAliveAtHeldFlush = heldFrame.pixelBuffer() != nullptr &&
                             heldFrame.ioSurface() != nullptr;
    heldFrame.reset();
    surfaceCountAfterHeldFlush =
        wam::macos::NativeSurfaceBudget::stats().currentSurfaces;
  }

  std::size_t enqueueCalls{0};
  std::size_t flushCalls{0};
  std::uint64_t lastFlushGeneration{0};
  std::uint64_t surfaceCountAtHeldFlush{0};
  std::uint64_t surfaceCountAfterHeldFlush{0};
  bool bufferAliveAtHeldFlush{false};
  wam::macos::FrameLease heldFrame;
};

class ProgressWakeProbe final {
public:
  [[nodiscard]] wam::macos::VideoDecoderProgressHandler
  handler() noexcept {
    return {&ProgressWakeProbe::notify, this};
  }

  wam::macos::VideoToolboxDecoder *decoder{nullptr};
  std::atomic<std::uint64_t> calls{0};
  std::atomic<std::size_t> lastInFlight{
      std::numeric_limits<std::size_t>::max()};
  std::atomic<bool> callbackLocksWereAvailable{true};

private:
  static void notify(void *context) noexcept {
    auto &probe = *static_cast<ProgressWakeProbe *>(context);
    std::size_t inFlight = std::numeric_limits<std::size_t>::max();
    const bool locksAvailable =
        probe.decoder != nullptr &&
        wam::macos::VideoToolboxDecoderTestAccess::inspectProgressState(
            *probe.decoder, &inFlight);
    if (!locksAvailable) {
      probe.callbackLocksWereAvailable.store(false,
                                              std::memory_order_release);
    } else {
      probe.lastInFlight.store(inFlight, std::memory_order_release);
    }
    probe.calls.fetch_add(1, std::memory_order_release);
  }
};

void testEventDrivenDecoderProgressWake() {
  using wam::test::BoundedFrameQueue;
  using wam::macos::FrameLease;
  using wam::macos::FrameTiming;
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::NativeSurfaceBudget;
  using wam::macos::VideoDecodeSubmitResult;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  using wam::macos::kNativeSurfaceBudgetProcessMaximumSurfaces;

  // A no-frame completion is an ordered tombstone. Its callback must publish
  // the 2 -> 1 admission-credit transition before signalling the owner, and
  // the signal must run after both callback-owned locks have been released.
  {
    constexpr std::uint64_t generation = 81;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(2, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 2, &error),
                     error);
    const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                             true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, nullptr, timing, noErr,
                         kVTDecodeInfo_FrameDropped, &error),
                     error);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.stats().inFlightFrames == 1);

    const FrameTiming secondTiming{CMTimeMake(1, 30), CMTimeMake(1, 30),
                                   generation, false};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 1, nullptr, secondTiming, noErr,
                         kVTDecodeInfo_FrameDropped, &error),
                     error);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 2);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    decoder.close();
  }

  // A successfully delivered zero-copy frame follows the same edge contract.
  // The injected callback is synchronous, matching VideoToolbox's legal
  // inline-before-submit-returns scheduling mode.
  {
    constexpr std::uint64_t generation = 87;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    CVPixelBufferRef surface = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                             true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, surface, timing, noErr, 0, &error),
                     error);
    CVPixelBufferRelease(surface);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.drainPresentation(generation, &error) ==
              wam::macos::VideoDecodeDrainProgress::Progress);
    REQUIRE(sink.tryTake().has_value());
    decoder.close();
  }

  // The callback's allocation-failure fail-closed path must also retire its
  // sequence and wake exactly after the error and credit are observable.
  {
    constexpr std::uint64_t generation = 88;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    VideoToolboxDecoderTestAccess::failNextCallbackAllocation(
        decoder,
        wam::macos::VideoToolboxDecoderTestAllocationPoint::CompletedDecode);
    const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                             true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, nullptr, timing, noErr, 0, &error),
                     error);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.stats().inFlightFrames == 0);
    const auto callbackError = decoder.takeLastError();
    REQUIRE(callbackError.has_value());
    REQUIRE(callbackError->find("exhausted bounded storage") !=
              std::string::npos);
    decoder.close();
  }

  // Flush is itself a progress edge, and the immutable callback context must
  // remain usable by a stale callback observed after the generation change.
  {
    constexpr std::uint64_t generation = 82;
    constexpr std::uint64_t nextGeneration = 83;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    decoder.flush(nextGeneration);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    const FrameTiming staleTiming{CMTimeMake(0, 1), CMTimeMake(1, 30),
                                  generation, true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, nullptr, staleTiming, noErr, 0, &error),
                     error);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 2);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.stats().droppedFrames == 1);
    decoder.close();
  }

  // Codec failure and output-format failure both retire their sequence and
  // wake the owner; neither error path may strand the admission credit.
  for (const bool formatFailure : {false, true}) {
    constexpr std::uint64_t generation = 84;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    CVPixelBufferRef mismatchedSurface = nullptr;
    if (formatFailure) {
      mismatchedSurface = createIOSurfacePixelBuffer(
          kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 64, 32);
    }
    const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                             true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, mismatchedSurface, timing,
                         formatFailure ? noErr : -1, 0, &error),
                     error);
    if (mismatchedSurface != nullptr) {
      CVPixelBufferRelease(mismatchedSurface);
    }
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.stats().inFlightFrames == 0);
    REQUIRE(decoder.takeLastError().has_value());
    // close() is a separate lifecycle-capacity edge.
    const std::uint64_t callbackCalls =
        probe.calls.load(std::memory_order_acquire);
    decoder.close();
    REQUIRE(probe.calls.load(std::memory_order_acquire) ==
              callbackCalls + 1);
  }

  // Surface-budget denial is a recoverable ordered no-frame completion and
  // therefore has the same event-driven retry edge as every other callback.
  {
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
    std::array<FrameLease,
               static_cast<std::size_t>(
                   kNativeSurfaceBudgetProcessMaximumSurfaces)>
        occupants;
    for (FrameLease &occupant : occupants) {
      CVPixelBufferRef pixelBuffer = createIOSurfacePixelBuffer(
          kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
      occupant = FrameLease(pixelBuffer);
      CVPixelBufferRelease(pixelBuffer);
      REQUIRE(occupant);
    }

    constexpr std::uint64_t generation = 85;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    CVPixelBufferRef deniedSurface = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                             true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                         decoder, 0, deniedSurface, timing, noErr, 0, &error),
                     error);
    CVPixelBufferRelease(deniedSurface);
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 1);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(probe.callbackLocksWereAvailable.load(
        std::memory_order_acquire));
    REQUIRE(decoder.stats().surfaceBudgetRejections == 1);
    const std::uint64_t callbackCalls =
        probe.calls.load(std::memory_order_acquire);
    decoder.close();
    REQUIRE(probe.calls.load(std::memory_order_acquire) ==
              callbackCalls + 1);
    for (FrameLease &occupant : occupants) {
      occupant.reset();
    }
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
  }

  // End-of-stream can release presentation-reorder capacity without another
  // decode callback, so it publishes its own retry edge.
  {
    constexpr std::uint64_t generation = 86;
    ProgressWakeProbe probe;
    wam::test::BoundedFrameQueue sink(1, generation);
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    options.progressHandler = probe.handler();
    VideoToolboxDecoder decoder(options);
    probe.decoder = &decoder;
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                         VideoDecodeDrainProgress::Done,
                     error);
    // Two bounded owner-visible transitions: EOS begins, then the zero-frame
    // tail is finalized at the sink.
    REQUIRE(probe.calls.load(std::memory_order_acquire) == 2);
    REQUIRE(probe.lastInFlight.load(std::memory_order_acquire) == 0);
    REQUIRE(sink.reachedEndOfStream());
    const std::uint64_t eosCalls = probe.calls.load(std::memory_order_acquire);
    decoder.close();
    REQUIRE(probe.calls.load(std::memory_order_acquire) == eosCalls + 1);
  }
}

void testExactDecoderRetirement() {
  using wam::test::BoundedFrameQueue;
  using wam::macos::VideoDecoderRetireProgress;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;

  constexpr std::uint64_t generation = 121;
  constexpr std::uint64_t invalidation = 130;
  ProgressWakeProbe probe;
  wam::test::BoundedFrameQueue sink(1, generation);
  VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 1;
  options.progressHandler = probe.handler();
  VideoToolboxDecoder decoder(options);
  probe.decoder = &decoder;
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, sink, generation, &error),
                   error);
  REQUIRE(decoder.retire(generation - 1, invalidation) ==
            VideoDecoderRetireProgress::StaleGeneration);
  REQUIRE(decoder.stats().configured);
  REQUIRE(decoder.stats().generation == generation);
  REQUIRE(decoder.retire(generation, generation) ==
            VideoDecoderRetireProgress::Failed);
  REQUIRE(decoder.stats().generation == generation);

  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                       decoder, 1, &error),
                   error);
  CVPixelBufferRef surface = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  const wam::macos::FrameTiming timing{
      CMTimeMake(0, 1), CMTimeMake(1, 30), generation, true};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 0, surface, timing, &error),
                   error);
  CVPixelBufferRelease(surface);
  REQUIRE(decoder.stats().pendingPresentationFrames == 1);

  const std::uint64_t callsBefore =
      probe.calls.load(std::memory_order_acquire);
  REQUIRE(decoder.retire(generation, invalidation) ==
            VideoDecoderRetireProgress::Done);
  const auto retired = decoder.stats();
  REQUIRE(!retired.configured);
  REQUIRE(retired.generation == invalidation);
  REQUIRE(retired.inFlightFrames == 0);
  REQUIRE(retired.retainedPresentationFrames == 0);
  REQUIRE(retired.pendingPresentationFrames == 0);
  REQUIRE(!retired.acceptsCompressedSample);
  REQUIRE(sink.generation() == invalidation);
  REQUIRE(probe.calls.load(std::memory_order_acquire) == callsBefore + 1);
  REQUIRE(decoder.retire(generation, invalidation) ==
            VideoDecoderRetireProgress::Done);
  REQUIRE(decoder.retire(generation, invalidation + 1) ==
            VideoDecoderRetireProgress::StaleGeneration);
  REQUIRE(decoder.stats().generation == invalidation);
  decoder.flush(invalidation + 10);
  REQUIRE(decoder.stats().generation == invalidation);
  REQUIRE(!decoder.configure(fixtureFreeStreamConfiguration(140), sink,
                               &error));
  REQUIRE(error == "VideoToolbox decoder was terminally retired");
  decoder.close();
  REQUIRE(decoder.stats().generation == invalidation);
}

void testDecodedSurfaceBudgetTombstoneAndGenerationFlush() {
  using wam::macos::FrameLease;
  using wam::macos::NativeSurfaceBudget;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  using wam::macos::kNativeSurfaceBudgetProcessMaximumSurfaces;

  REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
  REQUIRE(NativeSurfaceBudget::stats().currentBytes == 0);

  // A delivered old-generation frame remains accounted and keeps its
  // IOSurface alive until the sink's generation flush explicitly releases it.
  {
    constexpr std::uint64_t generation = 71;
    constexpr std::uint64_t nextGeneration = 72;
    SurfaceBudgetTrackingSink sink;
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    VideoToolboxDecoder decoder(options);
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    CVPixelBufferRef pixelBuffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    const wam::macos::FrameTiming timing{
        CMTimeMake(0, 1), CMTimeMake(1, 30), generation, true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                         decoder, 0, pixelBuffer, timing, &error),
                     error);
    CVPixelBufferRelease(pixelBuffer);

    REQUIRE(decoder.drainPresentation(generation, &error) ==
              wam::macos::VideoDecodeDrainProgress::Progress);
    REQUIRE(sink.enqueueCalls == 1);
    REQUIRE(sink.heldFrame);
    REQUIRE(decoder.stats().inFlightFrames == 0);
    REQUIRE(decoder.stats().surfaceBudgetRejections == 0);
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 1);
    decoder.flush(nextGeneration);
    REQUIRE(sink.flushCalls == 2);
    REQUIRE(sink.lastFlushGeneration == nextGeneration);
    REQUIRE(sink.bufferAliveAtHeldFlush);
    REQUIRE(sink.surfaceCountAtHeldFlush == 1);
    REQUIRE(sink.surfaceCountAfterHeldFlush == 0);
    REQUIRE(!sink.heldFrame);
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
    decoder.close();
  }

  // If a callback-owned container operation fails after admission, unwinding
  // must release both the FrameLease token and its retained pixel buffer while
  // the ordered fail-closed path retires the submission credit.
  {
    constexpr std::uint64_t generation = 74;
    SurfaceBudgetTrackingSink sink;
    VideoDecoderOptions options;
    options.maxInFlightFrames = 1;
    options.maxPendingPresentationFrames = 1;
    VideoToolboxDecoder decoder(options);
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 1, &error),
                     error);
    VideoToolboxDecoderTestAccess::failNextCallbackAllocation(
        decoder,
        wam::macos::VideoToolboxDecoderTestAllocationPoint::
            PendingPresentation);
    CVPixelBufferRef pixelBuffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    const wam::macos::FrameTiming timing{
        CMTimeMake(0, 1), CMTimeMake(1, 30), generation, true};
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                         decoder, 0, pixelBuffer, timing, &error),
                     error);
    CVPixelBufferRelease(pixelBuffer);
    REQUIRE(decoder.stats().inFlightFrames == 0);
    REQUIRE(decoder.stats().deliveredFrames == 0);
    REQUIRE(sink.enqueueCalls == 0);
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
    REQUIRE(NativeSurfaceBudget::stats().currentBytes == 0);
    const auto callbackError = decoder.takeLastError();
    REQUIRE(callbackError.has_value());
    REQUIRE(callbackError->find("exhausted bounded storage") !=
              std::string::npos);
    decoder.close();
  }

  // Ten small, unique decoded leases fill the count ceiling without using a
  // large fixture. The next otherwise-valid callback must become an ordered
  // tombstones: two drops, two budget rejections, zero sink calls, and zero
  // residual in-flight credit after the earlier sequence closes the gap.
  {
    constexpr std::uint64_t generation = 73;
    std::array<FrameLease,
               static_cast<std::size_t>(
                   kNativeSurfaceBudgetProcessMaximumSurfaces)>
        occupants;
    for (FrameLease &occupant : occupants) {
      CVPixelBufferRef pixelBuffer = createIOSurfacePixelBuffer(
          kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
      occupant = FrameLease(pixelBuffer);
      CVPixelBufferRelease(pixelBuffer);
      REQUIRE(occupant);
    }
    REQUIRE(NativeSurfaceBudget::stats().currentSurfaces ==
              kNativeSurfaceBudgetProcessMaximumSurfaces);

    SurfaceBudgetTrackingSink sink;
    VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 1;
    VideoToolboxDecoder decoder(options);
    std::string error;
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         decoder, sink, generation, &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         decoder, 2, &error),
                     error);
    CVPixelBufferRef firstDeniedBuffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    CVPixelBufferRef secondDeniedBuffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    const wam::macos::FrameTiming firstTiming{
        CMTimeMake(0, 1), CMTimeMake(1, 30), generation, true};
    const wam::macos::FrameTiming secondTiming{
        CMTimeMake(1, 30), CMTimeMake(1, 30), generation, false};

    // The later denial must remain behind the missing earlier callback and
    // may not prematurely retire its own admission credit.
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                         decoder, 1, secondDeniedBuffer, secondTiming, &error),
                     error);
    REQUIRE(decoder.stats().inFlightFrames == 2);
    REQUIRE(sink.enqueueCalls == 0);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                         decoder, 0, firstDeniedBuffer, firstTiming, &error),
                     error);
    CVPixelBufferRelease(firstDeniedBuffer);
    CVPixelBufferRelease(secondDeniedBuffer);

    const auto stats = decoder.stats();
    REQUIRE(stats.inFlightFrames == 0);
    REQUIRE(stats.deliveredFrames == 0);
    REQUIRE(stats.droppedFrames == 2);
    REQUIRE(stats.surfaceBudgetRejections == 2);
    REQUIRE(stats.pendingPresentationFrames == 0);
    REQUIRE(sink.enqueueCalls == 0);
    REQUIRE(!sink.heldFrame);
    REQUIRE(!decoder.takeLastError().has_value());
    decoder.close();

    // The public statistic is saturating: another denied callback at the
    // numeric ceiling cannot wrap the counter to zero.
    SurfaceBudgetTrackingSink saturationSink;
    VideoToolboxDecoder saturationDecoder(options);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                         saturationDecoder, saturationSink, generation,
                         &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::setSurfaceBudgetRejections(
                         saturationDecoder,
                         std::numeric_limits<std::uint64_t>::max(), &error),
                     error);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                         saturationDecoder, 1, &error),
                     error);
    CVPixelBufferRef saturationDeniedBuffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
    REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                         saturationDecoder, 0, saturationDeniedBuffer,
                         firstTiming, &error),
                     error);
    CVPixelBufferRelease(saturationDeniedBuffer);
    REQUIRE(saturationDecoder.stats().inFlightFrames == 0);
    REQUIRE(saturationDecoder.stats().surfaceBudgetRejections ==
              std::numeric_limits<std::uint64_t>::max());
    REQUIRE(saturationSink.enqueueCalls == 0);
    saturationDecoder.close();
    for (FrameLease &occupant : occupants) {
      occupant.reset();
    }
  }

  REQUIRE(NativeSurfaceBudget::stats().currentSurfaces == 0);
  REQUIRE(NativeSurfaceBudget::stats().currentBytes == 0);
}

void testInjectedCallbackOrderUsesDecodeSequence(
    const DemuxedVideo &video, bool requireHardware) {
  constexpr std::uint64_t generation = 41;
  constexpr std::size_t reorderDepth = 2;
  wam::test::BoundedFrameQueue queue(4, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 4;
  options.maxPendingPresentationFrames = 4;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::setPresentationReorderDepth(
          decoder, reorderDepth, &error),
      error);
  // Injected callbacks answer submitted refcon slots, so the four submissions
  // are reserved rather than decoded.
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
          decoder, 4, &error),
      error);

  // Decode order 0,3,1,2 is legal at reorder depth two. VideoToolbox's async
  // handlers arrive as 0,2,3,1 below: the former PTS high-water heuristic
  // emitted 2 before the final 1 callback and then dropped that legal frame.
  constexpr std::array<std::int64_t, 4> decodeOrderPts{0, 3, 1, 2};
  constexpr std::array<std::uint64_t, 4> callbackOrder{0, 3, 1, 2};
  std::array<CVPixelBufferRef, 4> buffers{};
  for (CVPixelBufferRef &buffer : buffers) {
    buffer = createIOSurfacePixelBuffer(
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        video.dimensions.width, video.dimensions.height);
  }
  for (const std::uint64_t sequence : callbackOrder) {
    const wam::macos::FrameTiming timing{
        CMTimeMake(decodeOrderPts[sequence], 1), CMTimeMake(1, 1), generation,
        sequence == 0};
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrame(
            decoder, sequence, buffers[sequence], timing, &error),
        error);
  }
  for (CVPixelBufferRef buffer : buffers) {
    CVPixelBufferRelease(buffer);
  }
  // The reorder window holds the last reorderDepth frames back until end of
  // stream proves no earlier presentation time can still arrive.
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  while (decoder.drainPresentation(generation, &error) ==
         wam::macos::VideoDecodeDrainProgress::Progress) {
  }

  std::vector<std::int64_t> deliveredPts;
  while (auto frame = queue.tryTake()) {
    deliveredPts.push_back(frame->timing().presentationTime.value);
  }
  REQUIRE((deliveredPts == std::vector<std::int64_t>{0, 1, 2, 3}));
  const auto stats = decoder.stats();
  REQUIRE(stats.codecReorderFrames == reorderDepth);
  REQUIRE(stats.peakPendingPresentationFrames <=
            reorderDepth + options.maxInFlightFrames);
  REQUIRE(stats.deliveredFrames == 4);
  REQUIRE(stats.droppedFrames == 0);
  REQUIRE(stats.outOfOrderDrops == 0);
  REQUIRE(stats.inFlightFrames == 0);
  REQUIRE(!decoder.takeLastError().has_value());
  decoder.close();
}

class OneSlotIdentitySink final : public wam::macos::DecodedFrameSink {
public:
  wam::macos::FrameEnqueueResult enqueue(wam::macos::FrameLease frame,
                                         std::string *error) override {
    if (error != nullptr) {
      error->clear();
    }
    attemptedBuffers.push_back(frame.pixelBuffer());
    attemptedTimes.push_back(frame.timing().presentationTime.value);
    if (held) {
      return wam::macos::FrameEnqueueResult::Backpressure;
    }
    held.emplace(std::move(frame));
    return wam::macos::FrameEnqueueResult::Accepted;
  }

  void endOfStream(std::uint64_t eosGeneration) override {
    ++endCalls;
    endGeneration = eosGeneration;
  }

  void flush(std::uint64_t nextGeneration) noexcept override {
    generation = nextGeneration;
    held.reset();
  }

  std::optional<wam::macos::FrameLease> take() {
    return std::exchange(held, std::nullopt);
  }

  std::uint64_t generation{0};
  std::uint64_t endGeneration{0};
  std::size_t endCalls{0};
  std::optional<wam::macos::FrameLease> held;
  std::vector<CVPixelBufferRef> attemptedBuffers;
  std::vector<std::int64_t> attemptedTimes;
};

void testOwnerProgressiveDeliveryRetainsBackpressureIdentity() {
  using wam::macos::FrameTiming;
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  constexpr std::uint64_t generation = 101;

  OneSlotIdentitySink sink;
  VideoDecoderOptions options;
  options.maxInFlightFrames = 2;
  options.maxPendingPresentationFrames = 2;
  VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, sink, generation, &error),
                   error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                       decoder, 2, &error),
                   error);

  CVPixelBufferRef first = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  CVPixelBufferRef second = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 0, first,
                       FrameTiming{CMTimeMake(0, 1), CMTimeMake(1, 1),
                                   generation, true},
                       &error),
                   error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 1, second,
                       FrameTiming{CMTimeMake(1, 1), CMTimeMake(1, 1),
                                   generation, false},
                       &error),
                   error);
  CVPixelBufferRelease(first);
  CVPixelBufferRelease(second);

  REQUIRE(sink.attemptedBuffers.empty());
  REQUIRE(decoder.stats().pendingPresentationFrames == 2);
  REQUIRE(!decoder.stats().acceptsCompressedSample);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(sink.held.has_value());
  REQUIRE(sink.held->timing().presentationTime.value == 0);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Quiescing);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Quiescing);
  REQUIRE(sink.attemptedBuffers.size() == 3);
  REQUIRE(sink.attemptedBuffers[1] == sink.attemptedBuffers[2]);
  REQUIRE(sink.attemptedTimes[1] == 1);
  REQUIRE(sink.attemptedTimes[2] == 1);
  REQUIRE(decoder.stats().pendingPresentationFrames == 1);
  REQUIRE(decoder.stats().droppedFrames == 0);
  REQUIRE(decoder.stats().sinkBackpressureRetries == 2);

  auto firstTaken = sink.take();
  REQUIRE(firstTaken.has_value());
  firstTaken.reset();
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Quiescing);
  auto secondTaken = sink.take();
  REQUIRE(secondTaken.has_value());
  REQUIRE(secondTaken->timing().presentationTime.value == 1);
  secondTaken.reset();

  REQUIRE(decoder.beginEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Done);
  REQUIRE(sink.endCalls == 1);
  REQUIRE(sink.endGeneration == generation);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Done);
  REQUIRE(sink.endCalls == 1);
  decoder.close();
}

void testOwnerProgressiveCallbacksStraddleEndOfStream() {
  using wam::macos::FrameTiming;
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  constexpr std::uint64_t generation = 104;
  OneSlotIdentitySink sink;
  VideoDecoderOptions options;
  options.maxInFlightFrames = 2;
  options.maxPendingPresentationFrames = 2;
  VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, sink, generation, &error), error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                       decoder, 2, &error), error);

  CVPixelBufferRef first = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  CVPixelBufferRef second = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 0, first,
                       FrameTiming{CMTimeMake(0, 1), CMTimeMake(1, 1),
                                   generation, true},
                       &error), error);
  REQUIRE(decoder.beginEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Quiescing);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Quiescing);
  REQUIRE(sink.attemptedBuffers.empty());

  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 1, second,
                       FrameTiming{CMTimeMake(1, 1), CMTimeMake(1, 1),
                                   generation, false},
                       &error), error);
  CVPixelBufferRelease(first);
  CVPixelBufferRelease(second);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  auto firstTaken = sink.take();
  REQUIRE(firstTaken.has_value());
  REQUIRE(firstTaken->timing().presentationTime.value == 0);
  firstTaken.reset();
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Done);
  auto secondTaken = sink.take();
  REQUIRE(secondTaken.has_value());
  REQUIRE(secondTaken->timing().presentationTime.value == 1);
  secondTaken.reset();
  REQUIRE(sink.endCalls == 1);
  REQUIRE(decoder.stats().pendingPresentationFrames == 0);
  REQUIRE(decoder.stats().droppedFrames == 0);
  decoder.close();
}

void testOwnerProgressiveTailFlushInvalidatesRetainedFrame() {
  using wam::macos::FrameTiming;
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  constexpr std::uint64_t generation = 102;
  constexpr std::uint64_t nextGeneration = 103;
  OneSlotIdentitySink sink;
  VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 2;
  VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, sink, generation, &error), error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                       decoder, 1, &error), error);
  CVPixelBufferRef frame = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 64, 32);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, 0, frame,
                       FrameTiming{CMTimeMake(7, 1), CMTimeMake(1, 1),
                                   generation, true},
                       &error), error);
  CVPixelBufferRelease(frame);
  REQUIRE(decoder.beginEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(decoder.stats().pendingPresentationFrames == 1);
  decoder.flush(nextGeneration);
  REQUIRE(decoder.stats().pendingPresentationFrames == 0);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::StaleGeneration);
  REQUIRE(sink.attemptedBuffers.empty());
  decoder.close();
}

void testOwnerProgressiveZeroFrameEndOfStream() {
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::VideoToolboxDecoder;
  using wam::macos::VideoDecoderOptions;
  using wam::macos::VideoToolboxDecoderTestAccess;
  constexpr std::uint64_t generation = 105;
  OneSlotIdentitySink sink;
  VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 1;
  VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, sink, generation, &error), error);
  REQUIRE(decoder.beginEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Done);
  REQUIRE(decoder.drainEndOfStream(generation, &error) ==
            VideoDecodeDrainProgress::Done);
  REQUIRE(sink.endCalls == 1);
  REQUIRE(sink.attemptedBuffers.empty());
  decoder.close();

  OneSlotIdentitySink failingSink;
  VideoToolboxDecoder failingDecoder(options);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       failingDecoder, failingSink, generation + 1, &error),
                   error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
                       failingDecoder, 1, &error), error);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrameResult(
                       failingDecoder, 0, nullptr,
                       wam::macos::FrameTiming{CMTimeMake(0, 1),
                                               CMTimeMake(1, 1),
                                               generation + 1, true},
                       -1, 0, &error), error);
  REQUIRE(failingDecoder.beginEndOfStream(generation + 1, &error) ==
            VideoDecodeDrainProgress::Failed);
  REQUIRE(!error.empty());
  REQUIRE(failingSink.endCalls == 0);
  failingDecoder.close();
}

void testInjectedCompletionGapPreservesAdmissionAndMakesProgress(
    const DemuxedVideo &video, std::size_t keyIndex, bool requireHardware) {
  constexpr std::uint64_t generation = 42;
  wam::test::BoundedFrameQueue queue(2, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 2;
  options.maxPendingPresentationFrames = 2;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::setPresentationReorderDepth(
          decoder, 0, &error),
      error);
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
          decoder, 2, &error),
      error);

  CVPixelBufferRef first = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      video.dimensions.width, video.dimensions.height);
  CVPixelBufferRef second = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      video.dimensions.width, video.dimensions.height);
  const wam::macos::FrameTiming secondTiming{
      CMTimeMake(1, 1), CMTimeMake(1, 1), generation, false};
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrame(
          decoder, 1, second, secondTiming, &error),
      error);

  // A later callback must not free its admission credit while sequence zero is
  // still missing. PROT_NONE makes a premature packet copy fail deterministically.
  REQUIRE(decoder.stats().inFlightFrames == 2);
  const long pageSize = sysconf(_SC_PAGESIZE);
  REQUIRE(pageSize > 0);
  void *inaccessibleBytes = mmap(nullptr, static_cast<std::size_t>(pageSize),
                                 PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(inaccessibleBytes != MAP_FAILED);
  {
    ScopedCMSampleBuffer guarded = makeGuardedCompressedSample(
        inaccessibleBytes, static_cast<std::size_t>(pageSize),
        packetFormat(video.packets[keyIndex]));
    REQUIRE(decoder.submitCMSampleBuffer(guarded.get(), generation,
                                           &error) ==
              wam::macos::VideoDecodeSubmitResult::Backpressure);
  }
  REQUIRE(munmap(inaccessibleBytes, static_cast<std::size_t>(pageSize)) == 0);

  const wam::macos::FrameTiming firstTiming{
      CMTimeMake(0, 1), CMTimeMake(1, 1), generation, true};
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrame(
          decoder, 0, first, firstTiming, &error),
      error);
  CVPixelBufferRelease(first);
  CVPixelBufferRelease(second);

  REQUIRE(decoder.stats().inFlightFrames == 0);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            wam::macos::VideoDecodeDrainProgress::Progress);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            wam::macos::VideoDecodeDrainProgress::Progress);
  auto firstOutput = queue.tryTake();
  auto secondOutput = queue.tryTake();
  REQUIRE(firstOutput.has_value());
  REQUIRE(secondOutput.has_value());
  REQUIRE(CMTimeCompare(firstOutput->timing().presentationTime,
                          CMTimeMake(0, 1)) == 0);
  REQUIRE(CMTimeCompare(secondOutput->timing().presentationTime,
                          CMTimeMake(1, 1)) == 0);
  REQUIRE(decoder.stats().backpressuredSubmissions == 1);
  REQUIRE(!decoder.takeLastError().has_value());
  decoder.close();
}

void testCallbackAllocationFailureFailsClosedAndRetiresInOrder() {
  using AllocationPoint =
      wam::macos::VideoToolboxDecoderTestAllocationPoint;

  auto exercise = [&](AllocationPoint point, std::uint64_t generation,
                      std::uint64_t failingSequence,
                      std::size_t expectedAfterFailure) {
    wam::test::BoundedFrameQueue queue(2, generation);
    wam::macos::VideoDecoderOptions options;
    options.maxInFlightFrames = 2;
    options.maxPendingPresentationFrames = 2;
    wam::macos::VideoToolboxDecoder decoder(options);
    std::string error;
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
            decoder, queue, generation, &error),
        error);
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::reserveInjectedSubmissions(
            decoder, 2, &error),
        error);

    const std::array<wam::macos::FrameTiming, 2> timings{
        wam::macos::FrameTiming{CMTimeMake(0, 1), CMTimeMake(1, 1),
                                generation, true},
        wam::macos::FrameTiming{CMTimeMake(1, 1), CMTimeMake(1, 1),
                                generation, false}};
    wam::macos::VideoToolboxDecoderTestAccess::failNextCallbackAllocation(
        decoder, point);
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrame(
            decoder, failingSequence, nullptr, timings[failingSequence],
            &error),
        error);
    REQUIRE(decoder.stats().inFlightFrames == expectedAfterFailure);

    const std::uint64_t remainingSequence = failingSequence == 0 ? 1 : 0;
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::injectDecodedFrame(
            decoder, remainingSequence, nullptr,
            timings[remainingSequence], &error),
        error);

    const auto stats = decoder.stats();
    REQUIRE(stats.inFlightFrames == 0);
    REQUIRE(stats.deliveredFrames == 0);
    REQUIRE(stats.pendingPresentationFrames == 0);
    REQUIRE(!queue.tryTake().has_value());
    const auto callbackError = decoder.takeLastError();
    REQUIRE(callbackError.has_value());
    REQUIRE(callbackError->find("exhausted bounded storage") !=
              std::string::npos);
    decoder.close();
  };

  // Sequence one fails before it can enter completedDecodes. Its tombstone
  // must remain behind sequence zero rather than prematurely releasing credit.
  exercise(AllocationPoint::CompletedDecode, 43, 1, 2);
  // Sequence zero reaches the presentation insertion before allocation fails;
  // its one credit retires exactly once, and the later callback closes the gap.
  exercise(AllocationPoint::PendingPresentation, 44, 0, 1);
}

void testCoreFoundationAllocationFailuresFailClosed() {
  using AllocationPoint =
      wam::macos::VideoToolboxDecoderTestCFAllocationPoint;
  using TestAccess = wam::macos::VideoToolboxDecoderTestAccess;

  constexpr std::array<AllocationPoint, 3> formatAllocationPoints{
      AllocationPoint::CodecAtomData,
      AllocationPoint::CodecAtomsDictionary,
      AllocationPoint::FormatExtensionsDictionary};
  for (const AllocationPoint point : formatAllocationPoints) {
    TestAccess::failNextCFAllocation(point);
    CMVideoFormatDescriptionRef format = nullptr;
    std::string error;
    REQUIRE(!TestAccess::copyFormatDescription(
        fixtureFreeStreamConfiguration(451), &format, &error));
    REQUIRE(format == nullptr);
    REQUIRE(!error.empty());

    // Every injected fault is one-shot. The same production builder must be
    // usable immediately afterward and must not retain a partial CF object.
    REQUIRE_DETAIL(TestAccess::copyFormatDescription(
                         fixtureFreeStreamConfiguration(452), &format, &error),
                     error);
    REQUIRE(format != nullptr);
    CFRelease(format);
  }

  constexpr std::array<AllocationPoint, 4> sessionAllocationPoints{
      AllocationPoint::DecoderSpecificationDictionary,
      AllocationPoint::IOSurfacePropertiesDictionary,
      AllocationPoint::ImageAttributesDictionary,
      AllocationPoint::PixelFormatNumber};
  std::uint64_t generation = 453;
  for (const AllocationPoint point : sessionAllocationPoints) {
    wam::test::BoundedFrameQueue queue(1, generation);
    wam::macos::VideoToolboxDecoder decoder;
    TestAccess::failNextCFAllocation(point);
    std::string error;
    REQUIRE(!decoder.configure(fixtureFreeStreamConfiguration(generation),
                                 queue, &error));
    REQUIRE(!decoder.stats().configured);
    REQUIRE(error.find("allocate") != std::string::npos);
    decoder.close();
    ++generation;
  }
}

void testDecodedDimensionMismatchFailsBeforeSurfaceAdmission() {
  using wam::macos::FrameTiming;
  using wam::macos::NativeSurfaceBudget;
  using wam::macos::VideoDecodeSubmitResult;
  using wam::macos::VideoToolboxDecoderTestAccess;

  constexpr std::uint64_t generation = 461;
  wam::test::BoundedFrameQueue queue(1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 1;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, queue, generation, &error),
                   error);

  const auto budgetBefore = NativeSurfaceBudget::stats();
  std::uint64_t sequence = 0;
  const FrameTiming timing{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                           true};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                       decoder, timing, &sequence, &error) ==
                       VideoDecodeSubmitResult::Accepted,
                   error);
  CVPixelBufferRef malformedDimensions = nullptr;
  const CVReturn createStatus = CVPixelBufferCreate(
      kCFAllocatorDefault, 128, 64, kCVPixelFormatType_32BGRA, nullptr,
      &malformedDimensions);
  REQUIRE(createStatus == kCVReturnSuccess);
  REQUIRE(malformedDimensions != nullptr);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, sequence, malformedDimensions, timing, &error),
                   error);
  CVPixelBufferRelease(malformedDimensions);

  const auto rejected = decoder.stats();
  REQUIRE(rejected.inFlightFrames == 0);
  REQUIRE(rejected.deliveredFrames == 0);
  REQUIRE(rejected.droppedFrames == 1);
  REQUIRE(rejected.pendingPresentationFrames == 0);
  REQUIRE(rejected.actualOutputPixelFormat == 0);
  REQUIRE(!queue.tryTake().has_value());
  const auto budgetAfter = NativeSurfaceBudget::stats();
  REQUIRE(budgetAfter.currentSurfaces == budgetBefore.currentSurfaces);
  REQUIRE(budgetAfter.currentBytes == budgetBefore.currentBytes);
  const auto callbackError = decoder.takeLastError();
  REQUIRE(callbackError.has_value());
  REQUIRE(callbackError->find("dimensions") != std::string::npos);
  decoder.close();
}

void testDecodedSdrColorAttachmentMatrix() {
  using TestAccess = wam::macos::VideoToolboxDecoderTestAccess;

  CVPixelBufferRef pixelBuffer = nullptr;
  REQUIRE(CVPixelBufferCreate(kCFAllocatorDefault, 64, 32,
                                kCVPixelFormatType_32BGRA, nullptr,
                                &pixelBuffer) == kCVReturnSuccess);
  REQUIRE(pixelBuffer != nullptr);
  std::string error;
  const auto validates = [&](bool expected) {
    const bool result =
        TestAccess::validateDecodedColorAttachments(pixelBuffer, &error);
    REQUIRE(result == expected);
    REQUIRE(expected ? error.empty() : !error.empty());
  };
  const auto resetAttachments = [&] {
    CVBufferRemoveAllAttachments(pixelBuffer);
    error.clear();
  };

  validates(true);
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferColorPrimariesKey,
                        kCVImageBufferColorPrimaries_ITU_R_709_2,
                        kCVAttachmentMode_ShouldNotPropagate);
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_ITU_R_709_2,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(true);

  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferColorPrimariesKey,
                        kCFBooleanTrue,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(false);
  // BT.2020 primaries and the PQ/HLG transfers are admitted on a decoded
  // surface, because the presentation path delivers them.
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferColorPrimariesKey,
                        kCVImageBufferColorPrimaries_ITU_R_2020,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(true);
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferYCbCrMatrixKey,
                        kCVImageBufferYCbCrMatrix_ITU_R_2020,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(true);
  // The matrix is checked at all now, which it was not before, so an
  // unrecognized one must still fail closed.
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferYCbCrMatrixKey,
                        kCVImageBufferYCbCrMatrix_SMPTE_240M_1995,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(false);
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey,
                        kCFBooleanTrue,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(false);
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(true);
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_ITU_R_2100_HLG,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(true);
  // sRGB stays outside the envelope, so the widening is bounded.
  resetAttachments();
  CVBufferSetAttachment(pixelBuffer, kCVImageBufferTransferFunctionKey,
                        kCVImageBufferTransferFunction_sRGB,
                        kCVAttachmentMode_ShouldNotPropagate);
  validates(false);

  const std::uint8_t metadataByte = 1;
  CFDataRef metadata = CFDataCreate(kCFAllocatorDefault, &metadataByte, 1);
  REQUIRE(metadata != nullptr);
  const std::int32_t metadataInteger = 1;
  CFNumberRef number = CFNumberCreate(
      kCFAllocatorDefault, kCFNumberSInt32Type, &metadataInteger);
  REQUIRE(number != nullptr);
  CFDictionaryRef dictionary = CFDictionaryCreate(
      kCFAllocatorDefault, nullptr, nullptr, 0,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  REQUIRE(dictionary != nullptr);
  const auto rejectsPresence = [&](CFStringRef key, CFTypeRef value) {
    resetAttachments();
    CVBufferSetAttachment(pixelBuffer, key, value,
                          kCVAttachmentMode_ShouldNotPropagate);
    validates(false);
  };
  rejectsPresence(kCVImageBufferGammaLevelKey, number);
  rejectsPresence(kCVImageBufferICCProfileKey, metadata);
  // The two HDR volume/light attachments are ACCEPTED. They are the payload
  // the presentation path delivers -- VideoToolbox copies them verbatim onto
  // the surface and the display layer's derived format description
  // reproduces them byte for byte -- and WindowServer tone-maps from them.
  const auto acceptsPresence = [&](CFStringRef key, CFTypeRef value) {
    resetAttachments();
    CVBufferSetAttachment(pixelBuffer, key, value,
                          kCVAttachmentMode_ShouldNotPropagate);
    validates(true);
  };
  acceptsPresence(kCVImageBufferMasteringDisplayColorVolumeKey, metadata);
  acceptsPresence(kCVImageBufferContentLightLevelInfoKey, metadata);
  rejectsPresence(
      kCMFormatDescriptionExtension_AlternativeTransferCharacteristics,
      kCVImageBufferTransferFunction_ITU_R_2100_HLG);
#if defined(__MAC_12_0) &&                                                \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_12_0
  if (@available(macOS 12.0, *)) {
    rejectsPresence(kCVImageBufferAmbientViewingEnvironmentKey, metadata);
    const std::array<std::uint8_t, 8> ambientBytes{0x00,0x2f,0xe9,0xa0,0x3d,0x13,0x40,0x42};
    CFDataRef ambient = CFDataCreate(kCFAllocatorDefault, ambientBytes.data(), ambientBytes.size());
    acceptsPresence(kCVImageBufferAmbientViewingEnvironmentKey, ambient);
    CFRelease(ambient);
  }
#endif
#if defined(__MAC_14_0) &&                                                \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_14_0
  if (@available(macOS 14.0, *)) {
    rejectsPresence(kCMFormatDescriptionExtension_ContentColorVolume,
                    metadata);
  }
#endif
#if defined(__MAC_14_2) &&                                                \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_14_2
  if (@available(macOS 14.2, *)) {
    rejectsPresence(kCVImageBufferLogTransferFunctionKey, CFSTR("test.log"));
  }
#endif
#if defined(__MAC_15_0) &&                                                \
    __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0
  if (@available(macOS 15.0, *)) {
    rejectsPresence(kCVImageBufferSceneIlluminationKey, number);
    rejectsPresence(kCVImageBufferPostDecodeProcessingSequenceMetadataKey,
                    dictionary);
    rejectsPresence(kCVImageBufferPostDecodeProcessingFrameMetadataKey,
                    dictionary);
  }
#endif
  CFRelease(dictionary);
  CFRelease(number);
  CFRelease(metadata);
  CVPixelBufferRelease(pixelBuffer);
}

void testDecodedColorCallbackRejectsHdrBeforeLease() {
  using wam::macos::FrameTiming;
  using wam::macos::NativeSurfaceBudget;
  using wam::macos::VideoDecodeDrainProgress;
  using wam::macos::VideoDecodeSubmitResult;
  using wam::macos::VideoToolboxDecoderTestAccess;

  constexpr std::uint64_t generation = 462;
  wam::test::BoundedFrameQueue queue(1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.maxPendingPresentationFrames = 1;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::prepareInjectedCallbacks(
                       decoder, queue, generation, &error),
                   error);
  REQUIRE_DETAIL(
      VideoToolboxDecoderTestAccess::setPermitSyntheticOutputSurface(
          decoder, true, &error),
      error);

  const auto createColorBuffer = [](CFStringRef transfer) {
    CVPixelBufferRef result = nullptr;
    REQUIRE(CVPixelBufferCreate(kCFAllocatorDefault, 64, 32,
                                  kCVPixelFormatType_32BGRA, nullptr,
                                  &result) == kCVReturnSuccess);
    REQUIRE(result != nullptr);
    CVBufferSetAttachment(result, kCVImageBufferColorPrimariesKey,
                          kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldNotPropagate);
    CVBufferSetAttachment(result, kCVImageBufferTransferFunctionKey, transfer,
                          kCVAttachmentMode_ShouldNotPropagate);
    return result;
  };

  const auto budgetBefore = NativeSurfaceBudget::stats();
  std::uint64_t sequence = 0;
  const FrameTiming hdrTiming{CMTimeMake(0, 1), CMTimeMake(1, 30), generation,
                              true};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                       decoder, hdrTiming, &sequence, &error) ==
                       VideoDecodeSubmitResult::Accepted,
                   error);
  // A refused frame is dropped BEFORE any surface is leased, leaving the
  // surface budget exactly where it was. sRGB stands for a refused transfer:
  // nothing in the presentation path implements it.
  CVPixelBufferRef refusedTransfer =
      createColorBuffer(kCVImageBufferTransferFunction_sRGB);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, sequence, refusedTransfer, hdrTiming, &error),
                   error);
  CVPixelBufferRelease(refusedTransfer);
  const auto rejected = decoder.stats();
  REQUIRE(rejected.inFlightFrames == 0);
  REQUIRE(rejected.deliveredFrames == 0);
  REQUIRE(rejected.droppedFrames == 1);
  REQUIRE(rejected.pendingPresentationFrames == 0);
  REQUIRE(rejected.actualOutputPixelFormat == 0);
  REQUIRE(!queue.tryTake().has_value());
  const auto budgetAfterHdr = NativeSurfaceBudget::stats();
  REQUIRE(budgetAfterHdr.currentSurfaces == budgetBefore.currentSurfaces);
  REQUIRE(budgetAfterHdr.currentBytes == budgetBefore.currentBytes);
  const auto callbackError = decoder.takeLastError();
  REQUIRE(callbackError.has_value());
  REQUIRE(callbackError->find("color or HDR") != std::string::npos);

  const FrameTiming sdrTiming{
      CMTimeMake(1, 30), CMTimeMake(1, 30), generation, false};
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::reserveInjectedSubmission(
                       decoder, sdrTiming, &sequence, &error) ==
                       VideoDecodeSubmitResult::Accepted,
                   error);
  CVPixelBufferRef bt709 =
      createColorBuffer(kCVImageBufferTransferFunction_ITU_R_709_2);
  REQUIRE_DETAIL(VideoToolboxDecoderTestAccess::injectDecodedFrame(
                       decoder, sequence, bt709, sdrTiming, &error),
                   error);
  CVPixelBufferRelease(bt709);
  REQUIRE(decoder.stats().pendingPresentationFrames == 1);
  REQUIRE(decoder.drainPresentation(generation, &error) ==
            VideoDecodeDrainProgress::Progress);
  REQUIRE(queue.tryTake().has_value());
  REQUIRE(decoder.stats().deliveredFrames == 1);
  REQUIRE(!decoder.takeLastError().has_value());
  const auto budgetAfterSdr = NativeSurfaceBudget::stats();
  REQUIRE(budgetAfterSdr.currentSurfaces == budgetBefore.currentSurfaces);
  REQUIRE(budgetAfterSdr.currentBytes == budgetBefore.currentBytes);
  decoder.close();
}

void testConfigurationByteBound(const DemuxedVideo &video) {
  constexpr std::uint64_t generation = 5;
  constexpr std::size_t oversizedConfigurationBytes =
      wam::macos::native_video_limits::
          kMaximumVideoCodecConfigurationBytes +
      1ULL;
  void *inaccessibleBytes =
      mmap(nullptr, oversizedConfigurationBytes, PROT_NONE,
           MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(inaccessibleBytes != MAP_FAILED);

  wam::test::BoundedFrameQueue queue(1, generation);
  wam::macos::VideoToolboxDecoder decoder;
  auto configuration = streamConfiguration(video, generation, false);
  configuration.codecConfiguration = std::span<const std::byte>(
      static_cast<const std::byte *>(inaccessibleBytes),
      oversizedConfigurationBytes);
  std::string error;
  REQUIRE(!decoder.configure(configuration, queue, &error));
  REQUIRE(!error.empty());
  REQUIRE(munmap(inaccessibleBytes, oversizedConfigurationBytes) == 0);
}

void testCodecParserAndDeclaredReorderBound(const DemuxedVideo &video) {
  constexpr std::uint64_t generation = 8;
  const auto configuration = streamConfiguration(video, generation, false);
  const auto reorderDepth =
      wam::macos::VideoToolboxDecoderTestAccess::codecReorderDepth(
          configuration);
  REQUIRE(reorderDepth.has_value());
  const auto reorderFrames =
      reorderDepth ? std::optional<std::size_t>(reorderDepth->frames)
                   : std::nullopt;
  REQUIRE(*reorderFrames > 0);
  REQUIRE(*reorderFrames <= 8);

  auto appendToFirstSps = [&](std::initializer_list<std::byte> suffix) {
    std::vector<std::byte> malformed = video.configuration;
    REQUIRE(malformed.size() >= 8);
    const std::size_t spsLength =
        (static_cast<std::size_t>(std::to_integer<std::uint8_t>(malformed[6]))
         << 8U) |
        std::to_integer<std::uint8_t>(malformed[7]);
    REQUIRE(spsLength <= malformed.size() - 8);
    const std::size_t expandedLength = spsLength + suffix.size();
    REQUIRE(expandedLength <= std::numeric_limits<std::uint16_t>::max());
    malformed.insert(malformed.begin() + static_cast<std::ptrdiff_t>(8 + spsLength),
                     suffix.begin(), suffix.end());
    malformed[6] =
        static_cast<std::byte>((expandedLength >> 8U) & 0xffU);
    malformed[7] = static_cast<std::byte>(expandedLength & 0xffU);
    return malformed;
  };

  for (std::vector<std::byte> malformed : {
           appendToFirstSps(
               {std::byte{0x00}, std::byte{0x00}, std::byte{0x03}}),
           appendToFirstSps({std::byte{0x00}, std::byte{0x00},
                             std::byte{0x03}, std::byte{0x04}})}) {
    auto malformedConfiguration = configuration;
    malformedConfiguration.codecConfiguration = malformed;
    REQUIRE(
        !wam::macos::VideoToolboxDecoderTestAccess::codecReorderDepth(
             malformedConfiguration)
             .has_value());
  }

  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 2;
  options.maxPendingPresentationFrames = *reorderFrames - 1;
  wam::macos::VideoToolboxDecoder decoder(options);
  wam::test::BoundedFrameQueue queue(2, generation);
  std::string error;
  REQUIRE(!decoder.configure(configuration, queue, &error));
  REQUIRE(error.find("exceeding the configured bound") != std::string::npos);
}

void testDefaultBoundMakesProgressBeforeEndOfStream(
    const DemuxedVideo &video, std::size_t keyIndex, bool requireHardware) {
  constexpr std::uint64_t generation = 9;
  const std::size_t packetCount = video.packets.size() - keyIndex;
  wam::test::BoundedFrameQueue queue(packetCount + 1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 2;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);

  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (true) {
      const auto result =
          submitPacket(decoder, video.packets[index], generation, &error);
      if (result == wam::macos::VideoDecodeSubmitResult::Accepted) {
        break;
      }
      REQUIRE_DETAIL(result ==
                           wam::macos::VideoDecodeSubmitResult::Backpressure,
                       error);
      REQUIRE_DETAIL(std::chrono::steady_clock::now() < deadline,
                       "finite decoder admission stalled before EOS");
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  const auto stats = decoder.stats();
  REQUIRE(stats.submittedFrames == packetCount);
  REQUIRE(stats.deliveredFrames == packetCount);
  REQUIRE(stats.droppedFrames == 0);
  if (requireHardware) {
    REQUIRE(stats.usingHardwareAcceleratedDecoder);
  }
  REQUIRE(stats.inFlightFrames == 0);
  decoder.close();
}

// A picture that is only a reference costs a decode and nothing else: no
// surface, no delivery, and no error for the output that did not come.
void testNeverShownPicturesDeliverNothing(const DemuxedVideo &video,
                                          std::size_t keyIndex) {
  constexpr std::uint64_t generation = 3;
  const std::size_t packetCount = video.packets.size() - keyIndex;
  const auto start = [&](std::size_t index) {
    return CMSampleBufferGetPresentationTimeStamp(video.packets[index].sample.get());
  };
  const CMTime firstShown = start(keyIndex + packetCount / 2);
  wam::test::BoundedFrameQueue queue(packetCount + 1, generation);
  wam::macos::VideoToolboxDecoder decoder;
  std::string error;
  REQUIRE_DETAIL(decoder.configure(streamConfiguration(video, generation, false),
                                   queue, &error), error);
  std::size_t skipped = 0;
  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    const bool neverShown = CMTimeCompare(start(index), firstShown) < 0;
    skipped += neverShown;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    wam::macos::VideoDecodeSubmitResult result;
    while ((result = decoder.submitCMSampleBuffer(video.packets[index].sample.get(),
                                                  generation, &error, neverShown)) ==
           wam::macos::VideoDecodeSubmitResult::Backpressure) {
      REQUIRE(std::chrono::steady_clock::now() < deadline);
      REQUIRE_DETAIL(decoder.drainPresentation(generation, &error) !=
                         wam::macos::VideoDecodeDrainProgress::Failed, error);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE_DETAIL(result == wam::macos::VideoDecodeSubmitResult::Accepted, error);
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                     wam::macos::VideoDecodeDrainProgress::Done, error);
  const auto stats = decoder.stats();
  REQUIRE(skipped != 0);
  REQUIRE(stats.neverShownFrames == skipped);
  REQUIRE(stats.deliveredFrames == packetCount - skipped);
  REQUIRE(stats.droppedFrames == 0);
  const auto first = queue.tryTake();
  REQUIRE(first && CMTimeCompare(first->timing().presentationTime, firstShown) == 0);
}

std::uint64_t pixelHash(CVPixelBufferRef pixels) {
  std::uint64_t hash = 1469598103934665603ULL;
  CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
  for (std::size_t plane = 0; plane != 2; ++plane) {
    const auto *row = static_cast<const std::uint8_t *>(
        CVPixelBufferGetBaseAddressOfPlane(pixels, plane));
    for (std::size_t y = 0; y != CVPixelBufferGetHeightOfPlane(pixels, plane);
         ++y, row += CVPixelBufferGetBytesPerRowOfPlane(pixels, plane)) {
      for (std::size_t x = 0; x != CVPixelBufferGetWidth(pixels); ++x) {
        hash = (hash ^ row[x]) * 1099511628211ULL;
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
  return hash;
}

// A seek: flush, then `count` pictures from a sync sample, without those that
// present before it, as the consumer submits them. Returns their pixels.
std::vector<std::uint64_t> decodeAfterFlush(
    wam::macos::VideoToolboxDecoder &decoder, wam::test::BoundedFrameQueue &queue,
    std::uint64_t generation, const DemuxedVideo &video, std::size_t from,
    std::size_t count) {
  decoder.flush(generation);
  std::string error;
  for (std::size_t index = from;
       index < std::min(from + count, video.packets.size()); ++index) {
    const OwnedPacket &packet = video.packets[index];
    if (earlier(packet.presentationTime, video.packets[from].presentationTime)) {
      continue;
    }
    while (submitPacket(decoder, packet, generation, &error) !=
           wam::macos::VideoDecodeSubmitResult::Accepted) {
      REQUIRE_DETAIL(error.empty(), error);
      static_cast<void>(decoder.drainPresentation(generation, &error));
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                     wam::macos::VideoDecodeDrainProgress::Done, error);
  std::vector<std::uint64_t> pixels;
  while (auto frame = queue.tryTake()) {
    pixels.push_back(pixelHash(frame->pixelBuffer()));
  }
  return pixels;
}

// A flush keeps the session, end of stream included, and every picture is the
// one a new session gives. H.264 recovery points need the new session.
void testFlushKeepsTheSession(const char *path, bool recoveryPoints) {
  const DemuxedVideo video = readCompressedVideo(path, kCMVideoCodecType_H264, 100, 120);
  std::vector<std::size_t> starts;
  for (std::size_t index = 0; index != video.packets.size(); ++index) {
    if (video.packets[index].keyFrame) starts.push_back(index);
  }
  REQUIRE(starts.size() >= 4);
  constexpr std::size_t kPictures = 20;
  wam::test::BoundedFrameQueue queue(kPictures, 1);
  wam::macos::VideoToolboxDecoder kept;
  std::string error;
  REQUIRE_DETAIL(kept.configure(streamConfiguration(video, 1, false), queue, &error), error);
  std::uint64_t generation = 1;
  for (const std::size_t before : starts) {
    for (const std::size_t from : starts) {
      static_cast<void>(decodeAfterFlush(kept, queue, ++generation, video, before, 11));
      const auto pixels = decodeAfterFlush(kept, queue, ++generation, video, from, kPictures);
      wam::test::BoundedFrameQueue freshQueue(kPictures, 1);
      wam::macos::VideoToolboxDecoder fresh;
      REQUIRE(fresh.configure(streamConfiguration(video, 1, false), freshQueue, &error));
      REQUIRE(pixels.size() > kPictures / 2);
      REQUIRE(pixels == decodeAfterFlush(fresh, freshQueue, 2, video, from, kPictures));
    }
  }
  const std::uint64_t sessions = kept.stats().sessionsCreated;
  // The first picture's own format description may replace the configured one.
  REQUIRE(recoveryPoints ? sessions > starts.size() : sessions <= 2);
  if (recoveryPoints) return;
  wam::macos::VideoToolboxDecoderTestAccess::ageSession(kept, 11'000'000'000);
  static_cast<void>(decodeAfterFlush(kept, queue, ++generation, video, starts[1], 4));
  REQUIRE(kept.stats().sessionsCreated == sessions + 1);
  kept.suspendForPreview(++generation);
  static_cast<void>(decodeAfterFlush(kept, queue, ++generation, video, starts[1], 4));
  REQUIRE(kept.stats().sessionsCreated == sessions + 2);
}

void testBFramePresentationOrderAndMetalImport(const DemuxedVideo &video,
                                               std::size_t keyIndex,
                                               bool requireHardware) {
  constexpr std::uint64_t generation = 40;
  const std::size_t packetCount = video.packets.size() - keyIndex;
  REQUIRE(packetCount >= 3);

  bool decodeOrderDiffersFromPresentationOrder = false;
  for (std::size_t index = keyIndex + 1; index < video.packets.size();
       ++index) {
    decodeOrderDiffersFromPresentationOrder |=
        earlier(video.packets[index].presentationTime,
                video.packets[index - 1].presentationTime);
  }
  REQUIRE_DETAIL(decodeOrderDiffersFromPresentationOrder,
                   "H.264 fixture must contain B-frame PTS reordering");

  wam::test::BoundedFrameQueue queue(packetCount + 1, generation);
  wam::macos::VideoToolboxDecoder decoder({packetCount + 1});
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);

  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    REQUIRE_DETAIL(
        submitPacket(decoder, video.packets[index], generation, &error) ==
            wam::macos::VideoDecodeSubmitResult::Accepted,
        error);
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);

  const wam::macos::VideoDecoderStats stats = decoder.stats();
  REQUIRE(stats.submittedFrames == packetCount);
  REQUIRE(stats.deliveredFrames == packetCount);
  REQUIRE(stats.droppedFrames == 0);
  REQUIRE(stats.outOfOrderDrops == 0);
  REQUIRE(stats.codecReorderFrames > 0);
  REQUIRE(stats.codecReorderFrames <= 8);
  REQUIRE(stats.requestedOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  REQUIRE(stats.actualOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);

  auto metalCache = wam::macos::MetalTextureCache::create(nullptr, &error);
  REQUIRE_DETAIL(metalCache != nullptr, error);

  std::vector<CMTime> outputTimes;
  outputTimes.reserve(packetCount);
  while (auto frame = queue.tryTake()) {
    REQUIRE(frame->isIOSurfaceBacked());
    REQUIRE(frame->pixelFormat() == stats.actualOutputPixelFormat);
    REQUIRE(CMTIME_IS_VALID(frame->timing().presentationTime));
    REQUIRE(CMTIME_IS_VALID(frame->timing().duration));
    if (!outputTimes.empty()) {
      REQUIRE(!earlier(frame->timing().presentationTime, outputTimes.back()));
    }
    outputTimes.push_back(frame->timing().presentationTime);

    auto metalFrame = metalCache->importFrame(*frame, &error);
    REQUIRE_DETAIL(metalFrame.has_value(), error);
    REQUIRE(metalFrame->planeCount() == 2);
    REQUIRE(metalFrame->nativeTexture(0) != nullptr);
    REQUIRE(metalFrame->nativeTexture(1) != nullptr);
  }
  REQUIRE(outputTimes.size() == packetCount);

  std::vector<CMTime> expectedTimes;
  expectedTimes.reserve(packetCount);
  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    expectedTimes.push_back(video.packets[index].presentationTime);
  }
  std::sort(expectedTimes.begin(), expectedTimes.end(),
            [](CMTime left, CMTime right) { return earlier(left, right); });
  for (std::size_t index = 0; index < expectedTimes.size(); ++index) {
    REQUIRE(CMTimeCompare(outputTimes[index], expectedTimes[index]) == 0);
  }
  REQUIRE(queue.reachedEndOfStream());
  decoder.close();
}

void testDecodedNV12OpenGLInterop(const DemuxedVideo &video,
                                  std::size_t keyIndex,
                                  bool requireHardware,
                                  CGLContextObj cglContext) {
  constexpr std::uint64_t generation = 45;
  const std::size_t packetCount = video.packets.size() - keyIndex;
  wam::test::BoundedFrameQueue queue(packetCount + 1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = packetCount + 1;
  options.outputInterop = wam::macos::VideoDecoderOutputInterop::OpenGL;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);
  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    REQUIRE_DETAIL(
        submitPacket(decoder, video.packets[index], generation, &error) ==
            wam::macos::VideoDecodeSubmitResult::Accepted,
        error);
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);

  const auto stats = decoder.stats();
  REQUIRE(stats.outputInterop ==
            wam::macos::VideoDecoderOutputInterop::OpenGL);
  REQUIRE(stats.requestedOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  REQUIRE(stats.actualOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  REQUIRE(stats.deliveredFrames == packetCount);
  REQUIRE(stats.droppedFrames == 0);
  if (requireHardware) {
    REQUIRE(stats.usingHardwareAcceleratedDecoder);
  }

  std::size_t importedFrames = 0;
  while (auto frame = queue.tryTake()) {
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::validateOutputSurface(
            frame->pixelBuffer(), stats.requestedOutputPixelFormat,
            wam::macos::VideoDecoderOutputInterop::OpenGL, &error),
        error);
    bindIOSurfacePlanesWithCGL(cglContext, frame->pixelBuffer());
    ++importedFrames;
  }
  REQUIRE(importedFrames == packetCount);
  REQUIRE(queue.reachedEndOfStream());
  REQUIRE(!decoder.takeLastError().has_value());
  std::cout << "NV12 VT-to-CGL decode passed ("
            << (stats.usingHardwareAcceleratedDecoder ? "hardware" : "software")
            << " VideoToolbox)\n";
  decoder.close();
}

void testDecodedP010OpenGLInterop(const DemuxedVideo &video,
                                  std::size_t keyIndex,
                                  bool requireHardware,
                                  CGLContextObj cglContext) {
  constexpr std::uint64_t generation = 46;
  const std::size_t packetCount = video.packets.size() - keyIndex;
  REQUIRE(packetCount > 0);
  wam::test::BoundedFrameQueue queue(packetCount + 1, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = packetCount + 1;
  options.outputInterop = wam::macos::VideoDecoderOutputInterop::OpenGL;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);
  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    REQUIRE_DETAIL(
        submitPacket(decoder, video.packets[index], generation, &error) ==
            wam::macos::VideoDecodeSubmitResult::Accepted,
        error);
  }
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);

  const auto stats = decoder.stats();
  REQUIRE(stats.outputInterop ==
            wam::macos::VideoDecoderOutputInterop::OpenGL);
  REQUIRE(stats.requestedOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
  REQUIRE(stats.actualOutputPixelFormat ==
            kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
  REQUIRE(stats.deliveredFrames == packetCount);
  REQUIRE(stats.droppedFrames == 0);
  if (requireHardware) {
    REQUIRE(stats.usingHardwareAcceleratedDecoder);
  }

  std::size_t importedFrames = 0;
  while (auto frame = queue.tryTake()) {
    REQUIRE_DETAIL(
        wam::macos::VideoToolboxDecoderTestAccess::validateOutputSurface(
            frame->pixelBuffer(), stats.requestedOutputPixelFormat,
            wam::macos::VideoDecoderOutputInterop::OpenGL, &error),
        error);
    bindIOSurfacePlanesWithCGL(cglContext, frame->pixelBuffer());
    ++importedFrames;
  }
  REQUIRE(importedFrames == packetCount);
  REQUIRE(queue.reachedEndOfStream());
  REQUIRE(!decoder.takeLastError().has_value());
  std::cout << "P010 VT-to-CGL decode passed ("
            << (stats.usingHardwareAcceleratedDecoder ? "hardware" : "software")
            << " VideoToolbox)\n";
  decoder.close();
}

void testSyntheticP010LayoutRejection(CGLContextObj cglContext) {
  CVPixelBufferRef p010 = createIOSurfacePixelBuffer(
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 128, 64,
      wam::macos::VideoDecoderOutputInterop::OpenGL);
  std::string error;
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::validateOutputSurface(
          p010, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
          wam::macos::VideoDecoderOutputInterop::OpenGL, &error),
      error);
  bindIOSurfacePlanesWithCGL(cglContext, p010);

  REQUIRE(!wam::macos::VideoToolboxDecoderTestAccess::validateOutputSurface(
      p010, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
      wam::macos::VideoDecoderOutputInterop::OpenGL, &error));
  REQUIRE(error.find("pixel format") != std::string::npos);
  CVPixelBufferRelease(p010);
}

void testSinkBackpressureIsRecoverable(const DemuxedVideo &video,
                                       std::size_t keyIndex,
                                       bool requireHardware) {
  constexpr std::uint64_t firstGeneration = 50;
  constexpr std::uint64_t secondGeneration = 51;
  wam::test::BoundedFrameQueue queue(1, firstGeneration);
  wam::macos::VideoToolboxDecoder decoder({video.packets.size() + 1});
  std::string error;
  REQUIRE_DETAIL(decoder.configure(streamConfiguration(video, firstGeneration,
                                                         requireHardware),
                                     queue, &error),
                   error);
  for (std::size_t index = keyIndex; index < video.packets.size(); ++index) {
    while (true) {
      const auto submitted = submitPacket(decoder, video.packets[index], firstGeneration, &error);
      if (submitted == wam::macos::VideoDecodeSubmitResult::Accepted) {
        break;
      }
      REQUIRE_DETAIL(
          submitted == wam::macos::VideoDecodeSubmitResult::Backpressure,
          error);
      (void)decoder.drainPresentation(firstGeneration, &error);
      if (auto frame = queue.tryTake()) {
      }
    }
  }
  REQUIRE(decoder.beginEndOfStream(firstGeneration, &error) !=
            wam::macos::VideoDecodeDrainProgress::Failed);
  while (decoder.drainEndOfStream(firstGeneration, &error) !=
         wam::macos::VideoDecodeDrainProgress::Done) {
    (void)queue.tryTake();
  }
  REQUIRE(decoder.stats().droppedFrames == 0);
  REQUIRE(!decoder.takeLastError().has_value());

  decoder.flush(secondGeneration);
  REQUIRE_DETAIL(
      submitPacket(decoder, video.packets[keyIndex], secondGeneration, &error) == wam::macos::VideoDecodeSubmitResult::Accepted,
      error);
  REQUIRE_DETAIL(drainToEndOfStream(decoder, secondGeneration, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  REQUIRE(queue.tryTake().has_value());
  REQUIRE(!decoder.takeLastError().has_value());
  decoder.close();
}

void testAdmissionBeforePayloadAccess(const DemuxedVideo &video,
                                      std::size_t keyIndex,
                                      bool requireHardware) {
  constexpr std::uint64_t generation = 6;
  wam::test::BoundedFrameQueue queue(2, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);

  // The test-only source build can reserve the decoder's one real admission
  // slot without depending on whether VideoToolbox invokes callbacks inline.
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::occupyInFlightCapacity(
          decoder, &error),
      error);
  REQUIRE(decoder.stats().inFlightFrames == 1);

  // PROT_NONE makes any payload read before the admission gate fail
  // deterministically.
  const long pageSize = sysconf(_SC_PAGESIZE);
  REQUIRE(pageSize > 0);
  void *inaccessibleBytes = mmap(nullptr, static_cast<std::size_t>(pageSize),
                                 PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(inaccessibleBytes != MAP_FAILED);
  {
    ScopedCMSampleBuffer guarded = makeGuardedCompressedSample(
        inaccessibleBytes, static_cast<std::size_t>(pageSize),
        packetFormat(video.packets[keyIndex]));
    REQUIRE(decoder.submitCMSampleBuffer(guarded.get(), generation,
                                           &error) ==
              wam::macos::VideoDecodeSubmitResult::Backpressure);
  }
  REQUIRE(munmap(inaccessibleBytes, static_cast<std::size_t>(pageSize)) == 0);
  REQUIRE(error.empty());
  REQUIRE(decoder.stats().inFlightFrames == 1);
  REQUIRE(decoder.stats().backpressuredSubmissions == 1);
  REQUIRE(!decoder.takeLastError().has_value());

  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::releaseInFlightCapacity(
          decoder, &error),
      error);
  REQUIRE(decoder.stats().inFlightFrames == 0);

  // Removing the synthetic reservation must leave the real decode lifecycle
  // usable; this catches a seam that accidentally poisons production state.
  REQUIRE_DETAIL(
      submitPacket(decoder, video.packets[keyIndex], generation, &error) ==
          wam::macos::VideoDecodeSubmitResult::Accepted,
      error);
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  REQUIRE(decoder.stats().submittedFrames == 1);
  REQUIRE(decoder.stats().inFlightFrames == 0);
  REQUIRE(queue.tryTake().has_value());
  decoder.close();
}

void testDirectCMSampleBufferSubmission(
    const char *path, const DemuxedVideo &video, bool requireHardware) {
  constexpr std::uint64_t generation = 51;
  ScopedCMSampleBuffer sample =
      copyFirstCompressedKeySample(path, video.codec);
  REQUIRE(sample);
  CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample.get());
  REQUIRE(block != nullptr);
  const std::size_t sampleBytes = CMBlockBufferGetDataLength(block);
  REQUIRE(sampleBytes != 0);

  wam::test::BoundedFrameQueue queue(4, generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  wam::macos::VideoToolboxDecoder decoder(options);
  std::string error;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        queue, &error),
      error);

  // The direct path must inspect only CoreMedia metadata before enforcing the
  // AU cap. A PROT_NONE block proves cap+1 rejection does not dereference,
  // flatten, or copy the media-controlled payload.
  constexpr std::size_t oversizedDirectBytes =
      wam::macos::native_video_limits::
          kMaximumCompressedVideoAccessUnitBytes +
      1ULL;
  void *inaccessibleDirectBytes =
      mmap(nullptr, oversizedDirectBytes, PROT_NONE,
           MAP_PRIVATE | MAP_ANON, -1, 0);
  REQUIRE(inaccessibleDirectBytes != MAP_FAILED);
  {
    ScopedCMSampleBuffer oversizedDirect = makeGuardedCompressedSample(
        inaccessibleDirectBytes, oversizedDirectBytes,
        CMSampleBufferGetFormatDescription(sample.get()));
    REQUIRE(decoder.submitCMSampleBuffer(oversizedDirect.get(), generation,
                                           &error) ==
              wam::macos::VideoDecodeSubmitResult::Rejected);
    REQUIRE(error.find("8 MiB") != std::string::npos);
    const auto oversizedStats = decoder.stats();
    REQUIRE(oversizedStats.submittedFrames == 0);
    REQUIRE(oversizedStats.directSampleBufferSubmissions == 0);
    REQUIRE(oversizedStats.directSampleBufferBytes == 0);
  }
  REQUIRE(munmap(inaccessibleDirectBytes, oversizedDirectBytes) == 0);

  // Generation rejection is metadata-only and cannot consume or retain this
  // caller-owned sample.
  REQUIRE(decoder.submitCMSampleBuffer(sample.get(), generation + 1,
                                         &error) ==
            wam::macos::VideoDecodeSubmitResult::Rejected);
  REQUIRE(error.find("stale generation") != std::string::npos);
  REQUIRE(decoder.stats().directSampleBufferSubmissions == 0);

  // A saturated decoder must return typed backpressure without accepting the
  // sample or accounting any copied/direct bytes. The same retained sample is
  // then safe to retry after capacity is released.
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::occupyInFlightCapacity(
          decoder, &error),
      error);
  REQUIRE(decoder.submitCMSampleBuffer(sample.get(), generation, &error) ==
            wam::macos::VideoDecodeSubmitResult::Backpressure);
  REQUIRE(error.empty());
  auto stats = decoder.stats();
  REQUIRE(stats.directSampleBufferSubmissions == 0);
  REQUIRE(stats.directSampleBufferBytes == 0);
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::releaseInFlightCapacity(
          decoder, &error),
      error);

  REQUIRE_DETAIL(
      decoder.submitCMSampleBuffer(sample.get(), generation, &error) ==
          wam::macos::VideoDecodeSubmitResult::Accepted,
      error);
  stats = decoder.stats();
  REQUIRE(stats.submittedFrames == 1);
  REQUIRE(stats.directSampleBufferSubmissions == 1);
  REQUIRE(stats.directSampleBufferBytes == sampleBytes);
  // VideoToolbox must own everything it needs after Accepted. Match the
  // AVAssetReader worker contract by releasing the caller's +1 immediately,
  // before asynchronous completion or end-of-stream draining.
  sample.reset();
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  REQUIRE(queue.tryTake().has_value());
  decoder.close();
}

class GatedSink final : public wam::macos::DecodedFrameSink {
public:
  explicit GatedSink(std::uint64_t generation) : queue_(4, generation) {}

  wam::macos::FrameEnqueueResult enqueue(wam::macos::FrameLease frame,
                                         std::string *error) override {
    return queue_.enqueue(std::move(frame), error);
  }

  void endOfStream(std::uint64_t generation) override {
    queue_.endOfStream(generation);
  }

  void flush(std::uint64_t nextGeneration) noexcept override {
    queue_.flush(nextGeneration);
  }

  std::optional<wam::macos::FrameLease> tryTake() { return queue_.tryTake(); }

private:
  wam::test::BoundedFrameQueue queue_;
};

class CallbackSchedulingProbe final {
public:
  explicit CallbackSchedulingProbe(std::atomic<bool> &submissionActive)
      : submissionActive_(submissionActive) {}

  [[nodiscard]] wam::macos::VideoDecoderProgressHandler
  handler() noexcept {
    return {&CallbackSchedulingProbe::notify, this};
  }

  bool waitForCalls(std::uint64_t minimum) {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5), [&] {
      return calls_ >= minimum;
    });
  }

  [[nodiscard]] bool overlappedSubmit() const noexcept {
    return overlappedSubmit_.load(std::memory_order_acquire);
  }

private:
  static void notify(void *context) noexcept {
    auto &probe = *static_cast<CallbackSchedulingProbe *>(context);
    if (probe.submissionActive_.load(std::memory_order_acquire)) {
      probe.overlappedSubmit_.store(true, std::memory_order_release);
    }
    {
      std::lock_guard lock(probe.mutex_);
      ++probe.calls_;
    }
    probe.condition_.notify_all();
  }

  std::atomic<bool> &submissionActive_;
  std::atomic<bool> overlappedSubmit_{false};
  std::mutex mutex_;
  std::condition_variable condition_;
  std::uint64_t calls_{0};
};

void testCallbackScheduling(const DemuxedVideo &video, std::size_t keyIndex,
                            bool requireHardware,
                            bool allowAsynchronousDecode) {
  constexpr std::uint64_t generation = 7;
  std::atomic<bool> submissionActive{false};
  CallbackSchedulingProbe callbackProbe(submissionActive);
  GatedSink sink(generation);
  wam::macos::VideoDecoderOptions options;
  options.maxInFlightFrames = 1;
  options.progressHandler = callbackProbe.handler();
  // Temporal processing is disabled in every build because it may retain a
  // frame indefinitely until EOS, defeating finite admission. This test only
  // varies whether the callback may run asynchronously.
  wam::macos::VideoToolboxDecoder decoder(options);
  wam::macos::VideoToolboxDecoderTestAccess::setAsynchronousDecompression(
      decoder, allowAsynchronousDecode);
  std::string configurationError;
  REQUIRE_DETAIL(
      decoder.configure(streamConfiguration(video, generation, requireHardware),
                        sink, &configurationError),
      configurationError);
  REQUIRE_DETAIL(
      wam::macos::VideoToolboxDecoderTestAccess::setPresentationReorderDepth(
          decoder, 0, &configurationError),
      configurationError);

  const std::size_t deliveryIndex = keyIndex + 1;
  REQUIRE(deliveryIndex < video.packets.size());

  struct SubmissionResults {
    wam::macos::VideoDecodeSubmitResult first{
        wam::macos::VideoDecodeSubmitResult::Rejected};
    wam::macos::VideoDecodeSubmitResult second{
        wam::macos::VideoDecodeSubmitResult::Rejected};
    std::string error;
  } results;

  std::thread submitter([&] {
    @autoreleasepool {
      auto trackedSubmit = [&](const OwnedPacket &packet) {
        submissionActive.store(true, std::memory_order_release);
        const auto result =
            submitPacket(decoder, packet, generation, &results.error);
        submissionActive.store(false, std::memory_order_release);
        return result;
      };

      results.first =
          trackedSubmit(video.packets[keyIndex]);
      if (results.first != wam::macos::VideoDecodeSubmitResult::Accepted) {
        return;
      }

      // With temporal processing disabled the first output callback cannot be
      // retained indefinitely. Waiting for it here makes the second accepted
      // packet the sole in-flight frame, regardless of decoder speed.
      const auto callbackDeadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (decoder.stats().inFlightFrames != 0 &&
             std::chrono::steady_clock::now() < callbackDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (decoder.stats().inFlightFrames != 0) {
        results.error = "first non-temporal callback did not complete";
        return;
      }
      if (decoder.drainPresentation(generation, &results.error) !=
          wam::macos::VideoDecodeDrainProgress::Progress) {
        if (results.error.empty()) {
          results.error = "first decoded frame was not presentable";
        }
        return;
      }
      results.second =
          trackedSubmit(video.packets[deliveryIndex]);
    }
  });

  const bool callbackArrived = callbackProbe.waitForCalls(1);
  submitter.join();
  REQUIRE_DETAIL(callbackArrived, "decoded-frame callback did not arrive");
  REQUIRE_DETAIL(
      results.first == wam::macos::VideoDecodeSubmitResult::Accepted,
      results.error);
  REQUIRE_DETAIL(
      results.second == wam::macos::VideoDecodeSubmitResult::Accepted,
      results.error);
  if (!allowAsynchronousDecode) {
    REQUIRE_DETAIL(
        callbackProbe.overlappedSubmit(),
        "synchronous VideoToolbox mode returned before its output callback");
  }
  REQUIRE(!decoder.takeLastError().has_value());

  std::string error;
  REQUIRE_DETAIL(drainToEndOfStream(decoder, generation, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  REQUIRE(decoder.stats().inFlightFrames == 0);
  auto frame = sink.tryTake();
  REQUIRE(frame.has_value());
  REQUIRE(frame->isIOSurfaceBacked());
  REQUIRE(frame->timing().generation == generation);
  decoder.close();
  decoder.close();
  REQUIRE(!decoder.stats().configured);
}

void testLifecycleAndGeneration(const DemuxedVideo &video, std::size_t keyIndex,
                                bool requireHardware) {
  constexpr std::uint64_t firstGeneration = 20;
  constexpr std::uint64_t secondGeneration = 21;
  wam::test::BoundedFrameQueue queue(8, firstGeneration);
  wam::macos::VideoToolboxDecoder decoder({4});
  std::string error;
  REQUIRE_DETAIL(decoder.configure(streamConfiguration(video, firstGeneration,
                                                         requireHardware),
                                     queue, &error),
                   error);
  REQUIRE(decoder.stats().configured);
  if (requireHardware) {
    REQUIRE(decoder.stats().usingHardwareAcceleratedDecoder);
  }
  REQUIRE_DETAIL(
      submitPacket(decoder, video.packets[keyIndex], firstGeneration, &error) == wam::macos::VideoDecodeSubmitResult::Accepted,
      error);
  REQUIRE_DETAIL(drainToEndOfStream(decoder, firstGeneration, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  auto firstFrame = queue.tryTake();
  REQUIRE(firstFrame.has_value());
  REQUIRE(firstFrame->isIOSurfaceBacked());
  REQUIRE(firstFrame->timing().generation == firstGeneration);

  decoder.flush(secondGeneration);
  REQUIRE(queue.generation() == secondGeneration);
  REQUIRE(decoder.stats().generation == secondGeneration);
  REQUIRE(decoder.stats().awaitingKeyFrame);
  REQUIRE(submitPacket(decoder, video.packets[keyIndex], firstGeneration, &error) ==
            wam::macos::VideoDecodeSubmitResult::Rejected);
  REQUIRE(error ==
            "compressed CoreMedia sample belongs to a stale generation");

  std::size_t nonKeyIndex = keyIndex + 1;
  while (nonKeyIndex < video.packets.size() &&
         video.packets[nonKeyIndex].keyFrame) {
    ++nonKeyIndex;
  }
  REQUIRE(nonKeyIndex < video.packets.size());
  REQUIRE(
      submitPacket(decoder, video.packets[nonKeyIndex], secondGeneration, &error) == wam::macos::VideoDecodeSubmitResult::Rejected);
  REQUIRE(error == "decoder requires a key frame after configure or flush");

  REQUIRE_DETAIL(
      submitPacket(decoder, video.packets[keyIndex], secondGeneration, &error) == wam::macos::VideoDecodeSubmitResult::Accepted,
      error);
  REQUIRE_DETAIL(drainToEndOfStream(decoder, secondGeneration, &error) ==
                       wam::macos::VideoDecodeDrainProgress::Done,
                   error);
  auto secondFrame = queue.tryTake();
  REQUIRE(secondFrame.has_value());
  REQUIRE(secondFrame->isIOSurfaceBacked());
  REQUIRE(secondFrame->timing().generation == secondGeneration);
  REQUIRE(decoder.stats().inFlightFrames == 0);
  REQUIRE(!decoder.takeLastError().has_value());

  decoder.close();
  REQUIRE(!decoder.stats().configured);
  REQUIRE(
      submitPacket(decoder, video.packets[keyIndex], secondGeneration, &error) == wam::macos::VideoDecodeSubmitResult::Rejected);
  REQUIRE(error == "VideoToolbox decoder is not configured");
}

void testHevcConfiguration(bool requireHardware) {
  constexpr std::uint64_t generation = 30;
  wam::test::BoundedFrameQueue queue(2, generation);
  wam::macos::VideoToolboxDecoder decoder({2});
  auto configuration = fixtureFreeStreamConfiguration(generation);
  configuration.preferHardwareDecode = true;
  configuration.requireHardwareDecode = requireHardware;
  std::string error;
  REQUIRE_DETAIL(decoder.configure(configuration, queue, &error), error);
  REQUIRE(decoder.stats().configured);
  REQUIRE(decoder.stats().codecReorderFrames <= 8);
  if (requireHardware) {
    REQUIRE(decoder.stats().usingHardwareAcceleratedDecoder);
  }
  decoder.close();
  REQUIRE(!decoder.stats().configured);
}

} // namespace

// A DISPLAY-LAYER session leaves its output pixel format UNPINNED -- see
// pinOutputPixelFormat in createSessionLocked -- so VideoToolbox returns the
// surface family the STREAM asks for rather than the one requestedPixelFormat()
// names. requestedPixelFormat() always names the VIDEO-RANGE fourcc, so a
// full-range stream (H.264 with video_full_range_flag = 1, i.e. ffmpeg's
// yuvj420p) returns a format the expectation never mentions.
//
// MEASURED on this platform against two real 1080x720 High-profile files: an unpinned session carrying the player's own
// IOSurface + Metal image attributes returns '&8f0'
// (Lossless_420YpCbCr8BiPlanarFullRange) for a full-range stream and '&8v0'
// (Lossless_420YpCbCr8BiPlanarVideoRange) for an otherwise identical
// video-range one. Admitting only the VideoRange family would drop EVERY
// decoded frame of a full-range file in the output callback, latch an async
// error, and fail the presentation drain closed part-way into playback --
// with zero frames ever submitted, while audio kept running.
//
// The range is not a property this route needs to predict: the display layer
// never samples the surface, it presents the buffer with the buffer's own
// attachments. Depth still is predicted, and stays exact below.
void testUnpinnedDisplayLayerAdmitsFullRangeDecodedSurfaces() {
  using wam::macos::VideoToolboxDecoderTestAccess;
  using wam::macos::VideoDecoderOutputInterop;
  const auto admits = [](OSType actual, OSType expected,
                         VideoDecoderOutputInterop interop) {
    return VideoToolboxDecoderTestAccess::admitsDecodedOutputPixelFormat(
        actual, expected, interop);
  };

  wam::macos::VideoStreamConfiguration configuration;
  configuration.codec = kCMVideoCodecType_AppleProRes4444;
  REQUIRE(VideoToolboxDecoderTestAccess::requestedOutputFormat(configuration) ==
            kCVPixelFormatType_30RGBLEPackedWideGamut);
  configuration.codec = kCMVideoCodecType_AppleProRes4444XQ;
  REQUIRE(VideoToolboxDecoderTestAccess::requestedOutputFormat(configuration) ==
            kCVPixelFormatType_30RGBLEPackedWideGamut);
  configuration.codec = kCMVideoCodecType_HEVC;
  configuration.codecConfiguration = std::as_bytes(std::span(kHevcMain422TenHvcC));
  REQUIRE(VideoToolboxDecoderTestAccess::requestedOutputFormat(configuration) ==
            kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange);
  for (const OSType format : {kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange,
                             kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange,
                             kCVPixelFormatType_30RGBLEPackedWideGamut}) {
    REQUIRE(admits(format, format, VideoDecoderOutputInterop::DisplayLayer));
    REQUIRE(!admits(format, format, VideoDecoderOutputInterop::OpenGL));
    REQUIRE(!admits(format, format, VideoDecoderOutputInterop::Metal));
  }
  REQUIRE(!admits(0x70343232U, kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange,
                    VideoDecoderOutputInterop::DisplayLayer));
  REQUIRE(admits(kCVPixelFormatType_422YpCbCr10BiPlanarFullRange,
                   kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange,
                   VideoDecoderOutputInterop::DisplayLayer));
  constexpr OSType videoRange8 =
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  constexpr OSType fullRange8 =
      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
  constexpr OSType losslessVideoRange8 =
      kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarVideoRange;
  constexpr OSType losslessFullRange8 =
      kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarFullRange;
  constexpr OSType videoRange10 =
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  constexpr OSType fullRange10 =
      kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;

  // The whole 8-bit family an unpinned display-layer session can return.
  REQUIRE(admits(videoRange8, videoRange8,
                   VideoDecoderOutputInterop::DisplayLayer));
  REQUIRE(admits(losslessVideoRange8, videoRange8,
                   VideoDecoderOutputInterop::DisplayLayer));
  REQUIRE(admits(fullRange8, videoRange8,
                   VideoDecoderOutputInterop::DisplayLayer));
  // The exact format measured on both specimen files.
  REQUIRE(admits(losslessFullRange8, videoRange8,
                   VideoDecoderOutputInterop::DisplayLayer));

  // Same rule at 10 bits: a 10-bit SDR stream also leaves the format unpinned.
  REQUIRE(admits(fullRange10, videoRange10,
                   VideoDecoderOutputInterop::DisplayLayer));

  // DEPTH stays exact. Widening the range must not widen the bit depth: the
  // surface budget and every sampler are sized from it.
  REQUIRE(!admits(videoRange10, videoRange8,
                    VideoDecoderOutputInterop::DisplayLayer));
  REQUIRE(!admits(fullRange10, videoRange8,
                    VideoDecoderOutputInterop::DisplayLayer));
  REQUIRE(!admits(videoRange8, videoRange10,
                    VideoDecoderOutputInterop::DisplayLayer));
  // And an unrelated format is still refused.
  REQUIRE(!admits(kCVPixelFormatType_32BGRA, videoRange8,
                    VideoDecoderOutputInterop::DisplayLayer));

  // Every other interop PINS the output format (pinOutputPixelFormat is true
  // whenever the interop is not DisplayLayer), so for those routes a format
  // that is not the requested one is a genuine contract violation and stays
  // refused -- including the range sibling.
  REQUIRE(admits(videoRange8, videoRange8,
                   VideoDecoderOutputInterop::OpenGL));
  REQUIRE(!admits(fullRange8, videoRange8,
                    VideoDecoderOutputInterop::OpenGL));
  REQUIRE(!admits(losslessFullRange8, videoRange8,
                    VideoDecoderOutputInterop::OpenGL));
  REQUIRE(!admits(losslessVideoRange8, videoRange8,
                    VideoDecoderOutputInterop::Metal));
}

int main(int argc, char **argv) {
  testSharedLimitBoundaries();
  testUnpinnedDisplayLayerAdmitsFullRangeDecodedSurfaces();
  testPersistentFrameRefConSlotLifecycle();
  testPersistentCallbackTailBlocksClose();
  testCoreFoundationAllocationFailuresFailClosed();
  testDecodedDimensionMismatchFailsBeforeSurfaceAdmission();
  testDecodedSdrColorAttachmentMatrix();
  testDecodedColorCallbackRejectsHdrBeforeLease();
  testCodecReorderDepthCarriesItsAuthority();
  testInferredReorderDepthIsClampedAndDeclaredIsRefused();
  if (argc == 2 && std::string_view(argv[1]) == "--progress-wake-only") {
    testEventDrivenDecoderProgressWake();
    testExactDecoderRetirement();
    std::cout << "VideoToolbox event-driven progress wakes passed\n";
    return EXIT_SUCCESS;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--limits-only") {
    testFixtureFreeProductionLimitAdmission();
    std::cout << "VideoToolbox shared compressed/configuration limits passed\n";
    return EXIT_SUCCESS;
  }
  if (argc == 2 &&
      std::string_view(argv[1]) == "--surface-budget-only") {
    testDecodedSurfaceBudgetTombstoneAndGenerationFlush();
    std::cout << "VideoToolbox decoded-surface budget handling passed\n";
    return EXIT_SUCCESS;
  }
  if (argc == 2 &&
      std::string_view(argv[1]) == "--progressive-drain-only") {
    testOwnerProgressiveDeliveryRetainsBackpressureIdentity();
    testOwnerProgressiveCallbacksStraddleEndOfStream();
    testOwnerProgressiveTailFlushInvalidatesRetainedFrame();
    testOwnerProgressiveZeroFrameEndOfStream();
    std::cout << "VideoToolbox owner-progressive delivery passed\n";
    return EXIT_SUCCESS;
  }
  if (argc == 4 && std::string_view(argv[1]) == "--seek") {
    const DemuxedVideo sought =
        readCompressedVideo(argv[2], kCMVideoCodecType_H264, 100, 120);
    testNeverShownPicturesDeliverNothing(sought, firstKeyFrame(sought));
    testFlushKeepsTheSession(argv[2], false);
    testFlushKeepsTheSession(argv[3], true);
    std::cout << "VideoToolbox decoding up to a seek target passed\n";
    return EXIT_SUCCESS;
  }
  const TestInputs inputs = parseTestInputs(argc, argv);
  DemuxedVideo video =
      readCompressedVideo(inputs.h264Path, kCMVideoCodecType_H264, 3, 4);
  const std::size_t keyIndex = firstKeyFrame(video);
  REQUIRE(keyIndex < video.packets.size());
  DemuxedVideo main10Video;
  std::size_t main10KeyIndex = 0;
  const bool hasMain10Fixture = inputs.main10Path != nullptr;
  if (hasMain10Fixture) {
    main10Video =
        readCompressedVideo(inputs.main10Path, kCMVideoCodecType_HEVC, 1, 2);
    main10KeyIndex = firstKeyFrame(main10Video);
    REQUIRE(main10KeyIndex < main10Video.packets.size());
  }

  if (inputs.requireHardware) {
    REQUIRE_DETAIL(VTIsHardwareDecodeSupported(kCMVideoCodecType_H264),
                     "this runner reports no hardware H.264 decoder");
    REQUIRE_DETAIL(VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC),
                     "this runner reports no hardware HEVC decoder");
  }
  if (inputs.callbackAllocationOnly) {
    testCallbackAllocationFailureFailsClosedAndRetiresInOrder();
    std::cout << "VideoToolbox callback allocation-failure handling passed\n";
    return EXIT_SUCCESS;
  }
  if (inputs.directSampleOnly) {
    testDirectCMSampleBufferSubmission(inputs.h264Path, video,
                                       inputs.requireHardware);
    std::cout << "VideoToolbox direct CMSampleBuffer submission passed\n";
    return EXIT_SUCCESS;
  }
  CGLInteropContext cglContext;
  std::cout << "Decoded-frame CGL import context: OpenGL 3.2 core, "
            << (cglContext.accelerated() ? "accelerated" : "non-accelerated")
            << ", "
            << (cglContext.usedCoreProfileFallback()
                    ? "available-core fallback"
                    : "accelerated preference")
            << '\n';
  testForcedCGLCoreProfileFallback();
  testFiniteAdmissionNeverEnablesTemporalProcessing();
  testDecodedSurfaceBudgetTombstoneAndGenerationFlush();
  testOwnerProgressiveDeliveryRetainsBackpressureIdentity();
  testOwnerProgressiveCallbacksStraddleEndOfStream();
  testOwnerProgressiveTailFlushInvalidatesRetainedFrame();
  testOwnerProgressiveZeroFrameEndOfStream();
  testConfigurationByteBound(video);
  testCodecParserAndDeclaredReorderBound(video);
  testAdmissionBeforePayloadAccess(video, keyIndex, inputs.requireHardware);
  testDirectCMSampleBufferSubmission(inputs.h264Path, video,
                                     inputs.requireHardware);
  testDefaultBoundMakesProgressBeforeEndOfStream(video, keyIndex,
                                                 inputs.requireHardware);
  testCallbackScheduling(video, keyIndex, inputs.requireHardware, true);
  testCallbackScheduling(video, keyIndex, inputs.requireHardware, false);
  testLifecycleAndGeneration(video, keyIndex, inputs.requireHardware);
  testInjectedCallbackOrderUsesDecodeSequence(video, inputs.requireHardware);
  testInjectedCompletionGapPreservesAdmissionAndMakesProgress(
      video, keyIndex, inputs.requireHardware);
  testCallbackAllocationFailureFailsClosedAndRetiresInOrder();
  testBFramePresentationOrderAndMetalImport(video, keyIndex,
                                            inputs.requireHardware);
  testDecodedNV12OpenGLInterop(video, keyIndex, inputs.requireHardware,
                               cglContext.get());
  if (hasMain10Fixture) {
    testDecodedP010OpenGLInterop(main10Video, main10KeyIndex,
                                 inputs.requireHardware, cglContext.get());
  } else {
    std::cout << "Real P010 VideoToolbox decode was not exercised: no Main 10 "
                 "HEVC fixture was supplied\n";
  }
  testSyntheticP010LayoutRejection(cglContext.get());
  testSinkBackpressureIsRecoverable(video, keyIndex, inputs.requireHardware);
  testHevcConfiguration(inputs.requireHardware);

  std::cout << "VideoToolbox H.264 B-frame ordering, zero-copy Metal/CGL "
               "NV12 and P010 import, HEVC configuration, bounded "
               "backpressure, flush, and shutdown passed\n";
  return EXIT_SUCCESS;
}
