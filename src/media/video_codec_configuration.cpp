#include "media/video_codec_configuration.hpp"

#include "media/rbsp_bit_reader.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <string>

namespace wam::media {
namespace {

using Error = VideoCodecConfigurationError;

[[nodiscard]] VideoCodecConfigurationInspection rejected(Error error) noexcept {
  return {error, std::nullopt};
}

[[nodiscard]] VideoCodecConfigurationLimits
effectiveLimits(VideoCodecConfigurationLimits requested) noexcept {
  requested.maximumConfigurationBytes =
      std::min(requested.maximumConfigurationBytes,
               MediaSourceLimits::kHardMaximumCodecConfigurationBytes);
  requested.maximumWidth =
      std::min(requested.maximumWidth, MediaSourceLimits::kHardMaximumCodedWidth);
  requested.maximumHeight =
      std::min(requested.maximumHeight, MediaSourceLimits::kHardMaximumCodedHeight);
  requested.maximumPixels =
      std::min(requested.maximumPixels, MediaSourceLimits::kHardMaximumCodedPixels);
  requested.maximumReorderFrames =
      std::min(requested.maximumReorderFrames, kMaximumVideoCodecReorderFrames);
  return requested;
}

[[nodiscard]] std::span<const std::uint8_t>
asBytes(std::span<const std::byte> bytes) noexcept {
  return {reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()};
}

[[nodiscard]] std::uint16_t readBigEndian16(std::span<const std::uint8_t> bytes,
                                            std::size_t offset) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(bytes[offset]) << 8U) |
      static_cast<std::uint16_t>(bytes[offset + 1U]));
}

[[nodiscard]] std::uint32_t readBigEndian32(std::span<const std::uint8_t> bytes,
                                            std::size_t offset) noexcept {
  return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
         (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
         (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
         static_cast<std::uint32_t>(bytes[offset + 3U]);
}

// AV1, VP9 and MPEG-4 Part 2 headers are plain bit strings: none of them uses
// the RBSP emulation-prevention escaping that RbspBitReader must undo, and
// applying that unescaping to them would corrupt any header containing
// 00 00 03. Same latching contract as RbspBitReader otherwise.
class PlainBitReader final {
public:
  explicit PlainBitReader(std::span<const std::uint8_t> bytes) noexcept
      : bytes_(bytes) {}

  [[nodiscard]] bool ok() const noexcept { return !failed_; }
  void require(bool condition) noexcept { failed_ = failed_ || !condition; }

  bool readBit() noexcept { return readBits(1U) != 0U; }

  std::uint32_t readBits(std::size_t count) noexcept {
    if (failed_ || count > 32U || count > bitsRemaining()) {
      failed_ = true;
      return 0U;
    }
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < count; ++index) {
      const std::uint8_t current = bytes_[bitOffset_ / 8U];
      const std::size_t shift = 7U - (bitOffset_ % 8U);
      value = (value << 1U) |
              static_cast<std::uint32_t>((current >> shift) & 1U);
      ++bitOffset_;
    }
    return value;
  }

  void skipBits(std::size_t count) noexcept {
    if (failed_ || count > bitsRemaining()) {
      failed_ = true;
      return;
    }
    bitOffset_ += count;
  }

  // AV1 uvlc(): a unary prefix of zeroes then that many suffix bits. A prefix
  // of 32 or more is the spec's saturated "value unknown" encoding, which no
  // field this parser needs may legitimately use, so it fails closed.
  std::uint32_t readUvlc() noexcept {
    std::size_t leadingZeroBits = 0;
    while (!readBit()) {
      if (failed_ || ++leadingZeroBits >= 32U) {
        failed_ = true;
        return 0U;
      }
    }
    const std::uint32_t suffix = readBits(leadingZeroBits);
    return static_cast<std::uint32_t>(
        suffix + (std::uint64_t{1} << leadingZeroBits) - 1U);
  }

  // AV1 trailing_bits(): a single one bit then zero bits to the byte boundary,
  // and nothing after it.
  [[nodiscard]] bool finishTrailingBits() noexcept {
    require(readBit());
    while ((bitOffset_ % 8U) != 0U && !failed_) {
      require(!readBit());
    }
    return ok() && bitOffset_ == bytes_.size() * 8U;
  }

  [[nodiscard]] std::size_t bitsRemaining() const noexcept {
    return bytes_.size() * 8U - bitOffset_;
  }

private:
  std::span<const std::uint8_t> bytes_;
  std::size_t bitOffset_{0};
  bool failed_{false};
};

// ISO/IEC 23091-2 value 2 is "unspecified": it carries exactly as much color
// information as an absent color description, which this function already
// admits. Rejecting it while admitting absence is not a safety property, it is
// an inconsistency -- and a costly one, because encoders routinely emit an
// explicit matrix with unspecified primaries/transfer. The same stream is
// admitted through AVFoundation, so refusing it only here would make one file
// play as .mp4 and fail as .mkv. Genuinely out-of-envelope descriptions
// (BT.2020 primaries, PQ/HLG transfer) remain rejected by this SDR predicate.
[[nodiscard]] constexpr bool sdrColorComponentAdmitted(
    std::uint32_t value, std::uint32_t bt709Value) noexcept {
  return value == bt709Value || value == 2U;
}

// The transfers that are the BT.709 curve: BT.709 (1), SMPTE 170M (6), and
// BT.2020's 10- and 12-bit forms (14, 15), which CoreMedia also names
// ITU_R_709_2 and mediaTransferFunctionFromIso maps to Bt709.
[[nodiscard]] constexpr bool bt709CurveTransfer(std::uint32_t value) noexcept {
  return value == 1U || value == 6U || value == 14U || value == 15U;
}

// SMPTE 170M (value 6) is admitted for primaries and transfer alongside
// BT.709: the transfer curve is the same function under two names, and the
// primaries are the SMPTE-C set every producer in this repo maps onto the
// single BT.601 primaries enumerator (mediaColorPrimariesFromIso in both
// demuxers) and spells back as SMPTE_C. BT.470BG (5) stays refused for
// primaries -- different chromaticities that one enumerator cannot carry.
[[nodiscard]] bool
supportedSdrColor(const VideoCodecColorFacts &color) noexcept {
  if (!color.colorDescriptionPresent) {
    return true;
  }
  return (sdrColorComponentAdmitted(color.colorPrimaries, 1U) ||
          color.colorPrimaries == 6U) &&
         (color.transferCharacteristics == 2U ||
          bt709CurveTransfer(color.transferCharacteristics)) &&
         (color.matrixCoefficients == 1U || color.matrixCoefficients == 2U ||
          color.matrixCoefficients == 5U || color.matrixCoefficients == 6U);
}

// The HDR widening, stated on the ISO/IEC 23091-2 numbers because this layer
// sees numbers rather than the modelled enums. The admitted set is exactly
// media::mediaVideoColorAdmitted()'s -- BT.2020 primaries (9), the PQ (16) and
// HLG (18) transfers, and the BT.2020 non-constant-luminance matrix (9) --
// restated here rather than shared, because the two vocabularies are
// genuinely different. The pairing is checked by a test that walks both.
//
// Note this is a SUPERSET of supportedSdrColor: an HDR-admitting route must
// still admit everything the SDR route did, so the SDR predicate is asked
// first and this only ever widens.
[[nodiscard]] bool supportedColor(const VideoCodecColorFacts &color,
                                  bool admitHdr) noexcept {
  if (supportedSdrColor(color)) {
    return true;
  }
  if (!admitHdr) {
    return false;
  }
  return (color.colorPrimaries == 1U || color.colorPrimaries == 2U ||
          color.colorPrimaries == 9U) &&
         (bt709CurveTransfer(color.transferCharacteristics) ||
          color.transferCharacteristics == 2U ||
          color.transferCharacteristics == 16U ||
          color.transferCharacteristics == 18U) &&
         (color.matrixCoefficients == 1U || color.matrixCoefficients == 2U ||
          color.matrixCoefficients == 5U || color.matrixCoefficients == 6U ||
          color.matrixCoefficients == 9U);
}

// vui_parameters() from aspect_ratio_info_present_flag through the colour
// description, shared by H.264 E.1.1 and HEVC E.2.1 which agree to the bit.
void parseVuiColorPrefix(RbspBitReader &bits,
                         VideoCodecColorFacts &color) noexcept {
  if (bits.readBit() && bits.readBits(8U) == 255U) {
    bits.skipBits(32U);
  }
  if (bits.readBit()) {
    bits.skipBits(1U);
  }
  color.videoSignalTypePresent = bits.readBit();
  if (!color.videoSignalTypePresent) {
    return;
  }
  bits.skipBits(3U);
  color.fullRange = bits.readBit();
  color.colorDescriptionPresent = bits.readBit();
  if (!color.colorDescriptionPresent) {
    return;
  }
  color.colorPrimaries = static_cast<std::uint8_t>(bits.readBits(8U));
  color.transferCharacteristics = static_cast<std::uint8_t>(bits.readBits(8U));
  color.matrixCoefficients = static_cast<std::uint8_t>(bits.readBits(8U));
}

void skipH264ScalingList(RbspBitReader &bits, std::size_t size) noexcept {
  std::int32_t lastScale = 8;
  std::int32_t nextScale = 8;
  for (std::size_t index = 0; index < size; ++index) {
    if (nextScale != 0) {
      nextScale =
          (lastScale + bits.readSignedExpGolombWithin(-128, 127) + 256) % 256;
    }
    if (nextScale != 0) {
      lastScale = nextScale;
    }
  }
}

void skipH264Hrd(RbspBitReader &bits) noexcept {
  const std::uint32_t cpbCountMinusOne = bits.readUnsignedExpGolombAtMost(31U);
  bits.skipBits(8U);
  for (std::uint32_t index = 0; index <= cpbCountMinusOne; ++index) {
    bits.skipExpGolomb(2U);
    bits.skipBits(1U);
  }
  bits.skipBits(20U);
}

[[nodiscard]] std::optional<std::uint32_t>
h264MaxDpbMacroblocks(std::uint32_t level, bool level1b) noexcept {
  switch (level) {
  case 9U:
  case 10U:
    return 396U;
  case 11U:
    return level1b ? 396U : 900U;
  case 12U:
  case 13U:
  case 20U:
    return 2376U;
  case 21U:
    return 4752U;
  case 22U:
  case 30U:
    return 8100U;
  case 31U:
    return 18000U;
  case 32U:
    return 20480U;
  case 40U:
  case 41U:
    return 32768U;
  case 42U:
    return 34816U;
  case 50U:
    return 110400U;
  case 51U:
  case 52U:
    return 184320U;
  case 60U:
  case 61U:
  case 62U:
    return 696320U;
  default:
    return std::nullopt;
  }
}

// Table A-1 MaxFS, paired with MaxDpbMbs for the inferred-depth repair.
[[nodiscard]] std::uint32_t h264MaxFrameMacroblocks(std::uint32_t level,
                                                   bool level1b) noexcept {
  switch (level) {
  case 9: case 10: return 99;
  case 11: return level1b ? 99 : 396;
  case 12: case 13: case 20: return 396;
  case 21: return 792;
  case 22: case 30: return 1620;
  case 31: return 3600;
  case 32: return 5120;
  case 40: case 41: return 8192;
  case 42: return 8704;
  case 50: return 22080;
  case 51: case 52: return 36864;
  case 60: case 61: case 62: return 139264;
  default: return 0;
  }
}

// The profiles whose SPS carries chroma_format_idc, the bit-depth fields and
// the scaling matrices (H.264 7.3.2.1.1). Reading a profile outside this set as
// "high" -- or one inside it as "not high" -- shifts every subsequent field by
// a variable number of bits, so this must be the full spec list, not the subset
// the admission whitelist below happens to reach today.
[[nodiscard]] constexpr bool h264HighProfile(std::uint32_t profile) noexcept {
  switch (profile) {
    case 44U:
    case 83U:
    case 86U:
    case 100U:
    case 110U:
    case 118U:
    case 122U:
    case 128U:
    case 134U:
    case 135U:
    case 138U:
    case 139U:
    case 244U:
      return true;
    default:
      return false;
  }
}

// The profiles for which constraint_set3_flag selects an intra-only profile
// (H.264 A.2.4-A.2.10): every picture is a reference-free intra picture, so
// the reorder depth is zero regardless of what the VUI declares.
[[nodiscard]] constexpr bool
h264ConstraintSet3ZeroReorder(std::uint32_t profile) noexcept {
  switch (profile) {
    case 44U:
    case 86U:
    case 100U:
    case 110U:
    case 122U:
    case 244U:
      return true;
    default:
      return false;
  }
}

// The one admission whitelist for AVC, read by the avcC record byte and again
// by every SPS inside it.
[[nodiscard]] constexpr bool h264AdmittedProfile(std::uint32_t profile) noexcept {
  return profile == 66U || profile == 77U || profile == 88U || profile == 100U;
}

// The admitted profiles and both classifiers must stay consistent: 100 is the
// only admitted profile whose SPS takes the high-profile parse path and the
// only one whose constraint_set3_flag means intra-only; 66/77/88 must take
// neither. Widening admission to a 10-bit profile without the parser and
// surface contract following would let the classifiers drift; these
// assertions pin that shut.
static_assert(h264HighProfile(100U) && h264ConstraintSet3ZeroReorder(100U));
static_assert(!h264HighProfile(66U) && !h264HighProfile(77U) &&
              !h264HighProfile(88U));
static_assert(!h264ConstraintSet3ZeroReorder(66U) &&
              !h264ConstraintSet3ZeroReorder(77U) &&
              !h264ConstraintSet3ZeroReorder(88U));
static_assert(h264AdmittedProfile(66U) && h264AdmittedProfile(77U) &&
              h264AdmittedProfile(88U) && h264AdmittedProfile(100U));

[[nodiscard]] constexpr bool
h264ConstraintSet3Level1b(std::uint32_t profile) noexcept {
  return profile == 66U || profile == 77U || profile == 88U;
}

// forbidden_zero_bit clear, the expected nal_unit_type, and a non-zero
// nal_ref_idc (a parameter set is always a reference NAL).
[[nodiscard]] bool validH264NalHeader(std::span<const std::uint8_t> nal,
                                      std::uint8_t expectedType,
                                      std::size_t minimumSize) noexcept {
  return nal.size() >= minimumSize && (nal[0] & 0x80U) == 0U &&
         (nal[0] & 0x1FU) == expectedType && (nal[0] & 0x60U) != 0U;
}

struct ParsedSpsFacts {
  std::uint32_t id{0};
  std::uint32_t dependencyId{0};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint8_t bitDepth{8};
  std::uint8_t chromaFormat{1};
  std::uint8_t reorderFrames{0};
  bool reorderFramesInferred{false};
  bool temporalIdNested{false};
  std::uint8_t frameNumberBits{0};
  VideoCodecColorFacts color{};
};

// chroma_format_idc through seq_scaling_matrix, present only for the
// high-profile family (H.264 7.3.2.1.1).
[[nodiscard]] Error parseH264SpsHighProfileFields(RbspBitReader &bits, bool software, bool hardware, ParsedSpsFacts& facts) noexcept {
  const std::uint32_t chromaFormat = bits.readUnsignedExpGolomb();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (chromaFormat != 1U && !((software || hardware) && chromaFormat == 2U) && !(hardware && chromaFormat == 3U)) {
    return Error::UnsupportedChromaFormat;
  }
  if (chromaFormat == 3U && bits.readBit()) return Error::UnsupportedChromaFormat;
  const std::uint32_t lumaDepthMinusEight = bits.readUnsignedExpGolomb();
  const std::uint32_t chromaDepthMinusEight = bits.readUnsignedExpGolomb();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (lumaDepthMinusEight != chromaDepthMinusEight ||
      (lumaDepthMinusEight != 0U && !((software || hardware) && chromaFormat != 3U && lumaDepthMinusEight == 2U))) {
    return Error::UnsupportedBitDepth;
  }
  facts.bitDepth = static_cast<std::uint8_t>(8U + lumaDepthMinusEight);
  facts.chromaFormat = static_cast<std::uint8_t>(chromaFormat);
  bits.skipBits(1U);
  if (bits.readBit()) {
    for (std::size_t index = 0; index < (chromaFormat == 3U ? 12U : 8U); ++index) {
      if (bits.readBit()) {
        skipH264ScalingList(bits, index < 6U ? 16U : 64U);
      }
    }
  }
  return Error::None;
}

// log2_max_frame_num_minus4 through the pic_order_cnt_type dependants.
void parseH264SpsPictureOrderCount(RbspBitReader &bits,
                                   ParsedSpsFacts &facts) noexcept {
  facts.frameNumberBits =
      static_cast<std::uint8_t>(bits.readUnsignedExpGolombAtMost(12U) + 4U);
  const std::uint32_t picOrderCountType = bits.readUnsignedExpGolombAtMost(2U);
  if (picOrderCountType == 0U) {
    bits.readUnsignedExpGolombAtMost(12U);
  } else if (picOrderCountType == 1U) {
    bits.skipBits(1U);
    bits.skipExpGolomb(2U);
    bits.skipExpGolomb(bits.readUnsignedExpGolombAtMost(255U));
  }
}

struct H264SpsGeometry {
  std::uint32_t maxReferenceFrames{0};
  std::uint64_t widthMbs{0};
  std::uint64_t heightMapUnits{0};
  std::uint64_t frameHeightMultiplier{1};
};

// max_num_ref_frames through frame_cropping. Reports the cropped luma
// dimensions into `facts` and keeps the macroblock geometry for the DPB bound.
[[nodiscard]] Error
parseH264SpsGeometry(RbspBitReader &bits,
                     const VideoCodecConfigurationLimits &limits,
                     H264SpsGeometry &geometry, ParsedSpsFacts &facts) noexcept {
  geometry.maxReferenceFrames = bits.readUnsignedExpGolomb();
  if (bits.readBit()) {  // gaps_in_frame_num_value_allowed_flag
    facts.frameNumberBits = 0U;
  }
  geometry.widthMbs = std::uint64_t{bits.readUnsignedExpGolomb()} + 1U;
  geometry.heightMapUnits = std::uint64_t{bits.readUnsignedExpGolomb()} + 1U;
  const bool frameMbsOnly = bits.readBit();
  geometry.frameHeightMultiplier = frameMbsOnly ? 1U : 2U;
  if (!frameMbsOnly) {
    bits.skipBits(1U);
  }
  bits.skipBits(1U);
  std::array<std::uint32_t, 4> crop{};
  if (bits.readBit()) {
    for (std::uint32_t &value : crop) {
      value = bits.readUnsignedExpGolomb();
    }
  }
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  // widthMbs and heightMapUnits are at most 2^32, so neither product can
  // overflow.
  const std::uint64_t storageWidth = geometry.widthMbs * 16U;
  const std::uint64_t storageHeight =
      geometry.heightMapUnits * geometry.frameHeightMultiplier * 16U;
  const std::uint64_t cropWidth =
      (static_cast<std::uint64_t>(crop[0]) + crop[1]) * (facts.chromaFormat == 3U ? 1U : 2U);
  const std::uint64_t cropHeight =
      (static_cast<std::uint64_t>(crop[2]) + crop[3]) *
      (frameMbsOnly ? 1U : 2U) * (facts.chromaFormat == 1U ? 2U : 1U);
  if (cropWidth >= storageWidth || cropHeight >= storageHeight) {
    return Error::MalformedRecord;
  }
  const std::uint64_t width = storageWidth - cropWidth;
  const std::uint64_t height = storageHeight - cropHeight;
  if (codecDimensionsExceedLimits(width, height, limits)) {
    return Error::DimensionLimitExceeded;
  }
  facts.width = static_cast<std::uint32_t>(width);
  facts.height = static_cast<std::uint32_t>(height);
  return Error::None;
}

// H.264 A.3.1 MaxDpbFrames for the level and picture size, bounded to the
// contract's reorder ceiling. Runs after the geometry gate, which bounds both
// axes to the contract ceiling, so the macroblock product fits in 2^59.
[[nodiscard]] Error h264MaximumDpbFrames(std::uint32_t profile,
                                         std::uint32_t compatibility,
                                         std::uint32_t level,
                                         const H264SpsGeometry &geometry,
                                         std::uint32_t &maximumDpbFrames) noexcept {
  const auto maximumDpbMacroblocks =
      h264MaxDpbMacroblocks(level, (compatibility & 0x10U) != 0U &&
                                       h264ConstraintSet3Level1b(profile));
  if (!maximumDpbMacroblocks) {
    return Error::MalformedRecord;
  }
  const std::uint64_t pictureMacroblocks = geometry.widthMbs *
                                           geometry.heightMapUnits *
                                           geometry.frameHeightMultiplier;
  maximumDpbFrames = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      kMaximumVideoCodecReorderFrames,
      static_cast<std::uint64_t>(*maximumDpbMacroblocks) / pictureMacroblocks));
  // Without a VUI buffering declaration, the SPS-owned DPB bound is its
  // max_num_ref_frames. This is separate from the E.2.1 reorder inference.
  if (geometry.maxReferenceFrames > 16U) return Error::MalformedRecord;
  const bool level1b = (compatibility & 0x10U) != 0U &&
                      h264ConstraintSet3Level1b(profile);
  if (maximumDpbFrames == 0U ||
      geometry.maxReferenceFrames > maximumDpbFrames ||
      pictureMacroblocks > h264MaxFrameMacroblocks(level, level1b)) {
    // A mislabelled level cannot override SPS geometry/reference statements.
    // If VUI supplies no reorder declaration, retain E.2.1's spec inference
    // using the smallest Table A-1 level admitting the picture, never refs as
    // a guessed reorder depth. Explicit VUI bounds are checked separately.
    maximumDpbFrames = 0;
    for (const auto candidate : {10U, 11U, 12U, 13U, 20U, 21U, 22U, 30U,
                                 31U, 32U, 40U, 41U, 42U, 50U, 51U, 52U,
                                 60U, 61U, 62U}) {
      const auto dpb = *h264MaxDpbMacroblocks(candidate, false);
      if (pictureMacroblocks <= h264MaxFrameMacroblocks(candidate, false) &&
          pictureMacroblocks <= dpb) {
        maximumDpbFrames = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(16U, dpb / pictureMacroblocks));
        break;
      }
    }
    if (maximumDpbFrames == 0U) return Error::MalformedRecord;
  }
  return Error::None;
}

