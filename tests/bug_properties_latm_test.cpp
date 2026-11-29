// Property test for the fixed LOAS/LATM framing bug. Ledger:
// docs/bug-properties.md.
//
// The LOAS frame writer lives in mpegts_demuxer_test.cpp; it is reused by
// including that file with its main() renamed. None of its tests run here.
#define main wamMpegTsDemuxerExamplesMain
#include "mpegts_demuxer_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "support/property.hpp"

namespace {

using wam::test::Random;
using wam::test::forAll;

// TS-07 (92d35b7): AAC in LOAS/LATM begins its access unit at a bit offset --
// one bit into the frame when the mux config is reused, further when it is
// restated -- which a byte skip cannot express, so the audio decoded as noise.
// Rule: for any payload and any StreamMuxConfig shape the reader accepts, the
// access unit copied out of a LOAS frame is byte-identical to the one muxed,
// with or without the config in the frame.
void latmAccessUnitsAreBitExact() {
  forAll("TS-07 LATM access units are extracted bit-exactly", 0x7507, 2000,
         [](Random& random, std::ostream& describe) {
    LatmFixtureOptions options;
    options.audioMuxVersion = static_cast<std::uint32_t>(random.range(0, 1));
    options.samplingFrequencyIndex =
        static_cast<std::uint32_t>(random.pick((const int[]){3, 4, 5, 6}));
    options.channelConfiguration =
        static_cast<std::uint32_t>(random.range(1, 2));
    // The fixture writer encodes otherDataLenBits in the audioMuxVersion 0
    // form only (the parser reads version 1's LatmGetValue form, as 14496-3
    // states it), so the two are not combined.
    options.otherDataPresent =
        options.audioMuxVersion == 0 && random.chance(1, 4);
    options.crcCheckPresent = random.chance(1, 4);
    Bytes payload(static_cast<std::size_t>(random.range(1, 2000)));
    for (std::byte& value : payload) {
      value = static_cast<std::byte>(random.range(0, 255));
    }
    describe << payload.size() << "-byte unit, audioMuxVersion "
             << options.audioMuxVersion << ", otherData "
             << options.otherDataPresent << ", crc " << options.crcCheckPresent;
    const Bytes first = makeLoasFrame(payload, true, options);
    LatmFrame facts{};
    const LatmStatus status = parseLatmFrame(first, nullptr, facts);
    const bool plain = options.audioMuxVersion == 0 &&
                       !options.otherDataPresent && !options.crcCheckPresent;
    if (status != LatmStatus::Ok) {
      describe << " -> " << latmStatusName(status);
      return !plain;  // the plain shape every muxer writes must be read
    }
    Bytes extracted(facts.payloadBytes);
    if (facts.payloadBytes != payload.size() ||
        !latmCopyPayload(first, facts, extracted) || extracted != payload) {
      describe << "; the config-bearing frame's unit differs";
      return false;
    }
    // The frame every later access unit arrives in: config reused.
    Bytes next(static_cast<std::size_t>(random.range(1, 2000)));
    for (std::byte& value : next) {
      value = static_cast<std::byte>(random.range(0, 255));
    }
    const Bytes second = makeLoasFrame(next, false, options);
    LatmFrame reused{};
    if (parseLatmFrame(second, &facts.config, reused) != LatmStatus::Ok) {
      describe << "; the config-less frame is refused";
      return false;
    }
    Bytes extractedNext(reused.payloadBytes);
    return reused.payloadBytes == next.size() &&
           latmCopyPayload(second, reused, extractedNext) &&
           extractedNext == next;
  });
}

}  // namespace

int main() {
  latmAccessUnitsAreBitExact();
  if (failures != 0) {
    std::cerr << failures << " LATM bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "LATM bug properties hold\n";
  return EXIT_SUCCESS;
}
