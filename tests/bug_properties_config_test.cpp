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

}  // namespace

int main() {
  inferredReorderDepthNeverRefuses();
  hevcRecordConventionsDoNotChangeAdmission();
  if (failures != 0) {
    std::cerr << failures << " codec configuration bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "codec configuration bug properties hold\n";
  return EXIT_SUCCESS;
}