// vui_parameters() (H.264 E.1.1) through bitstream_restriction.
// `reorderFrames` arrives as the E.2.1 inference and leaves as the stream's
// own statement when bitstream_restriction makes one.
[[nodiscard]] Error parseH264Vui(RbspBitReader &bits,
                                 const VideoCodecConfigurationLimits &limits,
                                 std::uint32_t maxReferenceFrames,
                                 ParsedSpsFacts &facts,
                                 std::uint32_t &reorderFrames) noexcept {
  parseVuiColorPrefix(bits, facts.color);
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (!supportedColor(facts.color, limits.admitHighDynamicRangeColor)) {
    return Error::UnsupportedColorDescription;
  }
  if (bits.readBit()) {
    bits.skipExpGolomb(2U);
  }
  if (bits.readBit()) {
    bits.require(bits.readBits(32U) != 0U);
    bits.require(bits.readBits(32U) != 0U);
    bits.skipBits(1U);
  }
  const bool nalHrd = bits.readBit();
  if (nalHrd) {
    skipH264Hrd(bits);
  }
  const bool vclHrd = bits.readBit();
  if (vclHrd) {
    skipH264Hrd(bits);
  }
  if (nalHrd || vclHrd) {
    bits.skipBits(1U);
  }
  bits.skipBits(1U);
  if (bits.readBit()) {
    bits.skipBits(1U);
    bits.skipExpGolomb(4U);
    reorderFrames = bits.readUnsignedExpGolomb();
    const std::uint32_t decodedFrameBuffering = bits.readUnsignedExpGolomb();
    // The SPS restriction is authoritative even when its level label implies
    // a smaller DPB. Keep all SPS-internal inequalities and the absolute cap.
    bits.require(reorderFrames <= decodedFrameBuffering &&
                 decodedFrameBuffering <= 16U &&
                 decodedFrameBuffering >= maxReferenceFrames);
    facts.reorderFramesInferred = false;
  }
  return bits.ok() ? Error::None : Error::MalformedRecord;
}

[[nodiscard]] Error parseH264Sps(std::span<const std::uint8_t> nal,
                                 std::uint8_t expectedProfile,
                                 std::uint8_t expectedCompatibility,
                                 std::uint8_t expectedLevel,
                                 const VideoCodecConfigurationLimits &limits,
                                 ParsedSpsFacts &facts) noexcept {
  if (!validH264NalHeader(nal, 7U, 5U)) {
    return Error::MalformedRecord;
  }
  RbspBitReader bits(nal.subspan(1U));
  const std::uint32_t profile = bits.readBits(8U);
  const std::uint32_t compatibility = bits.readBits(8U);
  const std::uint32_t level = bits.readBits(8U);
  if (!bits.ok() || profile != expectedProfile ||
      compatibility != expectedCompatibility || level != expectedLevel) {
    return Error::ParameterSetMismatch;
  }
  if ((compatibility & 0x03U) != 0U) {
    return Error::MalformedRecord;
  }
  if (!h264AdmittedProfile(profile) &&
      !((limits.admitSoftwareProfiles || limits.admitHardwareH264Profiles) && (profile == 110U || profile == 122U)) &&
      !(limits.admitHardwareH264Profiles && profile == 244U)) {
    return Error::UnsupportedProfile;
  }
  facts.id = bits.readUnsignedExpGolombAtMost(31U);
  if (h264HighProfile(profile)) {
    const Error error = parseH264SpsHighProfileFields(bits, limits.admitSoftwareProfiles && !h264AdmittedProfile(profile), limits.admitHardwareH264Profiles && !h264AdmittedProfile(profile), facts);
    if (error != Error::None) {
      return error;
    }
  }
  parseH264SpsPictureOrderCount(bits, facts);
  H264SpsGeometry geometry;
  const Error geometryError =
      parseH264SpsGeometry(bits, limits, geometry, facts);
  if (geometryError != Error::None) {
    return geometryError;
  }
  std::uint32_t maximumDpbFrames = 0;
  const Error dpbError = h264MaximumDpbFrames(profile, compatibility, level,
                                              geometry, maximumDpbFrames);
  if (dpbError != Error::None) {
    return dpbError;
  }
  // Nothing stated yet. E.2.1's two inference arms both apply: the
  // constraint_set3 arm infers an exact zero from a profile constraint the
  // stream really carries, so it is as good as a declaration; the general arm
  // infers MaxDpbFrames, which is only a ceiling.
  const bool intraOnly =
      (compatibility & 0x10U) != 0U && h264ConstraintSet3ZeroReorder(profile);
  std::uint32_t reorderFrames = intraOnly ? 0U : maximumDpbFrames;
  facts.reorderFramesInferred = !intraOnly;
  if (bits.readBit()) {
    const Error vuiError =
        parseH264Vui(bits, limits,
                     geometry.maxReferenceFrames, facts, reorderFrames);
    if (vuiError != Error::None) {
      return vuiError;
    }
  }
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (reorderFrames > limits.maximumReorderFrames) {
    return Error::ReorderLimitExceeded;
  }
  facts.reorderFrames = static_cast<std::uint8_t>(reorderFrames);
  return bits.finishRbsp() ? Error::None : Error::MalformedRecord;
}

struct HevcProfileTierLevel {
  std::uint8_t profileByte{0};
  std::uint32_t compatibility{0};
  std::uint32_t constraintHigh{0};
  std::uint16_t constraintLow{0};
  std::uint8_t level{0};
};

// profile_tier_level() (HEVC 7.3.3) checked against the hvcC's own copy.
// `subLayers` is at most 6, which bounds the per-layer arrays.
[[nodiscard]] bool
parseHevcProfileTierLevel(RbspBitReader &bits, std::uint32_t subLayers,
                          const HevcProfileTierLevel &expected) noexcept {
  const std::uint32_t profileByte = bits.readBits(8U);
  const std::uint32_t compatibility = bits.readBits(32U);
  const std::uint32_t constraintHigh = bits.readBits(32U);
  const std::uint32_t constraintLow = bits.readBits(16U);
  const std::uint32_t level = bits.readBits(8U);
  if (!bits.ok() || profileByte != expected.profileByte ||
      compatibility != expected.compatibility ||
      constraintHigh != expected.constraintHigh ||
      constraintLow != expected.constraintLow || level != expected.level) {
    return false;
  }
  std::array<bool, 7> profilePresent{};
  std::array<bool, 7> levelPresent{};
  for (std::uint32_t layer = 0; layer < subLayers; ++layer) {
    profilePresent[layer] = bits.readBit();
    levelPresent[layer] = bits.readBit();
  }
  for (std::uint32_t layer = subLayers; layer < 8U && subLayers != 0U;
       ++layer) {
    bits.require(bits.readBits(2U) == 0U);
  }
  for (std::uint32_t layer = 0; layer < subLayers; ++layer) {
    if (profilePresent[layer]) {
      const std::uint32_t subProfile = bits.readBits(8U);
      bits.require((subProfile & 0xC0U) == 0U &&
                   (subProfile & 0x1FU) == (expected.profileByte & 0x1FU));
      bits.skipBits(80U);
    }
    if (levelPresent[layer]) {
      bits.skipBits(8U);
    }
  }
  return bits.ok();
}

// sub_layer_ordering_info, identical in the VPS and the SPS. Returns the
// largest sps_max_num_reorder_pics / vps_max_num_reorder_pics.
std::uint32_t parseHevcSubLayerOrderingInfo(RbspBitReader &bits,
                                            std::uint32_t subLayers) noexcept {
  const std::uint32_t firstLayer = bits.readBit() ? 0U : subLayers;
  std::uint32_t previousBuffering = 0;
  std::uint32_t previousReorder = 0;
  std::uint32_t maximumReorder = 0;
  for (std::uint32_t layer = firstLayer; layer <= subLayers; ++layer) {
    const std::uint32_t bufferingMinusOne =
        bits.readUnsignedExpGolombAtMost(kMaximumVideoCodecReorderFrames - 1U);
    const std::uint32_t reorder =
        bits.readUnsignedExpGolombAtMost(bufferingMinusOne);
    bits.skipExpGolomb(1U);
    bits.require(layer == firstLayer || (bufferingMinusOne >= previousBuffering &&
                                         reorder >= previousReorder));
    previousBuffering = bufferingMinusOne;
    previousReorder = reorder;
    maximumReorder = std::max(maximumReorder, reorder);
  }
  return maximumReorder;
}

struct HevcHrdState {
  bool initialized{false};
  bool nalPresent{false};
  bool vclPresent{false};
  bool subPicture{false};
};

