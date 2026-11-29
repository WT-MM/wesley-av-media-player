// Property tests for fixed bugs in the video codec configuration parsers.
// Ledger: docs/bug-properties.md.
//
// The SPS/avcC/hvcC writers live in video_codec_configuration_test.cpp; they
// are reused by including that file with its main() renamed. None of its
// example tests run here.
#define main wamVideoCodecConfigurationExamplesMain
#include "video_codec_configuration_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "media/mpegts_demuxer.hpp"
#include "media/media_codec_facts.hpp"
#include "support/property.hpp"
#include "support/ts_builder.hpp"

namespace {

using wam::test::Random;
using wam::test::forAll;

// V-01 (06e657e, cc698f0 #18): an H.264 SPS with no bitstream_restriction
// states no reorder depth; the worst case its level allows was treated as a
// demand and the stream refused (every level-5.0 stream without the flag).
// Rule: a depth the parser had to infer never refuses the record -- it is
// reported, marked as inferred, within the parser's bound; a depth the SPS
// states is reported as stated and not marked.
void inferredReorderDepthNeverRefuses() {
  forAll("V-01 an inferred H.264 reorder depth never refuses", 0xE101, 2000,
         [](Random& random, std::ostream& describe) {
    H264SpsSpec spec;
    spec.profile = static_cast<std::uint8_t>(
        random.pick((const int[]){66, 77, 100}));
    spec.level = static_cast<std::uint8_t>(
        random.pick((const int[]){30, 31, 32, 40, 41, 42, 50, 51, 52}));
    spec.width = static_cast<std::uint32_t>(16 * random.range(4, 120));
    spec.height = static_cast<std::uint32_t>(16 * random.range(4, 68));
    spec.restriction = random.chance(1, 3);
    spec.reorderFrames = static_cast<std::uint32_t>(random.range(0, 4));
    spec.referenceFrames = std::max(1U, spec.reorderFrames);
    describe << "profile " << int{spec.profile} << " level " << int{spec.level}
             << ' ' << spec.width << 'x' << spec.height
             << (spec.restriction ? " stating depth " : " stating no depth ")
             << spec.reorderFrames;
    const auto result = inspectAvc(makeAvcC(std::array{spec}));
    if (!result.admitted()) {
      describe << " -> refused: "
               << wam::media::videoCodecConfigurationErrorName(result.error);
      return false;
    }
    describe << " -> depth " << int{result.facts->maximumReorderFrames}
             << (result.facts->maximumReorderFramesInferred ? " inferred" : "");
    if (spec.restriction) {
      return !result.facts->maximumReorderFramesInferred &&
             result.facts->maximumReorderFrames == spec.reorderFrames;
    }
    return result.facts->maximumReorderFramesInferred &&
           result.facts->maximumReorderFrames <=
               wam::media::kMaximumVideoCodecReorderFrames;
  });
}

// V-02 (622eb30): real HEVC records were refused on two muxer conventions --
// array_completeness, and declining to state temporal nesting or the layer
// count (Sony XAVC, iPhone HDR: 3 of 23 admitted). Rule: flipping
// array_completeness on any array, and declining either byte-21 claim, leaves
// the inspection exactly as it was; claiming more layers than the SPS has is
// still refused.
void hevcRecordConventionsDoNotChangeAdmission() {
  forAll("V-02 hvcC completeness bits and declined claims change nothing",
         0xE201, 2000, [](Random& random, std::ostream& describe) {
    HevcSpsSpec spec;
    spec.width = static_cast<std::uint32_t>(16 * random.range(1, 120));
    spec.height = static_cast<std::uint32_t>(16 * random.range(1, 68));
    spec.reorderFrames = static_cast<std::uint32_t>(random.range(0, 4));
    spec.depthMinusEight = random.chance(1, 2) ? 2 : 0;
    const std::vector<std::uint8_t> record = makeHvcC(std::array{spec});
    const auto reference = inspectHevc(record);
    if (!reference.admitted()) {
      describe << "the reference record is refused";
      return false;
    }
    std::vector<std::uint8_t> variant = record;
    std::size_t offset = 23;
    describe << "completeness";
    for (unsigned array = 0; array < record[22]; ++array) {
      const bool complete = random.chance(1, 2);
      describe << ' ' << complete;
      variant[offset] = static_cast<std::uint8_t>(
          (variant[offset] & 0x7FU) | (complete ? 0x80U : 0U));
      const unsigned count = (record[offset + 1] << 8U) | record[offset + 2];
      offset += 3;
      for (unsigned nal = 0; nal < count; ++nal) {
        offset += 2U + ((record[offset] << 8U) | record[offset + 1]);
      }
    }
    const unsigned layers = static_cast<unsigned>(random.range(0, 3));
    const bool nested = random.chance(1, 2);
    variant[21] = static_cast<std::uint8_t>((layers << 3U) |
                                            (nested ? 0x04U : 0U) | 0x03U);
    describe << ", claims " << layers << " layers, nested " << nested;
    const auto inspected = inspectHevc(variant);
    if (layers > 1) {
      return !inspected.admitted();
    }
    return inspected.admitted() && *inspected.facts == *reference.facts;
  });
}


// V-03 (B101, parser half): VideoToolbox's bit depth and chroma came from a
// separate raw vpcC reader guarded by call order instead of the one parsed
// record. Rule: for any 12-byte vpcC, the one parser admits it exactly when
// it is version 1 with no flags or init data, profile 0 at 8 bits or profile
// 2 at 10 bits, 4:2:0 siting, and a supported SDR (or, when HDR is admitted,
// HDR) colour description; it then reports exactly the record's profile,
// depth, range and colour; and the record the native decoder is configured
// with (buildVp9CodecConfiguration) reads back to the same facts.
void vpcCFactsAreTheRecordsFacts() {
  forAll("V-03 a vpcC's facts are its fields, both ways", 0xE301, 6000,
         [](Random& random, std::ostream& describe) {
    std::array<std::uint8_t, kVideoCodecVpcCBytes> record{};
    constexpr std::uint8_t kPrimaries[] = {1, 2, 5, 6, 9, 22};
    constexpr std::uint8_t kTransfers[] = {1, 2, 6, 13, 14, 15, 16, 18};
    constexpr std::uint8_t kMatrices[] = {0, 1, 2, 5, 6, 9};
    record[0] = random.chance(15, 16) ? 1U : 0U;
    record[3] = random.chance(15, 16) ? 0U : 1U;
    const auto depth = static_cast<std::uint8_t>(random.pick({8, 8, 10, 10, 12}));
    // Mostly the legal pairing, so most records reach the fact comparison.
    const auto profile = static_cast<std::uint8_t>(
        random.chance(3, 4) ? (depth == 8 ? 0 : 2) : random.range(0, 3));
    const auto chroma = static_cast<std::uint8_t>(
        random.chance(3, 4) ? random.range(0, 1) : random.range(0, 3));
    const bool full = random.chance(1, 2);
    record[4] = profile;
    record[5] = static_cast<std::uint8_t>(random.range(10, 62));
    record[6] = static_cast<std::uint8_t>((depth << 4U) | (chroma << 1U) | (full ? 1U : 0U));
    record[7] = random.pick(kPrimaries);
    record[8] = random.pick(kTransfers);
    record[9] = random.pick(kMatrices);
    const bool hdr = random.chance(1, 2);
    std::array<std::byte, kVideoCodecVpcCBytes> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
      bytes[index] = std::byte{record[index]};
    }
    VideoCodecConfigurationLimits limits;
    limits.admitHighDynamicRangeColor = hdr;
    const auto inspection = inspectVideoCodecConfiguration(
        MediaCodec::Vp9, MediaCodecConfigurationKind::VpcC, bytes, limits);
    // Model. SDR: the BT.709 or BT.601 families or unspecified; the BT.709
    // curve is transfer 1, 6 or BT.2020's 10/12-bit forms 14 and 15.
    const std::uint8_t p = record[7], t = record[8], m = record[9];
    const bool curve709 = t == 1 || t == 6 || t == 14 || t == 15;
    const bool sdr = (p == 1 || p == 2 || p == 6) && (curve709 || t == 2) &&
                     (m == 1 || m == 2 || m == 5 || m == 6);
    const bool hdrOk = (p == 1 || p == 2 || p == 9) &&
                       (curve709 || t == 2 || t == 16 || t == 18) &&
                       (m == 1 || m == 2 || m == 5 || m == 6 || m == 9);
    const bool want = record[0] == 1U && record[3] == 0U &&
                      ((profile == 0 && depth == 8) || (profile == 2 && depth == 10)) &&
                      chroma <= 1 && (sdr || (hdr && hdrOk));
    describe << "profile " << int(profile) << " depth " << int(depth) << " chroma "
             << int(chroma) << " colour " << int(p) << "/" << int(t) << "/" << int(m)
             << (hdr ? " hdr" : "") << " -> " << inspection.admitted()
             << ", model " << want;
    if (inspection.admitted() != want) {
      return false;
    }
    if (!want) {
      return true;
    }
    const VideoCodecConfigurationFacts& facts = *inspection.facts;
    if (facts.profile != profile || facts.bitDepth != depth ||
        facts.sampleFormat != (depth == 10 ? MediaVideoSampleFormat::Yuv420TenBit
                                           : MediaVideoSampleFormat::Yuv420EightBit) ||
        facts.color.fullRange != full || facts.color.colorPrimaries != p ||
        facts.color.transferCharacteristics != t ||
        facts.color.matrixCoefficients != m ||
        facts.color.colorDescriptionPresent != (p != 2 || t != 2 || m != 2)) {
      describe << "; facts differ from the record";
      return false;
    }
    VideoCodecConfigurationFacts sized = facts;
    sized.width = static_cast<std::uint32_t>(random.range(16, 4096));
    sized.height = static_cast<std::uint32_t>(random.range(16, 2304));
    std::array<std::byte, kVideoCodecVpcCBytes> rebuilt{};
    if (!buildVp9CodecConfiguration(sized, rebuilt)) {
      describe << "; decoder record not built";
      return false;
    }
    const auto again = inspectVideoCodecConfiguration(
        MediaCodec::Vp9, MediaCodecConfigurationKind::VpcC, rebuilt, limits);
    describe << "; rebuilt " << again.admitted();
    return again.admitted() && again.facts->profile == facts.profile &&
           again.facts->bitDepth == facts.bitDepth &&
           again.facts->sampleFormat == facts.sampleFormat &&
           again.facts->color == facts.color;
  });
}
// An avcC from raw parameter sets, with its two reserved-bit bytes as given.
std::vector<std::uint8_t> avcRecord(const H264SpsSpec& spec, std::uint8_t byte4,
                                    std::uint8_t byte5High,
                                    const std::vector<std::vector<std::uint8_t>>& sps,
                                    const std::vector<std::vector<std::uint8_t>>& pps) {
  std::vector<std::uint8_t> record{
      1U, spec.profile, spec.compatibility, spec.level, byte4,
      static_cast<std::uint8_t>(byte5High | sps.size())};
  for (const auto& nal : sps) {
    appendLength(record, nal.size());
    record.insert(record.end(), nal.begin(), nal.end());
  }
  record.push_back(static_cast<std::uint8_t>(pps.size()));
  for (const auto& nal : pps) {
    appendLength(record, nal.size());
    record.insert(record.end(), nal.begin(), nal.end());
  }
  return record;
}

