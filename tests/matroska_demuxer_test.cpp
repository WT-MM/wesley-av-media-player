#include "media/matroska_demuxer.hpp"

#include "media/matroska_aac.hpp"
#include "media/matroska_ebml.hpp"
#include "media/native_media_source.hpp"
#include "media/video_codec_configuration.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif
#include <utility>
#include <variant>
#include <vector>

#include "support/expect.hpp"
#include "support/ebml_builder.hpp"

namespace {

using namespace wam::media::matroska;
using wam::media::ByteRange;
using wam::media::CancellationToken;
using wam::media::FrameRange;
using wam::media::SeekableByteReader;
using wam::media::MediaAudioGenerationWindow;
using wam::media::MediaCodec;
using wam::media::MediaCodecConfigurationKind;
using wam::media::MediaColorPrimaries;
using wam::media::MediaMatrixCoefficients;
using wam::media::MediaSampleKind;
using wam::media::MediaSeekMode;
using wam::media::MediaSourceLimits;
using wam::media::MediaSourceOpenOptions;
using wam::media::MediaTime;
using wam::media::MediaTrackKind;
using wam::media::MediaTransferFunction;
using wam::media::MediaVideoSampleFormat;
using wam::media::MediaRefusalClass;
using wam::media::MediaSourceOpenStatus;
using wam::media::mediaRefusalClassName;

static_assert(!std::is_copy_constructible_v<MatroskaCursor>);
static_assert(!std::is_copy_assignable_v<MatroskaCursor>);
static_assert(std::is_nothrow_move_constructible_v<MatroskaCursor>);
static_assert(std::is_nothrow_move_assignable_v<MatroskaCursor>);
static_assert(!std::is_copy_constructible_v<MatroskaPreparedAsset>);
static_assert(!std::is_copy_assignable_v<MatroskaPreparedAsset>);
static_assert(!std::is_default_constructible_v<MatroskaPreparedAsset>);
static_assert(kMaximumMatroskaEncodedBlockBytes ==
              kMaximumMatroskaClusterBytes);
// A compressed sample is pure metadata: exact ranges into the retained reader
// with no owned payload storage of any kind.
static_assert(std::is_trivially_copyable_v<MatroskaCompressedSample>);
static_assert(sizeof(MatroskaCompressedSample) <=
              (sizeof(FrameRange) + sizeof(std::uint16_t)) *
                      ParseOptions::kHardMaximumLaceFrames +
                  128U);


// ---------------------------------------------------------------------------
// Exact EBML byte builders. These mirror tests/matroska_ebml_test.cpp so both
// suites construct byte-identical structures from the same primitives.
// ---------------------------------------------------------------------------

constexpr std::uint32_t kSegmentId{0x18538067};
constexpr std::uint32_t kInfoId{0x1549A966};
constexpr std::uint32_t kTimestampScaleId{0x2AD7B1};
constexpr std::uint32_t kDurationId{0x4489};
constexpr std::uint32_t kTracksId{0x1654AE6B};
constexpr std::uint32_t kTrackEntryId{0xAE};
constexpr std::uint32_t kTrackNumberId{0xD7};
constexpr std::uint32_t kTrackUidId{0x73C5};
constexpr std::uint32_t kTrackTypeId{0x83};
constexpr std::uint32_t kFlagLacingId{0x9C};
constexpr std::uint32_t kDefaultDurationId{0x23E383};
constexpr std::uint32_t kCodecIdId{0x86};
constexpr std::uint32_t kCodecPrivateId{0x63A2};
constexpr std::uint32_t kLanguageId{0x22B59C};
constexpr std::uint32_t kCodecDelayId{0x56AA};
constexpr std::uint32_t kSeekPreRollId{0x56BB};
constexpr std::uint32_t kVideoId{0xE0};
constexpr std::uint32_t kFlagInterlacedId{0x9A};
constexpr std::uint32_t kPixelWidthId{0xB0};
constexpr std::uint32_t kPixelHeightId{0xBA};
constexpr std::uint32_t kDisplayWidthId{0x54B0};
constexpr std::uint32_t kDisplayHeightId{0x54BA};
constexpr std::uint32_t kDisplayUnitId{0x54B2};
constexpr std::uint32_t kColourId{0x55B0};
constexpr std::uint32_t kProjectionId{0x7670};
constexpr std::uint32_t kProjectionTypeId{0x7671};
constexpr std::uint32_t kProjectionPrivateId{0x7672};
constexpr std::uint32_t kProjectionPoseYawId{0x7673};
constexpr std::uint32_t kProjectionPosePitchId{0x7674};
constexpr std::uint32_t kProjectionPoseRollId{0x7675};
constexpr std::uint32_t kBlockAdditionMappingId{0x41E4};
constexpr std::uint32_t kBlockAddIdValueId{0x41F0};
constexpr std::uint32_t kBlockAddIdTypeId{0x41E7};
constexpr std::uint32_t kBlockAddIdExtraDataId{0x41ED};
constexpr std::uint32_t kMaxCllId{0x55BC};
constexpr std::uint32_t kMaxFallId{0x55BD};
constexpr std::uint32_t kMasteringMetadataId{0x55D0};
constexpr std::uint32_t kMatrixCoefficientsId{0x55B1};
constexpr std::uint32_t kTransferCharacteristicsId{0x55BA};
constexpr std::uint32_t kPrimariesId{0x55BB};
constexpr std::uint32_t kAudioId{0xE1};
constexpr std::uint32_t kSamplingFrequencyId{0xB5};
constexpr std::uint32_t kChannelsId{0x9F};
constexpr std::uint32_t kBitDepthId{0x6264};
constexpr std::uint32_t kClusterId{0x1F43B675};
constexpr std::uint32_t kClusterTimestampId{0xE7};
constexpr std::uint32_t kSimpleBlockId{0xA3};
constexpr std::uint32_t kBlockGroupId{0xA0};
constexpr std::uint32_t kBlockId{0xA1};
constexpr std::uint32_t kBlockDurationId{0x9B};
constexpr std::uint32_t kReferenceBlockId{0xFB};
constexpr std::uint32_t kCuesId{0x1C53BB6B};
constexpr std::uint32_t kCuePointId{0xBB};
constexpr std::uint32_t kCueTimeId{0xB3};
constexpr std::uint32_t kCueTrackPositionsId{0xB7};
constexpr std::uint32_t kCueTrackId{0xF7};
constexpr std::uint32_t kCueClusterPositionId{0xF1};
constexpr std::uint32_t kCueRelativePositionId{0xF0};
constexpr std::uint32_t kCueBlockNumberId{0x5378};
constexpr std::uint32_t kVoidId{0xEC};

void appendSignedVint(Bytes& bytes, std::int64_t value) {
  unsigned width = 1;
  while (width < 8) {
    const std::int64_t bound =
        (std::int64_t{1} << (7U * width - 1U)) - 1;
    if (value >= -bound && value <= bound) {
      break;
    }
    ++width;
  }
  const std::int64_t bias =
      (std::int64_t{1} << (7U * width - 1U)) - 1;
  appendVintOfWidth(bytes, static_cast<std::uint64_t>(value + bias), width);
}

// Encoder-produced High-profile avcC for the repository's deterministic
// 1280x720 H.264 sample. It is byte-identical to the record admitted by
// tests/video_codec_configuration_test.cpp.
constexpr std::array<std::uint8_t, 45> kSampleAvcC{
    0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x1a, 0x67, 0x64, 0x00, 0x1f,
    0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00,
    0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83, 0x19, 0x60, 0x01, 0x00,
    0x04, 0x68, 0xef, 0x8f, 0xcb, 0xfd, 0xf8, 0xf8, 0x00};

constexpr std::uint32_t kSampleAvcWidth{1280};
constexpr std::uint32_t kSampleAvcHeight{720};

// The 18-byte av1C and the leading bytes of the first (key) frame from
// test-media/codec-envelope. Both are byte-identical to the records admitted
// by tests/video_codec_configuration_test.cpp; the Matroska Block payload for
// VP9 is the elementary-stream frame verbatim, so the keyframe bytes below are
// exactly what the demuxer hands the bitstream parser.
constexpr std::array<std::uint8_t, 18> kSampleAv1C{
    0x81, 0x08, 0x0c, 0x00, 0x0a, 0x0c, 0x02, 0x00, 0x00,
    0x42, 0x95, 0x5d, 0xfe, 0x1b, 0x80, 0x5f, 0x00, 0x08};
constexpr std::array<std::uint8_t, 12> kSampleVp9Keyframe{
    0x82, 0x49, 0x83, 0x42, 0x00, 0x77, 0xf0, 0x43, 0x76, 0x06, 0x38, 0x24};
// A real 12-byte vpcC for the same stream: version 1, profile 0, level 4.1,
// 8-bit 4:2:0 co-located narrow range, unspecified colour.
constexpr std::array<std::uint8_t, 12> kSampleVpcC{
    0x01, 0x00, 0x00, 0x00, 0x00, 0x29, 0x82, 0x02, 0x02, 0x02, 0x00, 0x00};

// The first ten bytes of the first coded frame of an ffmpeg-encoded
// 1920x1080 VP8 WebM, a key frame: the three-byte
// frame tag, the 9d 01 2a start code, and the two 14-bit dimension fields.
constexpr std::array<std::uint8_t, 10> kSampleVp8Keyframe{
    0x10, 0xb1, 0x03, 0x9d, 0x01, 0x2a, 0x80, 0x07, 0x38, 0x04};

constexpr std::uint32_t kSampleCodecEnvelopeWidth{1920};
constexpr std::uint32_t kSampleCodecEnvelopeHeight{1080};

// Real ffmpeg CodecPrivate from a 1920x1080 MPEG-4 Part 2 Matroska file: the
// start-code-delimited VisualObjectSequence, VisualObject, VideoObject,
// VideoObjectLayer and user_data. The two records differ only where the
// verdict is decided -- the first is Simple Profile (video_object_type_
// indication 1, verid 1), the second Advanced Simple (17 and 5), which is what
// Xvid and DivX produce and what Apple's VideoToolbox decoder refuses.
constexpr std::array<std::uint8_t, 47> kSampleMpeg4SimpleProfile{
    0x00, 0x00, 0x01, 0xb0, 0x01, 0x00, 0x00, 0x01, 0xb5, 0x89, 0x13, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x20, 0x00, 0xc4, 0x8d, 0x88, 0x00,
    0xf5, 0x3c, 0x04, 0x87, 0x14, 0x43, 0x00, 0x00, 0x01, 0xb2, 0x4c, 0x61,
    0x76, 0x63, 0x36, 0x32, 0x2e, 0x32, 0x38, 0x2e, 0x31, 0x30, 0x32};

constexpr std::array<std::uint8_t, 48> kSampleMpeg4AdvancedSimple{
    0x00, 0x00, 0x01, 0xb0, 0xf1, 0x00, 0x00, 0x01, 0xb5, 0xa9, 0x13, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x20, 0x08, 0xd4, 0x8d, 0x08, 0x00,
    0xf5, 0x3c, 0x04, 0x87, 0x14, 0x10, 0x3f, 0x00, 0x00, 0x01, 0xb2, 0x4c,
    0x61, 0x76, 0x63, 0x36, 0x32, 0x2e, 0x32, 0x38, 0x2e, 0x31, 0x30, 0x32};

// Canonical two-byte AAC-LC AudioSpecificConfig: 48 kHz, stereo, 1024 samples.
constexpr std::array<std::uint8_t, 2> kAacStereo48Asc{0x11, 0x90};
// The same AudioSpecificConfig with channelConfiguration 6 (5.1) instead of 2:
// audioObjectType 2, samplingFrequencyIndex 3 (48 kHz), then 0110 rather than
// 0010. This is the trait a real WEB-DL movie carries, and the one the whole
// stereo output chain refuses at admission.
constexpr std::array<std::uint8_t, 2> kAac51_48Asc{0x11, 0xB0};
// channelConfiguration 7: the eight-channel FRONT-WIDE 3/4.1 arrangement,
// whose front-left/right-of-centre channels have no measured downmix
// coefficient. It is the AAC trait the cheap header-only pre-admission pass
// still refuses, now that 5.1 is admitted.
constexpr std::array<std::uint8_t, 2> kAac71FrontWide_48Asc{0x11, 0xB8};

// The canonical 19-byte OpusHead every ffmpeg mux writes: version 1, stereo,
// pre-skip 312, 48 kHz encoder input, unity gain, channel mapping family 0.
constexpr std::array<std::uint8_t, 19> kOpusHeadStereo312{
    0x4F, 0x70, 0x75, 0x73, 0x48, 0x65, 0x61, 0x64, 0x01, 0x02,
    0x38, 0x01, 0x80, 0xBB, 0x00, 0x00, 0x00, 0x00, 0x00};

constexpr std::uint32_t kAudioSampleRate{48'000};
constexpr std::uint64_t kTimestampScaleNanoseconds{1'000'000};
constexpr std::uint64_t kVideoDefaultDurationNanoseconds{40'000'000};

Bytes fromOctets(std::span<const std::uint8_t> octets) {
  Bytes result;
  result.reserve(octets.size());
  for (const std::uint8_t octet : octets) {
    result.push_back(static_cast<std::byte>(octet));
  }
  return result;
}

// A Matroska A_VORBIS CodecPrivate: a packet-count byte, Xiph-lacing lengths
// for the identification and comment headers, then the three payloads. Stereo
// at kAudioSampleRate, with the packed block-size byte left to the caller so a
// test can vary that one field and nothing else.
Bytes vorbisCodecPrivate(std::uint8_t packedBlockSizes) {
  Bytes identification(30U, std::byte{0});
  identification[0] = std::byte{0x01};
  const char *magic = "vorbis";
  for (std::size_t index = 0; index < 6U; ++index) {
    identification[index + 1U] =
        static_cast<std::byte>(static_cast<std::uint8_t>(magic[index]));
  }
  identification[11] = std::byte{0x02};
  for (std::size_t index = 0; index < 4U; ++index) {
    identification[12U + index] =
        static_cast<std::byte>((kAudioSampleRate >> (8U * index)) & 0xFFU);
  }
  identification[28] = static_cast<std::byte>(packedBlockSizes);
  identification[29] = std::byte{0x01};

  const auto namedHeader = [magic](std::uint8_t type, std::size_t size) {
    Bytes header(size, std::byte{0x5A});
    header[0] = static_cast<std::byte>(type);
    for (std::size_t index = 0; index < 6U; ++index) {
      header[index + 1U] =
          static_cast<std::byte>(static_cast<std::uint8_t>(magic[index]));
    }
    return header;
  };
  const Bytes comment = namedHeader(3U, 16U);
  const Bytes setup = namedHeader(5U, 64U);

  Bytes blob;
  blob.push_back(std::byte{0x02});
  blob.push_back(static_cast<std::byte>(identification.size()));
  blob.push_back(static_cast<std::byte>(comment.size()));
  blob.insert(blob.end(), identification.begin(), identification.end());
  blob.insert(blob.end(), comment.begin(), comment.end());
  blob.insert(blob.end(), setup.begin(), setup.end());
  return blob;
}

// ---------------------------------------------------------------------------
// Block, Cluster, and document assembly with exact retained byte facts.
// ---------------------------------------------------------------------------

std::uint8_t lacingFlagBits(Lacing lacing) {
  switch (lacing) {
  case Lacing::None:
    return 0x00U;
  case Lacing::Xiph:
    return 0x02U;
  case Lacing::Fixed:
    return 0x04U;
  case Lacing::Ebml:
    return 0x06U;
  }
  return 0x00U;
}

struct FramePayload {
  Bytes bytes;
  std::vector<ByteRange> frames;
};

// Frame bytes are a deterministic rolling counter so any offset error in the
// demuxer changes the copied bytes instead of silently matching.
FramePayload buildFramePayload(Lacing lacing,
                               std::span<const std::size_t> sizes,
                               std::uint8_t& fill) {
  FramePayload result;
  const auto count = static_cast<std::uint8_t>(sizes.size() - 1U);
  switch (lacing) {
  case Lacing::None:
    break;
  case Lacing::Xiph: {
    result.bytes.push_back(static_cast<std::byte>(count));
    for (std::size_t index = 0; index + 1U < sizes.size(); ++index) {
      std::size_t remaining = sizes[index];
      while (remaining >= 255U) {
        result.bytes.push_back(std::byte{0xFF});
        remaining -= 255U;
      }
      result.bytes.push_back(static_cast<std::byte>(remaining));
    }
    break;
  }
  case Lacing::Fixed:
    result.bytes.push_back(static_cast<std::byte>(count));
    break;
  case Lacing::Ebml: {
    result.bytes.push_back(static_cast<std::byte>(count));
    appendSize(result.bytes, sizes.front());
    for (std::size_t index = 1; index + 1U < sizes.size(); ++index) {
      appendSignedVint(result.bytes,
                       static_cast<std::int64_t>(sizes[index]) -
                           static_cast<std::int64_t>(sizes[index - 1U]));
    }
    break;
  }
  }
  for (const std::size_t size : sizes) {
    const std::size_t offset = result.bytes.size();
    for (std::size_t index = 0; index < size; ++index) {
      result.bytes.push_back(static_cast<std::byte>(fill));
      fill = static_cast<std::uint8_t>(fill + 1U);
    }
    result.frames.push_back(
        ByteRange{static_cast<std::uint64_t>(offset),
                  static_cast<std::uint64_t>(size)});
  }
  return result;
}

Bytes blockBody(std::uint8_t flags, const Bytes& laceAndFrames,
                std::int16_t timestamp, std::uint64_t trackNumber) {
  Bytes payload{
      static_cast<std::byte>(0x80U | trackNumber),
      static_cast<std::byte>(
          (static_cast<std::uint16_t>(timestamp) >> 8U) & 0xFFU),
      static_cast<std::byte>(static_cast<std::uint16_t>(timestamp) & 0xFFU),
      static_cast<std::byte>(flags)};
  append(payload, laceAndFrames);
  return payload;
}

struct BuiltBlock {
  Bytes bytes;
  // Offsets are relative to bytes[0] until the fixture makes them absolute.
  std::vector<ByteRange> frames;
  std::uint64_t containerOffset{0};
  std::int64_t tick{0};
  std::uint64_t firstOrdinal{0};
  std::uint16_t frameCount{0};
  bool keyFrame{false};
  bool video{true};
  bool subtitle{false};
  bool invisible{false};
  bool discardable{false};
  std::optional<std::uint64_t> durationTicks;
};

BuiltBlock buildSimpleBlock(std::uint64_t track, std::int64_t tick,
                            std::int16_t relative, bool keyFrame,
                            bool invisible, bool discardable, Lacing lacing,
                            std::span<const std::size_t> sizes,
                            std::uint8_t& fill) {
  FramePayload payload = buildFramePayload(lacing, sizes, fill);
  const auto flags = static_cast<std::uint8_t>(
      (keyFrame ? 0x80U : 0U) | (invisible ? 0x08U : 0U) |
      lacingFlagBits(lacing) | (discardable ? 0x01U : 0U));
  const Bytes body = blockBody(flags, payload.bytes, relative, track);
  BuiltBlock block;
  block.bytes = element(kSimpleBlockId, body);
  const auto base =
      static_cast<std::uint64_t>(block.bytes.size() - body.size()) + 4U;
  for (const ByteRange frame : payload.frames) {
    block.frames.push_back(ByteRange{base + frame.offset, frame.size});
  }
  block.tick = tick;
  block.keyFrame = keyFrame;
  block.invisible = invisible;
  block.discardable = discardable;
  block.frameCount = static_cast<std::uint16_t>(sizes.size());
  return block;
}

BuiltBlock buildBlockGroup(std::uint64_t track, std::int64_t tick,
                           std::int16_t relative,
                           std::span<const std::int64_t> references,
                           std::optional<std::uint64_t> durationTicks,
                           bool invisible, Lacing lacing,
                           std::span<const std::size_t> sizes,
                           std::uint8_t& fill) {
  FramePayload payload = buildFramePayload(lacing, sizes, fill);
  const auto flags = static_cast<std::uint8_t>(
      (invisible ? 0x08U : 0U) | lacingFlagBits(lacing));
  const Bytes body = blockBody(flags, payload.bytes, relative, track);
  const Bytes blockElement = element(kBlockId, body);
  Bytes groupPayload;
  for (const std::int64_t reference : references) {
    append(groupPayload, signedElement(kReferenceBlockId, reference, 2));
  }
  if (durationTicks) {
    append(groupPayload, uintElement(kBlockDurationId, *durationTicks));
  }
  const auto blockOffset = static_cast<std::uint64_t>(groupPayload.size());
  append(groupPayload, blockElement);
  BuiltBlock block;
  block.bytes = element(kBlockGroupId, groupPayload);
  const auto groupPrefix =
      static_cast<std::uint64_t>(block.bytes.size() - groupPayload.size());
  const auto base = groupPrefix + blockOffset +
                    static_cast<std::uint64_t>(blockElement.size() -
                                               body.size()) +
                    4U;
  for (const ByteRange frame : payload.frames) {
    block.frames.push_back(ByteRange{base + frame.offset, frame.size});
  }
  block.tick = tick;
  block.keyFrame = references.empty();
  block.invisible = invisible;
  block.frameCount = static_cast<std::uint16_t>(sizes.size());
  block.durationTicks = durationTicks;
  return block;
}

struct BuiltCluster {
  Bytes bytes;
  std::uint64_t timestamp{0};
  std::uint64_t dataOffset{0};
  std::vector<BuiltBlock> blocks;
};

BuiltCluster buildCluster(std::uint64_t timestamp,
                          std::vector<BuiltBlock> blocks,
                          std::size_t voidPaddingBytes = 0) {
  Bytes payload = uintElement(kClusterTimestampId, timestamp);
  if (voidPaddingBytes != 0) {
    append(payload, element(kVoidId, Bytes(voidPaddingBytes, std::byte{0})));
  }
  for (BuiltBlock& block : blocks) {
    const auto at = static_cast<std::uint64_t>(payload.size());
    block.containerOffset = at;
    for (ByteRange& frame : block.frames) {
      frame.offset += at;
    }
    append(payload, block.bytes);
  }
  BuiltCluster cluster;
  cluster.bytes = element(kClusterId, payload);
  cluster.dataOffset =
      static_cast<std::uint64_t>(cluster.bytes.size() - payload.size());
  cluster.timestamp = timestamp;
  for (BuiltBlock& block : blocks) {
    block.containerOffset += cluster.dataOffset;
    for (ByteRange& frame : block.frames) {
      frame.offset += cluster.dataOffset;
    }
  }
  cluster.blocks = std::move(blocks);
  return cluster;
}

struct BlockFacts {
  std::uint64_t containerOffset{0};
  std::uint32_t clusterIndex{0};
  std::int64_t tick{0};
  std::uint64_t firstOrdinal{0};
  std::uint16_t frameCount{0};
  bool keyFrame{false};
  bool invisible{false};
  bool discardable{false};
  std::optional<std::uint64_t> durationTicks;
  std::vector<ByteRange> frames;
};

enum class CueVariant : std::uint8_t {
  Canonical,
  Absent,
  NonZeroFirst,
  Unsorted,
  DuplicateTime,
  NoRelativePosition,
  BlockNumberTwo,
  NonKeyFrameTarget,
  OutsideCluster,
  AudioTrackOnly,
};

struct FixtureSpec {
  std::uint64_t audioFirstOrdinal{0};
  std::optional<std::uint64_t> audioOmitOrdinal;
  std::vector<std::uint64_t> clusterTimestamps{0, 500, 1000};
  double durationTicks{1500.0};
  bool includeVideoTrack{true};
  bool includeAudioTrack{true};
  bool includeSubtitleTrack{true};
  std::string videoCodecId{"V_MPEG4/ISO/AVC"};
  std::string audioCodecId{"A_AAC"};
  // WebM is Matroska with a smaller codec set. Writing "webm" here is what
  // exercises the DocType-scoped audio allow-list.
  std::string docType{"matroska"};
  Bytes videoCodecPrivate{fromOctets(kSampleAvcC)};
  // WebM muxers routinely write no CodecPrivate at all for VP9, so the
  // element has to be omittable, not merely empty.
  bool includeVideoCodecPrivate{true};
  // When set, replaces the frame payload of every video random access point.
  // VP9 admission proves its facts from the first keyframe's bitstream, so
  // that keyframe has to carry a real VP9 uncompressed header.
  Bytes videoKeyframePayload;
  Bytes audioCodecPrivate{fromOctets(kAacStereo48Asc)};
  std::optional<std::uint64_t> videoInterlaced;
  std::optional<std::uint64_t> videoCodecDelayNanoseconds;
  std::uint64_t videoPixelWidth{kSampleAvcWidth};
  std::uint64_t videoPixelHeight{kSampleAvcHeight};
  // Video > DisplayWidth / DisplayHeight / DisplayUnit, each written only when
  // set so the "element absent entirely" shape stays reachable -- it is the
  // common one, and it is a different case from "present and equal to the
  // pixel size" for the admission rule these exercise.
  std::optional<std::uint64_t> videoDisplayWidth;
  std::optional<std::uint64_t> videoDisplayHeight;
  std::optional<std::uint64_t> videoDisplayUnit;
  // Video > Colour. The triple is (MatrixCoefficients, TransferCharacteristics,
  // Primaries) as ISO/IEC 23091-2 code points; the default is the BT.709
  // triple every prior fixture wrote inline. std::nullopt omits the Colour
  // element entirely, which is the shape a muxer that writes no colour uses.
  std::optional<std::array<std::uint64_t, 3>> videoColour{
      std::array<std::uint64_t, 3>{1, 1, 1}};
  std::optional<std::uint64_t> videoRange;
  bool videoMasteringMetadata{false};
  std::optional<std::uint64_t> videoMaxCll;
  std::optional<std::uint64_t> videoMaxFall;
  // The Projection element ffmpeg writes from an MP4 display matrix: type 0
  // and a single ProjectionPoseRoll. Yaw/pitch/private reach the other shapes.
  struct Projection {
    std::uint64_t type{0};
    float yaw{0.0F};
    float pitch{0.0F};
    float roll{0.0F};
    bool privateData{false};
  };
  std::optional<Projection> videoProjection;
  // One BlockAdditionMapping on the video track: BlockAddIDType and the
  // BlockAddIDExtraData payload, plus an optional BlockAddIDValue.
  struct BlockAdditionMapping {
    std::uint64_t type{0};
    Bytes extraData;
    std::optional<std::uint64_t> value;
  };
  std::optional<BlockAdditionMapping> videoBlockAdditionMapping;
  double audioSamplingFrequency{static_cast<double>(kAudioSampleRate)};
  std::uint64_t audioChannels{2};
  std::optional<std::uint64_t> audioBitDepth;
  std::optional<std::uint64_t> audioCodecDelayNanoseconds;
  std::optional<std::uint64_t> audioSeekPreRollNanoseconds;
  std::uint64_t videoTrackNumber{1};
  std::uint64_t audioTrackNumber{2};
  std::uint64_t audioTrackUid{0xAB22};
  std::size_t largeVideoFrameBytes{0};
  // Real muxers reserve Void padding at Segment and Cluster level; a nonzero
  // value writes one Void before every Cluster and one after every Timestamp.
  std::size_t voidPaddingBytes{0};
  CueVariant cues{CueVariant::Canonical};
  bool videoDefaultDuration{true};
  // The GStreamer VFR shape: bare SimpleBlocks with no BlockDuration, at
  // NON-UNIFORM spacing, on a track with no DefaultDuration. matroskamux
  // writes exactly this for a variable-frame-rate capture. Set this together
  // with videoDefaultDuration=false to reach the both-absent path.
  bool videoVariableFrameRate{false};
  // The subtitle-cue-heavy shape, which is what a real subtitled movie is:
  // N SimpleBlocks for the subtitle track placed at the TAIL of every Cluster,
  // and (with subtitleCues) one CuePoint naming each of them. Their
  // CueRelativePosition therefore points at the far end of the Block chain,
  // which is exactly what made proving them the dominant cost of preparation
  // on the 2.2 GB file this was measured against.
  std::size_t subtitleBlocksPerCluster{0};
  bool subtitleCues{false};
  // Each of those CuePoints this many times over: a long film with many tracks.
  std::size_t subtitleCueCopies{1};
  // Explicit audio Blocks (tick, one unlaced frame each) in place of the
  // AAC-sized grid, for codecs whose packets have a shape of their own.
  std::vector<std::pair<std::int64_t, Bytes>> audioBlocks;
  std::optional<double> audioOutputSamplingFrequency;
  // Raw TrackEntry elements appended after the ones above.
  Bytes extraTrackEntries;
};

// subtitleTrackEntry() writes this number; the cue shape above has to agree.
constexpr std::uint64_t kSubtitleTrackNumber{3};

struct Fixture {
  Bytes bytes;
  std::uint64_t segmentDataOffset{0};
  std::vector<std::uint64_t> clusterEncodedOffsets;
  std::vector<std::uint64_t> clusterDataOffsets;
  std::vector<std::uint64_t> clusterTimestamps;
  std::vector<BlockFacts> videoBlocks;
  std::vector<BlockFacts> audioBlocks;
  std::vector<std::uint64_t> cueTicks;

  [[nodiscard]] const BlockFacts* videoBlockAt(std::uint64_t offset) const {
    for (const BlockFacts& block : videoBlocks) {
      if (block.containerOffset == offset) {
        return &block;
      }
    }
    return nullptr;
  }
};

Bytes videoTrackEntry(const FixtureSpec& spec) {
  Bytes videoPayload;
  if (spec.videoInterlaced) {
    append(videoPayload, uintElement(kFlagInterlacedId, *spec.videoInterlaced));
  }
  append(videoPayload, uintElement(kPixelWidthId, spec.videoPixelWidth));
  append(videoPayload, uintElement(kPixelHeightId, spec.videoPixelHeight));
  if (spec.videoDisplayWidth) {
    append(videoPayload, uintElement(kDisplayWidthId, *spec.videoDisplayWidth));
  }
  if (spec.videoDisplayHeight) {
    append(videoPayload,
           uintElement(kDisplayHeightId, *spec.videoDisplayHeight));
  }
  if (spec.videoDisplayUnit) {
    append(videoPayload, uintElement(kDisplayUnitId, *spec.videoDisplayUnit));
  }
  if (spec.videoColour || spec.videoMasteringMetadata || spec.videoMaxCll ||
      spec.videoMaxFall || spec.videoRange) {
    Bytes colourPayload;
    if (spec.videoRange) append(colourPayload, uintElement(0x55B9, *spec.videoRange));
    if (spec.videoColour) {
      append(colourPayload,
             uintElement(kMatrixCoefficientsId, (*spec.videoColour)[0]));
      append(colourPayload,
             uintElement(kTransferCharacteristicsId, (*spec.videoColour)[1]));
      append(colourPayload, uintElement(kPrimariesId, (*spec.videoColour)[2]));
    }
    if (spec.videoMaxCll) {
      append(colourPayload, uintElement(kMaxCllId, *spec.videoMaxCll));
    }
    if (spec.videoMaxFall) {
      append(colourPayload, uintElement(kMaxFallId, *spec.videoMaxFall));
    }
    if (spec.videoMasteringMetadata) {
      // Presence is the whole fact the demuxer models, so an EMPTY
      // MasteringMetadata master is the exact shape under test. ffmpeg does
      // not write this element at all on a `-c copy` remux (measured), so a
      // synthetic fixture is the only way to reach this path.
      append(colourPayload, element(kMasteringMetadataId, Bytes{}));
    }
    append(videoPayload, element(kColourId, colourPayload));
  }
  if (spec.videoProjection) {
    Bytes projectionPayload;
    if (spec.videoProjection->type != 0) {
      append(projectionPayload,
             uintElement(kProjectionTypeId, spec.videoProjection->type));
    }
    if (spec.videoProjection->privateData) {
      append(projectionPayload,
             element(kProjectionPrivateId, Bytes{std::byte{0}}));
    }
    if (spec.videoProjection->yaw != 0.0F) {
      append(projectionPayload,
             floatElement(kProjectionPoseYawId, spec.videoProjection->yaw));
    }
    if (spec.videoProjection->pitch != 0.0F) {
      append(projectionPayload,
             floatElement(kProjectionPosePitchId, spec.videoProjection->pitch));
    }
    append(projectionPayload,
           floatElement(kProjectionPoseRollId, spec.videoProjection->roll));
    append(videoPayload, element(kProjectionId, projectionPayload));
  }

  Bytes payload;
  append(payload, uintElement(kTrackNumberId, spec.videoTrackNumber));
  append(payload, uintElement(kTrackUidId, 0xAB11));
  append(payload, uintElement(kTrackTypeId, 1));
  append(payload, uintElement(kFlagLacingId, 0));
  if (spec.videoBlockAdditionMapping) {
    Bytes mappingPayload;
    if (spec.videoBlockAdditionMapping->value) {
      append(mappingPayload,
             uintElement(kBlockAddIdValueId,
                         *spec.videoBlockAdditionMapping->value));
    }
    append(mappingPayload,
           uintElement(kBlockAddIdTypeId, spec.videoBlockAdditionMapping->type));
    append(mappingPayload, element(kBlockAddIdExtraDataId,
                                   spec.videoBlockAdditionMapping->extraData));
    append(payload, element(kBlockAdditionMappingId, mappingPayload));
  }
  if (spec.videoDefaultDuration) {
    append(payload, uintElement(kDefaultDurationId,
                                kVideoDefaultDurationNanoseconds));
  }
  if (spec.videoCodecDelayNanoseconds) {
    append(payload,
           uintElement(kCodecDelayId, *spec.videoCodecDelayNanoseconds));
  }
  append(payload, asciiElement(kCodecIdId, spec.videoCodecId));
  append(payload, asciiElement(kLanguageId, "und"));
  if (spec.includeVideoCodecPrivate) {
    append(payload, element(kCodecPrivateId, spec.videoCodecPrivate));
  }
  append(payload, element(kVideoId, videoPayload));
  return element(kTrackEntryId, payload);
}

Bytes audioTrackEntry(const FixtureSpec& spec) {
  Bytes audioPayload;
  append(audioPayload,
         doubleElement(kSamplingFrequencyId, spec.audioSamplingFrequency));
  append(audioPayload, uintElement(kChannelsId, spec.audioChannels));
  if (spec.audioOutputSamplingFrequency) {
    append(audioPayload,
           doubleElement(0x78B5, *spec.audioOutputSamplingFrequency));
  }
  if (spec.audioBitDepth) {
    append(audioPayload, uintElement(kBitDepthId, *spec.audioBitDepth));
  }

  Bytes payload;
  append(payload, uintElement(kTrackNumberId, spec.audioTrackNumber));
  append(payload, uintElement(kTrackUidId, spec.audioTrackUid));
  append(payload, uintElement(kTrackTypeId, 2));
  append(payload, asciiElement(kCodecIdId, spec.audioCodecId));
  append(payload, asciiElement(kLanguageId, "eng"));
  if (spec.audioCodecDelayNanoseconds) {
    append(payload,
           uintElement(kCodecDelayId, *spec.audioCodecDelayNanoseconds));
  }
  if (spec.audioSeekPreRollNanoseconds) {
    append(payload,
           uintElement(kSeekPreRollId, *spec.audioSeekPreRollNanoseconds));
  }
  // Empty means absent: AC-3, E-AC-3 and MP3 tracks carry no CodecPrivate.
  if (!spec.audioCodecPrivate.empty()) {
    append(payload, element(kCodecPrivateId, spec.audioCodecPrivate));
  }
  append(payload, element(kAudioId, audioPayload));
  return element(kTrackEntryId, payload);
}

Bytes subtitleTrackEntry() {
  Bytes payload;
  append(payload, uintElement(kTrackNumberId, kSubtitleTrackNumber));
  append(payload, uintElement(kTrackUidId, 0xAB33));
  append(payload, uintElement(kTrackTypeId, 0x11));
  append(payload, asciiElement(kCodecIdId, "S_TEXT/UTF8"));
  append(payload, asciiElement(kLanguageId, "fra"));
  return element(kTrackEntryId, payload);
}

struct CuePointSpec {
  std::uint64_t time{0};
  std::uint64_t track{1};
  std::uint64_t clusterPosition{0};
  std::optional<std::uint64_t> relativePosition;
  std::optional<std::uint64_t> blockNumber;
};

Bytes cuesElement(std::span<const CuePointSpec> points) {
  Bytes payload;
  for (const CuePointSpec& point : points) {
    Bytes positions;
    append(positions, uintElement(kCueTrackId, point.track));
    append(positions,
           uintElement(kCueClusterPositionId, point.clusterPosition));
    if (point.relativePosition) {
      append(positions,
             uintElement(kCueRelativePositionId, *point.relativePosition));
    }
    if (point.blockNumber) {
      append(positions, uintElement(kCueBlockNumberId, *point.blockNumber));
    }
    Bytes cuePoint = uintElement(kCueTimeId, point.time);
    append(cuePoint, element(kCueTrackPositionsId, positions));
    append(payload, element(kCuePointId, cuePoint));
  }
  return element(kCuesId, payload);
}

// Video pattern per Cluster: one SimpleBlock random access point, two
// BlockGroups (one reference-only, one B-frame with an explicit VFR
// BlockDuration), and two non-key SimpleBlocks carrying the invisible and
// discardable flags.
struct VideoBlockPlan {
  std::int64_t relative{0};
  bool simple{true};
  bool keyFrame{false};
  bool invisible{false};
  bool discardable{false};
  std::size_t frameBytes{6};
  std::vector<std::int64_t> references;
  std::optional<std::uint64_t> durationTicks;
};

std::vector<VideoBlockPlan> videoBlockPlans(const FixtureSpec& spec) {
  std::vector<VideoBlockPlan> plans;
  if (spec.videoVariableFrameRate) {
    // Deliberately non-uniform gaps -- 33, 67, 33, 67 ticks -- so a lookahead
    // that silently used a single fixed stride would produce visibly wrong
    // durations rather than accidentally-right ones.
    plans.push_back({0, true, true, false, false, 6, {}, std::nullopt});
    plans.push_back({33, true, false, false, false, 7, {}, std::nullopt});
    plans.push_back({100, true, false, false, false, 8, {}, std::nullopt});
    plans.push_back({133, true, false, false, false, 5, {}, std::nullopt});
    plans.push_back({200, true, false, false, false, 4, {}, std::nullopt});
    return plans;
  }
  plans.push_back({0, true, true, false, false, 6, {}, std::nullopt});
  plans.push_back({40, false, false, false, false, 7, {-40}, std::nullopt});
  plans.push_back({80, false, false, false, false, 8, {-40, 40}, 60});
  plans.push_back({120, true, false, true, false,
                   spec.largeVideoFrameBytes != 0 ? spec.largeVideoFrameBytes
                                                  : 5,
                   {}, std::nullopt});
  plans.push_back({160, true, false, false, true, 4, {}, std::nullopt});
  return plans;
}

struct AudioBlockPlan {
  std::uint16_t frameCount{4};
  Lacing lacing{Lacing::Fixed};
  std::vector<std::size_t> sizes;
};

std::vector<AudioBlockPlan> audioLacingCycle() {
  return {{4, Lacing::Fixed, {5, 5, 5, 5}},
          {4, Lacing::Xiph, {3, 4, 5, 6}},
          {3, Lacing::Ebml, {7, 6, 8}},
          {1, Lacing::None, {9}}};
}

Fixture buildFixture(const FixtureSpec& spec) {
  std::uint8_t fill = 1;
  Fixture fixture;

  Bytes infoPayload;
  append(infoPayload,
         uintElement(kTimestampScaleId, kTimestampScaleNanoseconds));
  append(infoPayload, doubleElement(kDurationId, spec.durationTicks));
  const Bytes infoElement = element(kInfoId, infoPayload);

  Bytes trackEntries;
  if (spec.includeVideoTrack) {
    append(trackEntries, videoTrackEntry(spec));
  }
  if (spec.includeAudioTrack) {
    append(trackEntries, audioTrackEntry(spec));
  }
  if (spec.includeSubtitleTrack) {
    append(trackEntries, subtitleTrackEntry());
  }
  append(trackEntries, spec.extraTrackEntries);

  std::vector<std::vector<BuiltBlock>> clusterBlocks(
      spec.clusterTimestamps.size());
  if (spec.includeVideoTrack) {
    const auto plans = videoBlockPlans(spec);
    for (std::size_t index = 0; index < spec.clusterTimestamps.size();
         ++index) {
      const std::uint64_t base = spec.clusterTimestamps[index];
      for (const VideoBlockPlan& plan : plans) {
        const std::int64_t tick =
            static_cast<std::int64_t>(base) + plan.relative;
        const bool realKeyframe =
            plan.keyFrame && !spec.videoKeyframePayload.empty();
        const std::array<std::size_t, 1> sizes{
            realKeyframe ? spec.videoKeyframePayload.size()
                         : plan.frameBytes};
        BuiltBlock block =
            plan.simple
                ? buildSimpleBlock(spec.videoTrackNumber, tick,
                                   static_cast<std::int16_t>(plan.relative),
                                   plan.keyFrame, plan.invisible,
                                   plan.discardable, Lacing::None, sizes,
                                   fill)
                : buildBlockGroup(spec.videoTrackNumber, tick,
                                  static_cast<std::int16_t>(plan.relative),
                                  plan.references, plan.durationTicks,
                                  plan.invisible, Lacing::None, sizes, fill);
        if (realKeyframe) {
          // Frame ranges are still Block-relative here; buildCluster shifts
          // them once the Block is placed.
          std::copy(spec.videoKeyframePayload.begin(),
                    spec.videoKeyframePayload.end(),
                    block.bytes.begin() +
                        static_cast<std::ptrdiff_t>(block.frames[0].offset));
        }
        block.video = true;
        clusterBlocks[index].push_back(std::move(block));
      }
    }
  }
  const auto clusterAt = [&spec](std::int64_t tick) {
    std::size_t cluster = 0;
    for (std::size_t index = 0; index < spec.clusterTimestamps.size();
         ++index) {
      if (static_cast<std::int64_t>(spec.clusterTimestamps[index]) <= tick) {
        cluster = index;
      }
    }
    return cluster;
  };
  if (spec.includeAudioTrack && !spec.audioBlocks.empty()) {
    for (const auto& [tick, payload] : spec.audioBlocks) {
      const std::size_t cluster = clusterAt(tick);
      const std::array<std::size_t, 1> sizes{payload.size()};
      BuiltBlock block = buildSimpleBlock(
          spec.audioTrackNumber, tick,
          static_cast<std::int16_t>(
              tick - static_cast<std::int64_t>(spec.clusterTimestamps[cluster])),
          true, false, false, Lacing::None, sizes, fill);
      std::copy(payload.begin(), payload.end(),
                block.bytes.begin() +
                    static_cast<std::ptrdiff_t>(block.frames[0].offset));
      block.video = false;
      clusterBlocks[cluster].push_back(std::move(block));
    }
  } else if (spec.includeAudioTrack) {
    const auto cycle = audioLacingCycle();
    std::uint64_t ordinal = spec.audioFirstOrdinal;
    std::size_t patternIndex = 0;
    while (true) {
      const auto tick = nearestMatroskaTick(
          {MediaTime{0, 1}, ordinal, kAudioSampleRate},
          kTimestampScaleNanoseconds);
      if (!tick ||
          static_cast<double>(*tick) >= spec.durationTicks) {
        break;
      }
      std::size_t cluster = 0;
      for (std::size_t index = 0; index < spec.clusterTimestamps.size();
           ++index) {
        if (static_cast<std::int64_t>(spec.clusterTimestamps[index]) <=
            *tick) {
          cluster = index;
        }
      }
      const AudioBlockPlan& plan = cycle[patternIndex % cycle.size()];
      const std::int64_t relative =
          *tick - static_cast<std::int64_t>(spec.clusterTimestamps[cluster]);
      BuiltBlock block = buildSimpleBlock(
          spec.audioTrackNumber, *tick, static_cast<std::int16_t>(relative),
          true, false, false, plan.lacing, plan.sizes, fill);
      block.video = false;
      block.firstOrdinal = ordinal;
      if (spec.audioOmitOrdinal != ordinal) clusterBlocks[cluster].push_back(std::move(block));
      ordinal += plan.frameCount;
      ++patternIndex;
    }
  }
  if (spec.includeSubtitleTrack && spec.subtitleBlocksPerCluster != 0) {
    for (std::size_t index = 0; index < spec.clusterTimestamps.size();
         ++index) {
      const auto base = static_cast<std::int64_t>(
          spec.clusterTimestamps[index]);
      std::int64_t last = base;
      for (const BuiltBlock& block : clusterBlocks[index]) {
        last = std::max(last, block.tick);
      }
      for (std::size_t count = 0; count < spec.subtitleBlocksPerCluster;
           ++count) {
        const std::int64_t tick =
            last + 1 + static_cast<std::int64_t>(count);
        const std::array<std::size_t, 1> sizes{5};
        BuiltBlock block = buildSimpleBlock(
            kSubtitleTrackNumber, tick,
            static_cast<std::int16_t>(tick - base), true, false, false,
            Lacing::None, sizes, fill);
        block.video = false;
        block.subtitle = true;
        clusterBlocks[index].push_back(std::move(block));
      }
    }
  }

  std::vector<BuiltCluster> clusters;
  clusters.reserve(spec.clusterTimestamps.size());
  for (std::size_t index = 0; index < spec.clusterTimestamps.size();
       ++index) {
    std::stable_sort(clusterBlocks[index].begin(), clusterBlocks[index].end(),
                     [](const BuiltBlock& lhs, const BuiltBlock& rhs) {
                       return lhs.tick < rhs.tick;
                     });
    clusters.push_back(buildCluster(spec.clusterTimestamps[index],
                                    std::move(clusterBlocks[index]),
                                    spec.voidPaddingBytes));
  }

  Bytes segmentPayload = infoElement;
  if (!trackEntries.empty()) {
    append(segmentPayload, element(kTracksId, trackEntries));
  }
  std::vector<std::uint64_t> clusterRelativeOffsets;
  for (const BuiltCluster& cluster : clusters) {
    if (spec.voidPaddingBytes != 0) {
      append(segmentPayload,
             element(kVoidId, Bytes(spec.voidPaddingBytes, std::byte{0})));
    }
    clusterRelativeOffsets.push_back(
        static_cast<std::uint64_t>(segmentPayload.size()));
    append(segmentPayload, cluster.bytes);
  }

  std::vector<CuePointSpec> cuePoints;
  if (spec.cues != CueVariant::Absent) {
    for (std::size_t index = 0; index < clusters.size(); ++index) {
      const BuiltCluster& cluster = clusters[index];
      const BuiltBlock* keyBlock = nullptr;
      const BuiltBlock* laterBlock = nullptr;
      const BuiltBlock* audioBlock = nullptr;
      for (const BuiltBlock& block : cluster.blocks) {
        if (!block.video) {
          if (audioBlock == nullptr) {
            audioBlock = &block;
          }
          continue;
        }
        if (block.keyFrame && keyBlock == nullptr) {
          keyBlock = &block;
        } else if (!block.keyFrame && laterBlock == nullptr) {
          laterBlock = &block;
        }
      }
      if (keyBlock == nullptr) {
        continue;
      }
      const BuiltBlock* target = keyBlock;
      if (spec.cues == CueVariant::NonKeyFrameTarget && laterBlock != nullptr) {
        target = laterBlock;
      } else if (spec.cues == CueVariant::AudioTrackOnly &&
                 audioBlock != nullptr) {
        target = audioBlock;
      }
      CuePointSpec point;
      // CueTime always names the Cluster's random access point so that an
      // index variant changes exactly one fact at a time.
      point.time = static_cast<std::uint64_t>(keyBlock->tick);
      point.track = spec.cues == CueVariant::AudioTrackOnly
                        ? spec.audioTrackNumber
                        : spec.videoTrackNumber;
      point.clusterPosition = clusterRelativeOffsets[index];
      point.relativePosition =
          target->containerOffset - cluster.dataOffset;
      point.blockNumber = 1;
      if (spec.cues == CueVariant::NoRelativePosition) {
        point.relativePosition.reset();
      }
      if (spec.cues == CueVariant::BlockNumberTwo) {
        point.blockNumber = 2;
      }
      if (spec.cues == CueVariant::OutsideCluster) {
        point.clusterPosition = clusterRelativeOffsets[index] + 1U;
      }
      cuePoints.push_back(point);
      if (!spec.subtitleCues) {
        continue;
      }
      // One cue per subtitle Block, naming the tail of this Cluster's chain.
      // CueBlockNumber is deliberately absent: it is optional, and a real
      // muxer's subtitle cues routinely omit it.
      for (const BuiltBlock& block : cluster.blocks) {
        if (!block.subtitle) {
          continue;
        }
        CuePointSpec subtitlePoint;
        subtitlePoint.time = static_cast<std::uint64_t>(block.tick);
        subtitlePoint.track = kSubtitleTrackNumber;
        subtitlePoint.clusterPosition = clusterRelativeOffsets[index];
        subtitlePoint.relativePosition =
            block.containerOffset - cluster.dataOffset;
        cuePoints.insert(cuePoints.end(), spec.subtitleCueCopies, subtitlePoint);
      }
    }
    if (spec.cues == CueVariant::NonZeroFirst && !cuePoints.empty()) {
      cuePoints.erase(cuePoints.begin());
    }
    if (spec.cues == CueVariant::Unsorted && cuePoints.size() >= 3) {
      std::swap(cuePoints[1], cuePoints[2]);
    }
    if (spec.cues == CueVariant::DuplicateTime && cuePoints.size() >= 2) {
      cuePoints[1].time = cuePoints[0].time;
    }
    append(segmentPayload, cuesElement(cuePoints));
  }

  fixture.bytes = ebmlHeader(1, 1, 8, 4, 2, spec.docType);
  const Bytes segmentElement = element(kSegmentId, segmentPayload);
  const auto segmentPrefix =
      static_cast<std::uint64_t>(segmentElement.size() - segmentPayload.size());
  fixture.segmentDataOffset =
      static_cast<std::uint64_t>(fixture.bytes.size()) + segmentPrefix;
  append(fixture.bytes, segmentElement);

  for (std::size_t index = 0; index < clusters.size(); ++index) {
    const BuiltCluster& cluster = clusters[index];
    const std::uint64_t base =
        fixture.segmentDataOffset + clusterRelativeOffsets[index];
    fixture.clusterEncodedOffsets.push_back(base);
    fixture.clusterDataOffsets.push_back(base + cluster.dataOffset);
    fixture.clusterTimestamps.push_back(cluster.timestamp);
    for (const BuiltBlock& block : cluster.blocks) {
      BlockFacts facts;
      facts.containerOffset = base + block.containerOffset;
      facts.clusterIndex = static_cast<std::uint32_t>(index);
      facts.tick = block.tick;
      facts.firstOrdinal = block.firstOrdinal;
      facts.frameCount = block.frameCount;
      facts.keyFrame = block.keyFrame;
      facts.invisible = block.invisible;
      facts.discardable = block.discardable;
      facts.durationTicks = block.durationTicks;
      for (const ByteRange frame : block.frames) {
        facts.frames.push_back(ByteRange{base + frame.offset, frame.size});
      }
      if (block.video) {
        fixture.videoBlocks.push_back(std::move(facts));
      } else {
        fixture.audioBlocks.push_back(std::move(facts));
      }
    }
  }
  for (const CuePointSpec& point : cuePoints) {
    fixture.cueTicks.push_back(point.time);
  }
  return fixture;
}

// A minimal-but-valid document whose Cluster count is caller controlled. The
// clusters carry only their mandatory Timestamp so an over-cap directory costs
// seven bytes per entry instead of a real payload.
Bytes buildMinimalClusterDocument(std::size_t clusterCount) {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;
  Bytes segmentPayload;
  Bytes infoPayload;
  append(infoPayload,
         uintElement(kTimestampScaleId, kTimestampScaleNanoseconds));
  append(infoPayload, doubleElement(kDurationId, 1000.0));
  append(segmentPayload, element(kInfoId, infoPayload));
  append(segmentPayload, element(kTracksId, videoTrackEntry(spec)));
  const Bytes cluster = element(kClusterId, uintElement(kClusterTimestampId, 0));
  for (std::size_t index = 0; index < clusterCount; ++index) {
    append(segmentPayload, cluster);
  }
  Bytes bytes = ebmlHeader();
  append(bytes, element(kSegmentId, segmentPayload));
  return bytes;
}

// One real Cluster plus a caller-controlled number of CuePoints that name it
// without a CueRelativePosition, so the Cue cap is reached without payloads.
Bytes buildRepeatedCueDocument(std::size_t cueCount,
                              std::size_t paddingBytes = 0) {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;
  Bytes segmentPayload;
  Bytes infoPayload;
  append(infoPayload,
         uintElement(kTimestampScaleId, kTimestampScaleNanoseconds));
  append(infoPayload, doubleElement(kDurationId, 1000.0));
  append(segmentPayload, element(kInfoId, infoPayload));
  append(segmentPayload, element(kTracksId, videoTrackEntry(spec)));
  const auto clusterPosition =
      static_cast<std::uint64_t>(segmentPayload.size());
  append(segmentPayload,
         element(kClusterId, uintElement(kClusterTimestampId, 0)));
  std::vector<CuePointSpec> points;
  points.reserve(cueCount);
  for (std::size_t index = 0; index < cueCount; ++index) {
    CuePointSpec point;
    point.time = index;
    point.track = 1;
    point.clusterPosition = clusterPosition;
    points.push_back(point);
  }
  append(segmentPayload, cuesElement(points));
  append(segmentPayload, element(0xEC, Bytes(paddingBytes)));
  Bytes bytes = ebmlHeader();
  append(bytes, element(kSegmentId, segmentPayload));
  return bytes;
}

// ---------------------------------------------------------------------------
// Readers and cancellation seams.
// ---------------------------------------------------------------------------

class ProbeReader final : public SeekableByteReader {
 public:
  explicit ProbeReader(Bytes bytes)
      : bytes_(std::move(bytes)),
        reportedSize_(static_cast<std::uint64_t>(bytes_.size())) {}

  [[nodiscard]] std::uint64_t size() const noexcept override {
    return reportedSize_;
  }

  [[nodiscard]] bool
  readAt(std::uint64_t offset,
         std::span<std::byte> destination) noexcept override {
    ++reads;
    readOffsets.push_back(offset);
    readSizes.push_back(destination.size());
    totalRead += destination.size();
    maximumRead = std::max(maximumRead, destination.size());
    if (failAtRead != 0 && reads >= failAtRead) {
      return false;
    }
    if (offset > bytes_.size() ||
        destination.size() > bytes_.size() - offset) {
      return false;
    }
    std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset),
                destination.size(), destination.begin());
    if (cancelAtRead != 0 && reads >= cancelAtRead && cancellation != nullptr) {
      cancellation->store(true, std::memory_order_release);
    }
    if (shrinkAtRead != 0 && reads == shrinkAtRead) {
      reportedSize_ -= 1U;
    }
    if (growAtRead != 0 && reads == growAtRead) {
      reportedSize_ += 1U;
    }
    return true;
  }