void skipHevcSubLayerHrd(RbspBitReader &bits, std::uint32_t cpbCountMinusOne,
                         bool subPicture) noexcept {
  for (std::uint32_t index = 0; index <= cpbCountMinusOne; ++index) {
    bits.skipExpGolomb(subPicture ? 4U : 2U);
    bits.skipBits(1U);
  }
}

// hrd_parameters() (HEVC E.2.2). The common information is stated once per
// VPS and shared by later hrd_parameters() in it, so `state` carries it.
void skipHevcHrd(RbspBitReader &bits, bool commonInformationPresent,
                 std::uint32_t subLayers, HevcHrdState &state) noexcept {
  if (commonInformationPresent) {
    state = {};
    state.nalPresent = bits.readBit();
    state.vclPresent = bits.readBit();
    if (state.nalPresent || state.vclPresent) {
      state.subPicture = bits.readBit();
      if (state.subPicture) {
        bits.skipBits(19U);
      }
      bits.skipBits(8U);
      if (state.subPicture) {
        bits.skipBits(4U);
      }
      bits.skipBits(15U);
    }
    state.initialized = true;
  }
  bits.require(state.initialized);
  for (std::uint32_t layer = 0; layer <= subLayers; ++layer) {
    const bool fixedGeneral = bits.readBit();
    const bool fixedWithin = fixedGeneral || bits.readBit();
    bool lowDelay = false;
    if (fixedWithin) {
      bits.skipExpGolomb(1U);
    } else {
      lowDelay = bits.readBit();
    }
    const std::uint32_t cpbCountMinusOne =
        lowDelay ? 0U : bits.readUnsignedExpGolombAtMost(31U);
    if (state.nalPresent) {
      skipHevcSubLayerHrd(bits, cpbCountMinusOne, state.subPicture);
    }
    if (state.vclPresent) {
      skipHevcSubLayerHrd(bits, cpbCountMinusOne, state.subPicture);
    }
  }
}

struct ParsedHevcVps {
  std::uint32_t id{0};
  std::uint32_t subLayers{0};
  bool temporalIdNested{false};
};

[[nodiscard]] Error parseHevcVps(std::span<const std::uint8_t> nal,
                                 const HevcProfileTierLevel &expected,
                                 ParsedHevcVps &vps) noexcept {
  if (nal.size() < 3U) {
    return Error::MalformedRecord;
  }
  RbspBitReader bits(nal.subspan(2U));
  vps.id = bits.readBits(4U);
  bits.skipBits(2U);
  bits.skipBits(6U);
  vps.subLayers = bits.readBitsAtMost(3U, 6U);
  vps.temporalIdNested = bits.readBit();
  bits.require(bits.readBits(16U) == 0xFFFFU);
  if (!parseHevcProfileTierLevel(bits, vps.subLayers, expected)) {
    return Error::ParameterSetMismatch;
  }
  parseHevcSubLayerOrderingInfo(bits, vps.subLayers);
  const std::uint32_t maximumLayerId = bits.readBitsAtMost(6U, 62U);
  const std::uint32_t layerSetsMinusOne =
      bits.readUnsignedExpGolombAtMost(1023U);
  for (std::uint32_t set = 1U; set <= layerSetsMinusOne; ++set) {
    bits.skipBits(static_cast<std::size_t>(maximumLayerId) + 1U);
  }
  if (bits.readBit()) {
    bits.require(bits.readBits(32U) != 0U);
    bits.require(bits.readBits(32U) != 0U);
    if (bits.readBit()) {
      bits.skipExpGolomb(1U);
    }
    const std::uint32_t hrdCount =
        bits.readUnsignedExpGolombAtMost(layerSetsMinusOne + 1U);
    HevcHrdState hrdState;
    for (std::uint32_t hrd = 0; hrd < hrdCount; ++hrd) {
      bits.readUnsignedExpGolombAtMost(layerSetsMinusOne);
      const bool commonInformationPresent = hrd == 0U || bits.readBit();
      skipHevcHrd(bits, commonInformationPresent, vps.subLayers, hrdState);
    }
  }
  const bool extensionPresent = bits.readBit();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (extensionPresent) {
    return Error::UnsupportedProfile;
  }
  return bits.finishRbsp() ? Error::None : Error::MalformedRecord;
}

void skipHevcScalingList(RbspBitReader &bits) noexcept {
  for (std::uint32_t sizeId = 0; sizeId < 4U; ++sizeId) {
    const std::uint32_t step = sizeId == 3U ? 3U : 1U;
    for (std::uint32_t matrixId = 0; matrixId < 6U; matrixId += step) {
      if (!bits.readBit()) {
        bits.readUnsignedExpGolombAtMost(matrixId);
        continue;
      }
      if (sizeId > 1U) {
        bits.skipExpGolomb(1U);
      }
      bits.skipExpGolomb(std::min<std::uint32_t>(64U, 1U << (4U + 2U * sizeId)));
    }
  }
}

constexpr std::uint32_t kHevcMaximumShortTermReferencePictureSets{64};

// st_ref_pic_set() for every set in the SPS (HEVC 7.3.7). `count` is at most
// kHevcMaximumShortTermReferencePictureSets, which bounds the per-set array;
// the derived picture counts are bounded by construction, so the
// inter-predicted walk is too.
void skipHevcShortTermReferencePictureSets(RbspBitReader &bits,
                                           std::uint32_t count) noexcept {
  constexpr std::uint32_t kMaximumPictures = 64U;
  std::array<std::uint32_t, kHevcMaximumShortTermReferencePictureSets>
      deltaPictureCounts{};
  for (std::uint32_t set = 0; set < count; ++set) {
    const bool interPrediction = set != 0U && bits.readBit();
    if (interPrediction) {
      bits.skipBits(1U);
      bits.skipExpGolomb(1U);
      const std::uint32_t referencePictures = deltaPictureCounts[set - 1U];
      std::uint32_t derivedPictures = 0;
      for (std::uint32_t picture = 0; picture <= referencePictures; ++picture) {
        const bool used = bits.readBit();
        const bool useDelta = used || bits.readBit();
        if (useDelta) {
          ++derivedPictures;
        }
      }
      bits.require(derivedPictures <= kMaximumPictures);
      deltaPictureCounts[set] = derivedPictures;
      continue;
    }
    const std::uint32_t negative =
        bits.readUnsignedExpGolombAtMost(kMaximumPictures);
    const std::uint32_t positive =
        bits.readUnsignedExpGolombAtMost(kMaximumPictures - negative);
    for (std::uint32_t picture = 0; picture < negative + positive; ++picture) {
      bits.skipExpGolomb(1U);
      bits.skipBits(1U);
    }
    deltaPictureCounts[set] = negative + positive;
  }
}

void skipH264SliceGroupMap(RbspBitReader &bits,
                           std::uint32_t sliceGroupsMinusOne) noexcept {
  const std::uint32_t mapType = bits.readUnsignedExpGolombAtMost(6U);
  switch (mapType) {
  case 0U:
    bits.skipExpGolomb(sliceGroupsMinusOne + 1U);
    break;
  case 2U:
    bits.skipExpGolomb(2U * sliceGroupsMinusOne);
    break;
  case 3U:
  case 4U:
  case 5U:
    bits.skipBits(1U);
    bits.skipExpGolomb(1U);
    break;
  case 6U: {
    constexpr std::uint32_t kMaximumMapUnits = 8192U;
    const std::uint32_t mapUnits =
        bits.readUnsignedExpGolombAtMost(kMaximumMapUnits - 1U) + 1U;
    const std::uint32_t groupCount = sliceGroupsMinusOne + 1U;
    const std::size_t groupIdBits = groupCount <= 2U   ? 1U
                                    : groupCount <= 4U ? 2U
                                                       : 3U;
    for (std::uint32_t unit = 0; unit < mapUnits; ++unit) {
      bits.readBitsAtMost(groupIdBits, groupCount - 1U);
    }
    break;
  }
  default:
    break;
  }
}

[[nodiscard]] bool parseH264Pps(std::span<const std::uint8_t> nal,
                                std::uint32_t spsIds, std::uint32_t &ppsId,
                                std::uint32_t &spsId) noexcept {
  RbspBitReader bits(nal.subspan(1U));
  ppsId = bits.readUnsignedExpGolombAtMost(255U);
  spsId = bits.readUnsignedExpGolombAtMost(31U);
  bits.require((spsIds & (std::uint32_t{1} << spsId)) != 0U);
  bits.skipBits(2U);
  const std::uint32_t sliceGroupsMinusOne = bits.readUnsignedExpGolombAtMost(7U);
  if (sliceGroupsMinusOne != 0U) {
    skipH264SliceGroupMap(bits, sliceGroupsMinusOne);
  }
  bits.readUnsignedExpGolombAtMost(31U);
  bits.readUnsignedExpGolombAtMost(31U);
  bits.skipBits(3U);
  bits.readSignedExpGolombWithin(-26, 25);
  bits.readSignedExpGolombWithin(-26, 25);
  bits.readSignedExpGolombWithin(-12, 12);
  bits.skipBits(3U);
  if (bits.moreRbspData()) {
    const bool transform8x8 = bits.readBit();
    if (bits.readBit()) {
      const std::size_t listCount = transform8x8 ? 8U : 6U;
      for (std::size_t index = 0; index < listCount; ++index) {
        if (bits.readBit()) {
          skipH264ScalingList(bits, index < 6U ? 16U : 64U);
        }
      }
    }
    bits.readSignedExpGolombWithin(-12, 12);
  }
  return bits.finishRbsp();
}

void skipHevcTiles(RbspBitReader &bits) noexcept {
  const std::uint32_t columnsMinusOne = bits.readUnsignedExpGolombAtMost(19U);
  const std::uint32_t rowsMinusOne = bits.readUnsignedExpGolombAtMost(21U);
  if (!bits.readBit()) {
    bits.skipExpGolomb(columnsMinusOne);
    bits.skipExpGolomb(rowsMinusOne);
  }
  bits.skipBits(1U);
}

void skipHevcDeblocking(RbspBitReader &bits) noexcept {
  bits.skipBits(1U);
  if (!bits.readBit()) {
    bits.readSignedExpGolombWithin(-6, 6);
    bits.readSignedExpGolombWithin(-6, 6);
  }
}

// pps_extension_4bits and the range extension are parsed; every other
// extension names a profile outside Main/Main10.
[[nodiscard]] Error parseHevcPpsExtensions(RbspBitReader &bits,
                                           std::uint8_t bitDepth,
                                           bool transformSkipEnabled) noexcept {
  const bool rangeExtension = bits.readBit();
  const bool otherExtensions = bits.readBits(3U) != 0U;
  const bool extension4Bits = bits.readBits(4U) != 0U;
  if (rangeExtension) {
    if (transformSkipEnabled) {
      bits.readUnsignedExpGolombAtMost(3U);
    }
    bits.skipBits(1U);
    if (bits.readBit()) {
      bits.readUnsignedExpGolombAtMost(6U);
      const std::uint32_t listLength = bits.readUnsignedExpGolombAtMost(5U) + 1U;
      for (std::uint32_t index = 0; index < listLength; ++index) {
        bits.readSignedExpGolombWithin(-12, 12);
        bits.readSignedExpGolombWithin(-12, 12);
      }
    }
    const std::uint32_t maximumSaoScale =
        bitDepth > 10U ? static_cast<std::uint32_t>(bitDepth - 10U) : 0U;
    bits.readUnsignedExpGolombAtMost(maximumSaoScale);
    bits.readUnsignedExpGolombAtMost(maximumSaoScale);
  }
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (otherExtensions || extension4Bits) {
    return Error::UnsupportedProfile;
  }
  return Error::None;
}

[[nodiscard]] Error parseHevcPps(std::span<const std::uint8_t> nal,
                                 std::uint8_t bitDepth, std::uint32_t &ppsId,
                                 std::uint32_t &spsId) noexcept {
  RbspBitReader bits(nal.subspan(2U));
  ppsId = bits.readUnsignedExpGolombAtMost(63U);
  spsId = bits.readUnsignedExpGolombAtMost(15U);
  bits.skipBits(2U);
  bits.skipBits(3U);
  bits.skipBits(2U);
  bits.readUnsignedExpGolombAtMost(14U);
  bits.readUnsignedExpGolombAtMost(14U);
  const auto qpBdOffsetY = static_cast<std::int32_t>(
      6U * (static_cast<std::uint32_t>(bitDepth) - 8U));
  bits.readSignedExpGolombWithin(-26 - qpBdOffsetY, 25);
  bits.skipBits(1U);
  const bool transformSkipEnabled = bits.readBit();
  if (bits.readBit()) {
    bits.readUnsignedExpGolombAtMost(6U);
  }
  bits.readSignedExpGolombWithin(-12, 12);
  bits.readSignedExpGolombWithin(-12, 12);
  bits.skipBits(4U);
  const bool tilesEnabled = bits.readBit();
  bits.skipBits(1U);
  if (tilesEnabled) {
    skipHevcTiles(bits);
  }
  bits.skipBits(1U);
  if (bits.readBit()) {
    skipHevcDeblocking(bits);
  }
  if (bits.readBit()) {
    skipHevcScalingList(bits);
  }
  bits.skipBits(1U);
  bits.readUnsignedExpGolombAtMost(6U);
  bits.skipBits(1U);
  if (bits.readBit()) {
    const Error error =
        parseHevcPpsExtensions(bits, bitDepth, transformSkipEnabled);
    if (error != Error::None) {
      return error;
    }
  }
  return bits.finishRbsp() ? Error::None : Error::MalformedRecord;
}

void parseHevcVui(RbspBitReader &bits, std::uint32_t subLayers,
                  VideoCodecColorFacts &color) noexcept {
  parseVuiColorPrefix(bits, color);
  if (bits.readBit()) {
    bits.skipExpGolomb(2U);
  }
  bits.skipBits(3U);
  if (bits.readBit()) {
    bits.skipExpGolomb(4U);
  }
  if (bits.readBit()) {
    bits.require(bits.readBits(32U) != 0U);
    bits.require(bits.readBits(32U) != 0U);
    if (bits.readBit()) {
      bits.skipExpGolomb(1U);
    }
    if (bits.readBit()) {
      HevcHrdState hrdState;
      skipHevcHrd(bits, true, subLayers, hrdState);
    }
  }
  if (bits.readBit()) {
    bits.skipBits(3U);
    bits.skipExpGolomb(5U);
  }
}