// V-04 (B145, cc698f0 #18): unambiguous avcC records were refused -- zeroed
// reserved padding in bytes 4 and 5, and a parameter set repeated byte for
// byte -- sending ordinary H.264 to compatibility playback. Rule: clearing any
// reserved bit and repeating the SPS and PPS identically change nothing but
// the counts; an SPS id redefined with different bytes (even with the same
// parsed facts) is refused as a mismatch.
void unambiguousAvcRecordsAreAdmitted() {
  forAll("V-04 reserved padding and identical repeats leave an avcC unchanged",
         0xB2100, 2000, [](Random& random, std::ostream& describe) {
    H264SpsSpec spec;
    spec.profile = static_cast<std::uint8_t>(random.pick((const int[]){66, 77, 100}));
    spec.level = static_cast<std::uint8_t>(random.pick((const int[]){40, 41, 42, 50, 51}));
    spec.width = static_cast<std::uint32_t>(16 * random.range(4, 120));
    spec.height = static_cast<std::uint32_t>(16 * random.range(4, 68));
    spec.restriction = true;
    spec.reorderFrames = static_cast<std::uint32_t>(random.range(0, 3));
    spec.referenceFrames = std::max(1U, spec.reorderFrames);
    const auto sps = makeH264Sps(spec);
    const auto pps = makeH264Pps(spec.id);
    const auto reference = inspectAvc(avcRecord(spec, 0xFF, 0xE0, {sps}, {pps}));
    if (!reference.admitted()) {
      describe << "reference record refused";
      return false;
    }
    const auto byte4 = static_cast<std::uint8_t>((random.range(0, 63) << 2) | 3);
    const auto byte5 = static_cast<std::uint8_t>(random.range(0, 7) << 5);
    std::vector<std::vector<std::uint8_t>> spsList(
        static_cast<std::size_t>(random.range(1, 3)), sps);
    std::vector<std::vector<std::uint8_t>> ppsList(
        static_cast<std::size_t>(random.range(1, 3)), pps);
    const bool redefine = random.chance(1, 4);
    if (redefine) {
      H264SpsSpec other = spec;  // same id and facts, different buffering bound
      other.buffering = std::max(spec.referenceFrames, spec.reorderFrames) +
                        static_cast<std::uint32_t>(random.range(1, 4));
      spsList.insert(spsList.begin() + random.range(1, static_cast<std::int64_t>(spsList.size())),
                     makeH264Sps(other));
    }
    const auto record = avcRecord(spec, byte4, byte5, spsList, ppsList);
    const auto inspected = inspectAvc(record);
    describe << "byte4 " << int{byte4} << " byte5 " << int{byte5} << ", "
             << spsList.size() << " SPS, " << ppsList.size() << " PPS"
             << (redefine ? ", one SPS redefined" : "") << " -> "
             << wam::media::videoCodecConfigurationErrorName(inspected.error);
    if (redefine) {
      return inspected.error == VideoCodecConfigurationError::ParameterSetMismatch;
    }
    if (!inspected.admitted()) {
      return false;
    }
    VideoCodecConfigurationFacts want = *reference.facts;
    want.spsCount = static_cast<std::uint16_t>(spsList.size());
    want.ppsCount = static_cast<std::uint16_t>(ppsList.size());
    want.avcCoreBytes = static_cast<std::uint32_t>(record.size());
    return *inspected.facts == want;
  });
}