  void shrink() noexcept { reportedSize_ -= 1U; }
  void grow() noexcept { reportedSize_ += 1U; }
  void restore() noexcept {
    reportedSize_ = static_cast<std::uint64_t>(bytes_.size());
  }

  std::size_t reads{0};
  std::size_t totalRead{0};
  std::size_t maximumRead{0};
  std::size_t failAtRead{0};
  std::size_t cancelAtRead{0};
  std::size_t shrinkAtRead{0};
  std::size_t growAtRead{0};
  std::vector<std::uint64_t> readOffsets;
  std::vector<std::size_t> readSizes;
  std::atomic<bool>* cancellation{nullptr};

 private:
  Bytes bytes_;
  std::uint64_t reportedSize_{0};
};

// Serves real bytes for a few explicit chunks and zeros elsewhere. It exists
// so the 64 MiB structural Cluster/Block ceilings can be proven without
// allocating 64 MiB: the parser only reads element headers and then skips the
// declared payload, so the virtual region is never interpreted.
class SparseReader final : public SeekableByteReader {
 public:
  SparseReader(std::uint64_t reportedSize,
               std::vector<std::pair<std::uint64_t, Bytes>> chunks)
      : chunks_(std::move(chunks)), size_(reportedSize) {}

  [[nodiscard]] std::uint64_t size() const noexcept override { return size_; }