[[nodiscard]] Error parseHevcSps(std::span<const std::uint8_t> nal,
                                 const HevcProfileTierLevel &expected,
                                 std::uint8_t expectedDepthMinusEight,
                                 std::uint8_t expectedChroma,
                                 const VideoCodecConfigurationLimits &limits,
                                 ParsedSpsFacts &facts,
                                 std::uint32_t &subLayersOut) noexcept {
  if (nal.size() < 3U) {
    return Error::MalformedRecord;
  }
  RbspBitReader bits(nal.subspan(2U));
  facts.dependencyId = bits.readBits(4U);
  const std::uint32_t subLayers = bits.readBitsAtMost(3U, 6U);
  facts.temporalIdNested = bits.readBit();
  if (!parseHevcProfileTierLevel(bits, subLayers, expected)) {
    return Error::ParameterSetMismatch;
  }
  subLayersOut = subLayers;
  facts.id = bits.readUnsignedExpGolombAtMost(15U);
  const std::uint32_t chromaFormat = bits.readUnsignedExpGolomb();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (chromaFormat != expectedChroma) {
    return Error::UnsupportedChromaFormat;
  }
  const std::uint32_t pictureWidth = bits.readUnsignedExpGolomb();
  bits.require(pictureWidth != 0U);
  const std::uint32_t pictureHeight = bits.readUnsignedExpGolomb();
  bits.require(pictureHeight != 0U);
  std::array<std::uint32_t, 4> crop{};
  if (bits.readBit()) {
    for (std::uint32_t &value : crop) {
      value = bits.readUnsignedExpGolomb();
    }
  }
  const std::uint32_t lumaDepthMinusEight = bits.readUnsignedExpGolomb();
  const std::uint32_t chromaDepthMinusEight = bits.readUnsignedExpGolomb();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (lumaDepthMinusEight != expectedDepthMinusEight ||
      chromaDepthMinusEight != expectedDepthMinusEight) {
    return Error::ParameterSetMismatch;
  }
  if (lumaDepthMinusEight != 0U && lumaDepthMinusEight != 2U) {
    return Error::UnsupportedBitDepth;
  }
  facts.bitDepth = static_cast<std::uint8_t>(8U + lumaDepthMinusEight);
  const std::uint32_t log2MaxPocLsb = bits.readUnsignedExpGolombAtMost(12U) + 4U;
  const std::uint32_t maximumReorder =
      parseHevcSubLayerOrderingInfo(bits, subLayers);
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (maximumReorder > limits.maximumReorderFrames) {
    return Error::ReorderLimitExceeded;
  }
  facts.reorderFrames = static_cast<std::uint8_t>(maximumReorder);

  const std::uint64_t cropWidth =
      (static_cast<std::uint64_t>(crop[0]) + crop[1]) * 2U;
  const std::uint64_t cropHeight =
      (static_cast<std::uint64_t>(crop[2]) + crop[3]) * (chromaFormat == 1U ? 2U : 1U);
  if (cropWidth >= pictureWidth || cropHeight >= pictureHeight) {
    return Error::MalformedRecord;
  }
  const std::uint64_t width = pictureWidth - cropWidth;
  const std::uint64_t height = pictureHeight - cropHeight;
  if (codecDimensionsExceedLimits(width, height, limits)) {
    return Error::DimensionLimitExceeded;
  }
  facts.width = static_cast<std::uint32_t>(width);
  facts.height = static_cast<std::uint32_t>(height);

  bits.skipExpGolomb(6U);
  if (bits.readBit() && bits.readBit()) {
    skipHevcScalingList(bits);
  }
  bits.skipBits(2U);
  if (bits.readBit()) {
    bits.skipBits(8U);
    bits.skipExpGolomb(2U);
    bits.skipBits(1U);
  }
  skipHevcShortTermReferencePictureSets(
      bits, bits.readUnsignedExpGolombAtMost(
                kHevcMaximumShortTermReferencePictureSets));
  if (bits.readBit()) {
    const std::uint32_t longTermCount = bits.readUnsignedExpGolombAtMost(32U);
    for (std::uint32_t index = 0; index < longTermCount; ++index) {
      bits.skipBits(log2MaxPocLsb);
      bits.skipBits(1U);
    }
  }
  bits.skipBits(2U);
  if (bits.readBit()) {
    parseHevcVui(bits, subLayers, facts.color);
  }
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (!supportedColor(facts.color, limits.admitHighDynamicRangeColor)) {
    return Error::UnsupportedColorDescription;
  }
  // Main/Main10 native v1 has no SPS extension contract. Reject instead of
  // pretending to validate range, multilayer, 3D, or SCC syntax.
  if (bits.readBit()) {
    return Error::UnsupportedProfile;
  }
  return bits.finishRbsp() ? Error::None : Error::MalformedRecord;
}

[[nodiscard]] bool validHevcNalHeader(std::span<const std::uint8_t> nal,
                                      std::uint8_t expectedType,
                                      bool parameterSet) noexcept {
  if (nal.size() < 2U || (nal[0] & 0x80U) != 0U ||
      ((nal[0] >> 1U) & 0x3FU) != expectedType || (nal[1] & 0x07U) == 0U) {
    return false;
  }
  const std::uint8_t layerId =
      static_cast<std::uint8_t>(((nal[0] & 0x01U) << 5U) | (nal[1] >> 3U));
  return !parameterSet ||
         (nal.size() >= 3U && layerId == 0U && (nal[1] & 0x07U) == 1U);
}

[[nodiscard]] bool sameImmutableFacts(const ParsedSpsFacts &left,
                                      const ParsedSpsFacts &right) noexcept {
  return left.width == right.width && left.height == right.height &&
         left.bitDepth == right.bitDepth && left.chromaFormat == right.chromaFormat &&
         left.reorderFrames == right.reorderFrames &&
         left.temporalIdNested == right.temporalIdNested &&
         left.color == right.color;
}