// H.264 Table A-1: MaxDpbMbs and MaxFS per level_idc (level 1b aside).
struct H264Level {
  unsigned idc, maxDpbMbs, maxFs;
};
constexpr H264Level kH264Levels[] = {
    {10, 396, 99},      {11, 900, 396},     {12, 2376, 396},    {13, 2376, 396},
    {20, 2376, 396},    {21, 4752, 792},    {22, 8100, 1620},   {30, 8100, 1620},
    {31, 18000, 3600},  {32, 20480, 5120},  {40, 32768, 8192},  {41, 32768, 8192},
    {42, 34816, 8704},  {50, 110400, 22080}, {51, 184320, 36864}, {52, 184320, 36864},
    {60, 696320, 139264}, {61, 696320, 139264}, {62, 696320, 139264}};

// V-05 (B146, cc698f0 #18): contradictory avcC hints or a level label too
// small for the picture overrode what the SPS states. Rule: for any High,
// High 10 or High 4:2:2 SPS, a high-profile avcC tail with ANY chroma and
// depth hints leaves the facts exactly as without it; chroma, depth and
// dimensions are the SPS's; a stated reorder depth is reported as stated, and
// a missing one is MaxDpbFrames of the labelled level when the picture fits
// it, else of the smallest Table A-1 level that admits the picture.
void spsFactsWinOverAvcHints() {
  forAll("V-05 SPS facts win over avcC hints and level labels", 0xB2200, 2000,
         [](Random& random, std::ostream& describe) {
    H264SpsSpec spec;
    spec.profile = static_cast<std::uint8_t>(random.pick((const int[]){100, 110, 122}));
    spec.chromaFormat = spec.profile == 122 ? static_cast<std::uint32_t>(random.range(1, 2)) : 1U;
    const std::uint32_t depth = spec.profile == 100 ? 0U : 2U * static_cast<std::uint32_t>(random.range(0, 1));
    spec.lumaDepthMinusEight = depth;
    spec.chromaDepthMinusEight = depth;
    const H264Level& labelled = random.pick(kH264Levels);
    spec.level = static_cast<std::uint8_t>(labelled.idc);
    spec.width = static_cast<std::uint32_t>(2 * random.range(32, 960));
    spec.height = static_cast<std::uint32_t>(2 * random.range(32, 544));
    spec.referenceFrames = static_cast<std::uint32_t>(random.range(1, 4));
    spec.reorderFrames = static_cast<std::uint32_t>(random.range(0, spec.referenceFrames));
    spec.restriction = random.chance(1, 3);
    VideoCodecConfigurationLimits limits;
    limits.admitSoftwareProfiles = true;
    auto record = makeAvcC(std::array{spec});
    const auto plain = inspectAvc(record, limits);
    const unsigned hints[3] = {static_cast<unsigned>(random.range(0, 3)),
                               static_cast<unsigned>(random.range(0, 7)),
                               static_cast<unsigned>(random.range(0, 7))};
    record.push_back(static_cast<std::uint8_t>(0xFCU | hints[0]));
    record.push_back(static_cast<std::uint8_t>(0xF8U | hints[1]));
    record.push_back(static_cast<std::uint8_t>(0xF8U | hints[2]));
    record.push_back(0U);
    const auto tailed = inspectAvc(record, limits);
    const std::uint64_t mbs = ((spec.width + 15U) / 16U) * ((spec.height + 15U) / 16U);
    std::uint64_t inferred = std::min<std::uint64_t>(16, labelled.maxDpbMbs / mbs);
    if (inferred == 0 || spec.referenceFrames > inferred || mbs > labelled.maxFs) {
      inferred = 0;
      for (const H264Level& level : kH264Levels) {
        if (mbs <= level.maxFs && mbs <= level.maxDpbMbs) {
          inferred = std::min<std::uint64_t>(16, level.maxDpbMbs / mbs);
          break;
        }
      }
    }
    describe << "profile " << int{spec.profile} << " chroma " << spec.chromaFormat
             << " depth " << 8 + depth << ' ' << spec.width << 'x' << spec.height
             << " level " << labelled.idc << " refs " << spec.referenceFrames
             << (spec.restriction ? " stating depth " : " stating none, ")
             << (spec.restriction ? spec.reorderFrames : inferred)
             << "; tail hints " << hints[0] << '/' << hints[1] << '/' << hints[2]
             << " -> " << wam::media::videoCodecConfigurationErrorName(plain.error)
             << '/' << wam::media::videoCodecConfigurationErrorName(tailed.error);
    if (!plain.admitted() || !tailed.admitted()) {
      return false;
    }
    const VideoCodecConfigurationFacts& facts = *tailed.facts;
    const auto format =
        spec.chromaFormat == 2U
            ? (depth ? MediaVideoSampleFormat::Yuv422TenBit : MediaVideoSampleFormat::Yuv422EightBit)
            : (depth ? MediaVideoSampleFormat::Yuv420TenBit : MediaVideoSampleFormat::Yuv420EightBit);
    describe << "; got depth " << int{facts.maximumReorderFrames};
    return facts == *plain.facts && facts.width == spec.width &&
           facts.height == spec.height && facts.bitDepth == 8 + depth &&
           facts.sampleFormat == format &&
           facts.maximumReorderFrames == (spec.restriction ? spec.reorderFrames : inferred);
  });
}