  [[nodiscard]] bool
  readAt(std::uint64_t offset,
         std::span<std::byte> destination) noexcept override {
    if (offset > size_ || destination.size() > size_ - offset) {
      return false;
    }
    std::fill(destination.begin(), destination.end(), std::byte{0});
    for (const auto& chunk : chunks_) {
      const std::uint64_t chunkEnd =
          chunk.first + static_cast<std::uint64_t>(chunk.second.size());
      const std::uint64_t readEnd =
          offset + static_cast<std::uint64_t>(destination.size());
      const std::uint64_t begin = std::max(offset, chunk.first);
      const std::uint64_t end = std::min(readEnd, chunkEnd);
      for (std::uint64_t position = begin; position < end; ++position) {
        destination[static_cast<std::size_t>(position - offset)] =
            chunk.second[static_cast<std::size_t>(position - chunk.first)];
      }
    }
    return true;
  }

 private:
  std::vector<std::pair<std::uint64_t, Bytes>> chunks_;
  std::uint64_t size_{0};
};

bool atomicCancellation(const void* context) noexcept {
  return static_cast<const std::atomic<bool>*>(context)->load(
      std::memory_order_acquire);
}

const std::filesystem::path kFixturePath{"/private/tmp/wam-demuxer-fixture.mkv"};

struct PreparedFixture {
  Fixture fixture;
  std::shared_ptr<ProbeReader> reader;
  MatroskaPrepareOutcome outcome;

  [[nodiscard]] const MatroskaPreparedAsset& asset() const noexcept {
    return *outcome.asset;
  }
};

PreparedFixture prepareFixture(const FixtureSpec& spec,
                               const MediaSourceOpenOptions& options = {}) {
  PreparedFixture prepared;
  prepared.fixture = buildFixture(spec);
  prepared.reader = std::make_shared<ProbeReader>(prepared.fixture.bytes);
  prepared.outcome =
      prepareMatroska(prepared.reader, kFixturePath, options);
  return prepared;
}

MediaTime reducedTime(std::uint64_t numerator, std::uint64_t denominator) {
  const std::uint64_t divisor = std::gcd(numerator, denominator);
  return MediaTime{static_cast<std::int64_t>(numerator / divisor),
                   static_cast<std::int32_t>(denominator / divisor)};
}

MediaTime tickTime(std::int64_t tick) {
  return reducedTime(static_cast<std::uint64_t>(tick) *
                         kTimestampScaleNanoseconds,
                     1'000'000'000U);
}

MediaTime audioGridTime(std::uint64_t ordinal) {
  return reducedTime(ordinal * 1024U, kAudioSampleRate);
}

// A WebM-shaped VP9 track: 1920x1080, no CodecPrivate, and every random access
// point carrying the repository sample's real VP9 uncompressed frame header.
FixtureSpec vp9FixtureSpec() {
  FixtureSpec spec;
  spec.videoCodecId = "V_VP9";
  spec.includeVideoCodecPrivate = false;
  spec.videoKeyframePayload = fromOctets(kSampleVp9Keyframe);
  spec.videoPixelWidth = kSampleCodecEnvelopeWidth;
  spec.videoPixelHeight = kSampleCodecEnvelopeHeight;
  return spec;
}

// A WebM-shaped VP8 track: 1920x1080, no CodecPrivate (RFC 6386 defines none),
// and every random access point carrying a real VP8 key frame header.
FixtureSpec vp8FixtureSpec() {
  FixtureSpec spec;
  spec.videoCodecId = "V_VP8";
  spec.includeVideoCodecPrivate = false;
  spec.videoKeyframePayload = fromOctets(kSampleVp8Keyframe);
  spec.videoPixelWidth = kSampleCodecEnvelopeWidth;
  spec.videoPixelHeight = kSampleCodecEnvelopeHeight;
  return spec;
}

// An ffmpeg-shaped MPEG-4 Part 2 track: 1920x1080, the raw VisualObjectSequence
// in CodecPrivate. ffmpeg writes V_MPEG4/ISO/ASP for Simple Profile too, which
// is exactly why the CodecID cannot be the profile gate.
FixtureSpec mpeg4VisualFixtureSpec() {
  FixtureSpec spec;
  spec.videoCodecId = "V_MPEG4/ISO/ASP";
  spec.videoCodecPrivate = fromOctets(kSampleMpeg4SimpleProfile);
  spec.videoPixelWidth = kSampleCodecEnvelopeWidth;
  spec.videoPixelHeight = kSampleCodecEnvelopeHeight;
  return spec;
}

FixtureSpec av1FixtureSpec() {
  FixtureSpec spec;
  spec.videoCodecId = "V_AV1";
  spec.videoCodecPrivate = fromOctets(kSampleAv1C);
  spec.videoPixelWidth = kSampleCodecEnvelopeWidth;
  spec.videoPixelHeight = kSampleCodecEnvelopeHeight;
  return spec;
}

void expectPrepareError(const FixtureSpec& spec, MediaRefusalClass expected,
                        const char* message) {
  const PreparedFixture prepared = prepareFixture(spec);
  const bool matched = prepared.outcome.asset == nullptr &&
                       prepared.outcome.error == expected &&
                       prepared.outcome.status != MediaSourceOpenStatus::Ready;
  if (!matched) {
    std::cerr << "  (observed " << mediaRefusalClassName(prepared.outcome.error)
              << ", expected " << mediaRefusalClassName(expected) << ": \""
              << prepared.outcome.message << "\")\n";
  }
  expect(matched, message);
}

// ---------------------------------------------------------------------------
// 1. Complete synthetic document preparation.
// ---------------------------------------------------------------------------

void testCompleteDocumentPreparation() {
  const PreparedFixture prepared = prepareFixture({});
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.error == MediaRefusalClass::None &&
             prepared.outcome.asset != nullptr,
         "complete synthetic Matroska document prepares Ready");
  if (prepared.outcome.asset == nullptr) {
    std::cerr << "  (" << prepared.outcome.message << ")\n";
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();
  const Fixture& fixture = prepared.fixture;

  expect(asset.path() == kFixturePath &&
             asset.timestampScaleNanoseconds() == kTimestampScaleNanoseconds,
         "prepared asset retains its path identity and TimestampScale");

  const auto descriptor = asset.descriptor();
  expect(descriptor != nullptr && descriptor->duration == MediaTime{3, 2},
         "Duration 1500 ticks at 1 ms scale is the exact rational 3/2 s");
  if (descriptor == nullptr) {
    return;
  }
  expect(descriptor->inventory.video == 1 && descriptor->inventory.audio == 1 &&
             descriptor->inventory.subtitle == 1 &&
             descriptor->inventory.total == 3 &&
             descriptor->tracks.size() == 2,
         "track inventory counts every TrackEntry but details only selections");
  expect(descriptor->selectedVideo == 1 && descriptor->selectedAudio == 2 &&
             !descriptor->selectedSubtitle,
         "default selection admits the first video and audio tracks");

  const auto* video = wam::media::findMediaTrack(*descriptor, 1);
  expect(video != nullptr, "selected video descriptor is present");
  if (video != nullptr) {
    expect(video->kind == MediaTrackKind::Video &&
               video->codec == MediaCodec::H264 &&
               video->codecConfigurationKind ==
                   MediaCodecConfigurationKind::AvcC &&
               video->codecConfiguration.size() == kSampleAvcC.size(),
           "video track publishes its exact avcC configuration bytes");
    expect(video->timeBase == MediaTime{1, 1'000'000'000} &&
               video->duration == MediaTime{3, 2} && video->language == "und",
           "video track carries a nanosecond time base and container language");
    expect(video->video && video->video->codedWidth == kSampleAvcWidth &&
               video->video->codedHeight == kSampleAvcHeight &&
               video->video->displayWidth == kSampleAvcWidth &&
               video->video->displayHeight == kSampleAvcHeight &&
               video->video->progressive &&
               video->video->sampleFormat ==
                   MediaVideoSampleFormat::Yuv420EightBit,
           "video format comes from the SPS and matches PixelWidth/Height");
    expect(video->video &&
               video->video->colorPrimaries == MediaColorPrimaries::Bt709 &&
               video->video->transferFunction == MediaTransferFunction::Bt709 &&
               video->video->matrixCoefficients ==
                   MediaMatrixCoefficients::Bt709,
           "container Colour BT.709 triple is admitted exactly");
  }

  const auto* audio = wam::media::findMediaTrack(*descriptor, 2);
  expect(audio != nullptr, "selected audio descriptor is present");
  if (audio != nullptr) {
    expect(audio->kind == MediaTrackKind::Audio &&
               audio->codec == MediaCodec::Aac &&
               audio->codecConfigurationKind ==
                   MediaCodecConfigurationKind::AudioMagicCookie &&
               !audio->codecConfiguration.empty(),
           "audio track publishes an ES_Descriptor magic cookie, not the ASC");
    expect(audio->timeBase ==
               MediaTime{1, static_cast<std::int32_t>(kAudioSampleRate)} &&
               audio->audio &&
               audio->audio->sampleRate ==
                   static_cast<double>(kAudioSampleRate) &&
               audio->audio->channels == 2 &&
               audio->audio->framesPerPacket == kAacLcSamplesPerAccessUnit &&
               audio->audio->channelLayoutPresent,
           "AAC-LC audio format is exact: 48 kHz stereo, 1024 frames/packet");
  }

  expect(fixture.clusterEncodedOffsets.size() == 3U &&
             fixture.videoBlocks.size() == 15U &&
             fixture.audioBlocks.size() == 23U && fixture.cueTicks.size() == 3U,
         "the canonical fixture holds 3 clusters, 15 video and 23 AAC blocks");
  expect(asset.clusters().size() == fixture.clusterEncodedOffsets.size(),
         "cluster directory holds exactly one entry per Cluster");
  bool clustersExact = asset.clusters().size() ==
                       fixture.clusterEncodedOffsets.size();
  for (std::size_t index = 0;
       clustersExact && index < asset.clusters().size(); ++index) {
    const MatroskaClusterIndexEntry& entry = asset.clusters()[index];
    clustersExact =
        entry.encodedOffset == fixture.clusterEncodedOffsets[index] &&
        entry.timestampTick == fixture.clusterTimestamps[index] &&
        entry.dataRange().offset == fixture.clusterDataOffsets[index] &&
        !entry.unknownSize() &&
        entry.encodedRange().offset + entry.encodedRange().size <=
            fixture.bytes.size();
  }
  expect(clustersExact,
         "cluster index entries carry exact encoded/data ranges and ticks");

  expect(asset.cues().size() == fixture.cueTicks.size() &&
             !asset.cues().empty() && asset.cues().front().timestampTick == 0,
         "selected-video cue index is populated and begins at tick zero");
  bool cuesExact = asset.cues().size() == fixture.cueTicks.size();
  for (std::size_t index = 0; cuesExact && index < asset.cues().size();
       ++index) {
    const MatroskaCueIndexEntry& cue = asset.cues()[index];
    const std::uint64_t blockOffset =
        asset.clusters()[cue.clusterIndex].dataRange().offset +
        cue.relativeBlockOffset;
    const BlockFacts* block = fixture.videoBlockAt(blockOffset);
    cuesExact = cue.timestampTick == fixture.cueTicks[index] &&
                cue.clusterIndex == index && block != nullptr &&
                block->keyFrame &&
                block->tick == static_cast<std::int64_t>(cue.timestampTick);
    if (cuesExact && index != 0) {
      cuesExact = asset.cues()[index - 1].timestampTick < cue.timestampTick &&
                  asset.cues()[index - 1].clusterIndex <= cue.clusterIndex;
    }
  }
  expect(cuesExact,
         "cue entries are strictly increasing and resolve to key-frame blocks");

  expect(prepared.reader->maximumRead <= ParseOptions::kHardMaximumReadBytes,
         "preparation never issues a read larger than 64 KiB");
}

void testPreparationRequestValidation() {
  const Fixture fixture = buildFixture({});
  const MediaSourceOpenOptions options;
  const auto nullOutcome =
      prepareMatroska(nullptr, kFixturePath, options);
  expect(nullOutcome.error == MediaRefusalClass::InvalidRequest &&
             nullOutcome.asset == nullptr,
         "a null reader is rejected as an invalid request");

  auto reader = std::make_shared<ProbeReader>(fixture.bytes);
  const auto emptyPath = prepareMatroska(reader, {}, options);
  expect(emptyPath.error == MediaRefusalClass::InvalidRequest,
         "an empty path identity is rejected as an invalid request");

  auto emptyReader = std::make_shared<ProbeReader>(Bytes{});
  expect(prepareMatroska(emptyReader, kFixturePath, options).error ==
             MediaRefusalClass::InvalidRequest,
         "a zero-length reader is rejected as an invalid request");

  MediaSourceOpenOptions negative;
  negative.initialPosition = {MediaTime{-1, 1'000}, MediaSeekMode::Accurate};
  auto negativeReader = std::make_shared<ProbeReader>(fixture.bytes);
  expect(prepareMatroska(negativeReader, kFixturePath, negative).error ==
             MediaRefusalClass::InvalidRequest,
         "a negative initial position is rejected before any I/O");

  MediaSourceOpenOptions accepted;
  accepted.initialPosition = {MediaTime{1, 2}, MediaSeekMode::KeyFrame};
  auto acceptedReader = std::make_shared<ProbeReader>(fixture.bytes);
  const auto positioned =
      prepareMatroska(acceptedReader, kFixturePath, accepted);
  expect(positioned.status == MediaSourceOpenStatus::Ready,
         "a representable initial position is planned during preparation");

  MediaSourceOpenOptions beyond;
  beyond.initialPosition = {MediaTime{3, 2}, MediaSeekMode::Accurate};
  auto beyondReader = std::make_shared<ProbeReader>(fixture.bytes);
  const auto rejected = prepareMatroska(beyondReader, kFixturePath, beyond);
  expect(rejected.asset == nullptr &&
             rejected.error == MediaRefusalClass::InvalidTimeline,
         "an initial position at the duration fails preparation closed");
}

// The display geometry the Qt layer shapes a window from now comes out of this
// descriptor -- AVFoundation cannot demux Matroska and answers (0, 0) for every
// one of these files, so what is published here is the only answer the aspect
// lock and the aspect snap ever see. These pin both halves of that: which
// DisplayUnit shapes are admitted at all, and what display size an admitted one
// reports.
//
// DisplayUnit is Matroska's units-of-DisplayWidth/DisplayHeight selector:
// 0 = pixels, 1 = centimetres, 2 = inches, 3 = display aspect ratio,
// 4 = unspecified. Pixel dimensions also prove an exact sample aspect ratio.
void testVideoDisplayGeometry() {
  const auto displaySizeOf = [](const FixtureSpec& spec)
      -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      return std::nullopt;
    }
    const auto descriptor = prepared.outcome.asset->descriptor();
    if (descriptor == nullptr) {
      return std::nullopt;
    }
    const auto* video = wam::media::findMediaTrack(*descriptor, 1);
    if (video == nullptr || !video->video) {
      return std::nullopt;
    }
    return std::pair{video->video->displayWidth, video->video->displayHeight};
  };

  // The overwhelmingly common shape: no display elements at all. The picture
  // is its pixel size, and that is what geometry must be handed.
  const auto absent = displaySizeOf({});
  expect(absent.has_value() &&
             absent->first == kSampleAvcWidth &&
             absent->second == kSampleAvcHeight,
         "a track with no Display elements reports its pixel size as the "
         "display size");

  // DisplayUnit 0 stating the pixel size explicitly is the same picture.
  FixtureSpec explicitPixels;
  explicitPixels.videoDisplayUnit = 0;
  explicitPixels.videoDisplayWidth = kSampleAvcWidth;
  explicitPixels.videoDisplayHeight = kSampleAvcHeight;
  const auto stated = displaySizeOf(explicitPixels);
  expect(stated.has_value() && stated->first == kSampleAvcWidth &&
             stated->second == kSampleAvcHeight,
         "DisplayUnit 0 restating the pixel size is admitted and agrees");

  // DisplayUnit 4 with no dimensions is what OBS records. It carries no
  // display information at all, so the pixel size stands.
  FixtureSpec unspecified;
  unspecified.videoDisplayUnit = 4;
  const auto obs = displaySizeOf(unspecified);
  expect(obs.has_value() && obs->first == kSampleAvcWidth &&
             obs->second == kSampleAvcHeight,
         "DisplayUnit 4 with no dimensions is admitted and reports the pixel "
         "size");

  // The refusals below all surface as CodecConfiguration rather than a
  // geometry-specific error: display geometry is checked inside the same
  // shared video-track admission helper that judges the avcC, and it reports
  // one verdict for the track. Pinned as observed -- the behaviour that
  // matters is the refusal (and the mpv route it hands the file to), not the
  // taxonomy.
  //
  // DisplayUnit 3 is what ffmpeg writes for anamorphic video: DisplayWidth and
  // DisplayHeight are a RATIO (16:9), not a size. Nothing here may read them
  // as pixels.
  FixtureSpec aspectRatio;
  aspectRatio.videoDisplayUnit = 3;
  aspectRatio.videoDisplayWidth = 16;
  aspectRatio.videoDisplayHeight = 9;
  expectPrepareError(aspectRatio, MediaRefusalClass::CodecConfiguration,
                     "DisplayUnit 3 (display aspect ratio) is refused rather "
                     "than read as a pixel size");

  FixtureSpec centimetres;
  centimetres.videoDisplayUnit = 1;
  centimetres.videoDisplayWidth = 16;
  centimetres.videoDisplayHeight = 9;
  expectPrepareError(centimetres, MediaRefusalClass::CodecConfiguration,
                     "DisplayUnit 1 (centimetres) is refused");

  FixtureSpec inches;
  inches.videoDisplayUnit = 2;
  inches.videoDisplayWidth = 16;
  inches.videoDisplayHeight = 9;
  expectPrepareError(inches, MediaRefusalClass::CodecConfiguration,
                     "DisplayUnit 2 (inches) is refused");

  // Anamorphic stated in pixels: a 1920-wide picture from a narrower coded
  // frame. Its exact SAR reaches the native presenter.
  FixtureSpec anamorphic;
  anamorphic.videoDisplayUnit = 0;
  anamorphic.videoDisplayWidth = kSampleAvcWidth * 2;
  anamorphic.videoDisplayHeight = kSampleAvcHeight;
  const auto anamorphicPrepared = prepareFixture(anamorphic);
  expect(anamorphicPrepared.outcome.asset != nullptr, "pixel display geometry is admitted");
  if (anamorphicPrepared.outcome.asset) {
    const auto* track = wam::media::findMediaTrack(*anamorphicPrepared.asset().descriptor(), 1);
    expect(track && track->video && track->video->pixelAspectNumerator == 2 &&
           track->video->pixelAspectDenominator == 1,
           "anamorphic descriptor retains exact reduced SAR");
  }

  // DisplayUnit 4 is "unspecified", so stating dimensions alongside it is a
  // contradiction the parser itself rejects.
  FixtureSpec contradictory;
  contradictory.videoDisplayUnit = 4;
  contradictory.videoDisplayWidth = kSampleAvcWidth;
  contradictory.videoDisplayHeight = kSampleAvcHeight;
  expect(prepareFixture(contradictory).outcome.asset == nullptr,
         "DisplayUnit 4 carrying dimensions is refused as contradictory");

  // And the whole point of the exercise: whatever survives admission reaches
  // geometry through one shared rule, with the display pair -- never the coded
  // pair -- as the preferred source.
  const PreparedFixture prepared = prepareFixture({});
  if (prepared.outcome.asset != nullptr) {
    const auto descriptor = prepared.outcome.asset->descriptor();
    if (descriptor != nullptr) {
      const wam::media::MediaDisplaySize size =
          wam::media::mediaSourceDisplaySize(*descriptor);
      expect(size.width == wam::media::MediaRational{kSampleAvcWidth, 1} && size.height == wam::media::MediaRational{kSampleAvcHeight, 1},
             "mediaSourceDisplaySize reads the selected Matroska video "
             "track's display size");
    }
  }
}

// ---------------------------------------------------------------------------
// 2. Bounded cluster and cue indexes.
// ---------------------------------------------------------------------------

void testBoundedIndexes() {
  {
    auto reader = std::make_shared<ProbeReader>(
        buildMinimalClusterDocument(kMaximumMatroskaClusters));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    // The directory itself is admitted at the cap; the document then fails
    // only because these minimal clusters carry no Cues.
    expect(outcome.error == MediaRefusalClass::SparseRandomAccess,
           "exactly 65,536 clusters stay inside the bounded directory");
  }
  {
    auto reader = std::make_shared<ProbeReader>(
        buildMinimalClusterDocument(kMaximumMatroskaClusters + 1U));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::IndexLimit,
           "65,537 clusters are rejected with IndexLimit");
  }
  {
    auto reader = std::make_shared<ProbeReader>(buildMinimalClusterDocument(0));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::IndexLimit,
           "a Segment without any Cluster is rejected with IndexLimit");
  }
  {
    auto reader = std::make_shared<ProbeReader>(
        buildRepeatedCueDocument(kMaximumMatroskaCues));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    // The cap is reached, every Cue is then discarded for its missing relative
    // position, and the Cluster scan that replaces them finds no Block in this
    // payload-free document -- so the refusal names the absent index, not the
    // Cue shape that triggered the rebuild.
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::SparseRandomAccess,
           "65,536 cues parse, are discarded, and the scan finds no Block");
  }
  {
    auto reader = std::make_shared<ProbeReader>(
        buildRepeatedCueDocument(kMaximumMatroskaCues + 1U));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::IndexLimit,
           "65,537 cues are rejected with IndexLimit");
  }
  {
    // A film of nothing but key frames has one for each. Its size says that it
    // may: 256 bytes for every cue.
    auto reader = std::make_shared<ProbeReader>(buildRepeatedCueDocument(
        kMaximumMatroskaCues + 1U, 256U * (kMaximumMatroskaCues + 1U)));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::SparseRandomAccess,
           "65,537 cues are admitted in a file large enough to need them");
  }
  static_assert(sizeof(MatroskaClusterIndexEntry) == 24U);
  static_assert(sizeof(MatroskaCueIndexEntry) == 16U);
  static_assert(kMaximumMatroskaClusters * sizeof(MatroskaClusterIndexEntry) +
                    kMaximumMatroskaCues * sizeof(MatroskaCueIndexEntry) <=
                3U * 1024U * 1024U);
}

// ---------------------------------------------------------------------------
// 3. Exact selected-codec admission and track selection.
// ---------------------------------------------------------------------------