[[nodiscard]] VideoCodecConfigurationInspection
inspectAvcC(std::span<const std::uint8_t> bytes,
            const VideoCodecConfigurationLimits &limits) noexcept {
  // Reserved avcC padding carries no decoding facts. Read the defined
  // length/count fields even when an encoder writes zero padding.
  if (bytes.size() < 8U || bytes[0] != 1U ||
      (bytes[4] & 0x03U) != 3U) {
    return rejected(Error::MalformedRecord);
  }
  const std::uint8_t profile = bytes[1];
  if (!h264AdmittedProfile(profile) &&
      !((limits.admitSoftwareProfiles || limits.admitHardwareH264Profiles) && (profile == 110U || profile == 122U)) &&
      !(limits.admitHardwareH264Profiles && profile == 244U)) {
    return rejected(Error::UnsupportedProfile);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::H264;
  result.kind = MediaCodecConfigurationKind::AvcC;
  result.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
  result.bitDepth = 8U;
  result.nalLengthBytes = 4U;

  const std::uint32_t spsCount = bytes[5] & 0x1FU;
  if (spsCount == 0U) {
    return rejected(Error::MissingParameterSet);
  }
  std::size_t offset = 6U;
  std::uint32_t spsIds = 0;
  std::array<std::span<const std::uint8_t>, 32> spsBytes{};
  std::optional<ParsedSpsFacts> canonical;
  for (std::uint32_t index = 0; index < spsCount; ++index) {
    if (offset > bytes.size() || bytes.size() - offset < 2U) {
      return rejected(Error::MalformedRecord);
    }
    const std::size_t length = readBigEndian16(bytes, offset);
    offset += 2U;
    if (length == 0U || length > bytes.size() - offset) {
      return rejected(Error::MalformedRecord);
    }
    ParsedSpsFacts parsed;
    const Error error = parseH264Sps(bytes.subspan(offset, length), profile,
                                     bytes[2], bytes[3], limits, parsed);
    if (error != Error::None) {
      return rejected(error);
    }
    const std::uint32_t idBit = std::uint32_t{1} << parsed.id;
    const auto payload = bytes.subspan(offset, length);
    // Repeated identical parameter sets have one unambiguous meaning. A
    // redefinition of an ID still fails closed, including changes to syntax
    // not represented by ParsedSpsFacts.
    if (((spsIds & idBit) != 0U &&
         !std::equal(payload.begin(), payload.end(),
                     spsBytes[parsed.id].begin(), spsBytes[parsed.id].end())) ||
        (canonical && !sameImmutableFacts(*canonical, parsed))) {
      return rejected(Error::ParameterSetMismatch);
    }
    spsIds |= idBit;
    spsBytes[parsed.id] = payload;
    if (!canonical) {
      canonical = parsed;
    }
    result.maximumReorderFrames =
        std::max(result.maximumReorderFrames, parsed.reorderFrames);
    result.frameNumberBits =
        index == 0U || result.frameNumberBits == parsed.frameNumberBits
            ? parsed.frameNumberBits
            : std::uint8_t{0};
    // Every admitted SPS states the same depth; the inference is only as weak
    // as its weakest statement, so one stated depth makes the record stated.
    result.maximumReorderFramesInferred =
        index == 0U ? parsed.reorderFramesInferred
                    : (result.maximumReorderFramesInferred &&
                       parsed.reorderFramesInferred);
    offset += length;
  }
  if (offset >= bytes.size()) {
    return rejected(Error::MissingParameterSet);
  }
  const std::uint32_t ppsCount = bytes[offset++];
  if (ppsCount == 0U) {
    return rejected(Error::MissingParameterSet);
  }
  std::array<std::uint64_t, 4> ppsIds{};
  std::array<std::span<const std::uint8_t>, 256> ppsBytes{};
  for (std::uint32_t index = 0; index < ppsCount; ++index) {
    if (offset > bytes.size() || bytes.size() - offset < 2U) {
      return rejected(Error::MalformedRecord);
    }
    const std::size_t length = readBigEndian16(bytes, offset);
    offset += 2U;
    if (length > bytes.size() - offset ||
        !validH264NalHeader(bytes.subspan(offset, length), 8U, 2U)) {
      return rejected(Error::MalformedRecord);
    }
    std::uint32_t ppsId = 0;
    std::uint32_t spsId = 0;
    if (!parseH264Pps(bytes.subspan(offset, length), spsIds, ppsId, spsId)) {
      return rejected(Error::MalformedRecord);
    }
    const std::size_t ppsWord = ppsId / 64U;
    const std::uint64_t ppsBit = std::uint64_t{1} << (ppsId % 64U);
    const auto payload = bytes.subspan(offset, length);
    if ((ppsIds[ppsWord] & ppsBit) != 0U &&
        !std::equal(payload.begin(), payload.end(),
                    ppsBytes[ppsId].begin(), ppsBytes[ppsId].end())) {
      return rejected(Error::ParameterSetMismatch);
    }
    ppsIds[ppsWord] |= ppsBit;
    ppsBytes[ppsId] = payload;
    offset += length;
  }

  result.avcCoreBytes = static_cast<std::uint32_t>(offset);
  if (offset != bytes.size()) {
    // The AVC high-profile record extension is optional in common avcC. When
    // present, its chroma/depth hints do not override the SPS. Still require
    // complete syntax and no unsupported SPS-ext payload. The decoder drops
    // this optional tail before constructing its CoreMedia description.
    if (!h264HighProfile(profile) || bytes.size() - offset != 4U ||
        (bytes[offset] & 0xFCU) != 0xFCU ||
        (bytes[offset + 1U] & 0xF8U) != 0xF8U ||
        (bytes[offset + 2U] & 0xF8U) != 0xF8U ||
        bytes[offset + 3U] != 0U) {
      return rejected(Error::MalformedRecord);
    }
    offset += 4U;
  }
  if (!canonical || offset != bytes.size()) {
    return rejected(Error::MalformedRecord);
  }
  result.bitDepth = canonical->bitDepth;
  result.profile = h264AdmittedProfile(profile) ? 0U : profile;
  if (canonical->chromaFormat == 3U)
    result.sampleFormat = MediaVideoSampleFormat::Yuv444EightBit;
  else if (canonical->chromaFormat == 2U)
    result.sampleFormat = canonical->bitDepth == 10U ? MediaVideoSampleFormat::Yuv422TenBit : MediaVideoSampleFormat::Yuv422EightBit;
  else
    result.sampleFormat = canonical->bitDepth == 10U ? MediaVideoSampleFormat::Yuv420TenBit : MediaVideoSampleFormat::Yuv420EightBit;
  result.width = canonical->width;
  result.height = canonical->height;
  result.color = canonical->color;
  result.spsCount = static_cast<std::uint16_t>(spsCount);
  result.ppsCount = static_cast<std::uint16_t>(ppsCount);
  return {Error::None, result};
}

[[nodiscard]] VideoCodecConfigurationInspection
inspectHvcC(std::span<const std::uint8_t> bytes,
            const VideoCodecConfigurationLimits &limits) noexcept {
  if (bytes.size() < 23U || bytes[0] != 1U || (bytes[13] & 0xF0U) != 0xF0U ||
      (bytes[15] & 0xFCU) != 0xFCU || (bytes[16] & 0xFCU) != 0xFCU ||
      (bytes[17] & 0xF8U) != 0xF8U || (bytes[18] & 0xF8U) != 0xF8U ||
      ((bytes[16] & 0x03U) != 1U && (bytes[16] & 0x03U) != 2U) || (bytes[21] & 0x03U) != 3U) {
    return rejected(Error::MalformedRecord);
  }
  const std::uint8_t lumaDepthMinusEight = bytes[17] & 0x07U;
  const std::uint8_t chromaDepthMinusEight = bytes[18] & 0x07U;
  if (lumaDepthMinusEight != chromaDepthMinusEight ||
      (lumaDepthMinusEight != 0U && lumaDepthMinusEight != 2U)) {
    return rejected(Error::UnsupportedBitDepth);
  }
  const std::uint8_t chroma = bytes[16] & 3U;
  const std::uint8_t expectedProfileId = chroma == 2U ? 4U : (lumaDepthMinusEight == 2U ? 2U : 1U);
  if ((bytes[1] & 0xC0U) != 0U || (bytes[1] & 0x1FU) != expectedProfileId) {
    return rejected(Error::UnsupportedProfile);
  }
  const HevcProfileTierLevel expected{bytes[1], readBigEndian32(bytes, 2U),
                                      readBigEndian32(bytes, 6U),
                                      readBigEndian16(bytes, 10U), bytes[12]};

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Hevc;
  result.kind = MediaCodecConfigurationKind::HvcC;
  result.sampleFormat = chroma == 2U
      ? (lumaDepthMinusEight == 2U ? MediaVideoSampleFormat::Yuv422TenBit
                                  : MediaVideoSampleFormat::Yuv422EightBit)
      : (lumaDepthMinusEight == 2U ? MediaVideoSampleFormat::Yuv420TenBit
                                  : MediaVideoSampleFormat::Yuv420EightBit);
  result.bitDepth = static_cast<std::uint8_t>(8U + lumaDepthMinusEight);
  result.nalLengthBytes = 4U;

  std::size_t offset = 23U;
  std::array<bool, 3> parameterSetArrays{};
  std::uint16_t vpsIds = 0;
  std::uint16_t spsIds = 0;
  std::uint16_t referencedVpsIds = 0;
  std::uint16_t referencedSpsIds = 0;
  std::uint64_t ppsIds = 0;
  std::optional<ParsedSpsFacts> canonical;
  std::optional<std::uint32_t> canonicalSubLayers;
  std::optional<std::uint32_t> canonicalVpsSubLayers;
  std::optional<bool> canonicalVpsTemporalIdNested;
  for (std::uint32_t array = 0; array < bytes[22]; ++array) {
    if (offset > bytes.size() || bytes.size() - offset < 3U) {
      return rejected(Error::MalformedRecord);
    }
    const std::uint8_t arrayHeader = bytes[offset];
    if ((arrayHeader & 0x40U) != 0U) {
      return rejected(Error::MalformedRecord);
    }
    const std::uint8_t nalType = arrayHeader & 0x3FU;
    const bool parameterSet = nalType >= 32U && nalType <= 34U;
    if (parameterSet) {
      const std::size_t setIndex = nalType - 32U;
      // array_completeness (bit 7) is a muxer convention, not a decodability
      // property. ISO/IEC 14496-15 lets it be zero to say the elementary
      // stream may also carry parameter sets in band, which VideoToolbox
      // handles either way. The MP4 and Matroska hvcC records for one
      // stream-copied stream are byte-identical apart from exactly this bit
      // (0xa0/0xa1/0xa2 versus 0x20/0x21/0x22), so requiring it would reject
      // the Matroska form of a stream admitted from MP4. A duplicate
      // array for the same parameter-set type remains a hard mismatch.
      if (parameterSetArrays[setIndex]) {
        return rejected(Error::ParameterSetMismatch);
      }
      parameterSetArrays[setIndex] = true;
    }
    const std::uint32_t nalCount = readBigEndian16(bytes, offset + 1U);
    if (parameterSet && nalCount == 0U) {
      return rejected(Error::MissingParameterSet);
    }
    offset += 3U;
    for (std::uint32_t index = 0; index < nalCount; ++index) {
      if (offset > bytes.size() || bytes.size() - offset < 2U) {
        return rejected(Error::MalformedRecord);
      }
      const std::size_t length = readBigEndian16(bytes, offset);
      offset += 2U;
      if (length == 0U || length > bytes.size() - offset) {
        return rejected(Error::MalformedRecord);
      }
      const auto nal = bytes.subspan(offset, length);
      if (!validHevcNalHeader(nal, nalType, parameterSet)) {
        return rejected(Error::MalformedRecord);
      }
      if (nalType == 32U) {
        ParsedHevcVps parsed;
        const Error error = parseHevcVps(nal, expected, parsed);
        if (error != Error::None) {
          return rejected(error);
        }
        const std::uint16_t idBit =
            static_cast<std::uint16_t>(std::uint16_t{1} << parsed.id);
        if ((vpsIds & idBit) != 0U) {
          return rejected(Error::ParameterSetMismatch);
        }
        if ((canonicalVpsSubLayers &&
             *canonicalVpsSubLayers != parsed.subLayers) ||
            (canonicalVpsTemporalIdNested &&
             *canonicalVpsTemporalIdNested != parsed.temporalIdNested)) {
          return rejected(Error::ParameterSetMismatch);
        }
        canonicalVpsSubLayers = parsed.subLayers;
        canonicalVpsTemporalIdNested = parsed.temporalIdNested;
        vpsIds = static_cast<std::uint16_t>(vpsIds | idBit);
        ++result.vpsCount;
      } else if (nalType == 33U) {
        ParsedSpsFacts parsed;
        std::uint32_t subLayers = 0;
        const Error error = parseHevcSps(nal, expected, lumaDepthMinusEight, chroma,
                                         limits, parsed, subLayers);
        if (error != Error::None) {
          return rejected(error);
        }
        referencedVpsIds = static_cast<std::uint16_t>(
            referencedVpsIds | (std::uint16_t{1} << parsed.dependencyId));
        const std::uint16_t idBit =
            static_cast<std::uint16_t>(std::uint16_t{1} << parsed.id);
        if ((spsIds & idBit) != 0U ||
            (canonical && !sameImmutableFacts(*canonical, parsed)) ||
            (canonicalSubLayers && *canonicalSubLayers != subLayers)) {
          return rejected(Error::ParameterSetMismatch);
        }
        spsIds = static_cast<std::uint16_t>(spsIds | idBit);
        canonicalSubLayers = subLayers;
        if (!canonical) {
          canonical = parsed;
        }
        result.maximumReorderFrames =
            std::max(result.maximumReorderFrames, parsed.reorderFrames);
        ++result.spsCount;
      } else if (nalType == 34U) {
        std::uint32_t ppsId = 0;
        std::uint32_t spsId = 0;
        const Error error = parseHevcPps(nal, result.bitDepth, ppsId, spsId);
        if (error != Error::None) {
          return rejected(error);
        }
        const std::uint64_t ppsBit = std::uint64_t{1} << ppsId;
        if ((ppsIds & ppsBit) != 0U) {
          return rejected(Error::ParameterSetMismatch);
        }
        ppsIds |= ppsBit;
        referencedSpsIds = static_cast<std::uint16_t>(
            referencedSpsIds | (std::uint16_t{1} << spsId));
        ++result.ppsCount;
      }
      offset += length;
    }
  }
  if (!parameterSetArrays[0] || !parameterSetArrays[1] ||
      !parameterSetArrays[2] || result.vpsCount == 0U ||
      result.spsCount == 0U || result.ppsCount == 0U) {
    return rejected(Error::MissingParameterSet);
  }
  if ((referencedVpsIds & vpsIds) != referencedVpsIds ||
      (referencedSpsIds & spsIds) != referencedSpsIds) {
    return rejected(Error::ParameterSetMismatch);
  }
  if (offset != bytes.size() || !canonical || !canonicalSubLayers) {
    return rejected(Error::MalformedRecord);
  }
  // Byte 21 of the record states two things ABOUT the parameter sets, and
  // ISO/IEC 14496-15 8.3.3.1.3 defines both as claims a muxer may decline to
  // make: numTemporalLayers 0 is "unknown whether the stream is temporally
  // scalable", and temporalIdNested 0 is "the nesting conditions are not or
  // MAY NOT be met". Only a positive claim can contradict the SPS -- a record
  // asserting more sub-layers than the SPS permits, or asserting nesting the
  // SPS and VPS do not state -- so those are the mismatches, and a declined
  // claim is admitted. Demanding equality would refuse most real records:
  // Apple and Sony muxers write temporalIdNested 0 over an
  // sps_temporal_id_nesting_flag that H.265 7.4.3.2.1 REQUIRES to be 1 for a
  // single-sub-layer SPS, and Apple's HLG muxer writes numTemporalLayers 0,
  // while VideoToolbox decodes all of them. ffmpeg-built records derive both
  // fields from the SPS, so they satisfy either rule.
  const std::uint32_t declaredTemporalLayers =
      (static_cast<std::uint32_t>(bytes[21]) >> 3U) & 0x07U;
  const bool declaredTemporalIdNested = (bytes[21] & 0x04U) != 0U;
  if (!canonicalVpsSubLayers || !canonicalVpsTemporalIdNested ||
      *canonicalVpsSubLayers != *canonicalSubLayers ||
      declaredTemporalLayers > *canonicalSubLayers + 1U ||
      (declaredTemporalIdNested &&
       (!canonical->temporalIdNested || !*canonicalVpsTemporalIdNested))) {
    return rejected(Error::ParameterSetMismatch);
  }
  result.width = canonical->width;
  result.height = canonical->height;
  result.color = canonical->color;
  return {Error::None, result};
}

// ---------------------------------------------------------------------------
// AV1
// ---------------------------------------------------------------------------

constexpr std::uint8_t kAv1SequenceHeaderObu{1};
constexpr std::uint8_t kAv1TemporalDelimiterObu{2};
constexpr std::uint8_t kAv1MetadataObu{5};
constexpr std::uint8_t kAv1PaddingObu{15};

struct Av1SequenceHeaderFacts {
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint8_t seqProfile{0};
  std::uint8_t bitDepth{0};
  bool monochrome{false};
  bool subsamplingX{false};
  bool subsamplingY{false};
  VideoCodecColorFacts color{};
};

// timing_info() and, when present, decoder_model_info() and the per-operating-
// point fields that depend on them (AV1 5.5.1). None of it is a fact this
// admission reports.
void skipAv1OperatingPoints(PlainBitReader &bits) noexcept {
  bool decoderModelInfoPresent = false;
  std::uint32_t bufferDelayLength = 0;
  if (bits.readBit()) {
    bits.skipBits(64U);
    if (bits.readBit()) {
      bits.readUvlc();
    }
    decoderModelInfoPresent = bits.readBit();
    if (decoderModelInfoPresent) {
      bufferDelayLength = bits.readBits(5U) + 1U;
      bits.skipBits(42U);
    }
  }
  const bool initialDisplayDelayPresent = bits.readBit();
  const std::uint32_t operatingPoints = bits.readBits(5U) + 1U;
  for (std::uint32_t index = 0; index < operatingPoints; ++index) {
    bits.skipBits(12U);
    if (bits.readBits(5U) > 7U) {
      bits.skipBits(1U);
    }
    if (decoderModelInfoPresent && bits.readBit()) {
      bits.skipBits(std::size_t{2} * bufferDelayLength + 1U);
    }
    if (initialDisplayDelayPresent && bits.readBit()) {
      bits.skipBits(4U);
    }
  }
}

// frame_id_numbers_present_flag through enable_restoration (AV1 5.5.1): the
// coding-tool flags between the frame size and color_config().
void skipAv1CodingTools(PlainBitReader &bits,
                        bool reducedStillPictureHeader) noexcept {
  if (!reducedStillPictureHeader && bits.readBit()) {
    bits.skipBits(7U);
  }
  bits.skipBits(3U);
  if (!reducedStillPictureHeader) {
    bits.skipBits(4U);
    const bool enableOrderHint = bits.readBit();
    if (enableOrderHint) {
      bits.skipBits(2U);
    }
    const bool forceScreenContentTools = bits.readBit() || bits.readBit();
    if (forceScreenContentTools && !bits.readBit()) {
      bits.skipBits(1U);
    }
    if (enableOrderHint) {
      bits.skipBits(3U);
    }
  }
  bits.skipBits(3U);
}

// color_config() (AV1 5.5.2). A monochrome stream ends its parse at
// color_range: nothing after it can change a verdict that inspectAv1C refuses
// on the av1C's own monochrome bit anyway.
[[nodiscard]] Error parseAv1ColorConfig(PlainBitReader &bits,
                                        std::uint32_t seqProfile,
                                        Av1SequenceHeaderFacts &facts) noexcept {
  const bool highBitdepth = bits.readBit();
  const bool twelveBit = seqProfile == 2U && highBitdepth && bits.readBit();
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (seqProfile > 2U) {
    return Error::UnsupportedProfile;
  }
  facts.bitDepth = twelveBit ? 12U : highBitdepth ? 10U : 8U;
  facts.monochrome = seqProfile != 1U && bits.readBit();
  facts.color.videoSignalTypePresent = true;
  facts.color.colorDescriptionPresent = bits.readBit();
  std::uint32_t primaries = 2U;
  std::uint32_t transfer = 2U;
  std::uint32_t matrix = 2U;
  if (facts.color.colorDescriptionPresent) {
    primaries = bits.readBits(8U);
    transfer = bits.readBits(8U);
    matrix = bits.readBits(8U);
    // An absent description leaves the reported values at zero, matching the
    // AVC and HEVC parsers; the spec's implied "unspecified" defaults are used
    // only for the sRGB shortcut test below, which is a bitstream syntax
    // decision rather than a reported fact.
    facts.color.colorPrimaries = static_cast<std::uint8_t>(primaries);
    facts.color.transferCharacteristics = static_cast<std::uint8_t>(transfer);
    facts.color.matrixCoefficients = static_cast<std::uint8_t>(matrix);
  }
  if (facts.monochrome) {
    facts.color.fullRange = bits.readBit();
    facts.subsamplingX = true;
    facts.subsamplingY = true;
    return bits.ok() ? Error::None : Error::MalformedRecord;
  }
  if (primaries == 1U && transfer == 13U && matrix == 0U) {
    // The spec's sRGB shortcut: 4:4:4 full range with no coded color_range.
    facts.color.fullRange = true;
    facts.subsamplingX = false;
    facts.subsamplingY = false;
  } else {
    facts.color.fullRange = bits.readBit();
    if (seqProfile == 0U) {
      facts.subsamplingX = true;
      facts.subsamplingY = true;
    } else if (seqProfile == 1U) {
      facts.subsamplingX = false;
      facts.subsamplingY = false;
    } else if (facts.bitDepth == 12U) {
      facts.subsamplingX = bits.readBit();
      facts.subsamplingY = facts.subsamplingX && bits.readBit();
    } else {
      facts.subsamplingX = true;
      facts.subsamplingY = false;
    }
    if (facts.subsamplingX && facts.subsamplingY) {
      bits.skipBits(2U);
    }
  }
  bits.skipBits(2U);
  return bits.finishTrailingBits() ? Error::None : Error::MalformedRecord;
}

// sequence_header_obu() of AV1 (AV1 Bitstream & Decoding Process 5.5). Parsed
// exactly through trailing_bits: an OBU this function cannot account for to
// the last bit is rejected rather than guessed at, because the fields this
// admission depends on (dimensions and color_config) sit at the end and a
// mis-parsed prefix would silently relocate them.
[[nodiscard]] Error
parseAv1SequenceHeader(std::span<const std::uint8_t> payload,
                       const VideoCodecConfigurationLimits &limits,
                       Av1SequenceHeaderFacts &facts) noexcept {
  PlainBitReader bits(payload);
  const std::uint32_t seqProfile = bits.readBits(3U);
  facts.seqProfile = static_cast<std::uint8_t>(seqProfile);
  bits.skipBits(1U);
  const bool reducedStillPictureHeader = bits.readBit();
  if (reducedStillPictureHeader) {
    bits.skipBits(5U);
  } else {
    skipAv1OperatingPoints(bits);
  }
  const std::uint32_t widthBits = bits.readBits(4U) + 1U;
  const std::uint32_t heightBits = bits.readBits(4U) + 1U;
  const std::uint64_t width = std::uint64_t{bits.readBits(widthBits)} + 1U;
  const std::uint64_t height = std::uint64_t{bits.readBits(heightBits)} + 1U;
  if (!bits.ok()) {
    return Error::MalformedRecord;
  }
  if (codecDimensionsExceedLimits(width, height, limits)) {
    return Error::DimensionLimitExceeded;
  }
  facts.width = static_cast<std::uint32_t>(width);
  facts.height = static_cast<std::uint32_t>(height);
  skipAv1CodingTools(bits, reducedStillPictureHeader);
  return parseAv1ColorConfig(bits, seqProfile, facts);
}

[[nodiscard]] bool readLeb128(std::span<const std::uint8_t> bytes,
                              std::size_t &offset,
                              std::uint64_t &value) noexcept {
  value = 0;
  for (std::size_t index = 0; index < 8U; ++index) {
    if (offset >= bytes.size()) {
      return false;
    }
    const std::uint8_t current = bytes[offset++];
    value |= static_cast<std::uint64_t>(current & 0x7FU) << (index * 7U);
    if ((current & 0x80U) == 0U) {
      return true;
    }
  }
  return false;
}

// Walks the av1C configOBUs. Only the OBU types a configuration record may
// legitimately carry are tolerated; a frame or tile OBU inside a configuration
// record is a malformed record, not payload to skip.
[[nodiscard]] Error
parseAv1ConfigObus(std::span<const std::uint8_t> bytes,
                   const VideoCodecConfigurationLimits &limits,
                   Av1SequenceHeaderFacts &facts, bool &found) noexcept {
  found = false;
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const std::uint8_t header = bytes[offset++];
    // obu_forbidden_bit and obu_reserved_1bit are both zero in any conforming
    // stream.
    if ((header & 0x80U) != 0U || (header & 0x01U) != 0U) {
      return Error::MalformedRecord;
    }
    const auto type = static_cast<std::uint8_t>((header >> 3U) & 0x0FU);
    const bool extension = (header & 0x04U) != 0U;
    const bool hasSizeField = (header & 0x02U) != 0U;
    if (extension) {
      // temporal_id f(3), spatial_id f(2), reserved f(3). A configuration
      // record for a scalable stream is outside this admission.
      if (offset >= bytes.size() || bytes[offset] != 0U) {
        return Error::MalformedRecord;
      }
      ++offset;
    }
    std::uint64_t size = 0;
    if (hasSizeField) {
      if (!readLeb128(bytes, offset, size)) {
        return Error::MalformedRecord;
      }
    } else {
      size = bytes.size() - offset;
    }
    if (size > bytes.size() - offset) {
      return Error::MalformedRecord;
    }
    const auto payload = bytes.subspan(offset, static_cast<std::size_t>(size));
    offset += static_cast<std::size_t>(size);
    switch (type) {
    case kAv1SequenceHeaderObu: {
      if (found) {
        return Error::ParameterSetMismatch;
      }
      const Error error = parseAv1SequenceHeader(payload, limits, facts);
      if (error != Error::None) {
        return error;
      }
      found = true;
      break;
    }
    case kAv1TemporalDelimiterObu:
    case kAv1MetadataObu:
    case kAv1PaddingObu:
      break;
    default:
      return Error::MalformedRecord;
    }
  }
  return Error::None;
}