// MPEG-4 Part 2 VisualObjectSequence + VisualObject + VideoObject +
// VideoObjectLayer headers, written field by field (ISO/IEC 14496-2 6.2).
struct Mpeg4Spec {
  std::uint8_t profileAndLevel{1};
  std::optional<std::uint32_t> objectVerid;  // VisualObject identifier
  std::uint32_t objectType{1};               // video_object_type_indication
  std::optional<std::uint32_t> layerVerid;   // VOL identifier
  std::uint32_t width{352};
  std::uint32_t height{288};
};

std::vector<std::uint8_t> makeMpeg4Headers(const Mpeg4Spec& spec) {
  std::vector<std::uint8_t> out{0, 0, 1, 0xB0, spec.profileAndLevel, 0, 0, 1, 0xB5};
  const auto finish = [&](PlainBitWriter& bits) {
    bits.put(0U, 1U);  // next_start_code() stuffing: a zero, then ones
    while (bits.bitCount % 8U != 0U) bits.put(1U, 1U);
    out.insert(out.end(), bits.bytes.begin(), bits.bytes.end());
  };
  PlainBitWriter object;
  object.put(spec.objectVerid ? 1U : 0U, 1U);
  if (spec.objectVerid) {
    object.put(*spec.objectVerid, 4U);
    object.put(1U, 3U);  // priority
  }
  object.put(1U, 4U);  // visual_object_type: video ID
  object.put(0U, 1U);  // video_signal_type
  finish(object);
  out.insert(out.end(), {0, 0, 1, 0x00, 0, 0, 1, 0x20});
  PlainBitWriter layer;
  layer.put(0U, 1U);  // random_accessible_vol
  layer.put(spec.objectType, 8U);
  layer.put(spec.layerVerid ? 1U : 0U, 1U);
  if (spec.layerVerid) {
    layer.put(*spec.layerVerid, 4U);
    layer.put(1U, 3U);
  }
  layer.put(1U, 4U);   // aspect_ratio_info: square
  layer.put(0U, 1U);   // vol_control_parameters
  layer.put(0U, 2U);   // shape: rectangular
  layer.put(1U, 1U);
  layer.put(30U, 16U); // vop_time_increment_resolution
  layer.put(1U, 1U);
  layer.put(0U, 1U);   // fixed_vop_rate
  layer.put(1U, 1U);
  layer.put(spec.width, 13U);
  layer.put(1U, 1U);
  layer.put(spec.height, 13U);
  layer.put(1U, 1U);
  layer.put(0U, 1U);   // interlaced
  layer.put(1U, 1U);   // obmc_disable
  layer.put(0U, spec.layerVerid.value_or(1U) == 1U ? 1U : 2U);  // sprite_enable
  layer.put(0U, 1U);   // not_8_bit
  layer.put(0U, 1U);   // quant_type
  finish(layer);
  return out;
}