void testCodecAdmissionAndSelection() {
  {
    FixtureSpec spec;
    spec.videoCodecId = "V_MPEGH/ISO/HEVC";
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an avcC record under an HEVC CodecID is not admitted");
  }
  {
    // V_VP9 is an admitted CodecID now, so an avcC under it is a codec
    // configuration verdict rather than a track-selection one; nothing in the
    // Block payloads is a VP9 keyframe header either.
    FixtureSpec spec;
    spec.videoCodecId = "V_VP9";
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a VP9 track whose blocks are not VP9 is not admitted");
  }
  {
    // MPEG-4 Part 2 Simple Profile. The Matroska CodecPrivate is the raw
    // VisualObjectSequence; what the descriptor publishes is the esds
    // CoreMedia needs, synthesized from it -- the same move VP8 and VP9 make
    // with their vpcC.
    const PreparedFixture prepared = prepareFixture(mpeg4VisualFixtureSpec());
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "an MPEG-4 Part 2 Simple Profile track is admitted");
    if (prepared.outcome.asset != nullptr) {
      const wam::media::MediaTrackDescriptor& video =
          prepared.outcome.asset->descriptor()->tracks.front();
      expect(video.codec == MediaCodec::Mpeg4Visual &&
                 video.codecConfigurationKind ==
                     MediaCodecConfigurationKind::CodecPrivate,
             "MPEG-4 Part 2 admission names the CodecPrivate record kind");
      expect(video.codecConfiguration.size() ==
                 wam::media::kMpeg4VisualEsdsOverheadBytes +
                     kSampleMpeg4SimpleProfile.size(),
             "MPEG-4 Part 2 admission publishes a synthesized esds");
      // The headers must survive byte for byte inside the descriptor: they are
      // the DecoderSpecificInfo VideoToolbox actually parses.
      expect(video.codecConfiguration.size() >
                     kSampleMpeg4SimpleProfile.size() + 6U &&
                 std::equal(kSampleMpeg4SimpleProfile.begin(),
                            kSampleMpeg4SimpleProfile.end(),
                            video.codecConfiguration.end() -
                                static_cast<std::ptrdiff_t>(
                                    kSampleMpeg4SimpleProfile.size()) -
                                6,
                            video.codecConfiguration.end() - 6,
                            [](std::uint8_t lhs, std::byte rhs) {
                              return static_cast<std::byte>(lhs) == rhs;
                            }),
             "the synthesized esds carries the headers byte for byte");
      expect(video.video &&
                 video.video->codedWidth == kSampleCodecEnvelopeWidth &&
                 video.video->codedHeight == kSampleCodecEnvelopeHeight &&
                 video.video->bitsPerComponent == 8U &&
                 video.video->sampleFormat ==
                     MediaVideoSampleFormat::Yuv420EightBit,
             "MPEG-4 Part 2 video format comes from the VideoObjectLayer");
    }
  }
  {
    // V_MPEG4/ISO/SP is the CodecID Matroska defines for Simple Profile. No
    // ffmpeg build this project has seen writes it, but the spec allows it and
    // the same headers must be admitted under it.
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.videoCodecId = "V_MPEG4/ISO/SP";
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "the V_MPEG4/ISO/SP CodecID is admitted for the same headers");
  }
  {
    // THE REFUSAL, at the container boundary. Advanced Simple Profile is every
    // Xvid/DivX-era file. VideoToolbox refuses it at session creation with
    // codecBadDataErr (-8969) -- measured 2026-08-20, and reproduced by
    // AVFoundation itself on a plain mp4v MP4 -- so it is refused here as a
    // codec-configuration verdict, which falls back cleanly rather than
    // failing an open.
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.videoCodecPrivate = fromOctets(kSampleMpeg4AdvancedSimple);
#if defined(WAM_ENABLE_AVCODEC_STAGE)
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready && prepared.outcome.asset,
           "Advanced Simple Profile is admitted when the libavcodec stage is built");
#else
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an Advanced Simple Profile MPEG-4 Part 2 track is not "
                       "admitted");
#endif
  }
  {
    // The headers are the only fact source, so a track without them cannot be
    // admitted no matter what the CodecID claims.
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.includeVideoCodecPrivate = false;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an MPEG-4 Part 2 track without CodecPrivate is not "
                       "admitted");
  }
  {
    // The VideoObjectLayer's own dimensions must agree with the container's,
    // exactly as they must for every other codec.
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.videoPixelWidth = 1280;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an MPEG-4 Part 2 track whose PixelWidth disagrees with "
                       "its VideoObjectLayer is not admitted");
  }
  {
    // V_MS/VFW/FOURCC is the old AVI-remux carriage for DivX/Xvid. Its
    // CodecPrivate is a BITMAPINFOHEADER rather than a VisualObjectSequence,
    // and the payload it wraps is Advanced Simple or MS-MPEG-4 v3, so the
    // CodecID is deliberately never selected at all.
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.videoCodecId = "V_MS/VFW/FOURCC";
    expectPrepareError(spec, MediaRefusalClass::TrackSelection,
                       "the VFW-wrapped DivX/Xvid CodecID is not admitted");
  }
  {
    // A WebM-shaped VP9 track: no CodecPrivate at all, facts proven from the
    // first keyframe's uncompressed header, and a vpcC synthesized from them
    // because VideoToolbox cannot open a VP9 session without one.
    FixtureSpec spec = vp9FixtureSpec();
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "a VP9 track with no CodecPrivate is admitted from its bitstream");
    if (prepared.outcome.asset != nullptr) {
      const wam::media::MediaTrackDescriptor& video =
          prepared.outcome.asset->descriptor()->tracks.front();
      expect(video.codec == MediaCodec::Vp9 &&
                 video.codecConfigurationKind ==
                     MediaCodecConfigurationKind::VpcC &&
                 video.codecConfiguration.size() == kSampleVpcC.size(),
             "VP9 admission produces a twelve-byte synthesized vpcC");
      expect(std::equal(video.codecConfiguration.begin(),
                        video.codecConfiguration.end(), kSampleVpcC.begin(),
                        kSampleVpcC.end(),
                        [](std::byte lhs, std::uint8_t rhs) {
                          return lhs == static_cast<std::byte>(rhs);
                        }),
             "the synthesized vpcC matches the proven bitstream facts exactly");
      expect(video.video && video.video->codedWidth ==
                                kSampleCodecEnvelopeWidth &&
                 video.video->codedHeight == kSampleCodecEnvelopeHeight &&
                 video.video->bitsPerComponent == 8U &&
                 video.video->sampleFormat ==
                     MediaVideoSampleFormat::Yuv420EightBit,
             "VP9 video format comes from the proven keyframe header");
    }
  }
  {
    // The same stream with a real vpcC present: it is adopted byte-identically
    // rather than re-synthesized.
    FixtureSpec spec = vp9FixtureSpec();
    spec.includeVideoCodecPrivate = true;
    spec.videoCodecPrivate = fromOctets(kSampleVpcC);
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "a VP9 track with a real vpcC is admitted");
    if (prepared.outcome.asset != nullptr) {
      const wam::media::MediaTrackDescriptor& video =
          prepared.outcome.asset->descriptor()->tracks.front();
      expect(std::equal(video.codecConfiguration.begin(),
                        video.codecConfiguration.end(), kSampleVpcC.begin(),
                        kSampleVpcC.end(),
                        [](std::byte lhs, std::uint8_t rhs) {
                          return lhs == static_cast<std::byte>(rhs);
                        }),
             "a present vpcC is adopted byte-identically");
    }
  }
  {
    // A vpcC that contradicts the bitstream describes a different stream.
    FixtureSpec spec = vp9FixtureSpec();
    spec.includeVideoCodecPrivate = true;
    auto contradicting = kSampleVpcC;
    contradicting[4] = 2U;    // profile 2
    contradicting[6] = 0xA2U; // 10-bit
    spec.videoCodecPrivate = fromOctets(contradicting);
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a vpcC that contradicts the keyframe is not admitted");
  }
  {
    FixtureSpec spec = vp9FixtureSpec();
    spec.videoPixelWidth = 1280;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "PixelWidth must equal the VP9 bitstream's coded width exactly");
  }
  {
    FixtureSpec spec = vp9FixtureSpec();
    spec.videoKeyframePayload.clear();
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "VP9 with no readable keyframe header is not admitted");
  }
#if defined(WAM_ENABLE_SOFTWARE_VP8)
  {
    // A WebM-shaped VP8 track. RFC 6386 defines no configuration record at
    // all, so the facts come from the key frame header and a vpcC is
    // synthesized from them purely to keep VP8 inside the pipeline's
    // "codec configuration is nonempty and bounded" envelope.
    FixtureSpec spec = vp8FixtureSpec();
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "a VP8 track with no CodecPrivate is admitted from its bitstream");
    if (prepared.outcome.asset != nullptr) {
      const wam::media::MediaTrackDescriptor& video =
          prepared.outcome.asset->descriptor()->tracks.front();
      expect(video.codec == MediaCodec::Vp8 &&
                 video.codecConfigurationKind ==
                     MediaCodecConfigurationKind::VpcC &&
                 video.codecConfiguration.size() == kSampleVpcC.size(),
             "VP8 admission produces a twelve-byte synthesized vpcC");
      // A VPCodecConfigurationBox describes vp08 and vp09 alike, and both are
      // profile 0, 8-bit, 4:2:0 co-located, narrow range and unspecified
      // colour here, so the same geometry yields byte-identical records. The
      // codec is distinguished by the sample entry, not by this box.
      expect(std::equal(video.codecConfiguration.begin(),
                        video.codecConfiguration.end(), kSampleVpcC.begin(),
                        kSampleVpcC.end(),
                        [](std::byte lhs, std::uint8_t rhs) {
                          return lhs == static_cast<std::byte>(rhs);
                        }),
             "the synthesized VP8 vpcC matches the proven bitstream facts");
      expect(video.video && video.video->codedWidth ==
                                kSampleCodecEnvelopeWidth &&
                 video.video->codedHeight == kSampleCodecEnvelopeHeight &&
                 video.video->bitsPerComponent == 8U &&
                 video.video->sampleFormat ==
                     MediaVideoSampleFormat::Yuv420EightBit,
             "VP8 video format comes from the proven key frame header");
      // The bitstream states no colour description at all (RFC 6386 has one
      // colour space and no primaries or transfer syntax), so the container's
      // Colour element -- which this fixture writes as the BT.709 triple -- is
      // the only thing that can describe it.
      expect(video.video->colorPrimaries == MediaColorPrimaries::Bt709 &&
                 video.video->transferFunction ==
                     MediaTransferFunction::Bt709 &&
                 video.video->matrixCoefficients ==
                     MediaMatrixCoefficients::Bt709,
             "VP8 colour comes from the container, never from the bitstream");
    }
  }
  {
    // VP8 has no configuration record, so a V_VP8 track that carries one
    // describes something this decoder cannot honour. Refusing it outright is
    // what keeps such a mux distinguishable from a conforming one.
    FixtureSpec spec = vp8FixtureSpec();
    spec.includeVideoCodecPrivate = true;
    spec.videoCodecPrivate = fromOctets(kSampleVpcC);
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a VP8 track carrying a CodecPrivate is not admitted");
  }
  {
    FixtureSpec spec = vp8FixtureSpec();
    spec.videoPixelWidth = 1280;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "PixelWidth must equal the VP8 bitstream's coded width exactly");
  }
  {
    FixtureSpec spec = vp8FixtureSpec();
    spec.videoPixelHeight = 720;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "PixelHeight must equal the VP8 bitstream's coded height exactly");
  }
  {
    FixtureSpec spec = vp8FixtureSpec();
    spec.videoKeyframePayload.clear();
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "VP8 with no readable key frame header is not admitted");
  }
  {
    // The header is exactly ten bytes; a shorter random access point cannot
    // state a dimension and must fail closed rather than be extrapolated.
    FixtureSpec spec = vp8FixtureSpec();
    spec.videoKeyframePayload =
        fromOctets(std::span<const std::uint8_t>(kSampleVp8Keyframe).first(9));
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a VP8 key frame shorter than its header is refused");
  }
  {
    // A V_VP8 CodecID over blocks that are not VP8 at all.
    FixtureSpec spec;
    spec.videoCodecId = "V_VP8";
    spec.includeVideoCodecPrivate = false;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a VP8 track whose blocks are not VP8 is not admitted");
  }
#else
  {
    // Without the libvpx stage compiled in, V_VP8 must not even be named as a
    // video CodecID: admitting the track and then failing the open is a worse
    // fallback than never selecting it.
    FixtureSpec spec = vp8FixtureSpec();
    expectPrepareError(spec, MediaRefusalClass::TrackSelection,
                       "V_VP8 is not a selectable CodecID without libvpx");
  }
#endif
  {
    // AV1 keeps CodecPrivate mandatory: the av1C is the only fact source.
    FixtureSpec spec = av1FixtureSpec();
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "an AV1 track with a real av1C is admitted");
    if (prepared.outcome.asset != nullptr) {
      const wam::media::MediaTrackDescriptor& video =
          prepared.outcome.asset->descriptor()->tracks.front();
      expect(video.codec == MediaCodec::Av1 &&
                 video.codecConfigurationKind ==
                     MediaCodecConfigurationKind::Av1C &&
                 std::equal(video.codecConfiguration.begin(),
                            video.codecConfiguration.end(),
                            kSampleAv1C.begin(), kSampleAv1C.end(),
                            [](std::byte lhs, std::uint8_t rhs) {
                              return lhs == static_cast<std::byte>(rhs);
                            }),
             "the av1C is adopted byte-identically under Kind::Av1C");
      expect(video.video &&
                 video.video->codedWidth == kSampleCodecEnvelopeWidth &&
                 video.video->codedHeight == kSampleCodecEnvelopeHeight &&
                 video.video->sampleFormat ==
                     MediaVideoSampleFormat::Yuv420EightBit,
             "AV1 dimensions come from the Sequence Header OBU");
    }
  }
  {
    FixtureSpec spec = av1FixtureSpec();
    spec.includeVideoCodecPrivate = false;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "AV1 without CodecPrivate has no fact source");
  }
  {
    FixtureSpec spec = av1FixtureSpec();
    spec.videoPixelHeight = 1088;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "PixelHeight must equal the AV1 sequence header height exactly");
  }
  {
    // An avcC under V_AV1 must not reach the HEVC parser, which is what the
    // previous CodecID-to-kind ternary would have done for every non-AVC id.
    FixtureSpec spec;
    spec.videoCodecId = "V_AV1";
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an avcC record under an AV1 CodecID is not admitted");
  }
  {
    // Product decision: a file that carries audio the native path cannot
    // decode falls back as a whole file rather than preparing video-only.
    // Preparing video-only would play the file natively and completely
    // silently; mpv plays the same file with sound. This deliberately
    // replaces the previous contract, which admitted video-only whenever
    // audio was optional.
    //
    // WMA has no admitted Matroska audio identity.
    FixtureSpec spec;
    spec.audioCodecId = "A_WMA";
    expectPrepareError(
        spec, MediaRefusalClass::TrackSelection,
        "a document whose only audio is undecodable falls back whole-file");
  }
  {
    // The no-audio-track case is a different thing entirely and stays admitted
    // as the correct silent-video path.
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr &&
               prepared.outcome.asset->descriptor()->selectedAudio ==
                   std::nullopt,
           "a document with no audio track at all still prepares video-only");
  }
  {
    FixtureSpec spec;
    spec.audioCodecId = "A_WMA";
    MediaSourceOpenOptions options;
    options.selection.requireAudio = true;
    const PreparedFixture prepared = prepareFixture(spec, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error == MediaRefusalClass::TrackSelection,
           "requireAudio rejects a document whose audio codec is unsupported");
  }
  {
    // Every AAC track FFmpeg *encodes* -- as opposed to copies -- carries a
    // CodecDelay. 21,333,333 ns is one 1024-frame access unit at 48 kHz,
    // which is the only priming AAC-LC can have, and it is honoured as an
    // exact head trim.
    FixtureSpec spec;
    spec.audioCodecDelayNanoseconds = 21'333'333;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "an AAC track whose CodecDelay is exactly one access unit is now "
           "admitted");
  }
  {
    // The iPhone shape: Apple's AAC encoder primes 2112 frames, which is not
    // a whole access unit, and ffmpeg copies it into CodecDelay as
    // 44,000,000 ns at 48 kHz. It is a whole number of frames, so it is an
    // exact head trim and is admitted; the derived origin and grid offset
    // are the proof that the trim is the WHOLE delay.
    FixtureSpec spec;
    spec.audioCodecDelayNanoseconds = 44'000'000;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "an AAC track whose CodecDelay is 2112 frames (Apple priming) is "
           "admitted");
    if (prepared.outcome.asset != nullptr) {
      const MatroskaPlanOutcome planned = prepared.asset().planGeneration(
          MediaTime{0, 1}, MediaSeekMode::Accurate);
      const MediaTime start =
          planned.plan ? planned.plan->audioWindow.decodeStart : MediaTime{};
      expect(planned.plan.has_value() && start.valid() &&
                 static_cast<std::int64_t>(start.value) * 48'000 ==
                     -2112 * static_cast<std::int64_t>(start.timescale),
             "the 2112-frame delay becomes the audio window's exact negative "
             "decode start, -2112/48000");
    }
  }
  {
    // A value that is not a rounded whole frame count is priming this path
    // cannot prove, so the historic distrust is kept exactly where it is
    // still earned. 6,505,000 ns is 312.24 frames at 48 kHz.
    FixtureSpec spec;
    spec.audioCodecDelayNanoseconds = 6'505'000;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "an AAC CodecDelay that is not a whole number of frames falls back");
  }
  {
    // Past the ceiling: 9 access units at 48 kHz.
    FixtureSpec spec;
    spec.audioCodecDelayNanoseconds = 192'000'000;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an AAC CodecDelay past the head-trim ceiling falls "
                       "back");
  }
  {
    // A_AC3, A_EAC3, A_FLAC and A_MPEG/L3 are now selectable CodecIDs, so a
    // track carrying one reaches codec admission instead of failing track
    // selection. The default fixture's audio payload is not a syncframe of
    // any of them, so admission is what refuses it -- and the verdict moving
    // from TrackSelection to CodecConfiguration is the proof that selection
    // now admits the CodecID.
    for (const char *codecId : {"A_AC3", "A_EAC3", "A_MPEG/L3"}) {
      FixtureSpec spec;
      spec.audioCodecId = codecId;
      expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                         "a selectable AC-3/E-AC-3/MP3 CodecID falls back at "
                         "admission, not at track selection");
    }
    {
      // Diagnostic control for the loop above: with the default A_AAC CodecID
      // the identical document prepares, so the refusals are the new codecs'
      // admission gates and not something about the fixture.
      const PreparedFixture control = prepareFixture({});
      expect(control.outcome.status == MediaSourceOpenStatus::Ready,
             "the same document with A_AAC still prepares");
    }
  }
  {
    // WebM's audio codec set is Vorbis and Opus. AC-3, E-AC-3, FLAC and MP3
    // are legal in Matroska and NOT legal in WebM, so a file whose DocType
    // says "webm" while carrying one of them is malformed -- and admitting it
    // would mean this source plays a file no other WebM decoder would.
    //
    // The verdict is TrackSelection rather than CodecConfiguration, which is
    // the load-bearing half: the track is never SELECTED, so this is the
    // DocType allow-list refusing it and not the codec admission that the
    // Matroska-DocType cases above exercise.
    for (const char *codecId : {"A_AC3", "A_EAC3", "A_MPEG/L3", "A_FLAC"}) {
      FixtureSpec spec;
      spec.docType = "webm";
      spec.audioCodecId = codecId;
      expectPrepareError(spec, MediaRefusalClass::TrackSelection,
                         "AC-3, E-AC-3, MP3 and FLAC are not selectable in a "
                         "WebM DocType");
    }
    {
      // The same document in a Matroska DocType reaches codec admission, so
      // the refusal above is provably the DocType gate.
      FixtureSpec spec;
      spec.audioCodecId = "A_FLAC";
      expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                         "the identical A_FLAC track in a Matroska DocType "
                         "reaches codec admission instead");
    }
    {
      // AAC is not WebM-legal either, but it WAS selectable in a WebM DocType
      // before this work and the rule is deliberately not extended to it: a
      // consistent gate that turned working files into fallbacks would be a
      // worse trade than an inconsistent one that changes nothing it was not
      // asked to. This case pins that decision rather than describing the
      // format.
      FixtureSpec spec;
      spec.docType = "webm";
      const PreparedFixture prepared = prepareFixture(spec);
      expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
                 prepared.outcome.asset != nullptr,
             "AAC in a WebM DocType keeps preparing, exactly as before");
    }
    FixtureSpec flac;
    flac.audioCodecId = "A_FLAC";
    expectPrepareError(flac, MediaRefusalClass::CodecConfiguration,
                       "an A_FLAC track whose CodecPrivate is not a fLaC "
                       "stream header falls back at admission");
  }
  {
    FixtureSpec spec;
    spec.audioSeekPreRollNanoseconds = 80'000'000;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "a nonzero SeekPreRoll on an AAC track still falls back");
  }
  {
    // A_OPUS is now a decodable CodecID, so track selection admits it and the
    // verdict moves to codec admission -- which refuses a CodecPrivate that is
    // not an OpusHead identification header.
    FixtureSpec spec;
    spec.audioCodecId = "A_OPUS";
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "an Opus track whose CodecPrivate is not an OpusHead falls back");
  }
  {
    // A well-formed OpusHead whose pre-skip the container's CodecDelay does
    // not corroborate is refused rather than guessed at: every downstream trim
    // is derived from that one number.
    FixtureSpec spec;
    spec.audioCodecId = "A_OPUS";
    spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
    spec.audioCodecDelayNanoseconds = 6'500'000 + 100'000;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "an Opus track whose CodecDelay disagrees with its pre-skip falls "
        "back");
  }
  {
    FixtureSpec spec;
    spec.audioCodecId = "A_OPUS";
    spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "an Opus track with no CodecDelay at all falls back");
  }
  {
    // A_VORBIS is likewise a decodable CodecID now, so its refusals are codec
    // admission rather than track selection.
    FixtureSpec spec;
    spec.audioCodecId = "A_VORBIS";
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "a Vorbis track whose CodecPrivate is not Xiph-laced headers falls "
        "back");
  }
  {
    // Well-formed headers, but the container states no CodecDelay to
    // corroborate the one-block presentation offset the trim is derived from.
    FixtureSpec spec;
    spec.audioCodecId = "A_VORBIS";
    spec.audioCodecPrivate = vorbisCodecPrivate(0xBBU);
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "a Vorbis track with no CodecDelay at all falls back");
  }
  {
    // 0xB8 is blocksize0 256 / blocksize1 2048, what reference libvorbis
    // emits. Each packet's duration then comes from its mode, and this
    // fixture's setup header has no mode table to read it from, so it falls
    // back. tests/vorbis_variable_block_proof.py plays real ones.
    FixtureSpec spec;
    spec.audioCodecId = "A_VORBIS";
    spec.audioCodecPrivate = vorbisCodecPrivate(0xB8U);
    spec.audioCodecDelayNanoseconds = 21'333'333;
    expectPrepareError(
        spec, MediaRefusalClass::CodecConfiguration,
        "a Vorbis track with unequal block sizes and no readable mode table "
        "falls back");
  }
  {
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    MediaSourceOpenOptions options;
    options.selection.requireAudio = true;
    const PreparedFixture prepared = prepareFixture(spec, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error == MediaRefusalClass::TrackSelection,
           "requireAudio rejects a document with no audio track at all");
  }
  {
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr &&
               !prepared.outcome.asset->descriptor()->selectedAudio,
           "audio remains optional by default");
    if (prepared.outcome.asset != nullptr) {
      MatroskaGenerationPlan plan;
      expect(prepared.asset().makeAudioCursor(plan) == nullptr,
             "an audio cursor is unavailable without a selected audio track");
    }
  }
  {
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    expectPrepareError(spec, MediaRefusalClass::TrackSelection,
                       "requireVideo, which is the default, still rejects an "
                       "audio-only document");
  }
  {
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    expectPrepareError(spec, MediaRefusalClass::InvalidContainer,
                       "a Segment with no Tracks element is not a container");
  }
  {
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = true;
    expectPrepareError(spec, MediaRefusalClass::TrackSelection,
                       "a subtitle-only Tracks element admits no A/V output");
  }
  {
    // Audio-only Matroska (an MKA, or an audio-only MKV/WebM). The clock is
    // audio-authoritative in every generation, so dropping the video lane is
    // the simpler of the two degenerate cases: nothing has to stand in for the
    // missing authority. The Cue index stays selected-video-only and is
    // therefore empty here; the Block scan seeds off the Cluster directory
    // instead, which is what lets a Cue-less MKA seek at all.
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    MediaSourceOpenOptions options;
    options.selection.requireVideo = false;
    const PreparedFixture prepared = prepareFixture(spec, options);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr &&
               !prepared.outcome.asset->descriptor()->selectedVideo &&
               prepared.outcome.asset->descriptor()->selectedAudio.has_value(),
           "requireVideo false admits an audio-only document with no video "
           "lane");
    if (prepared.outcome.asset != nullptr) {
      expect(prepared.asset().cues().empty(),
             "an audio-only asset builds no selected-video Cue index");
      const MatroskaPlanOutcome planned = prepared.asset().planGeneration(
          MediaTime{0, 1}, MediaSeekMode::Accurate);
      expect(planned.status == MediaSourceOpenStatus::Ready &&
                 planned.plan.has_value(),
             "an audio-only generation plans off the Cluster directory");
      if (planned.plan) {
        expect(planned.plan->actualDecodeStart.valid() &&
                   planned.plan->actualDecodeStart.value >= 0,
               "an audio-only plan states a nonnegative decode start");
        expect(prepared.asset().makeVideoCursor(*planned.plan) == nullptr,
               "a video cursor is unavailable without a selected video track");
        expect(prepared.asset().makeAudioCursor(*planned.plan) != nullptr,
               "the audio cursor is the only lane an audio-only asset opens");
      }
    }
  }
  {
    MediaSourceOpenOptions options;
    options.selection.preferredVideo = 2;
    const PreparedFixture prepared = prepareFixture({}, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error == MediaRefusalClass::TrackSelection,
           "a preferred video track that names the audio track is rejected");
  }
  {
    MediaSourceOpenOptions options;
    options.selection.preferredAudio = 7;
    const PreparedFixture prepared = prepareFixture({}, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error == MediaRefusalClass::TrackSelection,
           "a preferred audio track that does not exist is rejected");
  }
  {
    MediaSourceOpenOptions options;
    options.selection.preferredSubtitle = 3;
    const PreparedFixture prepared = prepareFixture({}, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error == MediaRefusalClass::TrackSelection,
           "any requested subtitle selection is rejected in v1");
  }
  {
    MediaSourceOpenOptions options;
    options.selection.preferredVideo = 1;
    options.selection.preferredAudio = 2;
    const PreparedFixture prepared = prepareFixture({}, options);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready,
           "explicitly preferred existing tracks are honored");
  }
  {
    FixtureSpec spec;
    spec.audioChannels = 1;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "Channels must equal the ASC channel configuration");
  }
  {
    FixtureSpec spec;
    spec.audioSamplingFrequency = 44'100.0;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "SamplingFrequency must equal the ASC sampling rate");
  }
  {
    // BitDepth is a PCM field. On a compressed AAC track it is informational
    // and cannot affect the bitstream, the ASC, or the derived ES_Descriptor,
    // so its presence is admitted and simply ignored. FFmpeg writes
    // BitDepth=32 on every AAC track it muxes; rejecting it rejected
    // essentially all real AAC-in-Matroska.
    FixtureSpec spec;
    spec.audioBitDepth = 16;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "a compressed AAC track may declare an ignored BitDepth");
  }
  {
    FixtureSpec spec;
    spec.audioCodecPrivate = Bytes{std::byte{0x12}, std::byte{0x10}};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a non AAC-LC AudioSpecificConfig is not admitted");
  }
  {
    FixtureSpec spec;
    spec.videoPixelWidth = 1'279;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "PixelWidth must equal the SPS cropped luma width");
  }
  {
    FixtureSpec spec;
    spec.videoPixelHeight = 721;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "PixelHeight must equal the SPS cropped luma height");
  }
  {
    FixtureSpec spec;
    spec.videoCodecPrivate = Bytes(8, std::byte{0x01});
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a malformed avcC record fails codec admission");
  }
  {
    FixtureSpec spec;
    spec.videoInterlaced = 1;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "FlagInterlaced interlaced content is not admitted");
  }
  {
    FixtureSpec spec;
    spec.videoInterlaced = 2;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready,
           "FlagInterlaced progressive is admitted like an absent flag");
  }
  {
    FixtureSpec spec;
    spec.videoCodecDelayNanoseconds = 1;
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a nonzero CodecDelay on the selected video is refused");
  }
  {
    FixtureSpec spec;
    spec.videoPixelWidth = kSampleAvcWidth;
    MediaSourceOpenOptions options;
    options.limits.maximumCodedWidth = 640;
    const PreparedFixture prepared = prepareFixture(spec, options);
    expect(prepared.outcome.asset == nullptr &&
               prepared.outcome.error ==
                   MediaRefusalClass::CodecConfiguration,
           "a tightened coded-width limit rejects the 1280x720 record");
  }
}

