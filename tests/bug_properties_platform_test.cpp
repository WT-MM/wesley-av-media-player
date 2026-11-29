// Property tests for fixed bugs in the macOS native backend's pure helpers
// (byte framing and predicates; no device, decoder or window is touched).
// Ledger: docs/bug-properties.md.

#include "media/media_iso_color.hpp"
#include "platform/macos/mpegts_sample_builder.hpp"
#include "platform/macos/native_presentation_admission.hpp"
#include "platform/macos/native_video_color.hpp"

#include "support/property.hpp"

#include <string>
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


std::string spelled(CFStringRef value) {
  if (value == nullptr) {
    return "(none)";
  }
  char buffer[128] = {};
  CFStringGetCString(value, buffer, sizeof buffer, kCFStringEncodingUTF8);
  return buffer;
}

// P-02 (B242, B368): SD files were refused, ISO unspecified (2) was mapped to
// OtherExplicit, and the ISO primaries mapping reached too wide (EBU 3213).
// Rule: for every ISO/IEC 23091-2 code point 0..255 on each axis, code 2 and
// only code 2 reads as Unknown; every value the mapping names and the decoder
// route can spell round-trips through its CoreMedia extension; and wherever
// CoreVideo itself names a code point, the decoder route reads that name as
// exactly the value the ISO mapping gives -- so no container is wider or
// narrower than the AVFoundation route on any code. One stated exception:
// transfers 14 and 15, below.
void isoColourCodesAgreeWithCoreVideo() {
  using namespace wam::macos;
  int failed = 0;
  const auto fail = [&](const std::string& what) {
    if (++failed <= 6) {
      std::cerr << "FAIL: P-02 " << what << '\n';
    }
  };
  for (int code = 0; code <= 255; ++code) {
    const auto c = static_cast<std::uint64_t>(code);
    const MediaColorPrimaries primaries = mediaColorPrimariesFromIso(c);
    const MediaTransferFunction transfer = mediaTransferFunctionFromIso(c);
    const MediaMatrixCoefficients matrix = mediaMatrixCoefficientsFromIso(c);
    if ((primaries == MediaColorPrimaries::Unknown) != (code == 2) ||
        (transfer == MediaTransferFunction::Unknown) != (code == 2) ||
        (matrix == MediaMatrixCoefficients::Unknown) != (code == 2)) {
      fail("code " + std::to_string(code) + " Unknown-ness is not code == 2");
    }
    if (CFStringRef ext = colorPrimariesExtension(primaries);
        ext != nullptr && colorPrimariesForExtension(ext) != primaries) {
      fail("primaries " + std::to_string(code) + " do not round-trip");
    }
    if (CFStringRef ext = transferFunctionExtension(transfer);
        ext != nullptr && transferFunctionForExtension(ext) != transfer) {
      fail("transfer " + std::to_string(code) + " does not round-trip");
    }
    if (CFStringRef ext = ycbcrMatrixExtension(matrix);
        ext != nullptr && ycbcrMatrixForExtension(ext) != matrix) {
      fail("matrix " + std::to_string(code) + " does not round-trip");
    }
    // CoreVideo's own name for the code point, read back by the decoder route.
    const auto check = [&](const char* axis, CFStringRef name, int back,
                           int mapped, bool mappedIsSpellable) {
      // back: the decoder route's reading of CoreVideo's name, -1 for none.
      if (name == nullptr || code == 2) {
        return;
      }
      if (mappedIsSpellable ? back != mapped : back != -1) {
        fail(std::string(axis) + " code " + std::to_string(code) + " ('" +
             spelled(name) + "') reads " + std::to_string(back) +
             ", ISO maps " + std::to_string(mapped));
      }
    };
    const auto value = [](auto optional) {
      return optional ? static_cast<int>(*optional) : -1;
    };
    if (CFStringRef name = CVColorPrimariesGetStringForIntegerCodePoint(code)) {
      check("primaries", name, value(colorPrimariesForExtension(name)),
            static_cast<int>(primaries),
            colorPrimariesExtension(primaries) != nullptr);
    }
    // Stated exception: CoreVideo names the BT.2020 transfers 14 and 15
    // ITU_R_709_2, but media_iso_color.hpp deliberately leaves them refused
    // until a fixture proves how they present (see the findings in
    // docs/bug-properties.md).
    if (CFStringRef name = CVTransferFunctionGetStringForIntegerCodePoint(code);
        name != nullptr && code != 14 && code != 15) {
      check("transfer", name, value(transferFunctionForExtension(name)),
            static_cast<int>(transfer),
            transferFunctionExtension(transfer) != nullptr);
    }
    if (CFStringRef name = CVYCbCrMatrixGetStringForIntegerCodePoint(code)) {
      check("matrix", name, value(ycbcrMatrixForExtension(name)),
            static_cast<int>(matrix), ycbcrMatrixExtension(matrix) != nullptr);
    }
  }
  expect(failed == 0, "P-02 ISO colour codes agree with CoreVideo: " +
                          std::to_string(failed) + " failing case(s)");
}