[[nodiscard]] VideoCodecConfigurationInspection
inspectAv1C(std::span<const std::uint8_t> bytes,
            const VideoCodecConfigurationLimits &limits) noexcept {
  // marker f(1) == 1 and version f(7) == 1 are jointly exactly 0x81.
  if (bytes.size() < 4U || bytes[0] != 0x81U || (bytes[3] & 0xE0U) != 0U) {
    return rejected(Error::MalformedRecord);
  }
  const auto seqProfile = static_cast<std::uint8_t>(bytes[1] >> 5U);
  const bool highBitdepth = (bytes[2] & 0x40U) != 0U;
  const bool twelveBit = (bytes[2] & 0x20U) != 0U;
  const bool monochrome = (bytes[2] & 0x10U) != 0U;
  const bool subsamplingX = (bytes[2] & 0x08U) != 0U;
  const bool subsamplingY = (bytes[2] & 0x04U) != 0U;
  const bool presentationDelayPresent = (bytes[3] & 0x10U) != 0U;
  const auto presentationDelayMinusOne =
      static_cast<std::uint8_t>(bytes[3] & 0x0FU);
  if (seqProfile != 0U) {
    return rejected(Error::UnsupportedProfile);
  }
  if (twelveBit) {
    return rejected(Error::UnsupportedBitDepth);
  }
  if (monochrome || !subsamplingX || !subsamplingY) {
    return rejected(Error::UnsupportedChromaFormat);
  }
  const std::uint32_t reorderFrames =
      presentationDelayPresent
          ? static_cast<std::uint32_t>(presentationDelayMinusOne) + 1U
          : 0U;
  if (reorderFrames > limits.maximumReorderFrames) {
    return rejected(Error::ReorderLimitExceeded);
  }

  Av1SequenceHeaderFacts sequence;
  bool found = false;
  const Error error =
      parseAv1ConfigObus(bytes.subspan(4U), limits, sequence, found);
  if (error != Error::None) {
    return rejected(error);
  }
  if (!found) {
    return rejected(Error::MissingParameterSet);
  }
  // The av1C fixed bytes are a redundant copy of sequence header facts. A
  // disagreement means one of the two is describing a different stream, so
  // neither can be trusted.
  if (sequence.seqProfile != seqProfile || sequence.monochrome != monochrome ||
      sequence.subsamplingX != subsamplingX ||
      sequence.subsamplingY != subsamplingY ||
      sequence.bitDepth != (highBitdepth ? 10U : 8U)) {
    return rejected(Error::ParameterSetMismatch);
  }
  if (!supportedColor(sequence.color, limits.admitHighDynamicRangeColor)) {
    return rejected(Error::UnsupportedColorDescription);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Av1;
  result.kind = MediaCodecConfigurationKind::Av1C;
  result.sampleFormat = sequence.bitDepth == 10U
                            ? MediaVideoSampleFormat::Yuv420TenBit
                            : MediaVideoSampleFormat::Yuv420EightBit;
  result.width = sequence.width;
  result.height = sequence.height;
  result.bitDepth = sequence.bitDepth;
  result.profile = seqProfile;
  // AV1 access units are OBUs with their own length signalling; there is no
  // AVC/HEVC-style NAL length prefix for a demuxer to strip or write.
  result.nalLengthBytes = 0U;
  result.maximumReorderFrames = static_cast<std::uint8_t>(reorderFrames);
  result.color = sequence.color;
  return {Error::None, result};
}

// ---------------------------------------------------------------------------
// VP9
// ---------------------------------------------------------------------------

// The VP9 uncompressed header's color_space field names a matrix, not a full
// color description: the bitstream carries no primaries or transfer function
// at all. Claiming BT.601 primaries for a CS_BT_601 stream would invent a fact
// the encoder never wrote, so everything except the BT.709 case -- where the
// name does denote the complete BT.709 description -- reports ISO/IEC 23091-2
// "unspecified" (2) for primaries and transfer and carries only the matrix.
// That is also what makes CS_BT_601 and CS_SMPTE_170 admissible under
// supportedSdrColor, whose matrix set {1, 2, 5, 6} was chosen for exactly the
// BT.709/BT.601 family.
[[nodiscard]] bool vp9ColorFromColorSpace(std::uint32_t colorSpace,
                                          VideoCodecColorFacts &color) noexcept {
  switch (colorSpace) {
  case 0U: // CS_UNKNOWN
    color.colorDescriptionPresent = false;
    return true;
  case 1U: // CS_BT_601
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 2U;
    color.transferCharacteristics = 2U;
    color.matrixCoefficients = 5U;
    return true;
  case 2U: // CS_BT_709
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 1U;
    color.transferCharacteristics = 1U;
    color.matrixCoefficients = 1U;
    return true;
  case 3U: // CS_SMPTE_170
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 2U;
    color.transferCharacteristics = 2U;
    color.matrixCoefficients = 6U;
    return true;
  case 4U: // CS_SMPTE_240
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 2U;
    color.transferCharacteristics = 2U;
    color.matrixCoefficients = 7U;
    return true;
  case 5U: // CS_BT_2020
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 9U;
    color.transferCharacteristics = 14U;
    color.matrixCoefficients = 9U;
    return true;
  case 7U: // CS_SRGB
    color.colorDescriptionPresent = true;
    color.colorPrimaries = 1U;
    color.transferCharacteristics = 13U;
    color.matrixCoefficients = 0U;
    return true;
  default: // CS_RESERVED
    return false;
  }
}

// VP9 level from the coded picture size alone (VP9 Bitstream & Decoding
// Process Specification, Annex A). The frame rate a level also bounds is not
// visible from a single keyframe, so each bucket names the level whose luma
// sample *rate* covers that picture size at 60 fps -- the highest rate this
// renderer's dimension envelope can present. VideoToolbox does not validate
// this field at all (0 and 40 both create a session), so the only requirement
// on it is that it never understates the stream.
[[nodiscard]] std::uint8_t vp9Level(std::uint32_t width,
                                    std::uint32_t height) noexcept {
  const std::uint64_t samples =
      static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
  if (samples <= 36864U) {
    return 11U;
  }
  if (samples <= 73728U) {
    return 20U;
  }
  if (samples <= 122880U) {
    return 21U;
  }
  if (samples <= 245760U) {
    return 30U;
  }
  if (samples <= 552960U) {
    return 31U;
  }
  if (samples <= 983040U) {
    return 40U;
  }
  if (samples <= 2228224U) {
    return 41U;
  }
  return 51U;
}

// VP Codec Configuration Box (VP Codec ISO Media File Format Binding, "vpcC"
// version 1): a fixed 12-byte record with no codec initialization data.
[[nodiscard]] VideoCodecConfigurationInspection
inspectVpcC(std::span<const std::uint8_t> bytes,
            const VideoCodecConfigurationLimits &limits) noexcept {
  (void)limits;
  if (bytes.size() != kVideoCodecVpcCBytes || bytes[0] != 1U ||
      bytes[1] != 0U || bytes[2] != 0U || bytes[3] != 0U ||
      readBigEndian16(bytes, 10U) != 0U) {
    return rejected(Error::MalformedRecord);
  }
  const std::uint8_t profile = bytes[4];
  const auto bitDepth = static_cast<std::uint8_t>(bytes[6] >> 4U);
  const auto chromaSubsampling = static_cast<std::uint8_t>((bytes[6] >> 1U) & 0x07U);
  const bool fullRange = (bytes[6] & 0x01U) != 0U;
  if (profile != 0U && profile != 2U) {
    return rejected(Error::UnsupportedProfile);
  }
  // 0 is 4:2:0 vertically co-sited, 1 is 4:2:0 co-located; 2 is 4:2:2 and 3 is
  // 4:4:4, neither of which this renderer presents.
  if (chromaSubsampling > 1U) {
    return rejected(Error::UnsupportedChromaFormat);
  }
  if (bitDepth != 8U && bitDepth != 10U) {
    return rejected(Error::UnsupportedBitDepth);
  }
  // VP9 profile 0 is 8-bit only and profile 2 is 10/12-bit only; a record that
  // pairs them differently is describing an impossible stream.
  if ((profile == 0U) != (bitDepth == 8U)) {
    return rejected(Error::UnsupportedProfile);
  }

  VideoCodecColorFacts color;
  color.videoSignalTypePresent = true;
  color.fullRange = fullRange;
  color.colorPrimaries = bytes[7];
  color.transferCharacteristics = bytes[8];
  color.matrixCoefficients = bytes[9];
  // All three "unspecified" is exactly as much information as the VP9
  // bitstream's CS_UNKNOWN, which reports no description at all. Treating them
  // identically is what lets a synthesized record round-trip.
  color.colorDescriptionPresent =
      color.colorPrimaries != 2U || color.transferCharacteristics != 2U ||
      color.matrixCoefficients != 2U;
  if (!supportedColor(color, limits.admitHighDynamicRangeColor)) {
    return rejected(Error::UnsupportedColorDescription);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Vp9;
  result.kind = MediaCodecConfigurationKind::VpcC;
  result.sampleFormat = bitDepth == 10U
                            ? MediaVideoSampleFormat::Yuv420TenBit
                            : MediaVideoSampleFormat::Yuv420EightBit;
  // A vpcC carries no dimensions whatsoever. Zero here is the honest answer
  // and is documented at the declaration as a caller obligation.
  result.width = 0U;
  result.height = 0U;
  result.bitDepth = bitDepth;
  result.profile = profile;
  result.nalLengthBytes = 0U;
  result.maximumReorderFrames = 0U;
  result.color = color;
  return {Error::None, result};
}

// ---------------------------------------------------------------------------
// MPEG-4 Part 2 (ISO/IEC 14496-2) headers, and the esds that carries them.
// ---------------------------------------------------------------------------

// ISO/IEC 14496-2 Table 6-3. VideoObject occupies 0x00..0x1F and
// VideoObjectLayer 0x20..0x2F; the rest are single-byte identities.
constexpr std::uint8_t kMpeg4VideoObjectFirst{0x00};
constexpr std::uint8_t kMpeg4VideoObjectLast{0x1F};
constexpr std::uint8_t kMpeg4VideoObjectLayerFirst{0x20};
constexpr std::uint8_t kMpeg4VideoObjectLayerLast{0x2F};
constexpr std::uint8_t kMpeg4VopStartCode{0xB6};
constexpr std::uint8_t kMpeg4VisualObjectSequenceStartCode{0xB0};
constexpr std::uint8_t kMpeg4VisualObjectSequenceEndCode{0xB1};
constexpr std::uint8_t kMpeg4UserDataStartCode{0xB2};
constexpr std::uint8_t kMpeg4VisualObjectStartCode{0xB5};

// The only video_object_type_indication and video_object_layer_verid pair
// Apple's decoder accepts. See the header for the measurement that establishes
// this and for why the profile byte is not the gate.
constexpr std::uint32_t kMpeg4SimpleVideoObjectType{1};
constexpr std::uint32_t kMpeg4Version1Verid{1};

// ISO/IEC 14496-2 Table G-1, the Simple Profile rows: levels 1, 2 and 3 are
// 0x01..0x03, and the later-added levels 0 and 0b are 0x08 and 0x09. Every
// other value names a profile whose VideoObjectLayer this parser refuses
// anyway; requiring agreement between the two means a stream that mislabels
// itself in either direction is refused rather than silently mis-decoded.
[[nodiscard]] constexpr bool
mpeg4SimpleProfileIndication(std::uint8_t profileAndLevel) noexcept {
  return profileAndLevel == 0x01U || profileAndLevel == 0x02U ||
         profileAndLevel == 0x03U || profileAndLevel == 0x08U ||
         profileAndLevel == 0x09U;
}

// ISO/IEC 14496-2 6.3.3: the fixed_vop_time_increment field is as many bits as
// it takes to represent vop_time_increment_resolution - 1, and never fewer
// than one. Exact integer bit-length arithmetic -- no log2 through double.
[[nodiscard]] constexpr std::size_t
mpeg4TimeIncrementBits(std::uint32_t resolution) noexcept {
  std::size_t bits = 0;
  for (std::uint32_t remaining = resolution - 1U; remaining != 0U;
       remaining >>= 1U) {
    ++bits;
  }
  return bits == 0U ? std::size_t{1} : bits;
}

struct Mpeg4VisualHeaders {
  std::span<const std::uint8_t> visualObject;
  std::span<const std::uint8_t> videoObjectLayer;
  std::uint8_t profileAndLevel{0};
  bool sequenceSeen{false};
};

// Splits the record on start codes. The record must BEGIN with one, must carry
// a VisualObjectSequence (the only source of profile_and_level_indication) and
// a VideoObjectLayer, and must carry no VOP: a configuration record holds
// headers, and coded frame data hiding inside one is a malformed record rather
// than something to skip past.
[[nodiscard]] bool
splitMpeg4VisualHeaders(std::span<const std::uint8_t> bytes,
                        Mpeg4VisualHeaders &out) noexcept {
  if (bytes.size() < 5U || bytes[0] != 0U || bytes[1] != 0U ||
      bytes[2] != 1U) {
    return false;
  }
  std::size_t index = 0;
  while (index + 3U < bytes.size()) {
    if (bytes[index] != 0U || bytes[index + 1U] != 0U ||
        bytes[index + 2U] != 1U) {
      ++index;
      continue;
    }
    const std::uint8_t code = bytes[index + 3U];
    const std::size_t payload = index + 4U;
    // Find where this element's payload ends: the next start code, or the end.
    std::size_t next = payload;
    while (next + 3U <= bytes.size()) {
      if (next + 2U < bytes.size() && bytes[next] == 0U &&
          bytes[next + 1U] == 0U && bytes[next + 2U] == 1U) {
        break;
      }
      ++next;
    }
    if (next + 3U > bytes.size()) {
      next = bytes.size();
    }
    if (code == kMpeg4VopStartCode) {
      return false;
    }
    if (code == kMpeg4VisualObjectSequenceStartCode) {
      if (payload >= bytes.size()) {
        return false;
      }
      out.profileAndLevel = bytes[payload];
      out.sequenceSeen = true;
    } else if (code == kMpeg4VisualObjectStartCode) {
      out.visualObject = bytes.subspan(payload, next - payload);
    } else if (code >= kMpeg4VideoObjectLayerFirst &&
               code <= kMpeg4VideoObjectLayerLast) {
      if (out.videoObjectLayer.empty()) {
        out.videoObjectLayer = bytes.subspan(payload, next - payload);
      }
    } else if (code != kMpeg4UserDataStartCode &&
               code != kMpeg4VisualObjectSequenceEndCode &&
               !(code >= kMpeg4VideoObjectFirst &&
                 code <= kMpeg4VideoObjectLast)) {
      // Anything else (GroupOfVOP, still-texture, mesh, face) does not belong
      // in a Simple Profile configuration record.
      return false;
    }
    index = next;
  }
  return out.sequenceSeen && !out.videoObjectLayer.empty();
}

// ISO/IEC 14496-2 6.2.2 VisualObject. Everything before video_signal_type is
// read only to reach it: this element carries the codec's ONLY colour
// description, and it is optional, which is why an absent one reports no
// description at all rather than an assumed BT.709.
[[nodiscard]] bool parseMpeg4VisualObject(std::span<const std::uint8_t> bytes,
                                          VideoCodecColorFacts &color,
                                          std::uint32_t &verid) noexcept {
  PlainBitReader bits(bytes);
  verid = kMpeg4Version1Verid;
  if (bits.readBit()) {
    verid = bits.readBits(4U);
    bits.skipBits(3U);
  }
  // 1 is "video ID"; 2 is still texture. Only the former is a coded video
  // object layer, which is the only thing this player decodes.
  bits.require(bits.readBits(4U) == 1U);
  if (!bits.readBit()) {
    return bits.ok();
  }
  bits.skipBits(3U);
  color.videoSignalTypePresent = true;
  color.fullRange = bits.readBit();
  if (!bits.readBit()) {
    return bits.ok();
  }
  color.colorDescriptionPresent = true;
  color.colorPrimaries = static_cast<std::uint8_t>(bits.readBits(8U));
  color.transferCharacteristics = static_cast<std::uint8_t>(bits.readBits(8U));
  color.matrixCoefficients = static_cast<std::uint8_t>(bits.readBits(8U));
  return bits.ok();
}

struct Mpeg4VideoObjectLayer {
  std::uint32_t videoObjectType{0};
  std::uint32_t verid{kMpeg4Version1Verid};
  std::uint32_t shape{0};
  std::uint32_t chromaFormat{1};
  std::uint32_t width{0};
  std::uint32_t height{0};
  bool controlParametersPresent{false};
  bool interlaced{false};
  bool spriteEnabled{false};
};

// ISO/IEC 14496-2 6.2.3 VideoObjectLayer, parsed only as far as sprite_enable
// -- the last field this admission has an opinion about. Nothing after it can
// change the verdict for a rectangular Simple Profile layer.
[[nodiscard]] bool
parseMpeg4VideoObjectLayer(std::span<const std::uint8_t> bytes,
                           Mpeg4VideoObjectLayer &out) noexcept {
  PlainBitReader bits(bytes);
  bits.skipBits(1U);
  out.videoObjectType = bits.readBits(8U);
  if (bits.readBit()) {
    out.verid = bits.readBits(4U);
    bits.skipBits(3U);
  }
  // 0x0F is extended_PAR: an explicit 8-bit numerator and denominator follow.
  if (bits.readBits(4U) == 0x0FU) {
    bits.skipBits(16U);
  }
  out.controlParametersPresent = bits.readBit();
  if (out.controlParametersPresent) {
    out.chromaFormat = bits.readBits(2U);
    bits.skipBits(1U);
    if (bits.readBit()) {
      // first_half_bit_rate(15) marker latter_half_bit_rate(15) marker
      // first_half_vbv_buffer_size(15) marker latter_half_vbv_buffer_size(3)
      // first_half_vbv_occupancy(11) marker latter_half_vbv_occupancy(15)
      // marker -- 79 bits in total, none of which this player consults.
      bits.skipBits(79U);
    }
  }
  out.shape = bits.readBits(2U);
  // Grayscale shape in a version 2 or later layer carries a 4-bit extension.
  // Unreachable for the Simple Profile this admits, but parsing it keeps the
  // reader honest about where the following marker bit is.
  if (out.shape == 3U && out.verid != kMpeg4Version1Verid) {
    bits.skipBits(4U);
  }
  bits.require(bits.readBit());
  const std::uint32_t timeIncrementResolution = bits.readBits(16U);
  bits.require(bits.readBit());
  bits.require(timeIncrementResolution != 0U);
  if (bits.readBit()) {
    bits.skipBits(mpeg4TimeIncrementBits(timeIncrementResolution));
  }
  // Shape 2 is "binary only", which codes no luma at all and therefore states
  // no dimensions. It is not a Simple Profile shape and is refused above, but
  // the reader must not walk off the end while proving that.
  if (out.shape == 2U) {
    return bits.ok();
  }
  if (out.shape == 0U) {
    bits.require(bits.readBit());
    out.width = bits.readBits(13U);
    bits.require(bits.readBit());
    out.height = bits.readBits(13U);
    bits.require(bits.readBit());
  }
  out.interlaced = bits.readBit();
  bits.skipBits(1U);
  // One bit in a version 1 layer; two from version 2 onward.
  out.spriteEnabled =
      bits.readBits(out.verid == kMpeg4Version1Verid ? 1U : 2U) != 0U;
  return bits.ok();
}

[[nodiscard]] VideoCodecConfigurationInspection
inspectMpeg4Visual(std::span<const std::uint8_t> bytes,
                   const VideoCodecConfigurationLimits &limits) noexcept {
  Mpeg4VisualHeaders headers;
  if (!splitMpeg4VisualHeaders(bytes, headers)) {
    return rejected(Error::MalformedRecord);
  }
  const bool asp = limits.admitSoftwareProfiles && headers.profileAndLevel >= 0xF0U && headers.profileAndLevel <= 0xF5U;
  if (!mpeg4SimpleProfileIndication(headers.profileAndLevel) && !asp) {
    return rejected(Error::UnsupportedProfile);
  }
  VideoCodecColorFacts color;
  std::uint32_t visualObjectVerid = kMpeg4Version1Verid;
  // The VisualObject element is not optional in a conforming sequence, and it
  // is the only place a colour description can live.
  if (headers.visualObject.empty() ||
      !parseMpeg4VisualObject(headers.visualObject, color,
                              visualObjectVerid)) {
    return rejected(Error::MalformedRecord);
  }
  Mpeg4VideoObjectLayer layer;
  if (!parseMpeg4VideoObjectLayer(headers.videoObjectLayer, layer)) {
    return rejected(Error::MalformedRecord);
  }
  // THE GATE. Unless the caller admits software profiles, both fields and the
  // profile byte must independently say Simple Profile version 1 -- this is
  // what VideoToolbox itself enforces, measured. A software-decode caller may
  // also admit an Advanced Simple layer (video_object_type_indication 17).
  if ((!asp && (layer.videoObjectType != kMpeg4SimpleVideoObjectType ||
      layer.verid != kMpeg4Version1Verid || visualObjectVerid != kMpeg4Version1Verid)) ||
      (asp && layer.videoObjectType != 17U)) {
    return rejected(Error::UnsupportedProfile);
  }
  // Everything below is a feature Simple Profile forbids, so a layer that
  // claims Simple and then uses one is describing an impossible stream.
  if (layer.shape != 0U || layer.interlaced || layer.spriteEnabled) {
    return rejected(Error::MalformedRecord);
  }
  // chroma_format 1 is 4:2:0 and is the only value Simple Profile defines. It
  // is only present when vol_control_parameters are, and defaults to 4:2:0.
  if (layer.controlParametersPresent && layer.chromaFormat != 1U) {
    return rejected(Error::UnsupportedChromaFormat);
  }
  if (layer.width == 0U || layer.height == 0U ||
      codecDimensionsExceedLimits(layer.width, layer.height, limits)) {
    return rejected(Error::DimensionLimitExceeded);
  }
  if (!supportedColor(color, limits.admitHighDynamicRangeColor)) {
    return rejected(Error::UnsupportedColorDescription);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Mpeg4Visual;
  result.kind = MediaCodecConfigurationKind::CodecPrivate;
  // Simple Profile is 8-bit 4:2:0 and defines no other sampling.
  result.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
  result.width = layer.width;
  result.height = layer.height;
  result.bitDepth = 8U;
  result.profile = headers.profileAndLevel;
  result.nalLengthBytes = 0U;
  // Simple Profile forbids B-VOPs, so decode order is presentation order and
  // nothing is ever held back. That zero is what lets the Matroska route carry
  // the codec with no reorder window at all. Advanced Simple, admitted only
  // for software decode, may carry B-VOPs and reports a depth of 2.
  result.maximumReorderFrames = asp ? 2U : 0U;
  result.color = color;
  return {Error::None, result};
}

// Writes an ISO/IEC 14496-1 descriptor length in the four-byte expandable
// form. Always four bytes so the overhead is a constant the caller can size a
// buffer from; CoreMedia accepts it (measured) and so does every MP4 parser,
// because the form is what the standard's own expandable syntax specifies.
void writeMpeg4DescriptorLength(std::span<std::byte> out, std::size_t offset,
                                std::size_t length) noexcept {
  out[offset] =
      static_cast<std::byte>(((length >> 21U) & 0x7FU) | 0x80U);
  out[offset + 1U] =
      static_cast<std::byte>(((length >> 14U) & 0x7FU) | 0x80U);
  out[offset + 2U] =
      static_cast<std::byte>(((length >> 7U) & 0x7FU) | 0x80U);
  out[offset + 3U] = static_cast<std::byte>(length & 0x7FU);
}

// Unwraps the DecoderSpecificInfo out of the esds this player stores. Reads
// the descriptor tree rather than assuming the exact bytes buildMpeg4VisualEsds
// writes, so a record that arrived some other way is still inspected honestly.
[[nodiscard]] bool
mpeg4VisualEsdsDecoderSpecificInfo(std::span<const std::uint8_t> esds,
                                   std::span<const std::uint8_t> &out) noexcept {
  // version(1) + flags(3), which must be zero.
  if (esds.size() < 5U || esds[0] != 0U || esds[1] != 0U || esds[2] != 0U ||
      esds[3] != 0U) {
    return false;
  }
  std::size_t offset = 4U;
  const auto readDescriptor = [&](std::uint8_t &tag, std::size_t &length,
                                  std::size_t &payload) noexcept -> bool {
    if (offset >= esds.size()) {
      return false;
    }
    tag = esds[offset++];
    length = 0;
    for (std::size_t index = 0; index < 4U; ++index) {
      if (offset >= esds.size()) {
        return false;
      }
      const std::uint8_t byte = esds[offset++];
      length = (length << 7U) | static_cast<std::size_t>(byte & 0x7FU);
      if ((byte & 0x80U) == 0U) {
        break;
      }
      if (index == 3U) {
        return false;
      }
    }
    payload = offset;
    return length <= esds.size() - offset;
  };
  std::uint8_t tag = 0;
  std::size_t length = 0;
  std::size_t payload = 0;
  if (!readDescriptor(tag, length, payload) || tag != 0x03U) {
    return false;
  }
  // ES_ID(2) + a flags byte whose optional trailers this player never writes.
  if (length < 3U || esds[payload + 2U] != 0U) {
    return false;
  }
  offset = payload + 3U;
  if (!readDescriptor(tag, length, payload) || tag != 0x04U || length < 13U) {
    return false;
  }
  // objectTypeIndication 0x20 is MPEG-4 Visual; streamType 4 is visual.
  if (esds[payload] != 0x20U || (esds[payload + 1U] >> 2U) != 0x04U) {
    return false;
  }
  // The DecoderConfigDescriptor's declared length bounds everything nested
  // inside it. Enforcing that is what makes a wrong length a parse failure
  // rather than a record that happens to decode anyway.
  const std::size_t decoderConfigEnd = payload + length;
  offset = payload + 13U;
  if (!readDescriptor(tag, length, payload) || tag != 0x05U || length == 0U ||
      payload + length != decoderConfigEnd) {
    return false;
  }
  out = esds.subspan(payload, length);
  return true;
}

} // namespace

VideoCodecConfigurationInspection
inspectMpeg4VisualHeaders(std::span<const std::byte> headers,
                          VideoCodecConfigurationLimits requestedLimits) noexcept {
  if (headers.empty()) {
    return rejected(Error::EmptyConfiguration);
  }
  const VideoCodecConfigurationLimits limits = effectiveLimits(requestedLimits);
  if (headers.size() > limits.maximumConfigurationBytes) {
    return rejected(Error::ConfigurationTooLarge);
  }
  return inspectMpeg4Visual(asBytes(headers), limits);
}

std::optional<std::span<const std::byte>>
mpeg4VisualDecoderSpecificInfo(std::span<const std::byte> esds) noexcept {
  std::span<const std::uint8_t> payload;
  if (!mpeg4VisualEsdsDecoderSpecificInfo(asBytes(esds), payload)) return std::nullopt;
  return std::span<const std::byte>(reinterpret_cast<const std::byte*>(payload.data()), payload.size());
}

bool buildMpeg4VisualEsds(std::span<const std::byte> headers,
                          std::span<std::byte> esds, std::size_t *written,
                          VideoCodecConfigurationLimits limits) noexcept {
  if (written == nullptr) {
    return false;
  }
  const std::size_t total = kMpeg4VisualEsdsOverheadBytes + headers.size();
  if (headers.empty() || esds.size() < total) {
    return false;
  }
  // An esds is never built around bytes this player would refuse to decode:
  // the record it produces is handed straight to CoreMedia.
  if (!inspectMpeg4VisualHeaders(headers, limits).admitted()) {
    return false;
  }
  std::fill_n(esds.begin(), total, std::byte{0});
  // esds full-box version and flags.
  std::size_t offset = 4U;
  esds[offset++] = std::byte{0x03U}; // ES_DescrTag
  writeMpeg4DescriptorLength(esds, offset, total - 9U);
  offset += 4U;
  esds[offset++] = std::byte{0x00U}; // ES_ID high
  esds[offset++] = std::byte{0x01U}; // ES_ID low
  esds[offset++] = std::byte{0x00U}; // streamDependence/URL/OCR flags, priority
  esds[offset++] = std::byte{0x04U}; // DecoderConfigDescrTag
  // The DecoderConfigDescriptor's payload is objectTypeIndication(1) +
  // streamType(1) + bufferSizeDB(3) + maxBitrate(4) + avgBitrate(4) = 13,
  // followed by the DecSpecificInfo descriptor: tag(1) + length(4) + headers.
  writeMpeg4DescriptorLength(esds, offset, headers.size() + 18U);
  offset += 4U;
  esds[offset++] = std::byte{0x20U}; // objectTypeIndication: MPEG-4 Visual
  esds[offset++] = std::byte{(0x04U << 2U) | 0x01U}; // streamType visual
  // bufferSizeDB(3), maxBitrate(4) and avgBitrate(4) are left zero: they are
  // rate hints for a conforming buffer model this player does not implement,
  // and VideoToolbox decodes with them zero (measured).
  offset += 11U;
  esds[offset++] = std::byte{0x05U}; // DecSpecificInfoTag
  writeMpeg4DescriptorLength(esds, offset, headers.size());
  offset += 4U;
  std::copy(headers.begin(), headers.end(), esds.begin() + static_cast<std::ptrdiff_t>(offset));
  offset += headers.size();
  esds[offset++] = std::byte{0x06U}; // SLConfigDescrTag
  writeMpeg4DescriptorLength(esds, offset, 1U);
  offset += 4U;
  esds[offset++] = std::byte{0x02U}; // predefined: MP4 stream
  *written = offset;
  return offset == total;
}

VideoCodecConfigurationInspection inspectVideoCodecConfiguration(
    MediaCodec codec, MediaCodecConfigurationKind kind,
    std::span<const std::byte> configuration,
    VideoCodecConfigurationLimits requestedLimits) noexcept {
  MediaCodecConfigurationKind expectedKind = MediaCodecConfigurationKind::None;
  switch (codec) {
  case MediaCodec::H264:
    expectedKind = MediaCodecConfigurationKind::AvcC;
    break;
  case MediaCodec::Hevc:
    expectedKind = MediaCodecConfigurationKind::HvcC;
    break;
  case MediaCodec::Av1:
    expectedKind = MediaCodecConfigurationKind::Av1C;
    break;
  case MediaCodec::Vp9:
    expectedKind = MediaCodecConfigurationKind::VpcC;
    break;
  case MediaCodec::Mpeg4Visual:
    // The stored record is the esds the demuxer synthesized, not the raw
    // CodecPrivate it was built from -- exactly as VP8 and VP9 store a
    // synthesized vpcC. MediaCodecConfigurationKind has no Esds enumerator and
    // gaining one is not authorised, so CodecPrivate names it: an opaque,
    // codec-private configuration record, which is what an esds is.
    expectedKind = MediaCodecConfigurationKind::CodecPrivate;
    break;
  default:
    return rejected(Error::UnsupportedCodec);
  }
  if (kind != expectedKind) {
    return rejected(Error::ConfigurationKindMismatch);
  }
  if (configuration.empty()) {
    return rejected(Error::EmptyConfiguration);
  }
  const VideoCodecConfigurationLimits limits = effectiveLimits(requestedLimits);
  if (configuration.size() > limits.maximumConfigurationBytes) {
    return rejected(Error::ConfigurationTooLarge);
  }
  const auto bytes = asBytes(configuration);
  switch (codec) {
  case MediaCodec::H264:
    return inspectAvcC(bytes, limits);
  case MediaCodec::Hevc:
    return inspectHvcC(bytes, limits);
  case MediaCodec::Av1:
    return inspectAv1C(bytes, limits);
  case MediaCodec::Mpeg4Visual: {
    std::span<const std::uint8_t> decoderSpecificInfo;
    if (!mpeg4VisualEsdsDecoderSpecificInfo(bytes, decoderSpecificInfo)) {
      return rejected(Error::MalformedRecord);
    }
    return inspectMpeg4Visual(decoderSpecificInfo, limits);
  }
  default:
    return inspectVpcC(bytes, limits);
  }
}

VideoCodecConfigurationInspection inspectVp9BitstreamKeyframe(
    std::span<const std::byte> keyframe,
    VideoCodecConfigurationLimits requestedLimits) noexcept {
  if (keyframe.empty()) {
    return rejected(Error::EmptyConfiguration);
  }
  const VideoCodecConfigurationLimits limits = effectiveLimits(requestedLimits);
  const auto all = asBytes(keyframe);
  const auto bytes = all.first(
      std::min<std::size_t>(all.size(), kVp9KeyframeHeaderMaximumBytes));
  PlainBitReader bits(bytes);

  bits.require(bits.readBits(2U) == 2U);
  const bool profileLowBit = bits.readBit();
  const bool profileHighBit = bits.readBit();
  const auto profile = static_cast<std::uint8_t>(
      (profileHighBit ? 2U : 0U) | (profileLowBit ? 1U : 0U));
  if (profile == 3U) {
    bits.require(!bits.readBit());
  }
  bits.require(!bits.readBit());
  bits.require(!bits.readBit());
  bits.skipBits(2U);
  bits.require(bits.readBits(24U) == 0x498342U);

  // color_config().
  std::uint8_t bitDepth = 8U;
  if (profile >= 2U) {
    bitDepth = bits.readBit() ? 12U : 10U;
  }
  const std::uint32_t colorSpace = bits.readBits(3U);
  VideoCodecColorFacts color;
  color.videoSignalTypePresent = true;
  bool subsamplingX = true;
  bool subsamplingY = true;
  if (colorSpace != 7U) {
    color.fullRange = bits.readBit();
    if (profile == 1U || profile == 3U) {
      subsamplingX = bits.readBit();
      subsamplingY = bits.readBit();
      bits.require(!bits.readBit());
    }
  } else {
    color.fullRange = true;
    if (profile == 1U || profile == 3U) {
      bits.require(!bits.readBit());
    }
    subsamplingX = false;
    subsamplingY = false;
  }

  // frame_size().
  const std::uint64_t width = std::uint64_t{bits.readBits(16U)} + 1U;
  const std::uint64_t height = std::uint64_t{bits.readBits(16U)} + 1U;
  if (!bits.ok()) {
    return rejected(Error::MalformedRecord);
  }

  if (profile != 0U && profile != 2U) {
    return rejected(Error::UnsupportedProfile);
  }
  if (!subsamplingX || !subsamplingY) {
    return rejected(Error::UnsupportedChromaFormat);
  }
  if (bitDepth != 8U && bitDepth != 10U) {
    return rejected(Error::UnsupportedBitDepth);
  }
  if (codecDimensionsExceedLimits(width, height, limits)) {
    return rejected(Error::DimensionLimitExceeded);
  }
  if (!vp9ColorFromColorSpace(colorSpace, color)) {
    return rejected(Error::MalformedRecord);
  }
  if (!supportedColor(color, limits.admitHighDynamicRangeColor)) {
    return rejected(Error::UnsupportedColorDescription);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Vp9;
  result.kind = MediaCodecConfigurationKind::VpcC;
  result.sampleFormat = bitDepth == 10U
                            ? MediaVideoSampleFormat::Yuv420TenBit
                            : MediaVideoSampleFormat::Yuv420EightBit;
  result.width = static_cast<std::uint32_t>(width);
  result.height = static_cast<std::uint32_t>(height);
  result.bitDepth = bitDepth;
  result.profile = profile;
  result.nalLengthBytes = 0U;
  // VP9 has no reordering: every frame is shown in coded order, and a
  // show_existing_frame repeat carries no independent presentation delay.
  result.maximumReorderFrames = 0U;
  result.color = color;
  return {Error::None, result};
}

VideoCodecConfigurationInspection inspectVp8BitstreamKeyframe(
    std::span<const std::byte> keyframe,
    VideoCodecConfigurationLimits requestedLimits) noexcept {
  if (keyframe.size() < kVp8KeyframeHeaderMaximumBytes) {
    // Ten bytes is the exact size of a VP8 key frame's uncompressed header.
    // Anything shorter cannot state a dimension, so it fails closed rather
    // than being extrapolated.
    return rejected(keyframe.empty() ? Error::EmptyConfiguration
                                     : Error::MalformedRecord);
  }
  const VideoCodecConfigurationLimits limits = effectiveLimits(requestedLimits);
  const auto bytes = asBytes(keyframe);

  // Frame tag: three bytes, little endian, RFC 6386 section 9.1.
  const std::uint32_t tag = static_cast<std::uint32_t>(bytes[0]) |
                            (static_cast<std::uint32_t>(bytes[1]) << 8U) |
                            (static_cast<std::uint32_t>(bytes[2]) << 16U);
  const std::uint32_t frameType = tag & 0x1U;
  const std::uint32_t version = (tag >> 1U) & 0x7U;
  const std::uint32_t showFrame = (tag >> 4U) & 0x1U;
  const std::uint32_t firstPartitionSize = (tag >> 5U) & 0x7FFFFU;
  if (frameType != 0U) {
    // Not a key frame. The caller located this access unit by the container's
    // own key-frame flag, so a disagreement is a mux this admission refuses.
    return rejected(Error::MalformedRecord);
  }
  if (showFrame != 1U) {
    // A key frame that is not shown cannot be the first displayed picture.
    return rejected(Error::MalformedRecord);
  }
  if (version > 3U) {
    // RFC 6386 section 9.1 defines versions 0-3; 4-7 are reserved and select
    // reconstruction filters this decoder has no defined behaviour for.
    return rejected(Error::UnsupportedProfile);
  }
  if (firstPartitionSize == 0U) {
    return rejected(Error::MalformedRecord);
  }
  if (bytes[3] != 0x9DU || bytes[4] != 0x01U || bytes[5] != 0x2AU) {
    return rejected(Error::MalformedRecord);
  }

  const std::uint32_t widthField = static_cast<std::uint32_t>(bytes[6]) |
                                   (static_cast<std::uint32_t>(bytes[7]) << 8U);
  const std::uint32_t heightField =
      static_cast<std::uint32_t>(bytes[8]) |
      (static_cast<std::uint32_t>(bytes[9]) << 8U);
  const std::uint64_t width = widthField & 0x3FFFU;
  const std::uint64_t height = heightField & 0x3FFFU;
  const std::uint32_t horizontalScale = widthField >> 14U;
  const std::uint32_t verticalScale = heightField >> 14U;
  if (horizontalScale != 0U || verticalScale != 0U) {
    // Upscaling is an optional display-time operation this square-pixel v1
    // renderer does not model, and the container's PixelWidth/PixelHeight
    // cross-check would disagree with the coded size anyway. It is a bitstream
    // option this admission declines, so it reports UnsupportedProfile rather
    // than claiming the record is malformed.
    return rejected(Error::UnsupportedProfile);
  }
  if (width == 0U || height == 0U) {
    return rejected(Error::MalformedRecord);
  }
  if (codecDimensionsExceedLimits(width, height, limits)) {
    return rejected(Error::DimensionLimitExceeded);
  }

  VideoCodecConfigurationFacts result;
  result.codec = MediaCodec::Vp8;
  result.kind = MediaCodecConfigurationKind::VpcC;
  // VP8 is 8-bit 4:2:0 and nothing else: RFC 6386 has no profile, bit depth or
  // chroma-format syntax element at all.
  result.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
  result.width = static_cast<std::uint32_t>(width);
  result.height = static_cast<std::uint32_t>(height);
  result.bitDepth = 8U;
  // The vpcC "profile" field for vp08 is 0. `version` is a reconstruction
  // filter selector, not a profile, so it is deliberately not reported here.
  result.profile = 0U;
  result.nalLengthBytes = 0U;
  // VP8 has no B-frames and no show_existing_frame: altref frames are never
  // displayed and every shown frame is shown in coded order, so decode order
  // is presentation order and no reorder buffer exists.
  result.maximumReorderFrames = 0U;
  // The bitstream states no colour description. See the header comment.
  result.color = VideoCodecColorFacts{};
  return {Error::None, result};
}

bool buildVp8CodecConfiguration(
    const VideoCodecConfigurationFacts &facts,
    std::span<std::byte, kVideoCodecVpcCBytes> configuration) noexcept {
  if (facts.codec != MediaCodec::Vp8 ||
      facts.kind != MediaCodecConfigurationKind::VpcC || facts.profile != 0U ||
      facts.bitDepth != 8U ||
      facts.sampleFormat != MediaVideoSampleFormat::Yuv420EightBit ||
      facts.width == 0U || facts.height == 0U) {
    return false;
  }
  const std::uint8_t primaries =
      facts.color.colorDescriptionPresent ? facts.color.colorPrimaries : 2U;
  const std::uint8_t transfer = facts.color.colorDescriptionPresent
                                    ? facts.color.transferCharacteristics
                                    : 2U;
  const std::uint8_t matrix =
      facts.color.colorDescriptionPresent ? facts.color.matrixCoefficients : 2U;
  constexpr std::uint8_t kChromaSubsampling420Colocated{1};
  // vp9Level() buckets by luma sample rate and is codec-neutral arithmetic;
  // VP8 has no level syntax of its own, so the field states the same
  // never-understated bound VP9 uses.
  const std::array<std::uint8_t, kVideoCodecVpcCBytes> record{
      1U,
      0U,
      0U,
      0U,
      0U,
      vp9Level(facts.width, facts.height),
      static_cast<std::uint8_t>((8U << 4U) |
                                (kChromaSubsampling420Colocated << 1U) |
                                (facts.color.fullRange ? 1U : 0U)),
      primaries,
      transfer,
      matrix,
      0U,
      0U};
  for (std::size_t index = 0; index < record.size(); ++index) {
    configuration[index] = static_cast<std::byte>(record[index]);
  }
  return true;
}

bool buildVp9CodecConfiguration(
    const VideoCodecConfigurationFacts &facts,
    std::span<std::byte, kVideoCodecVpcCBytes> configuration) noexcept {
  const MediaVideoSampleFormat expectedFormat =
      facts.bitDepth == 10U ? MediaVideoSampleFormat::Yuv420TenBit
                            : MediaVideoSampleFormat::Yuv420EightBit;
  if (facts.codec != MediaCodec::Vp9 ||
      facts.kind != MediaCodecConfigurationKind::VpcC ||
      (facts.profile != 0U && facts.profile != 2U) ||
      (facts.bitDepth != 8U && facts.bitDepth != 10U) ||
      (facts.profile == 0U) != (facts.bitDepth == 8U) ||
      facts.sampleFormat != expectedFormat || facts.width == 0U ||
      facts.height == 0U) {
    return false;
  }
  // A color description the bitstream did not carry is written as ISO/IEC
  // 23091-2 "unspecified" (2), never promoted to BT.709.
  const std::uint8_t primaries =
      facts.color.colorDescriptionPresent ? facts.color.colorPrimaries : 2U;
  const std::uint8_t transfer = facts.color.colorDescriptionPresent
                                    ? facts.color.transferCharacteristics
                                    : 2U;
  const std::uint8_t matrix =
      facts.color.colorDescriptionPresent ? facts.color.matrixCoefficients : 2U;
  constexpr std::uint8_t kChromaSubsampling420Colocated{1};
  const std::array<std::uint8_t, kVideoCodecVpcCBytes> record{
      1U,
      0U,
      0U,
      0U,
      facts.profile,
      vp9Level(facts.width, facts.height),
      static_cast<std::uint8_t>((facts.bitDepth << 4U) |
                                (kChromaSubsampling420Colocated << 1U) |
                                (facts.color.fullRange ? 1U : 0U)),
      primaries,
      transfer,
      matrix,
      0U,
      0U};
  for (std::size_t index = 0; index < record.size(); ++index) {
    configuration[index] = static_cast<std::byte>(record[index]);
  }
  return true;
}

namespace {

// Grouped thousands, so a nine-digit pixel count is readable in a one-line
// stderr verdict. No locale is involved: a diagnostic must read the same way
// on every machine it is captured on.
[[nodiscard]] std::string groupedDecimal(std::uint64_t value) {
  std::string digits = std::to_string(value);
  std::string grouped;
  grouped.reserve(digits.size() + digits.size() / 3);
  const std::size_t leading = digits.size() % 3 == 0 ? 3 : digits.size() % 3;
  for (std::size_t index = 0; index < digits.size(); ++index) {
    if (index >= leading && (index - leading) % 3 == 0) {
      grouped.push_back(',');
    }
    grouped.push_back(digits[index]);
  }
  return grouped;
}

} // namespace

std::string codedDimensionRefusalMessage(std::uint64_t width,
                                         std::uint64_t height) noexcept {
  try {
    // Stated as the rectangle rule it is. A "WxH ceiling" reads as a width
    // bound and a height bound, which makes the refusal of a portrait 4K file
    // look like a typo rather than a rule -- and it is the shorter-axis clause
    // that such a file would actually have to violate to be refused here.
    return "coded dimensions " + std::to_string(width) + "x" +
           std::to_string(height) + " (" + groupedDecimal(width * height) +
           " px) exceed the native v1 ceiling: no axis may exceed " +
           std::to_string(MediaSourceLimits::kHardMaximumCodedWidth) +
           ", the shorter axis may not exceed " +
           std::to_string(MediaSourceLimits::kHardMaximumCodedHeight) +
           ", and the frame may not exceed " +
           groupedDecimal(MediaSourceLimits::kHardMaximumCodedPixels) + " px";
  } catch (...) {
    // A diagnostic must never be the thing that fails an admission path.
    return "coded dimensions exceed the native v1 ceiling";
  }
}

} // namespace wam::media