// ---------------------------------------------------------------------------
// 4. Generation planning.
// ---------------------------------------------------------------------------

void expectAccuratePlan(const MatroskaPreparedAsset& asset, MediaTime target,
                        std::uint64_t expectedCueTick, const char* message) {
  const MatroskaPlanOutcome outcome =
      asset.planGeneration(target, MediaSeekMode::Accurate);
  bool matched = outcome.status == MediaSourceOpenStatus::Ready && outcome.plan;
  if (matched) {
    const MatroskaGenerationPlan& plan = *outcome.plan;
    const auto ceiling =
        wam::media::audioFrameAtOrAfter(target, kAudioSampleRate);
    const auto order =
        wam::media::compareMediaTime(plan.actualDecodeStart, target);
    matched = plan.requestedTarget == target &&
              plan.mode == MediaSeekMode::Accurate &&
              plan.actualDecodeStart == tickTime(
                  static_cast<std::int64_t>(expectedCueTick)) &&
              order && *order != wam::media::MediaTimeOrder::Greater &&
              ceiling && plan.audioWindow.presentationStart == *ceiling;
    // decodeStart names the first access unit the audio cursor actually
    // emits, which is the planned ordinal itself, not the first AU of the
    // Block containing it (those disagree on any mid-Block landing).
    const std::uint64_t audibleOrdinal =
        static_cast<std::uint64_t>(
            *wam::media::exactAudioFrameIndex(*ceiling, kAudioSampleRate)) /
        kAacLcSamplesPerAccessUnit;
    // A non-origin generation stages two whole access units of decoder
    // priming ahead of the first audible frame; at the origin there is
    // nothing earlier to stage.
    const std::uint64_t expectedOrdinal =
        audibleOrdinal >= 2U ? audibleOrdinal - 2U : 0U;
    matched = matched &&
              plan.audioWindow.decodeStart ==
                  audioGridTime(plan.audioAccessUnitOrdinal) &&
              plan.audioAccessUnitOrdinal == expectedOrdinal &&
              plan.audioWindow.startsAtStreamOrigin == (expectedOrdinal == 0U);
  }
  expect(matched, message);
}

void testLeadingAudioOrdinal() {
  FixtureSpec spec;
  spec.audioFirstOrdinal = 1;
  const auto prepared = prepareFixture(spec);
  expect(prepared.outcome.asset != nullptr, "leading AAC fixture prepares");
  if (!prepared.outcome.asset) return;
  for (const MediaTime target : {MediaTime{0,1}, MediaTime{1,100}, MediaTime{1,2}}) {
    const auto outcome = prepared.asset().planGeneration(target, MediaSeekMode::Accurate);
    expect(outcome.plan.has_value(), "leading AAC plans without scanning for missing ordinal zero");
    if (outcome.plan) {
      expect(outcome.plan->audioAccessUnitOrdinal >= 1, "preroll clamps to first present AU");
      expect(compareMediaTime(outcome.plan->audioWindow.mediaStart, MediaTime{21,1000}) == wam::media::MediaTimeOrder::Equal, "leading silence stays declared");
      expect(compareMediaTime(outcome.plan->audioWindow.presentationStart, MediaTime{21,1000}) != wam::media::MediaTimeOrder::Less,
             "PCM publication starts after declared silence");
      expect(outcome.plan->audioWindow.startsAtStreamOrigin ==
             (outcome.plan->audioAccessUnitOrdinal == 1), "origin means first present packet");
    }
  }
}

void testMissingAudioOrdinalFailsFast() {
  FixtureSpec spec;
  spec.clusterTimestamps.clear();
  for (unsigned i=0;i<100;++i) spec.clusterTimestamps.push_back(i*500);
  spec.durationTicks=50000;
  spec.audioOmitOrdinal=4; // The second laced Block; leave a hole before ordinal 8.
  const auto prepared=prepareFixture(spec);
  expect(prepared.outcome.asset != nullptr, "missing-interior-AU fixture prepares");
  if (!prepared.outcome.asset) return;
  const auto before=prepared.reader->reads;
  const auto result=prepared.asset().planGeneration({6*1024,48000},MediaSeekMode::Accurate);
  expect(!result.plan, "absent preroll ordinal fails rather than selecting a later packet");
  expect(prepared.reader->reads-before < 200, "missing ordinal stops at first later block, not the file tail");
}

void testAccuratePlanning() {
  const PreparedFixture prepared = prepareFixture({});
  if (prepared.outcome.asset == nullptr) {
    expect(false, "accurate planning fixture prepares");
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();

  expectAccuratePlan(asset, MediaTime{0, 1}, 0,
                     "accurate plan at zero uses the first cue exactly");
  expectAccuratePlan(asset, MediaTime{1, 10}, 0,
                     "accurate target before the second cue keeps cue zero");
  expectAccuratePlan(asset, MediaTime{1, 2}, 500,
                     "accurate target exactly on a cue selects that cue");
  expectAccuratePlan(asset, MediaTime{3, 4}, 500,
                     "accurate target between cues selects the earlier cue");
  expectAccuratePlan(asset, MediaTime{1, 1}, 1'000,
                     "accurate target on the last cue selects the last cue");
  expectAccuratePlan(asset, MediaTime{5, 4}, 1'000,
                     "accurate target after the last cue selects the last cue");

  // A = ceil(T * R) / R exactly, including a target that is one PCM frame
  // above an access-unit boundary.
  const MediaTime justAfterFrame{48'001, 96'000};
  const MatroskaPlanOutcome fractional =
      asset.planGeneration(justAfterFrame, MediaSeekMode::Accurate);
  expect(fractional.plan &&
             fractional.plan->audioWindow.presentationStart ==
                 MediaTime{24'001, 48'000},
         "an off-grid accurate target rounds the audio window up one frame");

  const MatroskaPlanOutcome onFrame =
      asset.planGeneration(MediaTime{24'000, 48'000}, MediaSeekMode::Accurate);
  expect(onFrame.plan &&
             onFrame.plan->audioWindow.presentationStart == MediaTime{1, 2},
         "an on-grid accurate target keeps its exact audio presentation start");

  const MatroskaPlanOutcome origin =
      asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
  expect(origin.plan && origin.plan->audioWindow.startsAtStreamOrigin &&
             origin.plan->audioAccessUnitOrdinal == 0 &&
             origin.plan->audioFrameIndex == 0 &&
             origin.plan->videoClusterIndex == 0,
         "planning at zero reports the stream origin window");

  const MatroskaPlanOutcome late =
      asset.planGeneration(MediaTime{5, 4}, MediaSeekMode::Accurate);
  expect(late.plan && !late.plan->audioWindow.startsAtStreamOrigin &&
             late.plan->audioClusterIndex >= 2 &&
             late.plan->videoClusterIndex == 2,
         "a late accurate target stages from the last cue's cluster");

  expect(asset.planGeneration(MediaTime{3, 2}, MediaSeekMode::Accurate)
                 .error == MediaRefusalClass::InvalidTimeline &&
             asset.planGeneration(MediaTime{2, 1}, MediaSeekMode::Accurate)
                     .error == MediaRefusalClass::InvalidTimeline,
         "targets at or beyond the finite duration are refused");
  expect(asset.planGeneration(MediaTime{-1, 1'000}, MediaSeekMode::Accurate)
                 .error == MediaRefusalClass::InvalidTimeline &&
             asset.planGeneration(MediaTime{1, 0}, MediaSeekMode::Accurate)
                     .error == MediaRefusalClass::InvalidTimeline,
         "negative and invalid targets are refused");
}

void testKeyFramePlanning() {
  const PreparedFixture prepared = prepareFixture({});
  if (prepared.outcome.asset == nullptr) {
    expect(false, "key-frame planning fixture prepares");
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();

  struct Case {
    MediaTime target;
    std::uint64_t cueTick;
    const char* message;
  };
  const std::array<Case, 5> cases{
      Case{MediaTime{0, 1}, 0,
           "key-frame plan at zero pins A = D = the origin RAP"},
      Case{MediaTime{1, 10}, 0,
           "key-frame plan before the second cue pins A = D = cue zero"},
      Case{MediaTime{1, 2}, 500,
           "key-frame plan exactly on a cue pins A = D = that RAP"},
      Case{MediaTime{3, 4}, 500,
           "key-frame plan between cues pins A = D = the earlier RAP"},
      Case{MediaTime{5, 4}, 1'000,
           "key-frame plan after the last cue pins A = D = the last RAP"}};
  for (const Case& item : cases) {
    const MatroskaPlanOutcome outcome =
        asset.planGeneration(item.target, MediaSeekMode::KeyFrame);
    bool matched = outcome.status == MediaSourceOpenStatus::Ready && outcome.plan;
    if (matched) {
      const MatroskaGenerationPlan& plan = *outcome.plan;
      const MediaTime rap = tickTime(static_cast<std::int64_t>(item.cueTick));
      const auto sameStart = wam::media::compareMediaTime(
          plan.audioWindow.presentationStart, plan.actualDecodeStart);
      const auto decodeOrder = wam::media::compareMediaTime(
          plan.audioWindow.decodeStart, plan.audioWindow.presentationStart);
      matched = plan.mode == MediaSeekMode::KeyFrame &&
                plan.actualDecodeStart == rap &&
                sameStart && *sameStart == wam::media::MediaTimeOrder::Equal &&
                decodeOrder &&
                *decodeOrder != wam::media::MediaTimeOrder::Greater;
    }
    expect(matched, item.message);
  }

  const MatroskaPlanOutcome accurate =
      asset.planGeneration(MediaTime{3, 4}, MediaSeekMode::Accurate);
  const MatroskaPlanOutcome keyFrame =
      asset.planGeneration(MediaTime{3, 4}, MediaSeekMode::KeyFrame);
  expect(accurate.plan && keyFrame.plan &&
             accurate.plan->actualDecodeStart ==
                 keyFrame.plan->actualDecodeStart &&
             accurate.plan->videoBlockOffset ==
                 keyFrame.plan->videoBlockOffset &&
             accurate.plan->audioWindow.presentationStart !=
                 keyFrame.plan->audioWindow.presentationStart,
         "both modes share the video RAP and differ only in the audio window");
}

void testPlanningRejectsNonRandomAccessCue() {
  FixtureSpec spec;
  spec.cues = CueVariant::NonKeyFrameTarget;
  const PreparedFixture prepared = prepareFixture(spec);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready,
         "a cue that names a non-key block still prepares structurally");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  const MatroskaPlanOutcome outcome =
      prepared.asset().planGeneration(MediaTime{0, 1}, MediaSeekMode::KeyFrame);
  expect(outcome.status != MediaSourceOpenStatus::Ready &&
             outcome.error == MediaRefusalClass::InvalidCue,
         "planning proves the cue block really is a random access point");
}

// A pictures-only consumer (the QuickLook thumbnail) asks for no audio, so a
// soundtrack this build cannot decode must not refuse the file there.
void testIgnoredAudioIsNotJudged() {
  FixtureSpec spec;
  spec.audioCodecId = "A_DTS";
  MediaSourceOpenOptions options;
  options.selection.ignoreAudio = true;
  const PreparedFixture prepared = prepareFixture(spec, options);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.asset != nullptr &&
             prepared.asset().descriptor()->selectedVideo &&
             !prepared.asset().descriptor()->selectedAudio,
         "ignoring audio admits a DTS-audio Matroska as video only");
  if (prepared.outcome.asset == nullptr) {
    std::cerr << "  " << prepared.outcome.message << '\n';
  }
}

void testPlanningWithoutAudio() {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  const PreparedFixture prepared = prepareFixture(spec);
  if (prepared.outcome.asset == nullptr) {
    expect(false, "video-only planning fixture prepares");
    return;
  }
  const MatroskaPlanOutcome outcome = prepared.asset().planGeneration(
      MediaTime{3, 4}, MediaSeekMode::Accurate);
  expect(outcome.status == MediaSourceOpenStatus::Ready && outcome.plan &&
             outcome.plan->audioWindow == MediaAudioGenerationWindow{} &&
             outcome.plan->audioAccessUnitOrdinal == 0,
         "a video-only plan carries the empty audio window encoding");
}

// ---------------------------------------------------------------------------
// 5. Payload-free capacity-one cursors.
// ---------------------------------------------------------------------------

const MatroskaCompressedSample* sampleOf(const MatroskaCursorReadResult& result) {
  return std::get_if<MatroskaCompressedSample>(&result);
}

void testVideoCursor() {
  FixtureSpec cursorSpec;
  // One deliberately large frame proves the cursor never copies payloads.
  cursorSpec.largeVideoFrameBytes = 150'000;
  const PreparedFixture prepared = prepareFixture(cursorSpec);
  if (prepared.outcome.asset == nullptr) {
    expect(false, "video cursor fixture prepares");
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();
  const Fixture& fixture = prepared.fixture;
  const MatroskaPlanOutcome plan =
      asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::KeyFrame);
  expect(plan.plan.has_value(), "video cursor plan is available");
  if (!plan.plan) {
    return;
  }
  auto cursor = asset.makeVideoCursor(*plan.plan);
  expect(cursor != nullptr, "video cursor is created from its plan");
  if (cursor == nullptr) {
    return;
  }

  expect(fixture.videoBlocks.size() == 15U,
         "the video cursor fixture holds every planned Block");
  const auto readsBefore = prepared.reader->totalRead;
  std::size_t index = 0;
  bool exact = true;
  bool sawKeyFrame = false;
  bool sawVfrDuration = false;
  bool sawDefaultDuration = false;
  bool sawInvisible = false;
  bool sawDiscardable = false;
  bool sawReordered = false;
  while (index < fixture.videoBlocks.size()) {
    const MatroskaCursorReadResult result = cursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    if (sample == nullptr) {
      exact = false;
      break;
    }
    const BlockFacts& facts = fixture.videoBlocks[index];
    const MediaTime expectedDuration =
        facts.durationTicks
            ? tickTime(static_cast<std::int64_t>(*facts.durationTicks))
            : reducedTime(kVideoDefaultDurationNanoseconds, 1'000'000'000U);
    exact = exact && sample->track == 1 &&
            sample->kind == MediaSampleKind::EncodedVideo &&
            sample->frameCount == 1 &&
            sample->frames[0] == FrameRange{facts.frames[0]} &&
            sample->aggregateBytes ==
                static_cast<std::size_t>(facts.frames[0].size) &&
            sample->presentationTime == tickTime(facts.tick) &&
            sample->duration == expectedDuration &&
            sample->keyFrame == facts.keyFrame &&
            sample->invisible == facts.invisible &&
            sample->discardable == facts.discardable &&
            !sample->decodeTime.valid();
    sawKeyFrame = sawKeyFrame || sample->keyFrame;
    sawVfrDuration = sawVfrDuration || facts.durationTicks.has_value();
    sawDefaultDuration =
        sawDefaultDuration || (!facts.durationTicks && !sample->keyFrame);
    sawInvisible = sawInvisible || sample->invisible;
    sawDiscardable = sawDiscardable || sample->discardable;
    sawReordered = sawReordered || (!sample->keyFrame && !sample->invisible &&
                                    !sample->discardable);
    ++index;
  }
  expect(exact && index == fixture.videoBlocks.size(),
         "the video cursor emits every block with exact ranges and timing");
  expect(sawKeyFrame && sawVfrDuration && sawDefaultDuration && sawInvisible &&
             sawDiscardable && sawReordered,
         "the video walk covers RAP, VFR, DefaultDuration, and flag variants");
  expect(std::holds_alternative<MatroskaCursorEnd>(cursor->readNext()) &&
             std::holds_alternative<MatroskaCursorEnd>(cursor->readNext()),
         "the video cursor reports an idempotent end of stream");

  // A complete payload-free walk reads element headers and bounded prefixes
  // only, so it can never approach the single 150,000-byte frame it crossed.
  expect(prepared.reader->totalRead - readsBefore <
             cursorSpec.largeVideoFrameBytes / 4U,
         "cursor reads stay structural instead of copying frame payloads");

  const MatroskaPlanOutcome middle =
      asset.planGeneration(MediaTime{1, 2}, MediaSeekMode::KeyFrame);
  expect(middle.plan.has_value(), "middle-cluster plan is available");
  if (!middle.plan) {
    return;
  }
  auto middleCursor = asset.makeVideoCursor(*middle.plan);
  expect(middleCursor != nullptr, "middle video cursor is created");
  if (middleCursor == nullptr) {
    return;
  }
  const BlockFacts* planned =
      fixture.videoBlockAt(middle.plan->videoBlockOffset);
  const MatroskaCursorReadResult first = middleCursor->readNext();
  const MatroskaCompressedSample* firstSample = sampleOf(first);
  expect(planned != nullptr && firstSample != nullptr &&
             firstSample->presentationTime == MediaTime{1, 2} &&
             firstSample->presentationTime == middle.plan->actualDecodeStart &&
             firstSample->keyFrame &&
             firstSample->frames[0] == FrameRange{planned->frames[0]},
         "a seeked video cursor starts exactly at its planned RAP block");
  std::size_t expectedRemaining = 0;
  for (const BlockFacts& block : fixture.videoBlocks) {
    if (block.containerOffset > middle.plan->videoBlockOffset) {
      ++expectedRemaining;
    }
  }
  std::size_t remaining = 0;
  while (sampleOf(middleCursor->readNext()) != nullptr) {
    ++remaining;
    if (remaining > fixture.videoBlocks.size()) {
      break;
    }
  }
  expect(remaining == expectedRemaining && expectedRemaining != 0,
         "a seeked video cursor emits exactly the remaining blocks");
}

void testAudioCursorLacingAndGrid() {
  const PreparedFixture prepared = prepareFixture({});
  if (prepared.outcome.asset == nullptr) {
    expect(false, "audio cursor fixture prepares");
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();
  const Fixture& fixture = prepared.fixture;
  const MatroskaPlanOutcome plan =
      asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
  expect(plan.plan.has_value(), "audio cursor plan is available");
  if (!plan.plan) {
    return;
  }
  auto cursor = asset.makeAudioCursor(*plan.plan);
  expect(cursor != nullptr, "audio cursor is created from its plan");
  if (cursor == nullptr) {
    return;
  }

  expect(fixture.audioBlocks.size() == 23U,
         "the audio cursor fixture holds every planned AAC Block");
  std::uint64_t ordinal = 0;
  std::size_t index = 0;
  bool exact = true;
  bool sawLaced = false;
  bool sawUnlaced = false;
  std::vector<std::uint16_t> observedFrameCounts;
  while (index < fixture.audioBlocks.size()) {
    const MatroskaCursorReadResult result = cursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    if (sample == nullptr) {
      exact = false;
      break;
    }
    const BlockFacts& facts = fixture.audioBlocks[index];
    exact = exact && sample->track == 2 &&
            sample->kind == MediaSampleKind::EncodedAudio &&
            sample->frameCount == facts.frameCount &&
            facts.firstOrdinal == ordinal &&
            sample->presentationTime == audioGridTime(ordinal) &&
            sample->duration ==
                reducedTime(static_cast<std::uint64_t>(sample->frameCount) *
                                kAacLcSamplesPerAccessUnit,
                            kAudioSampleRate) &&
            sample->keyFrame == false && !sample->decodeTime.valid();
    std::size_t aggregate = 0;
    for (std::uint16_t frame = 0; frame < sample->frameCount; ++frame) {
      exact = exact && frame < facts.frames.size() &&
              sample->frames[frame] == FrameRange{facts.frames[frame]};
      aggregate += static_cast<std::size_t>(facts.frames[frame].size);
    }
    exact = exact && sample->aggregateBytes == aggregate;
    sawLaced = sawLaced || sample->frameCount > 1;
    sawUnlaced = sawUnlaced || sample->frameCount == 1;
    if (observedFrameCounts.size() < 4U) {
      observedFrameCounts.push_back(sample->frameCount);
    }
    ordinal += sample->frameCount;
    ++index;
  }
  expect(exact && index == fixture.audioBlocks.size(),
         "every laced AAC block yields exact per-frame ranges and grid times");
  // The fixture cycles fixed(4), Xiph(4), EBML(3), and unlaced(1) blocks.
  expect(sawLaced && sawUnlaced &&
             observedFrameCounts ==
                 std::vector<std::uint16_t>{4, 4, 3, 1},
         "the audio walk covers fixed, Xiph, EBML, and unlaced blocks");
  expect(std::holds_alternative<MatroskaCursorEnd>(cursor->readNext()),
         "the audio cursor reports end of stream after the last block");

  // The ordinal grid is the deterministic ties-to-even quantization; these
  // exact ticks are the ones written into the fixture.
  expect(fixture.audioBlocks.size() > 4 && fixture.audioBlocks[0].tick == 0 &&
             fixture.audioBlocks[1].tick == 85 &&
             fixture.audioBlocks[2].tick == 171 &&
             fixture.audioBlocks[3].tick == 235,
         "fixture AAC block ticks are the exact quantized grid positions");

  const MatroskaPlanOutcome mid =
      asset.planGeneration(MediaTime{3, 4}, MediaSeekMode::Accurate);
  expect(mid.plan.has_value(), "mid-stream audio plan is available");
  if (!mid.plan) {
    return;
  }
  auto midCursor = asset.makeAudioCursor(*mid.plan);
  expect(midCursor != nullptr, "mid-stream audio cursor is created");
  if (midCursor == nullptr) {
    return;
  }
  const MatroskaCursorReadResult first = midCursor->readNext();
  const MatroskaCompressedSample* firstSample = sampleOf(first);
  const BlockFacts* startBlock = nullptr;
  for (const BlockFacts& block : fixture.audioBlocks) {
    if (block.containerOffset == mid.plan->audioBlockOffset) {
      startBlock = &block;
    }
  }
  expect(firstSample != nullptr && startBlock != nullptr &&
             firstSample->presentationTime ==
                 audioGridTime(mid.plan->audioAccessUnitOrdinal) &&
             firstSample->frameCount ==
                 startBlock->frameCount - mid.plan->audioFrameIndex &&
             firstSample->frames[0] ==
                 FrameRange{startBlock->frames[mid.plan->audioFrameIndex]},
         "a mid-block audio seek drops exactly the access units before it");

  std::uint64_t continued = mid.plan->audioAccessUnitOrdinal +
                            (firstSample != nullptr ? firstSample->frameCount
                                                    : 0U);
  bool continuous = firstSample != nullptr;
  while (continuous) {
    const MatroskaCursorReadResult result = midCursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    if (sample == nullptr) {
      continuous = std::holds_alternative<MatroskaCursorEnd>(result);
      break;
    }
    continuous = sample->presentationTime == audioGridTime(continued);
    continued += sample->frameCount;
  }
  expect(continuous,
         "the AAC ordinal grid advances exactly across cluster boundaries");
}

void testCursorSampleLimits() {
  FixtureSpec spec;
  MediaSourceOpenOptions options;
  options.limits.maximumAudioSampleBytes = 12;
  const PreparedFixture prepared = prepareFixture(spec, options);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready,
         "a tightened audio byte cap still prepares the document");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
      MediaTime{0, 1}, MediaSeekMode::Accurate);
  if (!plan.plan) {
    expect(false, "capped audio plan is available");
    return;
  }
  auto cursor = prepared.asset().makeAudioCursor(*plan.plan);
  if (cursor == nullptr) {
    expect(false, "capped audio cursor is created");
    return;
  }
  const MatroskaCursorReadResult result = cursor->readNext();
  const auto* failure = std::get_if<MatroskaCursorFailure>(&result);
  expect(failure != nullptr &&
             failure->error == MediaRefusalClass::SampleLimit,
         "a laced AAC block over the aggregate byte cap fails SampleLimit");

  MediaSourceOpenOptions videoOptions;
  videoOptions.limits.maximumVideoSampleBytes = 4;
  const PreparedFixture cappedVideo = prepareFixture(spec, videoOptions);
  expect(cappedVideo.outcome.asset == nullptr &&
             cappedVideo.outcome.error == MediaRefusalClass::SampleLimit,
         "a cue-targeted video block over its byte cap fails SampleLimit");
}

// ---------------------------------------------------------------------------
// 6. Exact payload copies.
// ---------------------------------------------------------------------------

void testCopyRanges() {
  FixtureSpec spec;
  spec.largeVideoFrameBytes = 150'000;
  const PreparedFixture prepared = prepareFixture(spec);
  if (prepared.outcome.asset == nullptr) {
    expect(false, "copy fixture prepares");
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();
  const Fixture& fixture = prepared.fixture;

  const BlockFacts* large = nullptr;
  for (const BlockFacts& block : fixture.videoBlocks) {
    if (block.frames[0].size == spec.largeVideoFrameBytes) {
      large = &block;
      break;
    }
  }
  expect(large != nullptr, "the fixture contains the large video frame");
  if (large == nullptr) {
    return;
  }

  const std::array<FrameRange, 1> single{FrameRange{large->frames[0]}};
  std::vector<std::byte> destination(spec.largeVideoFrameBytes);
  const auto readsBefore = prepared.reader->readSizes.size();
  MediaRefusalClass error = MediaRefusalClass::Io;
  const bool copied = asset.copyRanges(single, destination, {}, &error);
  expect(copied && error == MediaRefusalClass::None,
         "a large frame copies successfully");
  bool identical = copied;
  for (std::size_t index = 0; identical && index < destination.size();
       ++index) {
    identical = destination[index] ==
                fixture.bytes[static_cast<std::size_t>(
                    large->frames[0].offset) + index];
  }
  expect(identical, "the copied bytes equal the exact document bytes");

  std::vector<std::size_t> sizes;
  std::vector<std::uint64_t> offsets;
  for (std::size_t index = readsBefore;
       index < prepared.reader->readSizes.size(); ++index) {
    sizes.push_back(prepared.reader->readSizes[index]);
    offsets.push_back(prepared.reader->readOffsets[index]);
  }
  const std::size_t chunk = 64U * 1024U;
  bool splitting = sizes.size() == 3U && sizes[0] == chunk &&
                   sizes[1] == chunk &&
                   sizes[2] == spec.largeVideoFrameBytes - 2U * chunk;
  if (splitting) {
    splitting = offsets[0] == large->frames[0].offset &&
                offsets[1] == large->frames[0].offset + chunk &&
                offsets[2] == large->frames[0].offset + 2U * chunk;
  }
  expect(splitting, "copies are split into consecutive 64 KiB reads");

  const BlockFacts* laced = nullptr;
  for (const BlockFacts& block : fixture.audioBlocks) {
    if (block.frameCount == 4 && block.frames[0].size != block.frames[1].size) {
      laced = &block;
      break;
    }
  }
  expect(laced != nullptr, "the fixture contains a Xiph-laced audio block");
  if (laced != nullptr) {
    std::vector<FrameRange> ranges;
    std::size_t total = 0;
    for (const ByteRange frame : laced->frames) {
      ranges.push_back(FrameRange{frame});
      total += static_cast<std::size_t>(frame.size);
    }
    std::vector<std::byte> concatenated(total);
    MediaRefusalClass laceError = MediaRefusalClass::Io;
    const bool laceCopied =
        asset.copyRanges(ranges, concatenated, {}, &laceError);
    bool exact = laceCopied && laceError == MediaRefusalClass::None;
    std::size_t cursor = 0;
    for (const ByteRange frame : laced->frames) {
      for (std::uint64_t index = 0; exact && index < frame.size; ++index) {
        exact = concatenated[cursor + static_cast<std::size_t>(index)] ==
                fixture.bytes[static_cast<std::size_t>(frame.offset + index)];
      }
      cursor += static_cast<std::size_t>(frame.size);
    }
    expect(exact, "laced frames copy as an exact ordered concatenation");
  }

  MediaRefusalClass shortError = MediaRefusalClass::None;
  std::vector<std::byte> tooSmall(4);
  expect(!asset.copyRanges(single, tooSmall, {}, &shortError) &&
             shortError == MediaRefusalClass::InvalidRequest,
         "a destination smaller than the ranges is refused");
  const std::array<FrameRange, 2> doubled{FrameRange{large->frames[0]},
                                          FrameRange{large->frames[0]}};
  MediaRefusalClass aggregateError = MediaRefusalClass::None;
  expect(!asset.copyRanges(doubled, destination, {}, &aggregateError) &&
             aggregateError == MediaRefusalClass::SampleLimit,
         "ranges whose running total passes the destination fail SampleLimit");
  MediaRefusalClass longError = MediaRefusalClass::None;
  std::vector<std::byte> tooLarge(spec.largeVideoFrameBytes + 1U);
  expect(!asset.copyRanges(single, tooLarge, {}, &longError) &&
             longError == MediaRefusalClass::InvalidRequest,
         "a destination larger than the ranges is refused");
  MediaRefusalClass emptyError = MediaRefusalClass::Io;
  expect(asset.copyRanges({}, {}, {}, &emptyError) &&
             emptyError == MediaRefusalClass::None,
         "an empty copy request succeeds without any read");

  std::atomic<bool> cancelled{false};
  const CancellationToken token{&cancelled, atomicCancellation};
  prepared.reader->cancellation = &cancelled;
  prepared.reader->cancelAtRead = prepared.reader->reads + 1U;
  MediaRefusalClass cancelError = MediaRefusalClass::None;
  const bool cancelledCopy =
      asset.copyRanges(single, destination, token, &cancelError);
  prepared.reader->cancelAtRead = 0;
  prepared.reader->cancellation = nullptr;
  expect(!cancelledCopy && cancelError == MediaRefusalClass::Cancelled,
         "cancellation between split reads reports Cancelled exactly");

  std::atomic<bool> preCancelled{true};
  MediaRefusalClass preError = MediaRefusalClass::None;
  expect(!asset.copyRanges(single, destination,
                           {&preCancelled, atomicCancellation}, &preError) &&
             preError == MediaRefusalClass::Cancelled,
         "an already cancelled copy performs no read");

  std::atomic<bool> lateCancelled{false};
  const std::array<FrameRange, 1> tiny{
      FrameRange{fixture.videoBlocks.front().frames[0]}};
  std::vector<std::byte> tinyDestination(
      static_cast<std::size_t>(tiny[0].bytes.size));
  prepared.reader->cancellation = &lateCancelled;
  prepared.reader->cancelAtRead = prepared.reader->reads + 1U;
  MediaRefusalClass lateError = MediaRefusalClass::None;
  const bool lateCopy = asset.copyRanges(
      tiny, tinyDestination, {&lateCancelled, atomicCancellation}, &lateError);
  prepared.reader->cancelAtRead = 0;
  prepared.reader->cancellation = nullptr;
  expect(!lateCopy && lateError == MediaRefusalClass::Cancelled,
         "cancellation raised by the final read still reports Cancelled");

  prepared.reader->shrink();
  MediaRefusalClass changedError = MediaRefusalClass::None;
  expect(!asset.copyRanges(single, destination, {}, &changedError) &&
             changedError == MediaRefusalClass::FileChanged,
         "a shrunken reader fails the copy with FileChanged");
  prepared.reader->restore();

  prepared.reader->failAtRead = prepared.reader->reads + 1U;
  MediaRefusalClass ioError = MediaRefusalClass::None;
  expect(!asset.copyRanges(single, destination, {}, &ioError) &&
             ioError == MediaRefusalClass::Io,
         "a failing read reports Io while the reader identity is unchanged");
  prepared.reader->failAtRead = 0;

  MediaRefusalClass recoveredError = MediaRefusalClass::Io;
  expect(asset.copyRanges(single, destination, {}, &recoveredError) &&
             recoveredError == MediaRefusalClass::None,
         "the asset remains usable after a failed copy");
}

// ---------------------------------------------------------------------------
// 7. Mutation and cancellation proofs.
// ---------------------------------------------------------------------------

void testMutationAndCancellation() {
  {
    const PreparedFixture prepared = prepareFixture({});
    if (prepared.outcome.asset == nullptr) {
      expect(false, "mutation fixture prepares");
      return;
    }
    const MatroskaPreparedAsset& asset = prepared.asset();
    const MatroskaPlanOutcome plan =
        asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
    if (!plan.plan) {
      expect(false, "mutation fixture plans");
      return;
    }
    auto cursor = asset.makeVideoCursor(*plan.plan);
    if (cursor == nullptr) {
      expect(false, "mutation fixture cursor is created");
      return;
    }
    expect(sampleOf(cursor->readNext()) != nullptr,
           "the cursor emits one sample before the reader mutates");
    prepared.reader->grow();
    const MatroskaCursorReadResult grown = cursor->readNext();
    const auto* grownFailure = std::get_if<MatroskaCursorFailure>(&grown);
    expect(grownFailure != nullptr &&
               grownFailure->error == MediaRefusalClass::FileChanged,
           "a grown reader stops the cursor with FileChanged");
    expect(asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate)
                   .error == MediaRefusalClass::FileChanged,
           "planning against a grown reader fails with FileChanged");
    prepared.reader->restore();
    prepared.reader->shrink();
    const MatroskaCursorReadResult shrunk = cursor->readNext();
    const auto* shrunkFailure = std::get_if<MatroskaCursorFailure>(&shrunk);
    expect(shrunkFailure != nullptr &&
               shrunkFailure->error == MediaRefusalClass::FileChanged,
           "a shrunken reader stops the cursor with FileChanged");
    prepared.reader->restore();
    expect(sampleOf(cursor->readNext()) != nullptr,
           "a restored reader lets the same cursor continue deterministically");
  }
  {
    const PreparedFixture prepared = prepareFixture({});
    if (prepared.outcome.asset == nullptr) {
      return;
    }
    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{0, 1}, MediaSeekMode::Accurate);
    if (!plan.plan) {
      return;
    }
    auto cursor = prepared.asset().makeVideoCursor(*plan.plan);
    if (cursor == nullptr) {
      return;
    }
    prepared.reader->failAtRead = prepared.reader->reads + 1U;
    const MatroskaCursorReadResult result = cursor->readNext();
    const auto* failure = std::get_if<MatroskaCursorFailure>(&result);
    expect(failure != nullptr && failure->error == MediaRefusalClass::Io,
           "a failing read stops the cursor with Io and no undefined behavior");
    prepared.reader->failAtRead = 0;
  }
  {
    Fixture fixture = buildFixture({});
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    std::atomic<bool> cancelled{true};
    const auto outcome = prepareMatroska(reader, kFixturePath, {},
                                         {&cancelled, atomicCancellation});
    expect(outcome.status == MediaSourceOpenStatus::Cancelled &&
               outcome.error == MediaRefusalClass::Cancelled &&
               reader->reads == 0,
           "preparation cancelled before I/O performs no read");
  }
  {
    Fixture fixture = buildFixture({});
    // Cancel on the Nth cancellation probe, not the Nth read: preparation
    // serves header fields from a page window, so reads no longer mark
    // distinct points inside the parse.
    struct ProbeBudget {
      mutable std::size_t probes{0};
      std::size_t limit{0};
    };
    for (const std::size_t at : {std::size_t{2}, std::size_t{4},
                                 std::size_t{16}, std::size_t{64}}) {
      auto reader = std::make_shared<ProbeReader>(fixture.bytes);
      const ProbeBudget budget{0, at};
      const auto outcome = prepareMatroska(
          reader, kFixturePath, {},
          {&budget, [](const void* context) noexcept {
             const auto* counted = static_cast<const ProbeBudget*>(context);
             return ++counted->probes >= counted->limit;
           }});
      expect(outcome.asset == nullptr &&
                 outcome.error == MediaRefusalClass::Cancelled &&
                 outcome.status == MediaSourceOpenStatus::Cancelled,
             "preparation cancelled mid-parse reports Cancelled exactly");
    }
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    expect(prepareMatroska(reader, kFixturePath, {}).asset != nullptr &&
               reader->reads < 16,
           "preparation reads header fields from a page, not one read each");
  }
  {
    const PreparedFixture prepared = prepareFixture({});
    if (prepared.outcome.asset == nullptr) {
      return;
    }
    std::atomic<bool> cancelled{true};
    const CancellationToken token{&cancelled, atomicCancellation};
    const MatroskaPlanOutcome outcome = prepared.asset().planGeneration(
        MediaTime{1, 2}, MediaSeekMode::Accurate, token);
    expect(outcome.status == MediaSourceOpenStatus::Cancelled &&
               outcome.error == MediaRefusalClass::Cancelled,
           "planning observes cancellation before it scans any cluster");

    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{0, 1}, MediaSeekMode::Accurate);
    if (!plan.plan) {
      return;
    }
    auto cursor = prepared.asset().makeVideoCursor(*plan.plan);
    if (cursor == nullptr) {
      return;
    }
    expect(std::holds_alternative<MatroskaCursorCancelled>(
               cursor->readNext(token)),
           "a cancelled cursor read returns the cancelled marker");
    expect(sampleOf(cursor->readNext()) != nullptr,
           "a cancelled read leaves the cursor position untouched");
  }
  {
    // Cancellation raised by the reader in the middle of a cluster walk.
    const PreparedFixture prepared = prepareFixture({});
    if (prepared.outcome.asset == nullptr) {
      return;
    }
    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{0, 1}, MediaSeekMode::Accurate);
    if (!plan.plan) {
      return;
    }
    auto cursor = prepared.asset().makeVideoCursor(*plan.plan);
    if (cursor == nullptr) {
      return;
    }
    std::atomic<bool> cancelled{false};
    prepared.reader->cancellation = &cancelled;
    prepared.reader->cancelAtRead = prepared.reader->reads + 1U;
    const MatroskaCursorReadResult result =
        cursor->readNext({&cancelled, atomicCancellation});
    prepared.reader->cancelAtRead = 0;
    prepared.reader->cancellation = nullptr;
    const bool cancelledOrEmitted =
        std::holds_alternative<MatroskaCursorCancelled>(result) ||
        sampleOf(result) != nullptr;
    expect(cancelledOrEmitted,
           "a read cancelled by its own I/O never becomes a failure");
    cancelled.store(false, std::memory_order_release);
    const MatroskaCursorReadResult resumed = cursor->readNext();
    expect(sampleOf(resumed) != nullptr,
           "the cursor resumes exactly after an in-flight cancellation");
    if (const MatroskaCompressedSample* first = sampleOf(result);
        first != nullptr) {
      const MatroskaCompressedSample* second = sampleOf(resumed);
      expect(second != nullptr &&
                 second->frames[0].bytes.offset > first->frames[0].bytes.offset,
             "a cancelled walk never re-emits or skips a Block");
    }
  }
}