// P-03 (B088): the untagged SD/HD default disagreed between routes (width
// <= 704 in one, <= 1024x576 in another). Rule: for every size, the one
// untagged default is BT.601 matrix with SMPTE-C primaries exactly when the
// surface fits 1024x576 and BT.709 otherwise, with a BT.709 transfer either
// way -- the 705..1024 band included.
void untaggedDefaultIsOneRule() {
  using namespace wam::macos;
  forAll("P-03 the untagged SD/HD default is one rule", 0x7301, 6000,
         [](Random& random, std::ostream& describe) {
    const auto width = static_cast<std::size_t>(
        random.chance(1, 2) ? random.range(600, 1100) : random.range(1, 8192));
    const auto height = static_cast<std::size_t>(
        random.chance(1, 2) ? random.range(400, 700) : random.range(1, 4320));
    const bool sd = width <= 1024 && height <= 576;
    const UntaggedSurfaceTags tags = untaggedSurfaceTags(width, height);
    describe << width << "x" << height << " -> " << spelled(tags.matrix) << ", "
             << spelled(tags.primaries);
    return untaggedSurfaceIsStandardDefinition(width, height) == sd &&
           CFEqual(tags.matrix, sd ? kCVImageBufferYCbCrMatrix_ITU_R_601_4
                                   : kCVImageBufferYCbCrMatrix_ITU_R_709_2) &&
           CFEqual(tags.primaries, sd ? kCVImageBufferColorPrimaries_SMPTE_C
                                      : kCVImageBufferColorPrimaries_ITU_R_709_2) &&
           CFEqual(tags.transfer, kCVImageBufferTransferFunction_ITU_R_709_2);
  });
}

// B068: nativePresentationRefusal() defaulted the codec to Unknown, which
// silently skipped the ProRes 4444 refusal at call sites that omitted it. The
// rule -- every caller states the codec -- is a compile-time one.
template <typename... Arguments>
concept PresentationRefusalCallable =
    requires(Arguments... arguments) {
      wam::macos::nativePresentationRefusal(arguments...);
    };
static_assert(!PresentationRefusalCallable<const MediaVideoFormat&,
                                           const wam::macos::NativePresentationCapabilities&>,
              "B068: nativePresentationRefusal must not default the codec");
static_assert(PresentationRefusalCallable<const MediaVideoFormat&,
                                          const wam::macos::NativePresentationCapabilities&,
                                          MediaCodec>);

// P-04 (B203, B098): the scene-graph route admitted PQ/HLG and BT.2020 its
// shader never reads, and the presentation verdict did not normalise rotation.
// Rule: for any track and output, (a) an output that does not convert
// transfer and gamut refuses every transfer other than unknown/BT.709 and
// every primaries other than unknown/BT.709; and (b) the verdict for rotation
// r is the verdict for r + 360k for every k.
void presentationVerdictIsColourAndTurnSafe() {
  using namespace wam::macos;
  forAll("P-04 presentation refuses unread colour and normalises turns",
         0x7401, 6000, [](Random& random, std::ostream& describe) {
    MediaVideoFormat video;
    video.codedWidth = static_cast<std::uint32_t>(random.range(16, 4096));
    video.codedHeight = static_cast<std::uint32_t>(random.range(16, 2304));
    video.displayWidth = video.codedWidth;
    video.displayHeight = random.chance(7, 8)
                              ? video.codedHeight
                              : static_cast<std::uint32_t>(random.range(16, 2304));
    video.bitsPerComponent = random.chance(1, 2) ? 8 : 10;
    constexpr MediaVideoSampleFormat kFormats[] = {
        MediaVideoSampleFormat::Yuv420EightBit, MediaVideoSampleFormat::Yuv420TenBit,
        MediaVideoSampleFormat::Yuv422EightBit, MediaVideoSampleFormat::Yuv444EightBit};
    video.sampleFormat = random.pick(kFormats);
    video.transferFunction =
        static_cast<MediaTransferFunction>(random.range(0, 5));
    video.colorPrimaries = static_cast<MediaColorPrimaries>(random.range(0, 4));
    video.matrixCoefficients =
        static_cast<MediaMatrixCoefficients>(random.range(0, 4));
    constexpr int kTurns[] = {0, 90, 180, 270, 45, 1, 359};
    video.rotationDegrees = random.pick(kTurns);
    NativePresentationCapabilities output;
    output.samplesBeyondYuv420 = random.chance(1, 2);
    output.convertsTransferAndGamut = random.chance(1, 2);
    output.rationalDisplaySize = random.chance(1, 2);
    output.quarterTurns = random.chance(1, 2);
    constexpr MediaCodec kCodecs[] = {MediaCodec::H264, MediaCodec::Hevc,
                                      MediaCodec::ProRes4444, MediaCodec::Vp9};
    const MediaCodec codec = random.pick(kCodecs);
    const char* verdict = nativePresentationRefusal(video, output, codec);
    describe << "transfer " << static_cast<int>(video.transferFunction)
             << " primaries " << static_cast<int>(video.colorPrimaries)
             << " rotation " << video.rotationDegrees << " converts "
             << output.convertsTransferAndGamut << " -> "
             << (verdict ? verdict : "admitted");
    const bool unreadColour =
        (video.transferFunction != MediaTransferFunction::Unknown &&
         video.transferFunction != MediaTransferFunction::Bt709) ||
        (video.colorPrimaries != MediaColorPrimaries::Unknown &&
         video.colorPrimaries != MediaColorPrimaries::Bt709);
    if (!output.convertsTransferAndGamut && unreadColour && verdict == nullptr) {
      return false;
    }
    for (const int turns : {-3, -1, 1, 2, 7}) {
      MediaVideoFormat turned = video;
      turned.rotationDegrees = video.rotationDegrees + 360 * turns;
      const char* again = nativePresentationRefusal(turned, output, codec);
      if ((again == nullptr) != (verdict == nullptr) ||
          (again != nullptr && std::string(again) != verdict)) {
        describe << "; at " << turned.rotationDegrees << " -> "
                 << (again ? again : "admitted");
        return false;
      }
    }
    return true;
  });
}
}  // namespace

int main() {
  adtsFramesSurviveAnyPesCut();
  isoColourCodesAgreeWithCoreVideo();
  untaggedDefaultIsOneRule();
  presentationVerdictIsColourAndTurnSafe();
  if (failures != 0) {
    std::cerr << failures << " platform bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "platform bug properties hold\n";
  return EXIT_SUCCESS;
}
