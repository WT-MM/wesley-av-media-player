// Property tests for fixed bugs in the video codec configuration parsers.
// Ledger: docs/bug-properties.md.
//
// The SPS/avcC/hvcC writers live in video_codec_configuration_test.cpp; they
// are reused by including that file with its main() renamed. None of its
// example tests run here.
#define main wamVideoCodecConfigurationExamplesMain
#include "video_codec_configuration_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "support/property.hpp"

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
}  // namespace

int main() {
  inferredReorderDepthNeverRefuses();
  hevcRecordConventionsDoNotChangeAdmission();
  vpcCFactsAreTheRecordsFacts();
  if (failures != 0) {
    std::cerr << failures << " codec configuration bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "codec configuration bug properties hold\n";
  return EXIT_SUCCESS;
}