// V-06 (B309 in part, 6b6f2e1): ffmpeg writes V_MPEG4/ISO/ASP as the CodecID
// of Simple and Advanced Simple streams alike, so the profile can only come
// from the headers; an ASP stream decoded as SP drifts. Rule: for any profile
// byte, object type and verids, the headers are admitted exactly when the
// profile byte names Simple Profile, the layer is Simple (type 1) and both
// verids are 1 -- or, for a software-decode caller, the byte names Advanced
// Simple and the layer is type 17 -- and then report the layer's size, the
// profile byte, and reorder depth 0 (SP) or 2 (ASP).
void mpeg4ProfileComesFromTheHeaders() {
  forAll("V-06 MPEG-4 Part 2 admission is decided by the VOS/VO/VOL fields",
         0xB2300, 3000, [](Random& random, std::ostream& describe) {
    Mpeg4Spec spec;
    spec.profileAndLevel = static_cast<std::uint8_t>(
        random.chance(1, 6) ? random.range(0, 255)
                            : random.pick((const int[]){1, 2, 3, 8, 9, 0xF0, 0xF1, 0xF3, 0xF5}));
    constexpr std::uint32_t kVerids[] = {1, 1, 2, 4, 5};
    if (random.chance(1, 2)) spec.objectVerid = random.pick(kVerids);
    if (random.chance(1, 2)) spec.layerVerid = random.pick(kVerids);
    spec.objectType = static_cast<std::uint32_t>(
        random.chance(1, 6) ? random.range(0, 255) : random.pick((const int[]){1, 17}));
    spec.width = static_cast<std::uint32_t>(random.range(16, 1920));
    spec.height = static_cast<std::uint32_t>(random.range(16, 1080));
    const bool software = random.chance(1, 2);
    VideoCodecConfigurationLimits limits;
    limits.admitSoftwareProfiles = software;
    const auto inspected = inspectMpeg4(makeMpeg4Headers(spec), limits);
    const std::uint8_t pl = spec.profileAndLevel;
    const bool simpleByte = pl == 1 || pl == 2 || pl == 3 || pl == 8 || pl == 9;
    const bool aspByte = software && pl >= 0xF0 && pl <= 0xF5;
    const bool want =
        aspByte ? spec.objectType == 17
                : simpleByte && spec.objectType == 1 &&
                      spec.objectVerid.value_or(1) == 1 && spec.layerVerid.value_or(1) == 1;
    describe << "profile byte " << int{pl} << " type " << spec.objectType << " verids "
             << spec.objectVerid.value_or(1) << '/' << spec.layerVerid.value_or(1)
             << (software ? " software" : "") << " -> "
             << wam::media::videoCodecConfigurationErrorName(inspected.error)
             << ", model " << want;
    if (inspected.admitted() != want) return false;
    return !want || (inspected.facts->width == spec.width &&
                     inspected.facts->height == spec.height &&
                     inspected.facts->profile == pl &&
                     inspected.facts->maximumReorderFrames == (aspByte ? 2 : 0));
  });
}

// The colour sets the shared predicate admits, stated on ISO/IEC 23091-2
// numbers (as V-03 does): SDR always, the BT.2020/PQ/HLG widening on request.
bool colourAdmitted(const VideoCodecColorFacts& color, bool hdr) {
  if (!color.colorDescriptionPresent) return true;
  const unsigned p = color.colorPrimaries, t = color.transferCharacteristics,
                 m = color.matrixCoefficients;
  const bool matrix = m == 1 || m == 2 || m == 5 || m == 6;
  // The BT.709 curve: 1, 6, and BT.2020's 10/12-bit forms 14 and 15.
  const bool curve709 = t == 1 || t == 6 || t == 14 || t == 15;
  if ((p == 1 || p == 2 || p == 6) && (curve709 || t == 2) && matrix) return true;
  return hdr && (p == 1 || p == 2 || p == 9) && (curve709 || t == 2 || t == 16 || t == 18) &&
         (matrix || m == 9);
}

VideoCodecColorFacts randomColour(Random& random) {
  constexpr std::uint8_t kPrimaries[] = {1, 2, 5, 6, 9};
  constexpr std::uint8_t kTransfers[] = {1, 2, 6, 14, 15, 16, 18};
  constexpr std::uint8_t kMatrices[] = {1, 2, 5, 6, 9};
  VideoCodecColorFacts color;
  color.colorDescriptionPresent = random.chance(2, 3);
  if (color.colorDescriptionPresent) {
    color.colorPrimaries = random.pick(kPrimaries);
    color.transferCharacteristics = random.pick(kTransfers);
    color.matrixCoefficients = random.pick(kMatrices);
  }
  color.fullRange = random.chance(1, 2);
  return color;
}