// ---------------------------------------------------------------------------
// 7b. The scanned (synthetic) selected-video random access index.
//
// A Cues element is OPTIONAL and so is the CueRelativePosition inside it, so a
// live mux (GStreamer matroskamux, OBS, an interrupted capture) routinely
// writes an index this demuxer cannot use. Those files are still seekable:
// Cluster timestamps and Block headers name the same random access points, and
// buildScannedVideoCueIndex rebuilds the index from them.
//
// Three separable claims, tested separately:
//   1. the DEGENERACY PREDICATE fires on exactly the unusable shapes and never
//      on a healthy index;
//   2. the rebuilt index is BOUNDED and correct -- decimated, strictly
//      increasing, every entry a real keyframe Block;
//   3. seeks SEED from it exactly as they would from a file-supplied index.
// ---------------------------------------------------------------------------

// The decimation interval expressed in this fixture's own ticks. The fixtures
// use a 1 ms timestamp scale, so one scanned entry per second is one entry per
// 1,000 ticks; deriving it here rather than writing 1'000 keeps the test
// honest if either constant moves.
constexpr std::uint64_t kScannedSpacingTicks{
    kMatroskaScannedCueSpacingNanoseconds / kTimestampScaleNanoseconds};

// Shape of a scanned index over the default three-Cluster fixture (video
// keyframes at ticks 0, 500 and 1,000). Decimation keeps 0, drops 500 for
// being half an interval later, and keeps 1,000.
const std::vector<std::uint64_t> kScannedDefaultTicks{0, 1'000};

// Every claim an index has to satisfy no matter which source produced it.
[[nodiscard]] bool indexIsWellFormed(const MatroskaPreparedAsset& asset,
                                     const Fixture& fixture) {
  if (asset.cues().empty()) {
    return false;
  }
  for (std::size_t index = 0; index < asset.cues().size(); ++index) {
    const MatroskaCueIndexEntry& cue = asset.cues()[index];
    if (cue.clusterIndex >= asset.clusters().size()) {
      return false;
    }
    const BlockFacts* block = fixture.videoBlockAt(
        asset.clusters()[cue.clusterIndex].dataRange().offset +
        cue.relativeBlockOffset);
    if (block == nullptr || !block->keyFrame ||
        block->tick != static_cast<std::int64_t>(cue.timestampTick)) {
      return false;
    }
    if (index != 0 &&
        asset.cues()[index - 1].timestampTick >= cue.timestampTick) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::vector<std::uint64_t> indexTicks(
    const MatroskaPreparedAsset& asset) {
  std::vector<std::uint64_t> ticks;
  ticks.reserve(asset.cues().size());
  for (const MatroskaCueIndexEntry& cue : asset.cues()) {
    ticks.push_back(cue.timestampTick);
  }
  return ticks;
}

void testScannedRandomAccessIndex() {
  // --- 1. The predicate: healthy Cues are used verbatim, never scanned. -----
  //
  // The discriminator is decimation. The default fixture's own Cues name all
  // three keyframes; a scan of the same file would keep only two. So "the
  // index still has three entries" is positive proof the scan did NOT run,
  // which a Ready status alone could never show.
  {
    const PreparedFixture prepared = prepareFixture({});
    const bool untouched =
        prepared.outcome.asset != nullptr &&
        indexTicks(prepared.asset()) == prepared.fixture.cueTicks &&
        prepared.fixture.cueTicks.size() == 3U;
    expect(untouched, "a healthy Cue index is used verbatim and never scanned");
  }

  // --- 2. The predicate: every unusable Cue shape rebuilds instead of --------
  //        refusing, and the rebuild lands on the same scanned shape.
  struct DegenerateCase {
    CueVariant variant;
    const char* message;
  };
  const std::array<DegenerateCase, 6> degenerate{
      DegenerateCase{CueVariant::Absent,
                     "a document with no Cues at all is admitted on a scan"},
      DegenerateCase{CueVariant::NoRelativePosition,
                     "Cues without CueRelativePosition are admitted on a scan"},
      DegenerateCase{CueVariant::AudioTrackOnly,
                     "Cues for an unselected track are admitted on a scan"},
      DegenerateCase{CueVariant::Unsorted,
                     "unsorted selected-video Cues are admitted on a scan"},
      DegenerateCase{CueVariant::DuplicateTime,
                     "duplicate selected-video Cue times are admitted on a scan"},
      DegenerateCase{CueVariant::BlockNumberTwo,
                     "a CueBlockNumber other than 1 is admitted on a scan"}};
  for (const DegenerateCase& item : degenerate) {
    FixtureSpec spec;
    spec.cues = item.variant;
    const PreparedFixture prepared = prepareFixture(spec);
    const bool rebuilt =
        prepared.outcome.status == MediaSourceOpenStatus::Ready &&
        prepared.outcome.asset != nullptr &&
        indexIsWellFormed(prepared.asset(), prepared.fixture) &&
        indexTicks(prepared.asset()) == kScannedDefaultTicks;
    if (!rebuilt) {
      std::cerr << "  (status " << static_cast<int>(prepared.outcome.status)
                << " error " << mediaRefusalClassName(prepared.outcome.error) << ": \""
                << prepared.outcome.message << "\")\n";
    }
    expect(rebuilt, item.message);
  }

  // --- 3. Bounds: decimation holds the interval it promises. ---------------
  //
  // Sixty Clusters a tenth of a second apart carry sixty keyframes across six
  // seconds. A scan that recorded all of them would be correct but wasteful,
  // and at real durations it would breach the 65,536-entry budget; decimation
  // is what keeps the budget derivable from duration alone.
  {
    FixtureSpec spec;
    spec.cues = CueVariant::Absent;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    spec.clusterTimestamps.clear();
    for (std::uint64_t tick = 0; tick < 6'000; tick += 100) {
      spec.clusterTimestamps.push_back(tick);
    }
    spec.durationTicks = 6'100.0;
    const PreparedFixture prepared = prepareFixture(spec);
    bool spaced = prepared.outcome.asset != nullptr &&
                  indexIsWellFormed(prepared.asset(), prepared.fixture);
    const std::vector<std::uint64_t> ticks =
        prepared.outcome.asset != nullptr ? indexTicks(prepared.asset())
                                          : std::vector<std::uint64_t>{};
    for (std::size_t index = 1; spaced && index < ticks.size(); ++index) {
      spaced = ticks[index] - ticks[index - 1] >= kScannedSpacingTicks;
    }
    // 60 keyframes, one interval apart, over 6 s of media.
    expect(spaced && ticks.size() == 6U && ticks.front() == 0U,
           "the scanned index decimates to one entry per spacing interval");
  }

  // --- 4. Bounds: the entry cap and the span it buys are arithmetic. --------
  //
  // These are the derivation the header states, restated where a reader of the
  // tests can see it.
  static_assert(kMatroskaScannedCueSpacingNanoseconds <=
                static_cast<std::uint64_t>(
                    MediaSourceLimits::kHardMaximumVideoSeekPrerollSeconds) *
                    1'000'000'000ULL,
                "decimation must never cost a seek its seed");
  static_assert(kMatroskaScannedCueSpanNanoseconds ==
                65'536ULL * 1'000'000'000ULL);
  static_assert(kMatroskaScannedCueSpanNanoseconds / 3'600'000'000'000ULL ==
                18ULL);
  static_assert(kMaximumMatroskaCues * sizeof(MatroskaCueIndexEntry) ==
                1024U * 1024U);
  expect(kScannedSpacingTicks == 1'000U,
         "one scanned entry per second is one per 1,000 ticks at 1 ms scale");

  // --- 5. Seeds: a scanned index answers a seek exactly like a real one. ----
  //
  // Targets chosen around the decimated-away keyframe at tick 500: a seek to
  // 0.7 s must seed at tick 0 (the entry that survives), and a seek at or past
  // 1.0 s must seed at tick 1,000. Both must name a Block the fixture agrees
  // is a keyframe -- the plan carries a byte offset, and a wrong one would
  // start a generation on an undecodable frame.
  {
    FixtureSpec spec;
    spec.cues = CueVariant::Absent;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      expect(false, "the scanned-seek fixture prepares");
    } else {
      const MatroskaPreparedAsset& asset = prepared.asset();
      struct SeedCase {
        MediaTime target;
        std::uint64_t seedTick;
        const char* message;
      };
      const std::array<SeedCase, 4> cases{
          SeedCase{MediaTime{0, 1}, 0,
                   "a scanned seek at the origin seeds at the origin RAP"},
          SeedCase{MediaTime{7, 10}, 0,
                   "a scanned seek past a decimated RAP seeds at the kept one"},
          SeedCase{MediaTime{1, 1}, 1'000,
                   "a scanned seek exactly on an entry seeds at that entry"},
          SeedCase{MediaTime{5, 4}, 1'000,
                   "a scanned seek past the last entry seeds at the last RAP"}};
      for (const SeedCase& item : cases) {
        const MatroskaPlanOutcome outcome =
            asset.planGeneration(item.target, MediaSeekMode::KeyFrame);
        bool seeded = outcome.status == MediaSourceOpenStatus::Ready &&
                      outcome.plan.has_value();
        if (seeded) {
          const MatroskaGenerationPlan& plan = *outcome.plan;
          const BlockFacts* block =
              prepared.fixture.videoBlockAt(plan.videoBlockOffset);
          seeded = plan.actualDecodeStart ==
                       tickTime(static_cast<std::int64_t>(item.seedTick)) &&
                   block != nullptr && block->keyFrame &&
                   block->tick == static_cast<std::int64_t>(item.seedTick);
        }
        expect(seeded, item.message);
      }
    }
  }

  for (const auto duration : {14'000.0, 40'000.0}) {
    FixtureSpec spec;
    spec.clusterTimestamps = {0};
    spec.durationTicks = duration;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "single-RAP long GOP is admitted for bounded slow seek");
    if (prepared.outcome.asset && duration > 30'000) {
      const auto plan = prepared.asset().planGeneration({30, 1}, MediaSeekMode::Accurate);
      expect(plan.status == MediaSourceOpenStatus::Ready && plan.plan &&
                 plan.plan->actualDecodeStart == MediaTime{0, 1},
             "30-second slow seek retains the preceding RAP");
    }
  }

  // --- 8. A duration inside the preroll keeps a one-entry index legal. ------
  //
  // The tail bound is a bound, not a ban on short files: a 1.5 s medium whose
  // only RAP is at zero needs no second seed, and refusing it would have been
  // the obvious over-correction.
  {
    FixtureSpec spec;
    spec.clusterTimestamps = {0};
    spec.durationTicks = 1'500.0;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr &&
               prepared.asset().cues().size() == 1U,
           "a one-entry index inside the preroll stays admitted");
  }
}

// ---------------------------------------------------------------------------
// 8. Malformed input hardening.
// ---------------------------------------------------------------------------

void testMalformedDocuments() {
  // Every Cue shape this index cannot use now routes to the Cluster scan
  // instead of a refusal; testScannedRandomAccessIndex below owns those cases.
  // What stays here are the shapes that fail before any index is built.
  {
    // A stream-copied Matroska routinely places its first video keyframe a few
    // milliseconds after zero (FFmpeg emits a first CueTime of 21 ms for a
    // 30 fps remux), and that cue is the true origin of the video timeline.
    // planGeneration clamps any earlier target to cue zero, so a non-zero
    // first cue is admitted rather than rejected.
    FixtureSpec spec;
    spec.cues = CueVariant::NonZeroFirst;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "selected-video Cues may begin after tick zero");
  }
  {
    FixtureSpec spec;
    spec.cues = CueVariant::OutsideCluster;
    expectPrepareError(spec, MediaRefusalClass::InvalidContainer,
                       "a Cue pointing outside any Cluster is rejected");
  }
  {
    FixtureSpec spec;
    spec.clusterTimestamps = {0, 500, 400};
    spec.durationTicks = 1'500.0;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    const auto prepared = prepareFixture(spec);
    expect(prepared.outcome.asset != nullptr,
           "video Cluster bases may regress with a monotonic scanned Cue index");
    if (prepared.outcome.asset) {
      const auto cues = prepared.asset().cues();
      for (std::size_t i = 1; i < cues.size(); ++i)
        expect(cues[i].timestampTick > cues[i-1].timestampTick,
               "video seek index remains strictly ordered");
    }

  }
  {
    const Fixture fixture = buildFixture({});
    for (const std::size_t trim : {std::size_t{1}, std::size_t{7},
                                   std::size_t{40}, std::size_t{200}}) {
      Bytes truncated = fixture.bytes;
      truncated.resize(truncated.size() - trim);
      auto reader = std::make_shared<ProbeReader>(std::move(truncated));
      const auto outcome = prepareMatroska(reader, kFixturePath, {});
      expect(outcome.asset == nullptr &&
                 outcome.status != MediaSourceOpenStatus::Ready,
             "a truncated document never prepares an asset");
    }
  }
  {
    const Fixture fixture = buildFixture({});
    Bytes noHeader(fixture.bytes.begin() +
                       static_cast<std::ptrdiff_t>(ebmlHeader().size()),
                   fixture.bytes.end());
    auto reader = std::make_shared<ProbeReader>(std::move(noHeader));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::InvalidContainer,
           "a Segment without its EBML header is not a Matroska document");
  }
  {
    const Fixture fixture = buildFixture({});
    Bytes twoDocuments = fixture.bytes;
    append(twoDocuments, fixture.bytes);
    auto reader = std::make_shared<ProbeReader>(std::move(twoDocuments));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::SegmentLayout &&
               outcome.status == MediaSourceOpenStatus::Unsupported,
           "a trailing second document is explicitly unsupported");
  }
  {
    // The anti-polyglot gate, stated directly.
    //
    // Preparation does not parse to EOF on an admitted file. One document,
    // one Segment and nothing trailing are the PRECONDITION for that path: it
    // runs only when one known-size Segment ends exactly at reader.size().
    // Everything else -- including every byte of trailing content, whether
    // or not it parses as a document -- takes the whole-document path.
    //
    // One appended byte is the smallest witness of that.
    for (const std::byte trailing :
         {std::byte{0x00}, std::byte{0x1A}, std::byte{0xFF}}) {
      const Fixture fixture = buildFixture({});
      Bytes padded = fixture.bytes;
      padded.push_back(trailing);
      auto reader = std::make_shared<ProbeReader>(std::move(padded));
      const auto outcome = prepareMatroska(reader, kFixturePath, {});
      expect(outcome.asset == nullptr &&
                 outcome.status == MediaSourceOpenStatus::Failed &&
                 outcome.error == MediaRefusalClass::InvalidContainer,
             "one byte after the Segment still refuses the whole document");
    }
  }
  {
    FixtureSpec spec;
    spec.durationTicks = 0.0;
    const Fixture fixture = buildFixture(spec);
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.status != MediaSourceOpenStatus::Ready,
           "a zero Duration is refused");
  }
  {
    // A Cluster whose declared size runs past the Segment boundary.
    Bytes segmentPayload;
    Bytes infoPayload;
    append(infoPayload,
           uintElement(kTimestampScaleId, kTimestampScaleNanoseconds));
    append(infoPayload, doubleElement(kDurationId, 1'000.0));
    append(segmentPayload, element(kInfoId, infoPayload));
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    append(segmentPayload, element(kTracksId, videoTrackEntry(spec)));
    Bytes overrun;
    appendId(overrun, kClusterId);
    appendSize(overrun, 4'096);
    append(overrun, uintElement(kClusterTimestampId, 0));
    append(segmentPayload, overrun);
    Bytes bytes = ebmlHeader();
    append(bytes, element(kSegmentId, segmentPayload));
    auto reader = std::make_shared<ProbeReader>(std::move(bytes));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::InvalidContainer,
           "a Cluster claiming bytes past the Segment is rejected");
  }
  {
    // Void padding at Segment and Cluster level must not disturb any exact
    // offset the demuxer retains.
    FixtureSpec spec;
    spec.voidPaddingBytes = 23;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "Segment and Cluster Void padding still prepares Ready");
    if (prepared.outcome.asset == nullptr) {
      return;
    }
    const Fixture& padded = prepared.fixture;
    bool exact = prepared.asset().clusters().size() ==
                     padded.clusterEncodedOffsets.size() &&
                 prepared.asset().cues().size() == padded.cueTicks.size();
    for (std::size_t index = 0;
         exact && index < prepared.asset().clusters().size(); ++index) {
      exact = prepared.asset().clusters()[index].encodedOffset ==
              padded.clusterEncodedOffsets[index];
    }
    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{1, 2}, MediaSeekMode::KeyFrame);
    expect(plan.plan.has_value(), "the padded document plans a key-frame seek");
    if (!plan.plan) {
      return;
    }
    auto cursor = prepared.asset().makeVideoCursor(*plan.plan);
    expect(cursor != nullptr, "the padded document creates a video cursor");
    if (cursor == nullptr) {
      return;
    }
    const MatroskaCursorReadResult result = cursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    const BlockFacts* planned =
        padded.videoBlockAt(plan.plan->videoBlockOffset);
    expect(exact && sample != nullptr && planned != nullptr &&
               sample->frames[0] == FrameRange{planned->frames[0]},
           "Void padding never shifts a retained Cluster, Cue, or frame range");
  }
}

