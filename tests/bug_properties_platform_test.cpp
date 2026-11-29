// Property tests for fixed bugs in the macOS native backend's pure helpers
// (byte framing and predicates; no device, decoder or window is touched).
// Ledger: docs/bug-properties.md.

#include "platform/macos/mpegts_sample_builder.hpp"

#include "support/property.hpp"

#include <vector>

namespace {

using namespace wam::media;
using wam::test::Random;
using wam::test::forAll;
using Bytes = std::vector<std::byte>;

// One ADTS AAC-LC 48 kHz stereo frame; the body avoids 0xFF so no syncword is
// emulated.
Bytes adtsFrame(Random& random, std::size_t size) {
  Bytes frame{std::byte{0xFF}, std::byte{0xF1}, std::byte{0x4C},
              static_cast<std::byte>(0x80U | ((size >> 11) & 3U)),
              static_cast<std::byte>((size >> 3) & 0xFFU),
              static_cast<std::byte>(((size & 7U) << 5) | 0x1FU),
              std::byte{0xFC}};
  while (frame.size() < size) {
    frame.push_back(static_cast<std::byte>(random.range(0, 0xFE)));
  }
  return frame;
}

// P-01 (a52f95c, #46): a transport stream whose ADTS frames straddle PES
// packets was refused ("audio PES does not divide into whole access units"),
// and one whose first audio PES opens mid-frame was mis-framed.
// Rule: however an ADTS stream is cut into PES payloads, and wherever in a
// frame the first payload opens, joining each payload to the partial frame
// carried from the one before recovers exactly the access units that commence
// in what was read -- no unit lost, split or invented.
//
// Scope: this drives the two framing functions the source's join loop is
// built from (layOutMpegTsAudioFrames with a partial tail, and
// findAdtsAccessUnitStart) through the same carry protocol; the loop inside
// MpegTsMediaSource itself, and its PES timestamp check, are not driven.
void adtsFramesSurviveAnyPesCut() {
  forAll("P-01 ADTS access units are independent of PES boundaries", 0xD101,
         1500, [](Random& random, std::ostream& describe) {
    std::vector<Bytes> frames;
    Bytes elementary;
    std::vector<std::size_t> starts;
    const int count = static_cast<int>(random.range(2, 40));
    for (int i = 0; i < count; ++i) {
      frames.push_back(
          adtsFrame(random, static_cast<std::size_t>(random.range(8, 700))));
      starts.push_back(elementary.size());
      elementary.insert(elementary.end(), frames.back().begin(),
                        frames.back().end());
    }
    // The generation opens anywhere inside the first frame (or on it).
    const std::size_t skip =
        random.chance(1, 3) ? 0
                            : static_cast<std::size_t>(random.range(
                                  1, static_cast<std::int64_t>(frames[0].size()) - 1));
    std::size_t firstWhole = skip == 0 ? 0 : 1;
    describe << count << " frames, opening " << skip << " bytes in, PES sizes";

    wam::macos::MpegTsAudioFrameLayout layout;
    std::vector<Bytes> got;
    Bytes carry;
    bool anchored = false;
    std::size_t at = skip;
    while (at < elementary.size()) {
      const std::size_t size = std::min<std::size_t>(
          static_cast<std::size_t>(random.chance(1, 4) ? random.range(1, 12)
                                                       : random.range(20, 1400)),
          elementary.size() - at);
      describe << ' ' << size;
      Bytes joined = carry;
      joined.insert(joined.end(), elementary.begin() + at,
                    elementary.begin() + at + size);
      at += size;
      std::span<const std::byte> view(joined);
      if (!anchored) {
        const auto start = wam::macos::findAdtsAccessUnitStart(
            view, 48'000, 2, 1024, layout);
        // The first unit commencing in this payload, if any.
        const std::size_t begin = at - size;
        while (firstWhole < frames.size() && starts[firstWhole] < begin) {
          ++firstWhole;
        }
        // A unit can be anchored only once its whole seven-byte header is in
        // view; an opening payload that ends inside a header proves nothing,
        // and that one unit is given up with the fragment (a stated limit of
        // the anchor rule, not of the join).
        const bool commences =
            firstWhole < frames.size() && starts[firstWhole] + 7 <= at;
        if (start.has_value() != commences ||
            (start && *start != starts[firstWhole] - begin)) {
          describe << "; anchor "
                   << (start ? static_cast<std::int64_t>(*start) : -1)
                   << " where a unit commences at "
                   << (commences
                           ? static_cast<std::int64_t>(starts[firstWhole] - begin)
                           : -1);
          return false;
        }
        if (!start) {
          carry.clear();
          while (firstWhole < frames.size() && starts[firstWhole] < at) {
            ++firstWhole;
          }
          continue;
        }
        view = view.subspan(*start);
        anchored = true;
      }
      std::size_t tail = view.size();
      std::string error;
      layout.reset();
      if (!view.empty() &&
          !wam::macos::layOutMpegTsAudioFrames(
              view, MediaCodec::Aac, nullptr, 48'000, 2, 1024, layout, &error,
              &tail)) {
        describe << "; refused: " << error;
        return false;
      }
      for (std::size_t i = 0; i < layout.count; ++i) {
        got.emplace_back(view.begin() + layout.outputOffset[i],
                         view.begin() + layout.outputOffset[i] +
                             static_cast<std::ptrdiff_t>(layout.outputSize[i]));
      }
      carry.assign(view.begin() + static_cast<std::ptrdiff_t>(tail), view.end());
    }
    if (!carry.empty()) {
      describe << "; " << carry.size() << " bytes left over";
      return false;
    }
    if (got.size() != frames.size() - firstWhole) {
      describe << "; " << got.size() << " units for "
               << frames.size() - firstWhole;
      return false;
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
      const Bytes& frame = frames[firstWhole + i];
      if (!std::equal(got[i].begin(), got[i].end(), frame.begin() + 7,
                      frame.end())) {
        describe << "; unit " << i << " differs";
        return false;
      }
    }
    return true;
  });
}

}  // namespace

int main() {
  adtsFramesSurviveAnyPesCut();
  if (failures != 0) {
    std::cerr << failures << " platform bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "platform bug properties hold\n";
  return EXIT_SUCCESS;
}