// V-07 (B101 av1C half; B354 in part, 7e69533/bce41ae): VideoToolbox's depth
// and chroma came from a separate raw av1C reader instead of the one parsed
// record. Rule: for any av1C whose fixed bytes may or may not restate the
// sequence header it carries, the record is admitted exactly when the header
// is profile 0 4:2:0 at 8 or 10 bits, the fixed bytes agree with it, and the
// colour is admitted; it then reports exactly the header's size, depth,
// colour and range, the av1C's presentation delay as the reorder depth, and a
// sample format of that depth (a 10-bit record never names an 8-bit format).
void av1RecordFactsAreTheSequenceHeaders() {
  forAll("V-07 an av1C's facts are its sequence header's", 0xB2400, 3000,
         [](Random& random, std::ostream& describe) {
    Av1cSpec spec;
    Av1SequenceHeaderSpec& seq = spec.sequence;
    seq.seqProfile = random.chance(5, 6) ? 0U : static_cast<std::uint32_t>(random.range(1, 2));
    seq.highBitdepth = random.chance(1, 2);
    seq.twelveBit = seq.seqProfile == 2 && seq.highBitdepth && random.chance(1, 2);
    seq.monochrome = seq.seqProfile != 1 && random.chance(1, 8);
    const VideoCodecColorFacts colour = randomColour(random);
    seq.colorDescriptionPresent = colour.colorDescriptionPresent;
    seq.colorPrimaries = colour.colorDescriptionPresent ? colour.colorPrimaries : 2U;
    seq.transferCharacteristics = colour.colorDescriptionPresent ? colour.transferCharacteristics : 2U;
    seq.matrixCoefficients = colour.colorDescriptionPresent ? colour.matrixCoefficients : 2U;
    seq.fullRange = colour.fullRange;
    seq.width = static_cast<std::uint32_t>(random.range(1, 2304));
    seq.height = static_cast<std::uint32_t>(random.range(1, 2304));
    // The fixed bytes: mostly an honest restatement, sometimes one lie.
    const bool subX = seq.seqProfile != 1, subY = seq.seqProfile == 0 || seq.monochrome;
    spec.declaredProfile = seq.seqProfile;
    spec.declaredHighBitdepth = seq.highBitdepth;
    spec.declaredTwelveBit = seq.twelveBit;
    spec.declaredMonochrome = seq.monochrome;
    spec.declaredSubsamplingX = subX || seq.monochrome;
    spec.declaredSubsamplingY = subY;
    const int lie = random.chance(1, 3) ? static_cast<int>(random.range(0, 4)) : -1;
    if (lie == 0) spec.declaredProfile ^= 1U;
    if (lie == 1) spec.declaredHighBitdepth = !spec.declaredHighBitdepth;
    if (lie == 2) spec.declaredMonochrome = !spec.declaredMonochrome;
    if (lie == 3) spec.declaredSubsamplingX = !spec.declaredSubsamplingX;
    if (lie == 4) spec.declaredSubsamplingY = !spec.declaredSubsamplingY;
    spec.presentationDelayPresent = random.chance(1, 2);
    spec.presentationDelayMinusOne = static_cast<std::uint8_t>(random.range(0, 15));
    const bool hdr = random.chance(1, 2);
    VideoCodecConfigurationLimits limits;
    limits.admitHighDynamicRangeColor = hdr;
    const auto inspected = inspectAv1(makeAv1C(spec), limits);
    const bool want = seq.seqProfile == 0 && !seq.twelveBit && !seq.monochrome &&
                      lie < 0 && colourAdmitted(colour, hdr);
    describe << "profile " << seq.seqProfile << (seq.highBitdepth ? " high" : "")
             << (seq.twelveBit ? " twelve" : "") << (seq.monochrome ? " mono" : "")
             << ' ' << seq.width << 'x' << seq.height << " colour "
             << int{colour.colorPrimaries} << '/' << int{colour.transferCharacteristics}
             << '/' << int{colour.matrixCoefficients} << (hdr ? " hdr" : "")
             << ", fixed-byte lie " << lie << " -> "
             << wam::media::videoCodecConfigurationErrorName(inspected.error)
             << ", model " << want;
    if (inspected.admitted() != want) return false;
    if (!want) return true;
    const VideoCodecConfigurationFacts& facts = *inspected.facts;
    VideoCodecColorFacts wantColour = colour;
    wantColour.videoSignalTypePresent = true;
    const unsigned depth = seq.highBitdepth ? 10U : 8U;
    return facts.width == seq.width && facts.height == seq.height &&
           facts.bitDepth == depth && facts.profile == 0 &&
           facts.sampleFormat == (depth == 10 ? MediaVideoSampleFormat::Yuv420TenBit
                                              : MediaVideoSampleFormat::Yuv420EightBit) &&
           facts.maximumReorderFrames ==
               (spec.presentationDelayPresent ? spec.presentationDelayMinusOne + 1 : 0) &&
           facts.color == wantColour;
  });
}