struct SparseDocument {
  std::uint64_t reportedSize{0};
  std::vector<std::pair<std::uint64_t, Bytes>> chunks;
};

// One Cluster holding a small random access point and a SimpleBlock whose
// declared size is caller controlled. Only headers are ever materialized.
SparseDocument buildGiantBlockDocument(std::uint64_t giantDataSize,
                                       bool cueTargetsGiantBlock) {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;

  Bytes infoPayload;
  append(infoPayload,
         uintElement(kTimestampScaleId, kTimestampScaleNanoseconds));
  append(infoPayload, doubleElement(kDurationId, 1'000.0));
  const Bytes infoElement = element(kInfoId, infoPayload);
  const Bytes tracksElement = element(kTracksId, videoTrackEntry(spec));
  const Bytes timestamp = uintElement(kClusterTimestampId, 0);

  std::uint8_t fill = 1;
  const std::array<std::size_t, 1> smallSizes{1};
  const BuiltBlock small = buildSimpleBlock(1, 0, 0, true, false, false,
                                            Lacing::None, smallSizes, fill);
  Bytes giantHeader;
  appendId(giantHeader, kSimpleBlockId);
  appendVintOfWidth(giantHeader, giantDataSize, 8);
  const Bytes giantBodyPrefix = blockBody(0x80U, {}, 0, 1);

  const auto clusterDataSize =
      static_cast<std::uint64_t>(timestamp.size() + small.bytes.size() +
                                 giantHeader.size()) +
      giantDataSize;
  Bytes clusterPrefix;
  appendId(clusterPrefix, kClusterId);
  appendVintOfWidth(clusterPrefix, clusterDataSize, 8);

  const auto clusterRelative =
      static_cast<std::uint64_t>(infoElement.size() + tracksElement.size());
  const std::uint64_t clusterDataRelative =
      clusterRelative + static_cast<std::uint64_t>(clusterPrefix.size());
  const std::uint64_t smallRelative =
      clusterDataRelative + static_cast<std::uint64_t>(timestamp.size());
  const std::uint64_t giantRelative =
      smallRelative + static_cast<std::uint64_t>(small.bytes.size());

  CuePointSpec point;
  point.time = 0;
  point.track = 1;
  point.clusterPosition = clusterRelative;
  point.relativePosition =
      (cueTargetsGiantBlock ? giantRelative : smallRelative) -
      clusterDataRelative;
  point.blockNumber = 1;
  const std::array<CuePointSpec, 1> points{point};
  const Bytes cuesBytes = cuesElement(points);

  const std::uint64_t segmentPayloadSize =
      clusterDataRelative + clusterDataSize +
      static_cast<std::uint64_t>(cuesBytes.size());
  Bytes headBytes = ebmlHeader();
  Bytes segmentPrefix;
  appendId(segmentPrefix, kSegmentId);
  appendVintOfWidth(segmentPrefix, segmentPayloadSize, 8);
  const auto segmentDataOffset =
      static_cast<std::uint64_t>(headBytes.size() + segmentPrefix.size());
  append(headBytes, segmentPrefix);
  append(headBytes, infoElement);
  append(headBytes, tracksElement);
  append(headBytes, clusterPrefix);
  append(headBytes, timestamp);
  append(headBytes, small.bytes);
  append(headBytes, giantHeader);
  append(headBytes, giantBodyPrefix);

  SparseDocument sparse;
  sparse.reportedSize = segmentDataOffset + segmentPayloadSize;
  sparse.chunks.emplace_back(0, std::move(headBytes));
  sparse.chunks.emplace_back(
      segmentDataOffset + clusterDataRelative + clusterDataSize, cuesBytes);
  return sparse;
}

void testStructuralByteCeilings() {
  {
    // Encoded SimpleBlock of exactly kMaximumMatroskaEncodedBlockBytes + 1.
    SparseDocument sparse = buildGiantBlockDocument(
        kMaximumMatroskaEncodedBlockBytes + 1U - 9U, true);
    auto reader = std::make_shared<SparseReader>(sparse.reportedSize,
                                                 std::move(sparse.chunks));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::SampleLimit,
           "an encoded Block past the 64 MiB ceiling fails SampleLimit");
  }
  {
    // The same Block one byte smaller passes the Block ceiling, but its
    // Cluster then exceeds kMaximumMatroskaClusterBytes.
    SparseDocument sparse =
        buildGiantBlockDocument(kMaximumMatroskaEncodedBlockBytes - 9U, false);
    auto reader = std::make_shared<SparseReader>(sparse.reportedSize,
                                                 std::move(sparse.chunks));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.error == MediaRefusalClass::InvalidTimeline,
           "a Cluster past the 64 MiB ceiling is not indexable");
  }
  {
    SparseDocument sparse = buildGiantBlockDocument(1'024U, false);
    auto reader = std::make_shared<SparseReader>(sparse.reportedSize,
                                                 std::move(sparse.chunks));
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.status == MediaSourceOpenStatus::Ready &&
               outcome.asset != nullptr &&
               outcome.asset->clusters().size() == 1U,
           "the same sparse layout under both ceilings prepares normally");
  }
}

// ---------------------------------------------------------------------------
// Cursor ownership: a cursor keeps its immutable asset state alive.
// ---------------------------------------------------------------------------

void testCursorOwnershipAndMoves() {
  Fixture fixture = buildFixture({});
  auto reader = std::make_shared<ProbeReader>(fixture.bytes);
  MatroskaPrepareOutcome outcome =
      prepareMatroska(reader, kFixturePath, {});
  if (outcome.asset == nullptr) {
    expect(false, "cursor ownership fixture prepares");
    return;
  }
  const MatroskaPlanOutcome plan =
      outcome.asset->planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
  if (!plan.plan) {
    expect(false, "cursor ownership fixture plans");
    return;
  }
  auto videoCursor = outcome.asset->makeVideoCursor(*plan.plan);
  auto audioCursor = outcome.asset->makeAudioCursor(*plan.plan);
  expect(videoCursor != nullptr && audioCursor != nullptr,
         "both cursors are created before the asset handle is released");
  if (videoCursor == nullptr || audioCursor == nullptr) {
    return;
  }
  outcome.asset.reset();
  expect(sampleOf(videoCursor->readNext()) != nullptr &&
             sampleOf(audioCursor->readNext()) != nullptr,
         "cursors keep the immutable asset state alive after the asset drops");

  MatroskaCursor moved(std::move(*videoCursor));
  expect(sampleOf(moved.readNext()) != nullptr,
         "a moved-to cursor continues exactly where its source stopped");
  MatroskaCursor target(std::move(*audioCursor));
  target = std::move(moved);
  expect(sampleOf(target.readNext()) != nullptr,
         "move assignment preserves the surviving cursor position");
}

// ---------------------------------------------------------------------------
// Duration is a FLOAT element and a muxer may state a fractional tick count.
// ---------------------------------------------------------------------------

// GStreamer's matroskamux does exactly this: the wild screencast that exposed
// it carried Duration 491295.376732 against TimestampScale 1 ms. A fractional
// tick count must not fall out of the exact integral-tick path into the
// seconds conversion, which fails closed -- 491.295376732 s has no exact
// int32-timescale rational -- and would refuse the whole container.
//
// The fraction is resolved at the timeline's own resolution: one nanosecond.
void testFractionalDuration() {
  struct Case {
    double ticks;
    MediaTime expected;
    const char* what;
  };
  static const Case cases[] = {
      // The exact fraction the wild GStreamer file carried, scaled to the
      // fixture's own duration so the Cues stay inside the timeline.
      {1500.376732, MediaTime{375'094'183, 250'000'000},
       "a fractional tick count becomes an exact nanosecond rational"},
      // A half tick is 500 microseconds at this scale and stays exact.
      {1500.5, MediaTime{3'001, 2'000},
       "a half-tick Duration reduces to its exact rational"},
      // One nanosecond past a whole tick: the finest step the timeline has.
      {1500.000001, MediaTime{1'500'000'001, 1'000'000'000},
       "a one-nanosecond fraction survives the conversion"},
      // Whole tick counts must keep producing byte-identical results.
      {1500.0, MediaTime{3, 2},
       "a whole tick count is unchanged by the fractional path"},
  };
  for (const Case& testCase : cases) {
    FixtureSpec spec;
    spec.durationTicks = testCase.ticks;
    const Fixture fixture = buildFixture(spec);
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    if (outcome.asset == nullptr) {
      expect(false, testCase.what);
      std::cerr << "  (" << outcome.message << ")\n";
      continue;
    }
    const auto descriptor = outcome.asset->descriptor();
    expect(descriptor != nullptr && descriptor->duration == testCase.expected,
           testCase.what);
  }

  // Sub-nanosecond precision is below what MediaTime can represent, so it
  // rounds to the nearest nanosecond rather than failing the container. The
  // rounding is stated, not accidental: a duration is admitted to the exact
  // limit of the timeline's resolution and no further.
  {
    FixtureSpec spec;
    spec.durationTicks = 1500.0000000004;  // 0.4 ns past a whole tick.
    const Fixture fixture = buildFixture(spec);
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    const auto descriptor =
        outcome.asset == nullptr ? nullptr : outcome.asset->descriptor();
    expect(descriptor != nullptr && descriptor->duration == MediaTime{3, 2},
           "a sub-nanosecond fraction rounds to the timeline's resolution");
  }

  // A negative Duration is still no Duration at all: widening the exact path
  // to fractions must not widen the sign gate with it.
  //
  // NaN and infinity are deliberately NOT driven through buildFixture: the
  // fixture's own block-emission loop terminates on
  // `tick >= spec.durationTicks`, which is never true for either, so the
  // builder -- not the parser -- would spin. `trackDuration`'s isfinite gate
  // is ahead of everything this test reaches and is unchanged by this work.
  for (const double negative : {-1.0, -0.5}) {
    FixtureSpec spec;
    spec.durationTicks = negative;
    const Fixture fixture = buildFixture(spec);
    auto reader = std::make_shared<ProbeReader>(fixture.bytes);
    const auto outcome = prepareMatroska(reader, kFixturePath, {});
    expect(outcome.asset == nullptr &&
               outcome.status != MediaSourceOpenStatus::Ready,
           "a negative Duration is still refused");
  }
}

// ---------------------------------------------------------------------------
// Local-file preparation retains one descriptor for its whole lifetime.
// ---------------------------------------------------------------------------

void testLocalFilePreparation() {
  const Fixture fixture = buildFixture({});
  const std::string pattern = (std::filesystem::temp_directory_path() /
      "wam-matroska-demuxer-XXXXXX").string();
  std::vector<char> path(pattern.begin(), pattern.end());
  path.push_back('\0');
#if defined(_WIN32)
    const int descriptor = ::_mktemp_s(path.data(), path.size()) == 0
        ? ::_open(path.data(), _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                  _S_IREAD | _S_IWRITE) : -1;
#else
    const int descriptor = ::mkstemp(path.data());
#endif
  expect(descriptor >= 0, "temporary Matroska fixture opens");
  if (descriptor < 0) {
    return;
  }
  std::size_t written = 0;
  while (written < fixture.bytes.size()) {
    const auto count = ::write(
        descriptor, fixture.bytes.data() + static_cast<std::ptrdiff_t>(written),
        fixture.bytes.size() - written);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    written += static_cast<std::size_t>(count);
  }
  static_cast<void>(::close(descriptor));
  expect(written == fixture.bytes.size(), "temporary fixture is written whole");

  const std::filesystem::path localPath(path.data());
  auto outcome = prepareMatroskaLocalFile(localPath, {});
  expect(outcome.status == MediaSourceOpenStatus::Ready && outcome.asset &&
             outcome.asset->path() == localPath,
         "a real local Matroska file prepares through one retained descriptor");
  if (outcome.asset) {
    const MatroskaPlanOutcome plan = outcome.asset->planGeneration(
        MediaTime{1, 2}, MediaSeekMode::KeyFrame);
    expect(plan.status == MediaSourceOpenStatus::Ready,
           "the local-file asset plans a mid-stream key-frame seek");
    if (plan.plan) {
      auto cursor = outcome.asset->makeVideoCursor(*plan.plan);
      expect(cursor != nullptr && sampleOf(cursor->readNext()) != nullptr,
             "the local-file asset emits its planned video sample");
    }
    const int appender = ::open(path.data(), O_WRONLY | O_APPEND);
    if (appender >= 0) {
      const std::byte extra{0};
      static_cast<void>(::write(appender, &extra, 1));
      static_cast<void>(::close(appender));
    }
    const MatroskaPlanOutcome afterGrowth = outcome.asset->planGeneration(
        MediaTime{0, 1}, MediaSeekMode::KeyFrame);
    expect(afterGrowth.error == MediaRefusalClass::FileChanged,
           "growing the local file invalidates the retained asset identity");
  }

  std::atomic<bool> cancelled{true};
  const auto cancelledOutcome = prepareMatroskaLocalFile(
      localPath, {}, {&cancelled, atomicCancellation});
  expect(cancelledOutcome.status == MediaSourceOpenStatus::Cancelled &&
             cancelledOutcome.error == MediaRefusalClass::Cancelled,
         "local-file preparation honors cancellation before opening");

  const auto missing = prepareMatroskaLocalFile(
      (std::filesystem::temp_directory_path() / "wam-matroska-demuxer-absent"), {});
  expect(missing.asset == nullptr && missing.error == MediaRefusalClass::Io,
         "a missing local file fails with Io");

  outcome.asset.reset();
  static_cast<void>(::unlink(path.data()));
}

}  // namespace

// 5.1 AAC-LC is ADMITTED. The output chain is stereo (NativePcmRing::kChannels
// == 2) and AudioConverter's own downmix was measured wrong for these codecs,
// so the player decodes the full native layout and folds it to stereo itself
// with exact BS.775 coefficients. The descriptor must state six channels and, crucially,
// NO channel layout tag -- this demuxer knows a channel count but not
// AudioToolbox's per-codec channel ORDER, and the platform layer reads the
// authoritative order back from the decoder.
void testMultichannelAacAdmitted() {
  FixtureSpec spec;
  spec.audioCodecPrivate = fromOctets(kAac51_48Asc);
  spec.audioChannels = 6;
  const PreparedFixture prepared = prepareFixture(spec);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.asset != nullptr,
         "5.1 AAC-LC in Matroska is admitted natively");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  const auto descriptor = prepared.outcome.asset->descriptor();
  expect(descriptor != nullptr, "the 5.1 fixture publishes a descriptor");
  if (descriptor == nullptr) {
    return;
  }
  const auto* audio = wam::media::findMediaTrack(*descriptor, 2);
  expect(audio != nullptr && audio->audio, "the 5.1 audio track is present");
  if (audio == nullptr || !audio->audio) {
    return;
  }
  expect(audio->codec == MediaCodec::Aac && audio->audio->channels == 6U,
         "the admitted descriptor states six AAC channels");
  expect(!audio->audio->channelLayoutPresent &&
             audio->audio->channelLayoutTag == 0U,
         "a multichannel descriptor states no channel layout tag at all");
}

// How the remaining refusal FEELS. A full-file cluster-metadata walk issues
// four unbuffered pread(2) calls per element: on a 1.9 GiB movie, 3,030,956
// reads and seconds of dead window before the fallback engaged, growing with
// file size. Every fact behind the refusal is
// stated in Tracks, at the head of the file. Pinning "not one byte at or after
// the first Cluster was read" says that in a way no fixture size can dilute,
// and fails loudly if the cheap pre-admission pass in prepareMatroska is ever
// removed or reordered behind the scan.
void testInadmissibleAacRefusedBeforeClusterScan() {
  FixtureSpec spec;
  spec.audioCodecPrivate = fromOctets(kAac71FrontWide_48Asc);
  spec.audioChannels = 8;
  const PreparedFixture prepared = prepareFixture(spec);

  expect(prepared.outcome.status == MediaSourceOpenStatus::Unsupported &&
             prepared.outcome.error ==
                 MediaRefusalClass::CodecConfiguration &&
             prepared.outcome.asset == nullptr,
         "front-wide 7.1 AAC-LC is a clean whole-file fallback verdict");

  expect(!prepared.fixture.clusterEncodedOffsets.empty(),
         "the refused fixture really does carry clusters to scan");
  if (prepared.fixture.clusterEncodedOffsets.empty()) {
    return;
  }
  // The first Cluster's own element header is read -- that read is how the
  // parser learns a Cluster is what it reached, and it is what stops the
  // pre-pass. Nothing INSIDE any Cluster may be touched, which is where all
  // the cost lives, so the boundary pinned here is the first Cluster's data
  // offset rather than its encoded offset.
  const std::uint64_t firstClusterData =
      prepared.fixture.clusterDataOffsets.front();
  std::uint64_t furthest = 0;
  for (const std::uint64_t offset : prepared.reader->readOffsets) {
    furthest = std::max(furthest, offset);
  }
  expect(furthest < firstClusterData,
         "the header-only refusal reads no byte inside any Cluster");

  // The control: the identical fixture with a stereo ASC is still admitted, so
  // the pre-pass refuses the trait and not the shape of the file.
  const PreparedFixture stereo = prepareFixture({});
  expect(stereo.outcome.status == MediaSourceOpenStatus::Ready,
         "the same fixture with a stereo ASC is still admitted natively");
}

// The other half of the same defect: what an ADMITTED file costs.
//
// The refusal above became header-fast, but a file that plays natively still
// paid ParseOptions::scanClusterMetadata -- a walk that abandons the parser's
// O(1) skip-by-declared-size and reads an element header for every Block of
// every Cluster in the file, purely to collect one ClusterTimestamp each. On
// the 2.2 GB HEVC/5.1-AAC movie this was written for that walk was 2,152,353
// of preparation's 3,270,191 reads and about 1.1 s of the dead window, and it
// grows with file length. The Timestamp it wants is a handful of bytes at the
// HEAD of each Cluster.
//
// Preparation now skips the Clusters and harvests those Timestamps from each
// Cluster's bounded head, so it must never reach a Cluster's TAIL. That is
// what this pins, and it is the assertion no fixture size can dilute: adding
// Blocks to a Cluster moves the last Block further out, and a pass that still
// walked the chain would read further out with it.
// Mutation-measured on this exact fixture:
//   1,347 reads with the bounded head harvest   (this pass)
//   1,499 reads with scanClusterMetadata = true (the pass it replaced)
// The ceiling sits between them. The margin is small because these Clusters
// hold a dozen Blocks each, so the walk has almost nothing to walk -- the
// fixture cannot express a cost that is 2,152,353 of 3,270,191 reads on a real
// 2.2 GB file. It is still the assertion that fails loudly if the whole-file
// walk comes back, and the number is meant to be re-derived deliberately, by
// re-running the mutation, rather than nudged.
constexpr std::size_t kAdmittedPreparationReadCeiling = 1'400;

void testAdmittedPreparationDoesNotWalkClusterTails() {
  const PreparedFixture prepared = prepareFixture({});
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.asset != nullptr,
         "the canonical fixture is admitted natively");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  // The COST, pinned as a ceiling on preparation's total reads.
  //
  // A per-Cluster "never reads the tail" assertion cannot discriminate on a
  // fixture this small: the video descriptor inspects the first random access
  // point, the audio descriptor walks the AAC ordinal grid to its tail Block,
  // and the Cue proof walks to each Cue target -- all bounded, all named, and
  // together they already touch most of a 274-byte Cluster. What the removed
  // cluster-metadata walk added on top is still plainly visible in the total:
  //
  //   with ParseOptions::scanClusterMetadata = true   (the old pass)
  //   with the bounded head harvest                   (this pass)
  //
  // The two numbers are printed by this test on failure so the ceiling can be
  // re-derived deliberately rather than nudged. It exists to fail loudly if
  // the whole-file walk ever comes back -- on a real 2.2 GB file that walk is
  // 2,152,353 of 3,270,191 reads, which no fixture can express, so this is the
  // fixture-scale shadow of it.
  const std::size_t reads = prepared.reader->readOffsets.size();
  if (reads > kAdmittedPreparationReadCeiling) {
    std::cerr << "  (preparation issued " << reads << " reads, ceiling "
              << kAdmittedPreparationReadCeiling << ")\n";
  }
  expect(reads <= kAdmittedPreparationReadCeiling,
         "admitted preparation stays under its pinned read ceiling");

  // And the values are the ones the walk would have produced: the asset's
  // Cluster directory still states every Timestamp the fixture wrote.
  const auto& clusters = prepared.outcome.asset->clusters();
  expect(clusters.size() == prepared.fixture.clusterTimestamps.size(),
         "the harvested directory has one entry per Cluster");
  bool timestampsMatch = clusters.size() ==
                         prepared.fixture.clusterTimestamps.size();
  for (std::size_t index = 0;
       timestampsMatch && index < clusters.size(); ++index) {
    timestampsMatch = clusters[index].timestampTick ==
                      prepared.fixture.clusterTimestamps[index];
  }
  expect(timestampsMatch,
         "every harvested ClusterTimestamp equals the one the file states");
}

// The last, and largest, share of an admitted open: the file's OWN Cues.
//
// After the Cluster walk was removed, 1,079,956 of preparation's remaining
// 1,137,251 reads on the 2.2 GB movie -- 95 % -- were its Cues. Not parsing
// them: PROVING them. 3,847 CueTrackPositions, of which 3,087 belong to two
// SUBTITLE tracks, and every one was proven by walking its Cluster's Block
// chain from the data start to the CueRelativePosition it names. The demuxer
// then discarded all 3,087: the seek index is selected-video-only and always
// has been (see the harvest loop's `continue`).
//
// Preparation now hands the targeted Cues parse the track table with
// ParseOptions::visitUnselectedTrackCues = false, so a cue for a track no
// cursor will ever read is passed over.
//
// The fixture is built for exactly that shape: every Cluster carries six
// subtitle SimpleBlocks at the TAIL of its Block chain and a CuePoint for each
// one, so a pass that still proved them would walk each chain to its far end.
// Mutation-measured on this exact fixture:
//
//   4,059 reads  visitUnselectedTrackCues = false          (this pass)
//   4,771 reads  visitUnselectedTrackCues = true            (the mutation)
//   5,224 reads  the whole directory-driven pass disabled,
//                i.e. parseDocument() to EOF as before      (the pass it replaced)
//
// The ceiling sits between the first two. The margin is 712 reads because
// these Clusters hold about twenty Blocks each, so a chain walk has almost
// nothing to walk -- the fixture cannot express a cost that is 1,079,956 of
// 1,137,251 reads on a real 2.2 GB file with 3,847 cues. It is still the
// assertion that fails loudly if the proof comes back, and the number is meant
// to be re-derived by re-running the mutation rather than nudged.
constexpr std::size_t kSubtitleCueProofReadCeiling = 4'400;