// V-08 (B101 hvcC half; B354 in part): the same rule for hvcC. For any SPS
// size, depth, reorder depth and colour, and a record whose depth bytes may
// disagree with the SPS, the record is admitted exactly when they agree and
// the colour is admitted; it then reports exactly the SPS's size, depth,
// reorder depth and colour, and a sample format of that depth.
void hevcRecordFactsAreTheSps() {
  forAll("V-08 an hvcC's facts are its SPS's", 0xB2500, 3000,
         [](Random& random, std::ostream& describe) {
    HevcSpsSpec spec;
    spec.width = static_cast<std::uint32_t>(8 * random.range(2, 288));
    spec.height = static_cast<std::uint32_t>(8 * random.range(2, 270));
    spec.reorderFrames = static_cast<std::uint32_t>(random.range(0, 4));
    spec.depthMinusEight = random.chance(1, 2) ? 2 : 0;
    const VideoCodecColorFacts colour = randomColour(random);
    spec.color.videoSignalTypePresent = true;
    spec.color.fullRange = colour.fullRange;
    spec.color.descriptionPresent = colour.colorDescriptionPresent;
    spec.color.primaries = colour.colorPrimaries;
    spec.color.transfer = colour.transferCharacteristics;
    spec.color.matrix = colour.matrixCoefficients;
    auto record = makeHvcC(std::array{spec});
    // Sometimes the record's depth bytes state the other depth.
    const bool lie = random.chance(1, 4);
    if (lie) {
      const std::uint8_t other = spec.depthMinusEight == 2 ? 0 : 2;
      record[17] = static_cast<std::uint8_t>(0xF8U | other);
      record[18] = static_cast<std::uint8_t>(0xF8U | other);
      record[1] = other == 2 ? 2U : 1U;  // the profile that depth names
    }
    const bool hdr = random.chance(1, 2);
    VideoCodecConfigurationLimits limits;
    limits.admitHighDynamicRangeColor = hdr;
    const auto inspected = inspectHevc(record, limits);
    const bool want = !lie && colourAdmitted(colour, hdr);
    describe << spec.width << 'x' << spec.height << " depth "
             << 8 + spec.depthMinusEight << " reorder " << spec.reorderFrames
             << " colour " << int{colour.colorPrimaries} << '/'
             << int{colour.transferCharacteristics} << '/' << int{colour.matrixCoefficients}
             << (hdr ? " hdr" : "") << (lie ? ", record states the other depth" : "")
             << " -> " << wam::media::videoCodecConfigurationErrorName(inspected.error)
             << ", model " << want;
    if (inspected.admitted() != want) return false;
    if (!want) return true;
    const VideoCodecConfigurationFacts& facts = *inspected.facts;
    VideoCodecColorFacts wantColour = colour;
    wantColour.videoSignalTypePresent = true;
    const unsigned depth = 8U + spec.depthMinusEight;
    return facts.width == spec.width && facts.height == spec.height &&
           facts.bitDepth == depth && facts.maximumReorderFrames == spec.reorderFrames &&
           facts.sampleFormat == (depth == 10 ? MediaVideoSampleFormat::Yuv420TenBit
                                              : MediaVideoSampleFormat::Yuv420EightBit) &&
           facts.color == wantColour;
  });
}
// One keyframe access unit of `codec` stating a coded size of width x height,
// in Annex B (H.264, HEVC) or as MPEG-2 video headers.
std::vector<std::uint8_t> sizedKeyframe(MediaCodec codec, std::uint32_t width,
                                        std::uint32_t height) {
  std::vector<std::uint8_t> unit;
  const auto nal = [&](const std::vector<std::uint8_t>& body) {
    unit.insert(unit.end(), {0, 0, 0, 1});
    unit.insert(unit.end(), body.begin(), body.end());
  };
  if (codec == MediaCodec::H264) {
    H264SpsSpec spec;
    spec.profile = 100;
    spec.level = 51;
    spec.width = width;
    spec.height = height;
    spec.reorderFrames = 0;
    nal(makeH264Sps(spec));
    nal(makeH264Pps(0));
    nal({0x65, 0x88, 0x80});
  } else if (codec == MediaCodec::Hevc) {
    HevcSpsSpec spec;
    spec.width = width;
    spec.height = height;
    spec.reorderFrames = 0;
    nal(makeHevcVps(1));
    nal(makeHevcSps(spec));
    nal(makeHevcPps(0, 0));
    nal({0x26, 0x01, 0xAF});  // IDR_W_RADL, first_slice_segment_in_pic_flag
  } else {
    // sequence_header (25 fps), group_of_pictures, an I picture_header.
    unit = {0, 0, 1, 0xB3, static_cast<std::uint8_t>(width >> 4),
            static_cast<std::uint8_t>(((width & 0xF) << 4) | (height >> 8)),
            static_cast<std::uint8_t>(height & 0xFF), 0x13, 0xFF, 0xFF, 0xE0, 0x18,
            0, 0, 1, 0xB8, 0x00, 0x08, 0x00, 0x00,
            0, 0, 1, 0x00, 0x00, 0x0F, 0xFF, 0xF8, 0, 0, 1, 0x01};
  }
  unit.insert(unit.end(), 200, 0xAA);
  return unit;
}

// TS-10 (B128 7cd954f, B228 7d8900e): an over-ceiling H.264/HEVC picture in
// MPEG-TS was refused as CodecConfiguration (Matroska and AVFoundation say
// CodedDimensionLimit), and MPEG-2 in TS checked its own orientation-bound
// ceiling instead of the amendment-8 predicate. Rule: for every codec the
// route carries and any coded size, the TS demuxer admits the stream exactly
// when the size is inside the one orientation-agnostic ceiling (longer side
// <= 4096, shorter <= 2320, area <= 9,502,720), reports that coded size, and
// refuses everything else as CodedDimensionLimit -- the same class the shared
// inspector's DimensionLimitExceeded maps to on every route.
void transportStreamDimensionCeilingIsTheSharedOne() {
  forAll("TS-10 one coded-dimension ceiling and refusal class in MPEG-TS",
         0xB2600, 600, [](Random& random, std::ostream& describe) {
    constexpr MediaCodec kCodecs[] = {MediaCodec::H264, MediaCodec::Hevc,
                                      MediaCodec::Mpeg2Video};
    const MediaCodec codec = random.pick(kCodecs);
    // Sizes around each edge of the ceiling, in both orientations. MPEG-2's
    // sequence header holds 12 bits per axis.
    const std::uint32_t cap = codec == MediaCodec::Mpeg2Video ? 4095 : 4600;
    std::uint32_t longer = static_cast<std::uint32_t>(
        random.chance(1, 2) ? random.range(3600, cap) : random.range(64, 3600));
    std::uint32_t shorter = static_cast<std::uint32_t>(random.range(
        64, std::min<std::int64_t>(longer, random.chance(1, 2) ? 2600 : 2320)));
    const std::uint32_t align = codec == MediaCodec::Hevc ? 8 : codec == MediaCodec::H264 ? 2 : 1;
    longer -= longer % align;
    shorter -= shorter % align;
    const bool portrait = random.chance(1, 2);
    const std::uint32_t width = portrait ? shorter : longer;
    const std::uint32_t height = portrait ? longer : shorter;
    const bool inside = std::max(width, height) <= 4096 &&
                        std::min(width, height) <= 2320 &&
                        std::uint64_t{width} * height <= 9'502'720;
    const auto unit = sizedKeyframe(codec, width, height);
    const std::span<const std::byte> payload(
        reinterpret_cast<const std::byte*>(unit.data()), unit.size());
    namespace ts = wam::test::ts;
    ts::Mux out;
    const unsigned streamType = codec == MediaCodec::H264   ? 0x1B
                                : codec == MediaCodec::Hevc ? 0x24
                                                            : 0x02;
    out.tables(0x100, {{streamType, 0x100}});
    for (std::uint64_t k = 0; k < 8; ++k) {
      const std::uint64_t pts = 126'000 + k * 3'600;
      out.write(0x100, ts::pes(0xE0, pts, std::nullopt, payload), pts - 63'000, true);
    }
    const auto prepared = wam::media::mpegts::prepareMpegTs(
        std::make_shared<ts::MemoryReader>(out.take()), "ceiling.ts", {});
    describe << static_cast<int>(codec) << ' ' << width << 'x' << height
             << (inside ? " inside" : " outside") << " -> "
             << static_cast<int>(prepared.error) << ' ' << prepared.message;
    if (!inside) {
      return prepared.asset == nullptr &&
             prepared.status == MediaSourceOpenStatus::Unsupported &&
             prepared.error == MediaRefusalClass::CodedDimensionLimit;
    }
    if (prepared.asset == nullptr) return false;
    const auto& descriptor = *prepared.asset->descriptor();
    const MediaTrackDescriptor* video = findMediaTrack(descriptor, *descriptor.selectedVideo);
    return video != nullptr && video->video && video->video->codedWidth == width &&
           video->video->codedHeight == height;
  });
}
// F-14 (B193, 7a2ecc3): H.264 High 10 and High 4:2:2 were refused at
// admission on the false assumption that VideoToolbox cannot decode them.
// Rule: under the VideoToolbox limits, an avcC record is admitted for every
// profile, chroma format and bit depth the hardware decoder accepts --
// Baseline, Main, Extended and High at 4:2:0 8-bit; the High 10, 4:2:2 and
// 4:4:4 profiles at any chroma format 8-bit and at 4:2:0 or 4:2:2 10-bit --
// with that depth and chroma reported, and refused for every other
// combination (other profiles, 9- or 12-bit, unequal luma/chroma depth).
void hardwareH264ProfilesAreAdmitted() {
  forAll("F-14 H.264 admission is the hardware decoder's profile set", 0xB3170,
         4000, [](Random& random, std::ostream& describe) {
    H264SpsSpec spec;
    spec.profile = static_cast<std::uint8_t>(
        random.pick((const int[]){66, 77, 88, 100, 110, 122, 244, 65, 90}));
    spec.chromaFormat = static_cast<std::uint32_t>(random.range(1, 3));
    spec.lumaDepthMinusEight =
        static_cast<std::uint32_t>(random.pick((const int[]){0, 0, 2, 2, 1, 4}));
    spec.chromaDepthMinusEight =
        random.chance(9, 10) ? spec.lumaDepthMinusEight : 2 - spec.lumaDepthMinusEight % 3;
    spec.width = static_cast<std::uint32_t>(16 * random.range(2, 60));
    spec.height = static_cast<std::uint32_t>(16 * random.range(2, 40));
    const bool high = spec.profile >= 100;
    const unsigned chroma = high ? spec.chromaFormat : 1;
    const unsigned depth = high ? spec.lumaDepthMinusEight : 0;
    const bool equalDepth = !high || spec.lumaDepthMinusEight == spec.chromaDepthMinusEight;
    bool want = false;
    switch (spec.profile) {
      case 66: case 77: case 88: want = true; break;
      case 100: want = chroma == 1 && depth == 0; break;
      // Admission reads the coded chroma and depth, not the profile's own
      // limits: a High 10 SPS that states 4:2:2 is admitted as the 4:2:2
      // stream it codes.
      case 110: case 122: case 244:
        want = depth == 0 || (depth == 2 && chroma <= 2);
        break;
      default: break;
    }
    want = want && equalDepth;
    VideoCodecConfigurationLimits limits;
    limits.admitHighDynamicRangeColor = true;
    limits.admitHardwareH264Profiles = true;
    const auto result = inspectAvc(makeAvcC(std::array{spec}), limits);
    describe << "profile " << int{spec.profile} << " chroma " << spec.chromaFormat
             << " depth " << spec.lumaDepthMinusEight << '/'
             << spec.chromaDepthMinusEight << " -> "
             << (result.admitted()
                     ? "admitted"
                     : wam::media::videoCodecConfigurationErrorName(result.error));
    if (result.admitted() != want) return false;
    return !want || (result.facts->bitDepth == 8 + depth &&
                     wam::media::mediaSampleFormatDepth(result.facts->sampleFormat) ==
                         8 + depth &&
                     wam::media::mediaSampleFormatIs422(result.facts->sampleFormat) ==
                         (chroma == 2));
  });
}

}  // namespace

int main() {
  hardwareH264ProfilesAreAdmitted();
  inferredReorderDepthNeverRefuses();
  hevcRecordConventionsDoNotChangeAdmission();
  vpcCFactsAreTheRecordsFacts();
  unambiguousAvcRecordsAreAdmitted();
  spsFactsWinOverAvcHints();
  mpeg4ProfileComesFromTheHeaders();
  av1RecordFactsAreTheSequenceHeaders();
  hevcRecordFactsAreTheSps();
  transportStreamDimensionCeilingIsTheSharedOne();
  if (failures != 0) {
    std::cerr << failures << " codec configuration bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "codec configuration bug properties hold\n";
  return EXIT_SUCCESS;
}