void testSubtitleCuesAreNotProvenAtOpen() {
  FixtureSpec spec;
  spec.clusterTimestamps = {0, 500, 1'000, 1'500, 2'000, 2'500, 3'000, 3'500};
  spec.durationTicks = 4'000.0;
  spec.subtitleBlocksPerCluster = 6;
  spec.subtitleCues = true;
  const PreparedFixture prepared = prepareFixture(spec);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.asset != nullptr,
         "a subtitle-cue-heavy document is admitted natively");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  const std::size_t reads = prepared.reader->readOffsets.size();
  if (reads > kSubtitleCueProofReadCeiling) {
    std::cerr << "  (preparation issued " << reads << " reads, ceiling "
              << kSubtitleCueProofReadCeiling << ")\n";
  }
  expect(reads <= kSubtitleCueProofReadCeiling,
         "an admitted open does not prove unselected-track Cues");

  // Correctness, which the saving must not have bought: the seek index is
  // exactly the file's selected-video Cues, one per Cluster, in order.
  const auto& cues = prepared.outcome.asset->cues();
  bool indexMatches =
      cues.size() == prepared.fixture.clusterTimestamps.size();
  for (std::size_t index = 0; indexMatches && index < cues.size(); ++index) {
    indexMatches = cues[index].timestampTick ==
                   prepared.fixture.clusterTimestamps[index];
  }
  expect(indexMatches,
         "the seek index still holds one selected-video Cue per Cluster");

  // However many captions there are: a muxer indexes every one, and a long film
  // with several tracks has more than the index may hold.
  spec.subtitleCueCopies = 1'500;
  const PreparedFixture many = prepareFixture(spec);
  expect(many.outcome.status == MediaSourceOpenStatus::Ready &&
             many.outcome.asset != nullptr &&
             many.outcome.asset->cues().size() == cues.size(),
         "72,000 captions in the index do not refuse the film");

  // And the subtitle track is still there to be read lazily by its own lane.
  const auto descriptor = prepared.outcome.asset->descriptor();
  expect(descriptor != nullptr && descriptor->inventory.subtitle == 1,
         "the unproven subtitle track is still inventoried");
}

// Matroska-carried HDR.
//
// Before this, makeVideoDescriptor hard-returned false for ANY container
// Colour primaries/transfer/matrix value other than 1, and refused outright on
// the mere PRESENCE of MasteringMetadata/MaxCLL/MaxFALL. Both are now mapped
// onto the modelled facts and decided by the ONE rule the MP4 route uses,
// media::mediaVideoColorAdmitted().
//
// Note what each case pins. The admissions prove the mapping; the refusals
// prove the rule still refuses BY NAME rather than by accident, which is the
// property that would silently rot if the mapping ever grew a default branch
// that guessed.
void testContainerColourMapping() {
  struct Case {
    const char *name;
    std::array<std::uint64_t, 3> colour;  // matrix, transfer, primaries
    bool admitted;
    MediaColorPrimaries primaries;
    MediaTransferFunction transfer;
    MediaMatrixCoefficients matrix;
  };
  // ISO/IEC 23091-2: primaries 9 = BT.2020, transfer 16 = PQ, 18 = HLG,
  // matrix 9 = BT.2020 non-constant luminance, 5/6 = the BT.601 spellings,
  // transfer 13 = sRGB, primaries 5 = BT.470BG.
  const Case cases[] = {
      {"BT.709 triple", {1, 1, 1}, true, MediaColorPrimaries::Bt709,
       MediaTransferFunction::Bt709, MediaMatrixCoefficients::Bt709},
      {"BT.2020 PQ", {9, 16, 9}, true, MediaColorPrimaries::Bt2020,
       MediaTransferFunction::Pq, MediaMatrixCoefficients::Bt2020Ncl},
      {"BT.2020 HLG", {9, 18, 9}, true, MediaColorPrimaries::Bt2020,
       MediaTransferFunction::Hlg, MediaMatrixCoefficients::Bt2020Ncl},
      // The SDR case this work incidentally fixed: a plain BT.601-matrix WebM
      // (test-media/sample-vp9.webm carries exactly MatrixCoefficients=5) was
      // refused outright and fell back to mpv, even though the identical
      // stream in MP4 has always been admitted.
      {"BT.601 matrix", {5, 1, 1}, true, MediaColorPrimaries::Bt709,
       MediaTransferFunction::Bt709, MediaMatrixCoefficients::Bt601},
      {"unspecified triple", {2, 2, 2}, true, MediaColorPrimaries::Unknown,
       MediaTransferFunction::Unknown, MediaMatrixCoefficients::Unknown},
      // BT.2020's 10/12-bit transfers are the BT.709 curve; CoreMedia names
      // them ITU_R_709_2 and the same stream is admitted from MP4.
      {"BT.2020 SDR, transfer 14", {9, 14, 9}, true, MediaColorPrimaries::Bt2020,
       MediaTransferFunction::Bt709, MediaMatrixCoefficients::Bt2020Ncl},
      {"BT.2020 SDR, transfer 15", {9, 15, 9}, true, MediaColorPrimaries::Bt2020,
       MediaTransferFunction::Bt709, MediaMatrixCoefficients::Bt2020Ncl},
      // Refusals, each for its own reason.
      {"sRGB transfer", {1, 13, 1}, false, {}, {}, {}},
      {"BT.601 primaries", {1, 1, 5}, false, {}, {}, {}},
      {"unknown transfer 17", {9, 17, 9}, false, {}, {}, {}},
  };
  for (const Case &c : cases) {
    FixtureSpec spec;
    spec.videoColour = c.colour;
    const PreparedFixture prepared = prepareFixture(spec);
    const bool ready = prepared.outcome.status == MediaSourceOpenStatus::Ready &&
                       prepared.outcome.asset != nullptr;
    const std::string decidedMessage =
        std::string("container Colour case is decided as expected: ") + c.name;
    expect(ready == c.admitted, decidedMessage.c_str());
    if (!ready || !c.admitted) {
      continue;
    }
    const auto descriptor = prepared.outcome.asset->descriptor();
    const auto *video = descriptor != nullptr
                            ? wam::media::findMediaTrack(*descriptor, 1)
                            : nullptr;
    const std::string mappedMessage =
        std::string("container Colour maps onto the modelled facts: ") + c.name;
    expect(video != nullptr && video->video &&
               video->video->colorPrimaries == c.primaries &&
               video->video->transferFunction == c.transfer &&
               video->video->matrixCoefficients == c.matrix,
           mappedMessage.c_str());
  }
}

// MasteringMetadata / MaxCLL / MaxFALL are PRESENCE facts, not payloads:
// VideoToolbox copies the real MDCV and CLLI onto the decoded surface from the
// in-band SEI, so re-carrying the container's copy would create a second copy
// that could only ever disagree with the decoder's.
//
// This is fixture-only coverage on purpose, and the reason is recorded rather
// than hidden: ffmpeg's matroska muxer writes NO MasteringMetadata, MaxCLL or
// MaxFALL on a `-c copy` remux of an MP4 that demonstrably carries all three
// (measured with an EBML dump). No available tool produces a real .mkv with these elements, so the synthetic fixture is the
// only thing that reaches this path.
void testHdrMetadataPresenceIsModelledNotRefused() {
  {
    FixtureSpec spec;
    spec.videoColour = std::array<std::uint64_t, 3>{9, 16, 9};
    spec.videoMasteringMetadata = true;
    spec.videoMaxCll = 1000;
    spec.videoMaxFall = 400;
    const PreparedFixture prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
               prepared.outcome.asset != nullptr,
           "HDR mastering/light metadata no longer refuses the track");
    if (prepared.outcome.asset == nullptr) {
      return;
    }
    const auto descriptor = prepared.outcome.asset->descriptor();
    const auto *video = descriptor != nullptr
                            ? wam::media::findMediaTrack(*descriptor, 1)
                            : nullptr;
    expect(video != nullptr && video->video &&
               video->video->masteringDisplayColorVolumePresent &&
               video->video->contentLightLevelInfoPresent,
           "mastering-display and content-light presence reach the descriptor");
  }
  {
    // MaxCLL = 0 is a PRESENT element carrying zero, not an absent one. The
    // old refusal tested the optional's engaged-ness and so refused this too;
    // the presence fact must still report it.
    FixtureSpec spec;
    spec.videoMaxCll = 0;
    const PreparedFixture prepared = prepareFixture(spec);
    const auto descriptor = prepared.outcome.asset != nullptr
                                ? prepared.outcome.asset->descriptor()
                                : nullptr;
    const auto *video = descriptor != nullptr
                            ? wam::media::findMediaTrack(*descriptor, 1)
                            : nullptr;
    expect(video != nullptr && video->video &&
               video->video->contentLightLevelInfoPresent &&
               !video->video->masteringDisplayColorVolumePresent,
           "a present MaxCLL of zero is still a content-light presence fact");
  }
  {
    FixtureSpec spec;
    spec.videoColour = std::nullopt;
    const PreparedFixture prepared = prepareFixture(spec);
    const auto descriptor = prepared.outcome.asset != nullptr
                                ? prepared.outcome.asset->descriptor()
                                : nullptr;
    const auto *video = descriptor != nullptr
                            ? wam::media::findMediaTrack(*descriptor, 1)
                            : nullptr;
    expect(video != nullptr && video->video &&
               !video->video->masteringDisplayColorVolumePresent &&
               !video->video->contentLightLevelInfoPresent,
           "a file with no Colour element states no HDR presence facts");
  }
}

// THE REMUXED PORTRAIT CAPTURE. ffmpeg writes an MP4 display matrix into a
// Matroska Projection as a bare ProjectionPoseRoll (type 0, no yaw/pitch),
// -90 for every iPhone/Sony portrait clip. That is the same quarter turn the
// MP4 route carries on rotationDegrees, and the picture must reach the layer
// upright; everything that is not that one shape stays refused.
void testProjectionQuarterTurn() {
  struct Rotation {
    std::int16_t degrees{0};
    bool identity{true};
    wam::media::MediaRational displayWidth{};
    wam::media::MediaRational displayHeight{};
  };
  const auto rotationOf =
      [](const FixtureSpec& spec) -> std::optional<Rotation> {
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      return std::nullopt;
    }
    const auto descriptor = prepared.outcome.asset->descriptor();
    const auto* video = descriptor != nullptr
                            ? wam::media::findMediaTrack(*descriptor, 1)
                            : nullptr;
    if (video == nullptr || !video->video) {
      return std::nullopt;
    }
    const auto size = wam::media::mediaVideoDisplaySize(*video->video);
    return Rotation{video->video->rotationDegrees,
                    video->video->identityTransform, size.width, size.height};
  };
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.roll = -90.0F};
    const auto rotation = rotationOf(spec);
    expect(rotation.has_value() && rotation->degrees == 90 &&
               !rotation->identity &&
               rotation->displayWidth == wam::media::MediaRational{kSampleAvcHeight, 1} &&
               rotation->displayHeight == wam::media::MediaRational{kSampleAvcWidth, 1},
           "a rectangular Projection with roll -90 is the 90-degree clockwise "
           "quarter turn, and the display rectangle is transposed");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.roll = 90.0F};
    const auto rotation = rotationOf(spec);
    expect(rotation.has_value() && rotation->degrees == 270 &&
               !rotation->identity,
           "roll +90 (counter-clockwise) is the 270-degree clockwise turn");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.roll = 180.0F};
    const auto rotation = rotationOf(spec);
    expect(rotation.has_value() && rotation->degrees == 180 &&
               !rotation->identity &&
               rotation->displayWidth == wam::media::MediaRational{kSampleAvcWidth, 1},
           "roll 180 is the half turn and keeps the coded rectangle");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.roll = 0.0F};
    const auto rotation = rotationOf(spec);
    expect(rotation.has_value() && rotation->degrees == 0 &&
               rotation->identity,
           "a rectangular Projection with roll 0 is the identity");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.roll = -45.0F};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a roll that is not a quarter turn is refused");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.type = 1, .roll = -90.0F};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "an equirectangular Projection is refused even with a "
                       "quarter-turn roll");
  }
  {
    FixtureSpec spec;
    spec.videoProjection = FixtureSpec::Projection{.yaw = 90.0F};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a Projection with yaw is refused");
  }
  {
    FixtureSpec spec;
    spec.videoProjection =
        FixtureSpec::Projection{.roll = -90.0F, .privateData = true};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a Projection carrying ProjectionPrivate is refused");
  }
}

// THE REMUXED HDR iPHONE CAPTURE. ffmpeg copies the MP4's dvvC box into a
// BlockAdditionMapping; the base layer is plain HEVC Main 10 (HLG) that
// VideoToolbox decodes, so a profile-8 record with a cross-compatible base and
// no enhancement layer is admitted and ignored. Records whose base layer is
// not a standalone stream, and every other mapping, keep refusing.
void testDolbyVisionMappingAdmission() {
  constexpr std::uint64_t kDvvC{0x64767643};
  constexpr std::uint64_t kDvcC{0x64766343};
  // dv_version 1.0, then profile/level/flags and the compatibility id.
  const auto record = [](std::uint8_t profile, std::uint8_t level,
                         bool rpu, bool el, bool bl,
                         std::uint8_t compatibility) {
    Bytes bytes(24, std::byte{0});
    bytes[0] = std::byte{1};
    bytes[2] = static_cast<std::byte>((profile << 1U) | (level >> 5U));
    bytes[3] = static_cast<std::byte>(((level & 0x1FU) << 3U) |
                                      (rpu ? 4U : 0U) | (el ? 2U : 0U) |
                                      (bl ? 1U : 0U));
    bytes[4] = static_cast<std::byte>(compatibility << 4U);
    return bytes;
  };
  const auto admitted = [](const FixtureSpec& spec) {
    const PreparedFixture prepared = prepareFixture(spec);
    return prepared.outcome.status == MediaSourceOpenStatus::Ready &&
           prepared.outcome.asset != nullptr;
  };
  {
    // Profile 8.4 (HLG base), the lake_summit_29 / iPhone HDR shape.
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(8, 4, true, false, true, 4)};
    expect(admitted(spec),
           "a dvvC profile 8.4 mapping (HLG cross-compatible base layer) is "
           "admitted");
  }
  {
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvcC, record(8, 5, true, false, true, 1)};
    expect(admitted(spec),
           "a dvcC profile 8.1 mapping (HDR10 base layer) is admitted");
  }
  {
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(5, 6, true, false, true, 0)};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "profile 5 (no standalone base layer) is refused");
  }
  {
    // The profile rule on its own: a profile-5 record that claims an HLG
    // compatibility id is still refused, because profile 5's base layer is
    // IPT-PQ-C2 whatever the id says.
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(5, 6, true, false, true, 4)};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "profile 5 is refused even with a compatibility id");
  }
  {
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(7, 6, true, true, true, 6)};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "profile 7 (enhancement layer present) is refused");
  }
  {
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(8, 4, true, false, true, 0)};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "profile 8 with compatibility id 0 is refused");
  }
  {
    // The enhancement-layer rule on its own: an otherwise admissible
    // profile-8 record that states an enhancement layer is refused, because
    // the base layer alone is then not the picture the file describes.
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        kDvvC, record(8, 4, true, true, true, 4)};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "profile 8 with an enhancement layer is refused");
  }
  {
    Bytes truncated = record(8, 4, true, false, true, 4);
    truncated.pop_back();
    FixtureSpec spec;
    spec.videoBlockAdditionMapping =
        FixtureSpec::BlockAdditionMapping{kDvvC, truncated};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a record that is not exactly 24 bytes is refused");
  }
  {
    // BlockAddIDType 0 with a BlockAddIDValue is a per-Block addition
    // (alpha, or an opaque extension), which no Block here may carry.
    FixtureSpec spec;
    spec.videoBlockAdditionMapping = FixtureSpec::BlockAdditionMapping{
        0, record(8, 4, true, false, true, 4), 2};
    expectPrepareError(spec, MediaRefusalClass::CodecConfiguration,
                       "a non-Dolby-Vision BlockAdditionMapping is refused");
  }
}

// THE GSTREAMER VFR CASE.
//
// matroskamux writes neither BlockDuration nor DefaultDuration for a
// variable-frame-rate capture. Before the one-Block lookahead, such a file
// PLAYED -- the cursor's two-arm duration chain has no trailing else, so the
// sample simply came out with a default-constructed, invalid MediaTime -- but
// it could not serve an Accurate seek, because matroskaAccurateVideoDecodeOnly
// refuses a sample whose interval is not exact and positive.
//
// The fixture's gaps are deliberately non-uniform (33, 67, 33, 67 ticks), so a
// lookahead that assumed a fixed stride would be caught rather than flattered.
void testVariableFrameRateDurationLookahead() {
  FixtureSpec spec;
  spec.videoVariableFrameRate = true;
  spec.videoDefaultDuration = false;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;
  const PreparedFixture prepared = prepareFixture(spec);
  expect(prepared.outcome.status == MediaSourceOpenStatus::Ready &&
             prepared.outcome.asset != nullptr,
         "a VFR file with no BlockDuration and no DefaultDuration prepares");
  if (prepared.outcome.asset == nullptr) {
    return;
  }
  const MatroskaPreparedAsset& asset = prepared.asset();
  const MatroskaPlanOutcome plan =
      asset.planGeneration(MediaTime{0, 1}, MediaSeekMode::KeyFrame);
  expect(plan.plan.has_value(), "the VFR fixture plans from its origin");
  if (!plan.plan) {
    return;
  }
  auto cursor = asset.makeVideoCursor(*plan.plan);
  expect(cursor != nullptr, "the VFR fixture makes a video cursor");
  if (cursor == nullptr) {
    return;
  }

  // Ticks are 0,33,100,133,200 within each Cluster, and the Clusters start at
  // 0, 500 and 1000. So the expected durations are the successor deltas --
  // including ACROSS a Cluster boundary, where the gap is 300 -- and the final
  // frame falls to the last-frame rule.
  const std::int64_t ticks[] = {0,   33,  100,  133,  200,
                                500, 533, 600,  633,  700,
                                1000, 1033, 1100, 1133, 1200};
  constexpr std::size_t kBlocks = 15;
  const auto readsBefore = prepared.reader->totalRead;
  bool allValid = true;
  bool allExact = true;
  std::size_t seen = 0;
  for (std::size_t index = 0; index < kBlocks; ++index) {
    const MatroskaCursorReadResult result = cursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    if (sample == nullptr) {
      break;
    }
    ++seen;
    allValid = allValid && sample->duration.valid() &&
               sample->duration.value > 0;
    // The last frame has no successor and takes the previous delta (67).
    const std::int64_t expectedTicks =
        index + 1 < kBlocks ? ticks[index + 1] - ticks[index] : 67;
    allExact = allExact && sample->presentationTime == tickTime(ticks[index]) &&
               sample->duration == tickTime(expectedTicks);
  }
  expect(seen == kBlocks, "the VFR cursor emits every Block exactly once");
  expect(allValid,
         "every VFR video sample carries a valid positive duration");
  expect(allExact,
         "each VFR duration is its successor's timestamp delta, and the final "
         "frame takes the last derived duration");
  expect(std::holds_alternative<MatroskaCursorEnd>(cursor->readNext()),
         "the VFR cursor ends after its last Block");
  expect(std::holds_alternative<MatroskaCursorEnd>(cursor->readNext()),
         "the VFR cursor's end is idempotent");

  // THE READ-COUNT GUARANTEE. The lookahead DEFERS a parse, it never repeats
  // one: `pending` owns the already-parsed successor, so a full walk still
  // parses every Block exactly once and still copies no frame payload. This is
  // the same ceiling the non-VFR cursor walk is held to.
  expect(prepared.reader->totalRead - readsBefore <
             spec.largeVideoFrameBytes / 4U + 4096U,
         "the VFR lookahead keeps cursor reads structural");
}

// A read cancelled while the lookahead is parsing the successor must not lose
// the frame it was holding: the cursor resumes with it, exactly as a cancelled
// read without lookahead resumes at the same Block.
void testVariableFrameRateLookaheadSurvivesCancellation() {
  FixtureSpec spec;
  spec.videoVariableFrameRate = true;
  spec.videoDefaultDuration = false;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;
  const std::int64_t ticks[] = {0,   33,  100,  133,  200,
                                500, 533, 600,  633,  700,
                                1000, 1033, 1100, 1133, 1200};
  bool sawCancellation = false;
  for (std::size_t at = 1; at <= 64; ++at) {
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      expect(false, "the VFR fixture prepares");
      return;
    }
    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{0, 1}, MediaSeekMode::KeyFrame);
    auto cursor =
        plan.plan ? prepared.asset().makeVideoCursor(*plan.plan) : nullptr;
    if (cursor == nullptr) {
      expect(false, "the VFR fixture makes a video cursor");
      return;
    }
    std::atomic<bool> cancelled{false};
    prepared.reader->cancellation = &cancelled;
    prepared.reader->cancelAtRead = prepared.reader->reads + at;
    std::vector<MediaTime> presented;
    MatroskaCursorReadResult result =
        cursor->readNext({&cancelled, atomicCancellation});
    prepared.reader->cancelAtRead = 0;
    prepared.reader->cancellation = nullptr;
    sawCancellation = sawCancellation ||
                      std::holds_alternative<MatroskaCursorCancelled>(result);
    for (;;) {
      if (const MatroskaCompressedSample* sample = sampleOf(result)) {
        presented.push_back(sample->presentationTime);
      } else if (!std::holds_alternative<MatroskaCursorCancelled>(result)) {
        break;
      }
      result = cursor->readNext();
    }
    bool complete = presented.size() == std::size(ticks);
    for (std::size_t index = 0; complete && index < presented.size(); ++index)
      complete = presented[index] == tickTime(ticks[index]);
    expect(complete,
           "a cancelled lookahead neither skips nor repeats a VFR frame");
  }
  expect(sawCancellation, "the sweep cancels at least one cursor read");
}

int main() {
  {
    constexpr std::array<std::uint8_t,52> avcc{0x01,0xf4,0x00,0x1e,0xff,0xe1,0x00,0x1e,0x67,0xf4,0x00,0x1e,0x91,0x9b,0x28,0x14,0x05,0xff,0x13,0x80,0xb5,0x01,0x01,0x01,0x40,0x00,0x00,0x03,0x00,0x40,0x00,0x00,0x0c,0x83,0xc5,0x8b,0x65,0x80,0x01,0x00,0x07,0x68,0xeb,0xe0,0x43,0x11,0x21,0x10,0xff,0xf8,0xf8,0x00};
    for (const auto range : {0U, 1U, 2U, 3U, 4U}) {
      FixtureSpec spec;
      spec.videoCodecPrivate = fromOctets(avcc);
      spec.videoPixelWidth = 640; spec.videoPixelHeight = 360;
      spec.videoRange = range;
      const auto prepared = prepareFixture(spec);
      expect(bool(prepared.outcome.asset) == (0 == 0 && range < 2),
             "444 requires limited coded range and unambiguous limited presentation range");
    }
  }
  {
    constexpr std::array<std::uint8_t,52> avcc{0x01,0xf4,0x00,0x1e,0xff,0xe1,0x00,0x1e,0x67,0xf4,0x00,0x1e,0x91,0x9b,0x28,0x14,0x05,0xff,0x13,0x80,0xb7,0x01,0x01,0x01,0x40,0x00,0x00,0x03,0x00,0x40,0x00,0x00,0x0c,0x83,0xc5,0x8b,0x65,0x80,0x01,0x00,0x07,0x68,0xeb,0xe0,0x43,0x11,0x21,0x10,0xff,0xf8,0xf8,0x00};
    for (const auto range : {0U, 1U, 2U, 3U, 4U}) {
      FixtureSpec spec;
      spec.videoCodecPrivate = fromOctets(avcc);
      spec.videoPixelWidth = 640; spec.videoPixelHeight = 360;
      spec.videoRange = range;
      const auto prepared = prepareFixture(spec);
      expect(bool(prepared.outcome.asset) == (1 == 0 && range < 2),
             "444 requires limited coded range and unambiguous limited presentation range");
    }
  }
  {
    constexpr std::array<std::uint8_t,51> fullRangeAvcc{0x01,0x64,0x00,0x1e,0xff,0xe1,0x00,0x1e,0x67,0x64,0x00,0x1e,0xac,0xd9,0x40,0xa0,0x2f,0xf9,0x70,0x16,0xe0,0x40,0x40,0xc8,0x00,0x00,0x03,0x00,0x08,0x00,0x00,0x03,0x01,0x90,0x78,0xb1,0x6c,0xb0,0x01,0x00,0x06,0x68,0xeb,0xe3,0xcb,0x22,0xc0,0xfd,0xf8,0xf8,0x00};
    for (const auto range : {0U, 1U, 2U}) {
      FixtureSpec spec;
      spec.videoCodecPrivate = fromOctets(fullRangeAvcc);
      spec.videoPixelWidth = 640; spec.videoPixelHeight = 360;
      spec.videoRange = range;
      const auto prepared = prepareFixture(spec);
      expect(prepared.outcome.asset &&
                 prepared.outcome.asset->descriptor()->tracks.front().video->fullRangeVideo == (range != 1),
             "unspecified Matroska range inherits the full-range VUI; explicit range overrides it");
    }
  }
  {
    FixtureSpec spec;
    spec.videoRange = 2;
    const auto prepared = prepareFixture(spec);
    expect(prepared.outcome.asset && prepared.outcome.asset->descriptor()->tracks.front().video->fullRangeVideo,
           "Matroska retains full range for scoped presentation qualification");
  }
  {
    FixtureSpec spec = mpeg4VisualFixtureSpec();
    spec.videoRange = 2;
    const auto prepared = prepareFixture(spec);
    expect(prepared.outcome.status == MediaSourceOpenStatus::Unsupported &&
               prepared.outcome.message == "SoftwareColorUnqualified: MPEG-4 full-range container signaling",
           "unqualified Apple Simple Profile full range retains its named refusal");
#if defined(WAM_ENABLE_AVCODEC_STAGE)
    spec.videoCodecPrivate = fromOctets(kSampleMpeg4AdvancedSimple);
    const auto asp = prepareFixture(spec);
    expect(asp.outcome.asset && asp.outcome.asset->descriptor()->tracks.front().video->fullRangeVideo,
           "qualified ASP retains its container range in the published descriptor");
#endif
  }
  testCompleteDocumentPreparation();
  testVariableFrameRateDurationLookahead();
  testVariableFrameRateLookaheadSurvivesCancellation();
  testContainerColourMapping();
  testHdrMetadataPresenceIsModelledNotRefused();
  testAdmittedPreparationDoesNotWalkClusterTails();
  testSubtitleCuesAreNotProvenAtOpen();
  testVideoDisplayGeometry();
  testProjectionQuarterTurn();
  testDolbyVisionMappingAdmission();
  testMultichannelAacAdmitted();
  testInadmissibleAacRefusedBeforeClusterScan();
  testPreparationRequestValidation();
  testBoundedIndexes();
  testCodecAdmissionAndSelection();
  testLeadingAudioOrdinal();
  testMissingAudioOrdinalFailsFast();
  testAccuratePlanning();
  testKeyFramePlanning();
  testPlanningRejectsNonRandomAccessCue();
  testPlanningWithoutAudio();
  testIgnoredAudioIsNotJudged();
  testVideoCursor();
  testAudioCursorLacingAndGrid();
  testCursorSampleLimits();
  testCursorOwnershipAndMoves();
  testCopyRanges();
  testMutationAndCancellation();
  testScannedRandomAccessIndex();
  testMalformedDocuments();
  testStructuralByteCeilings();
  testFractionalDuration();
  testLocalFilePreparation();
  if (failures != 0) {
    std::cerr << failures << " Matroska demuxer test(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Matroska demuxer tests passed\n";
  return EXIT_SUCCESS;
}
