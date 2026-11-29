// Property tests for fixed bugs in the macOS native backend's pure helpers
// (byte framing and predicates; no device, decoder or window is touched).
// Ledger: docs/bug-properties.md.

#include "media/media_iso_color.hpp"
#include "platform/macos/mpegts_sample_builder.hpp"
#include "platform/macos/native_layer_presentation_state.hpp"
#include "platform/macos/native_presentation_admission.hpp"
#include "platform/macos/native_tracked_video_output.hpp"
#include "platform/macos/native_video_color.hpp"

#include "platform/macos/core_media_source_support.hpp"
#include "platform/macos/native_audio_admission.hpp"
#include "platform/macos/native_surface_budget.hpp"
#include "platform/macos/native_video_decode_plan.hpp"
#include "platform/macos/software_vp8_decoder.hpp"
#include "platform/macos/video_quarter_turn.hpp"
#include <cmath>
#include <optional>
#include "support/property.hpp"

#include <atomic>
#include <string>
#include <type_traits>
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

// O-01 (B069 63bde73, B097 7e69533): the layer and GL outputs each kept their
// own capacity, sequence, flush and close state and could answer
// closePending, generation 0 and retainedFrames differently; the layer
// reported its lease count as retainedFrames where GL reported the
// capacity-one credit. Rule: driven through the shape both presenters share
// (capacity, admit, publish, take, flush and close steps, a renderer proof
// that may lag), the shared protocol's answers and facts() equal the stated
// contract at every step: capacity is never Available for generation 0, a
// stale generation, a closing output or an outstanding frame; at most one
// frame is admitted until its event is taken; retainedFrames is exactly that
// credit (0 or 1); event sequences are 1, 2, 3, ... with no gap; and
// invalidationPending is true exactly while a flush or close awaits its proof.
//
// Scope: the protocol core both presenters hold (NativeTrackedOutputProtocol);
// the presenters' renderer halves need CoreAnimation or a GL context.
void trackedOutputProtocolKeepsTheContract() {
  using wam::macos::NativeTrackedFrameSequence;
  using wam::macos::NativeTrackedOutputProtocol;
  using wam::macos::NativeTrackedVideoCapacity;
  using wam::macos::NativeTrackedVideoEventKind;
  using Step = NativeTrackedOutputProtocol::Step;
  forAll("O-01 the tracked-output protocol keeps the capacity-one contract",
         0xB4201, 2000, [](Random& random, std::ostream& describe) {
    NativeTrackedOutputProtocol protocol;
    // The model, written from the contract comments.
    enum class Life { Open, Flushing, Flushed, Closing, Closed };
    Life life = Life::Open;
    std::uint64_t lifeA = 0;  // flush retired, or close final
    std::uint64_t lifeB = 0;  // flush next
    std::uint64_t accepted = 0;
    bool usable = true;
    std::uint64_t frame = 0;
    std::uint64_t frameGeneration = 0;
    std::uint64_t lastFrame = 0;
    bool eventPending = false;
    std::uint64_t events = 0;
    std::uint64_t submitted = 0;
    std::uint64_t drawn = 0;
    std::uint64_t superseded = 0;
    const auto outstanding = [&] { return frame != 0 || eventPending; };
    if (random.chance(3, 4)) {  // most outputs are activated first
      describe << " flush(0,1,proved)";
      (void)protocol.beginFlush(0, 1, true);
      protocol.completeFlush();
      life = Life::Flushed;
      lifeB = accepted = 1;
    }
    const int steps = static_cast<int>(random.range(10, 80));
    for (int step = 0; step < steps; ++step) {
      const auto op = random.range(0, 5);
      describe << ' ';
      if (op == 0) {  // capacity + submit
        constexpr std::int64_t kOffsets[] = {0, 0, 0, 1, -1};
        std::uint64_t generation =
            random.chance(1, 8) ? 0 : accepted + random.pick(kOffsets);
        std::uint64_t sequence = lastFrame + random.range(1, 3);
        if (lastFrame != 0 && random.chance(1, 12)) {
          sequence = lastFrame - random.range(0, 1);
        }
        describe << "submit(g" << generation << ",#" << sequence << ')';
        NativeTrackedVideoCapacity want = NativeTrackedVideoCapacity::Available;
        if (!usable || life == Life::Closing || life == Life::Closed) {
          want = NativeTrackedVideoCapacity::Failed;
        } else if (generation == 0 || generation != accepted) {
          want = NativeTrackedVideoCapacity::StaleGeneration;
        } else if (outstanding() || life == Life::Flushing) {
          want = NativeTrackedVideoCapacity::Backpressure;
        }
        if (protocol.capacity(generation, generation == accepted, usable) !=
            want) {
          describe << " -> capacity differs from the contract";
          return false;
        }
        if (want == NativeTrackedVideoCapacity::Available) {
          const bool advances = lastFrame == 0 || sequence > lastFrame;
          if (protocol.advances({sequence}) != advances) {
            describe << " -> identity order differs";
            return false;
          }
          if (!advances) {
            usable = false;  // the presenter latches the violation as fatal
          } else {
            wam::macos::FrameTiming timing;
            timing.generation = generation;
            protocol.admit({sequence}, timing);
            frame = lastFrame = sequence;
            frameGeneration = generation;
            ++submitted;
          }
        }
      } else if (op == 1) {  // the renderer settles the admitted frame
        const bool drawnKind = random.chance(3, 4);
        describe << (drawnKind ? "drawn" : "superseded");
        const bool ok = protocol.publish(
            drawnKind ? NativeTrackedVideoEventKind::FrameDrawn
                      : NativeTrackedVideoEventKind::FrameSuperseded);
        if (ok != (frame != 0 && !eventPending)) {
          describe << " -> publish answered " << ok;
          return false;
        }
        if (ok) {
          eventPending = true;
          ++events;
          ++(drawnKind ? drawn : superseded);
        }
      } else if (op == 2) {  // the consumer takes the event
        describe << "take";
        const auto event = protocol.take();
        if (event.has_value() != eventPending ||
            (event && (event->eventSequence != events ||
                       event->frameSequence.value != frame ||
                       event->generation != frameGeneration))) {
          describe << " -> event differs from the contract";
          return false;
        }
        if (event) {
          eventPending = false;
          frame = 0;
        }
      } else if (op == 3) {  // flushProgress(retired, next)
        const std::uint64_t retirable = life == Life::Flushed ? lifeB : 0;
        std::uint64_t retired = random.chance(3, 4)
                                    ? retirable
                                    : static_cast<std::uint64_t>(
                                          random.range(0, accepted + 1));
        std::uint64_t next = retired + random.range(0, 2);
        if (life == Life::Flushing && random.chance(1, 2)) {
          retired = lifeA;  // an exact replay of the pending flush
          next = lifeB;
        }
        const bool proof = random.chance(1, 2);
        describe << "flush(" << retired << ',' << next
                 << (proof ? ",proved)" : ")");
        Step want = Step::Started;
        if (!usable || next == 0 || next <= retired) {
          want = Step::Failed;
        } else if (life == Life::Flushing) {
          want = lifeA == retired && lifeB == next ? Step::Continuing
                                                   : Step::Stale;
        } else if (life == Life::Flushed && lifeA == retired &&
                   lifeB == next) {
          want = Step::Done;
        } else if (life == Life::Closing || life == Life::Closed) {
          want = Step::Failed;
        } else if (retired != retirable) {
          want = Step::Stale;
        }
        if (protocol.beginFlush(retired, next, usable) != want) {
          describe << " -> flush step differs from the contract";
          return false;
        }
        if (want == Step::Started) {
          life = Life::Flushing;
          lifeA = retired;
          lifeB = next;
          accepted = next;
        }
        if ((want == Step::Started || want == Step::Continuing) && proof &&
            !outstanding()) {
          protocol.completeFlush();
          life = Life::Flushed;
        }
      } else if (op == 4) {  // closeProgress(final)
        constexpr std::int64_t kOffsets[] = {1, 1, 2, 0, -1};
        std::uint64_t final = random.chance(1, 10)
                                  ? 0
                                  : accepted + random.pick(kOffsets);
        if ((life == Life::Closing || life == Life::Closed) &&
            random.chance(1, 2)) {
          final = lifeA;
        }
        const bool proof = random.chance(1, 2);
        describe << "close(" << final << (proof ? ",proved)" : ")");
        Step want = Step::Started;
        if (life == Life::Closed) {
          want = final == lifeA ? Step::Done : Step::Stale;
        } else if (final == 0) {
          want = Step::Failed;
        } else if (life == Life::Closing) {
          want = final == lifeA ? Step::Continuing : Step::Stale;
        } else if (final <= accepted) {
          want = Step::Failed;
        }
        if (protocol.beginClose(final, accepted) != want) {
          describe << " -> close step differs from the contract";
          return false;
        }
        if (want == Step::Started) {
          life = Life::Closing;
          lifeA = final;
          accepted = final;
        }
        if ((want == Step::Started || want == Step::Continuing) && proof &&
            !outstanding()) {
          if (!protocol.detachWake()) {
            describe << " -> an unpinned gate did not drain";
            return false;
          }
          protocol.completeClose();
          life = Life::Closed;
        }
      } else {  // the presenter latches a renderer failure
        if (random.chance(1, 6)) {
          describe << "fail";
          usable = false;
        }
      }
      const auto facts =
          protocol.facts(accepted, protocol.closed(), !usable);
      const bool invalidating = life == Life::Flushing || life == Life::Closing;
      if (facts.generation != accepted || facts.admittedFrame.value != frame ||
          facts.retainedFrames != (frame != 0 ? 1U : 0U) ||
          facts.submittedFrames != submitted || facts.drawnFrames != drawn ||
          facts.supersededFrames != superseded ||
          facts.lastEventSequence != events ||
          facts.eventPending != eventPending ||
          facts.invalidationPending != invalidating ||
          facts.closed != (life == Life::Closed) ||
          protocol.frameOutstanding() != outstanding()) {
        describe << " -> facts differ: retained " << facts.retainedFrames
                 << ", invalidating " << facts.invalidationPending
                 << ", events " << facts.lastEventSequence;
        return false;
      }
    }
    return true;
  });
}

// O-02 (B096, 7e69533): the layer output's wake gate lacked the GL copy's
// saturation guard, so a full in-flight count could wrap into the closed bit.
// Rule: from any starting in-flight count (including one short of
// saturation) and any pin/unpin/signal/close sequence, the gate's word is
// always (closed bit | count) with the count never wrapping; a pin succeeds
// iff the gate is open and unsaturated; a closed or saturated gate signals
// nothing; drained() is true iff the count is zero.
void wakeGateNeverWraps() {
  using wam::macos::NativeTrackedWakeGate;
  // The gate is one atomic word in a standard-layout class, so the test can
  // seed a count (reaching 2^63 - 1 pins by pinning is not practical).
  static_assert(std::is_standard_layout_v<NativeTrackedWakeGate> &&
                sizeof(NativeTrackedWakeGate) == sizeof(std::uint64_t));
  constexpr std::uint64_t kClosed = std::uint64_t{1} << 63U;
  constexpr std::uint64_t kMask = kClosed - 1U;
  forAll("O-02 the wake gate's in-flight count never wraps", 0xB4301, 3000,
         [](Random& random, std::ostream& describe) {
    NativeTrackedWakeGate gate;
    auto& word = *reinterpret_cast<std::atomic<std::uint64_t>*>(&gate);
    std::uint64_t count = random.chance(1, 2)
                              ? kMask - static_cast<std::uint64_t>(
                                            random.range(0, 3))
                              : static_cast<std::uint64_t>(random.range(0, 3));
    bool closed = false;
    word.store(count);
    describe << "start " << (kMask - count) << " below saturation:";
    int signals = 0;
    const wam::macos::NativeTrackedVideoOutputWakeSeam seam{
        [](void* context) noexcept { ++*static_cast<int*>(context); },
        &signals};
    const int steps = static_cast<int>(random.range(4, 30));
    for (int step = 0; step < steps; ++step) {
      const auto op = random.range(0, 9);
      const bool admits = !closed && count < kMask;
      if (op <= 3) {
        describe << " pin";
        if (gate.tryPin() != admits) {
          describe << " -> pin answered " << !admits;
          return false;
        }
        count += admits ? 1U : 0U;
      } else if (op <= 6) {
        if (count == 0) {
          continue;  // callers unpin only what they pinned
        }
        describe << " unpin";
        gate.unpin();
        --count;
      } else if (op <= 8) {
        describe << " signal";
        const int before = signals;
        gate.signal(seam);
        if (signals - before != (admits ? 1 : 0)) {
          describe << " -> signalled " << (signals - before);
          return false;
        }
      } else {
        describe << " close";
        gate.close();
        closed = true;
      }
      if (word.load() != ((closed ? kClosed : 0U) | count) ||
          gate.drained() != (count == 0)) {
        describe << " -> word " << word.load() << ", drained "
                 << gate.drained();
        return false;
      }
    }
    return true;
  });
}

// O-03 (B289 409b794, B350 f16ab13): the layer-presentation gate was a bare
// bool, so a route swap that builds its replacement before dropping the old
// output cleared it while presenting; and its bound was 2 where windows x
// swap overlap is 32. Rule: for any number of windows up to the window cap,
// each doing route swaps in either order (build-then-drop or drop-then-build)
// interleaved arbitrarily with the others, the gate is active iff some output
// is retained, the counter equals the retained outputs and never exceeds
// kMaxConcurrentLayerPresentations, and it returns to zero once all release.
//
// Scope: the process-global counter; the once-only release latch inside
// NativeLayerVideoOutput::State needs a real layer output.
void layerPresentationGateCountsOverlaps() {
  using namespace wam::macos;
  forAll("O-03 the layer-presentation gate counts overlapping outputs",
         0xB4401, 2000, [](Random& random, std::ostream& describe) {
    if (nativeLayerPresentationCounter().load() != 0) {
      describe << "counter not zero at start";
      return false;
    }
    const auto windows = static_cast<std::size_t>(
        random.range(1, kMaximumConcurrentPlayerWindows));
    // Outputs each window holds: 0 (closed), 1, or 2 mid-swap.
    std::vector<int> held(windows, 0);
    int outstanding = 0;
    describe << windows << " windows:";
    const auto check = [&] {
      const int counter = nativeLayerPresentationCounter().load();
      return counter == outstanding &&
             counter <= kMaxConcurrentLayerPresentations &&
             nativeLayerPresentationActive() == (outstanding > 0);
    };
    const int steps = static_cast<int>(random.range(10, 200));
    for (int step = 0; step < steps; ++step) {
      const auto window = static_cast<std::size_t>(
          random.range(0, static_cast<std::int64_t>(windows) - 1));
      // Build when the window has room and either wants it or must.
      const bool build =
          held[window] == 0 || (held[window] == 1 && random.chance(1, 2));
      describe << ' ' << (build ? '+' : '-') << window;
      if (build) {
        retainNativeLayerPresentation();
        ++held[window];
        ++outstanding;
      } else {
        releaseNativeLayerPresentation();
        --held[window];
        --outstanding;
      }
      if (!check()) {
        describe << " -> counter " << nativeLayerPresentationCounter().load()
                 << " for " << outstanding << " outputs";
        while (nativeLayerPresentationCounter().load() > 0) {
          releaseNativeLayerPresentation();
        }
        nativeLayerPresentationCounter().store(0);
        return false;
      }
    }
    for (std::size_t window = 0; window < windows; ++window) {
      for (; held[window] > 0; --held[window]) {
        releaseNativeLayerPresentation();
        --outstanding;
        if (!check()) {
          describe << " -> teardown counter "
                   << nativeLayerPresentationCounter().load();
          nativeLayerPresentationCounter().store(0);
          return false;
        }
      }
    }
    return nativeLayerPresentationCounter().load() == 0;
  });
}
// One ADTS AAC-LC 48 kHz stereo frame; the body avoids 0xFF so no syncword is
// emulated.
std::byte octetOf(Random& random) {
  return static_cast<std::byte>(random.range(0, 255));
}

// F-04 (B110, 9c5ccd2): the libavformat route reported actualDecodeStart 0
// rather than the target when the first video RAP follows the target. Rule:
// a located start is refused if it is not a time; a negative one is 0; one at
// or before the target (0 without one) is itself; one after it is the target
// when it is the video origin, itself when there is no target, and refused
// otherwise. So every reported start lies in [0, target].
void decodeStartNeverPassesTheTarget() {
  forAll("F-04 a decode start lies in [0, target]", 0xB3080, 8000,
         [](Random& random, std::ostream& describe) {
    const auto time = [&] {
      const auto scale = static_cast<std::int32_t>(
          random.pick((const int[]){1, 1000, 48'000, 90'000, 30'000}));
      return MediaTime{random.range(-3 * scale, 10 * scale), scale};
    };
    MediaTime located = random.chance(1, 12) ? MediaTime{5, 0} : time();
    std::optional<MediaTime> target;
    if (random.chance(3, 4)) target = time();
    if (target && target->value < 0) target->value = -target->value;
    std::optional<MediaTime> origin;
    if (random.chance(3, 4)) origin = random.chance(1, 2) ? located : time();
    describe << "located " << located.value << '/' << located.timescale;
    if (target) describe << " target " << target->value << '/' << target->timescale;
    if (origin) describe << " origin " << origin->value << '/' << origin->timescale;
    const auto got = wam::macos::timelineWindowDecodeStart(located, target, origin);
    if (got) describe << " -> " << got->value << '/' << got->timescale;
    const auto order = [](MediaTime a, MediaTime b) {
      return *compareMediaTime(a, b);
    };
    std::optional<MediaTime> want;
    const MediaTime ceiling = target.value_or(MediaTime{0, 1});
    if (!located.valid()) {
    } else if (located.value < 0) {
      want = MediaTime{0, 1};
    } else if (order(located, ceiling) != MediaTimeOrder::Greater) {
      want = located;
    } else if (origin && order(located, *origin) == MediaTimeOrder::Equal) {
      want = ceiling;
    } else if (!target) {
      want = located;
    }
    if (got.has_value() != want.has_value()) return false;
    if (!got) return true;
    return order(*got, *want) == MediaTimeOrder::Equal && got->value >= 0 &&
           (!target || order(*got, *target) != MediaTimeOrder::Greater);
  });
}

// F-07 (B215 rate half, 0e8f075): eight rates below 44.1 kHz were refused by
// a hand-copied whitelist ahead of any CoreAudio call. Rule: a sample rate is
// admitted, with its exact integer written back, iff it is exactly one of the
// eleven proven rates 8, 11.025, 12, 16, 22.05, 24, 32, 44.1, 48, 96 and
// 192 kHz; and the track admission's verdict on an otherwise admissible AAC
// track is that same predicate.
void admittedRatesAreTheProvenSet() {
  constexpr double kProven[] = {8'000,  11'025, 12'000, 16'000,
                                22'050, 24'000, 32'000, 44'100,
                                48'000, 96'000, 192'000};
  forAll("F-07 the admitted rates are exactly the proven set", 0xB3090, 4000,
         [&](Random& random, std::ostream& describe) {
    double rate = random.pick(kProven);
    switch (random.range(0, 4)) {
      case 0: break;
      case 1: rate = std::nextafter(rate, random.chance(1, 2) ? 0.0 : 1e9); break;
      case 2: rate = random.pick((const double[]){88'200, 64'000, 7'350, 0, -48'000,
                                                  384'000, 1e300, std::nan("")}); break;
      case 3: rate = static_cast<double>(random.range(1, 400'000)); break;
      default: rate += 0.5; break;
    }
    const bool want =
        std::find(std::begin(kProven), std::end(kProven), rate) != std::end(kProven);
    std::uint32_t exact = 0;
    const bool admitted = wam::macos::nativeAudioSampleRateSupported(rate, &exact);
    MediaTrackDescriptor track;
    track.id = 2;
    track.kind = MediaTrackKind::Audio;
    track.codec = MediaCodec::Aac;
    MediaAudioFormat audio;
    audio.sampleRate = rate;
    audio.channels = 2;
    audio.formatTag = kAudioFormatMPEG4AAC;
    audio.framesPerPacket = 1024;
    audio.interleaved = true;
    audio.channelLayoutPresent = true;
    audio.channelLayoutTag = kAudioChannelLayoutTag_Stereo;
    track.audio = audio;
    const auto picked = wam::macos::admitAudioTrack(track);
    describe << rate << " -> admitted " << admitted << " exact " << exact
             << " track " << picked.has_value();
    return admitted == want && (!want || exact == rate) &&
           picked.has_value() == want &&
           (!picked || picked->sampleRate == exact);
  });
}

// F-08 (B300, 6f9eeb3): surface and pool counts were asserted but no byte
// bound followed the ceiling, so counts held while the bytes behind them
// quadrupled. Rule: for every coded size the envelope admits and every surface
// layout the route can lease (4:2:0 and 4:2:2 at 8 and 10 bits, 4:4:4 8-bit,
// packed RGB10), the padded surface -- each row up to 255 bytes of alignment,
// each plane up to 16 KiB -- fits the stated worst-case surface, and a full
// complement of such surfaces fits the per-session byte budget.
void everyAdmittedSurfaceFitsTheBudget() {
  forAll("F-08 every admitted surface fits the byte budget", 0xB30A0, 20000,
         [](Random& random, std::ostream& describe) {
    const auto axis = [&](std::int64_t edge) {
      return static_cast<std::uint64_t>(
          random.chance(1, 2) ? edge - random.range(0, 8)
                              : random.range(1, 8192));
    };
    std::uint64_t width = axis(random.chance(1, 2) ? 4096 : 2320);
    std::uint64_t height = axis(random.chance(1, 2) ? 4096 : 2320);
    if (random.chance(1, 4)) height = 9'502'720 / std::max<std::uint64_t>(width, 1);
    if (!MediaSourceLimits::codedDimensionsWithinHardCeiling(width, height)) {
      return true;
    }
    struct Plane { std::uint64_t rowBytes, rows; };
    const std::uint64_t cw = (width + 1) / 2, ch = (height + 1) / 2;
    const std::vector<std::vector<Plane>> layouts{
        {{width, height}, {2 * cw, ch}},               // 4:2:0 8-bit
        {{2 * width, height}, {4 * cw, ch}},           // 4:2:0 10-bit
        {{width, height}, {2 * cw, height}},           // 4:2:2 8-bit
        {{2 * width, height}, {4 * cw, height}},       // 4:2:2 10-bit
        {{width, height}, {2 * width, height}},        // 4:4:4 8-bit
        {{4 * width, height}},                         // packed RGB10
    };
    describe << width << 'x' << height;
    for (std::size_t i = 0; i < layouts.size(); ++i) {
      std::uint64_t bytes = 0;
      for (const Plane& plane : layouts[i]) {
        bytes += plane.rows * (plane.rowBytes + 255) + 16 * 1024;
      }
      if (bytes > wam::macos::kNativeSurfaceBudgetWorstCaseSurfaceBytes ||
          bytes * wam::macos::kNativeSurfaceBudgetMaximumSurfaces >
              wam::macos::kNativeSurfaceBudgetMaximumBytes) {
        describe << " layout " << i << " needs " << bytes << " bytes";
        return false;
      }
    }
    return true;
  });
}

// F-09 (B057 stage-not-built half, 58295ca): the decode plan admitted the
// libavcodec stage that the lane then refused, and in a build without the
// stage the plan did not say StageNotBuilt. Rule: in this build (no stage)
// the plan never selects libavcodec, its libavcodec rung is StageNotBuilt
// whenever the record was not refused outright, and every rung ahead of the
// selected one carries a named refusal.
void decodePlanSaysTheStageIsNotBuilt() {
#if !defined(WAM_ENABLE_AVCODEC_STAGE)
  forAll("F-09 the plan names the missing libavcodec stage", 0xB30B0, 3000,
         [](Random& random, std::ostream& describe) {
    std::vector<std::uint32_t> types;
    for (const MediaCodecFacts& facts : kMediaCodecFacts) {
      if (facts.coreMediaType != 0) types.push_back(facts.coreMediaType);
    }
    types.push_back(wam::macos::kWamVideoCodecTypeVp8);
    types.push_back(static_cast<std::uint32_t>(random.next()));
    wam::macos::VideoStreamConfiguration configuration;
    configuration.codec = types[random.next() % types.size()];
    Bytes record(static_cast<std::size_t>(random.range(0, 24)));
    for (auto& b : record) b = octetOf(random);
    configuration.codecConfiguration = record;
    configuration.highDynamicRangeTransfer = random.chance(1, 4);
    const bool hardware = random.chance(1, 2);
    const auto plan = wam::macos::nativeVideoDecodePlan(
        configuration, random.chance(1, 2), hardware);
    const auto& rung = plan.candidates[3];
    describe << "codec " << std::hex << configuration.codec << std::dec
             << " record " << record.size() << " hardware " << hardware
             << " -> implementation " << static_cast<int>(plan.implementation)
             << " libavcodec " << static_cast<int>(rung.refusal);
    const bool refusedOutright =
        plan.candidates[0].refusal == wam::media::DecodeRefusal::PresentationUnsupported;
    if (plan.implementation == wam::media::DecodeImplementation::Libavcodec ||
        rung.implementation != wam::media::DecodeImplementation::Libavcodec ||
        (!refusedOutright && rung.refusal != wam::media::DecodeRefusal::StageNotBuilt)) {
      return false;
    }
    for (const auto& candidate : plan.candidates) {
      if (candidate.implementation == plan.implementation) break;
      if (candidate.refusal == wam::media::DecodeRefusal::None) return false;
    }
    return true;
  });
#endif
}

// F-10 (B247 classification half, 04d35bd): quarter-turn rotated MP4s were
// refused. Rule: a track matrix is classified as a quarter turn iff its
// linear part is exactly one of the four rotation matrices (any translation,
// all entries finite), and the angle is that matrix's; mirrors, shears and
// near misses are not.
void quarterTurnsAreClassifiedOnTheLinearPart() {
  forAll("F-10 quarter turns are read from the linear part", 0xB30C0, 8000,
         [](Random& random, std::ostream& describe) {
    const double entries[] = {-1.0, 0.0, 1.0};
    const auto entry = [&] {
      if (random.chance(1, 12)) return random.unit() * 4 - 2;
      if (random.chance(1, 30)) return std::nan("");
      if (random.chance(1, 30)) return std::nextafter(1.0, 2.0);
      return random.pick(entries);
    };
    CGAffineTransform t{entry(), entry(), entry(), entry(),
                        static_cast<double>(random.range(-4000, 4000)),
                        random.chance(1, 20) ? INFINITY
                                             : static_cast<double>(random.range(-4000, 4000))};
    std::optional<int> want;
    if (std::isfinite(t.tx) && std::isfinite(t.ty)) {
      if (t.a == 1 && t.b == 0 && t.c == 0 && t.d == 1) want = 0;
      if (t.a == 0 && t.b == 1 && t.c == -1 && t.d == 0) want = 90;
      if (t.a == -1 && t.b == 0 && t.c == 0 && t.d == -1) want = 180;
      if (t.a == 0 && t.b == -1 && t.c == 1 && t.d == 0) want = 270;
    }
    const auto got = wam::macos::quarterTurnDegrees(t);
    describe << t.a << ' ' << t.b << ' ' << t.c << ' ' << t.d << " t " << t.tx
             << ',' << t.ty << " -> " << got.value_or(-1);
    return got == want;
  });
}

// F-15 (B246 counterpart half, 04d35bd): the display route's output-surface
// contract rejected the full-range 4:2:0 formats an unpinned VideoToolbox
// session returns, so the first frame failed to drain. Rule: for each pinned
// video-range 4:2:0 and 4:2:2 family the full-range counterpart is that
// family's full-range twin (same depth and subsampling), each 4:2:0 twin has
// a lossless form of its own, and no format outside those families has a
// counterpart -- so the widened set names both ranges of every family once.
void fullRangeTwinsAreTheSameFamily() {
  struct Family {
    OSType video, full, losslessVideo, losslessFull;
  };
  const Family families[] = {
      {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
       kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
       kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarVideoRange,
       kCVPixelFormatType_Lossless_420YpCbCr8BiPlanarFullRange},
      {kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
       kCVPixelFormatType_420YpCbCr10BiPlanarFullRange,
       kCVPixelFormatType_Lossless_420YpCbCr10PackedBiPlanarVideoRange,
       0x26786630},
      {kCVPixelFormatType_422YpCbCr8BiPlanarVideoRange,
       kCVPixelFormatType_422YpCbCr8BiPlanarFullRange, 0, 0},
      {kCVPixelFormatType_422YpCbCr10BiPlanarVideoRange,
       kCVPixelFormatType_422YpCbCr10BiPlanarFullRange,
       kCVPixelFormatType_Lossless_422YpCbCr10PackedBiPlanarVideoRange, 0},
  };
  int failed = 0;
  const auto check = [&failed](bool ok, OSType format, const char* what) {
    if (!ok && ++failed <= 3) {
      std::cerr << "FAIL: F-15 format " << std::hex << format << std::dec
                << ": " << what << '\n';
    }
  };
  for (const Family& family : families) {
    check(wam::macos::fullRangeCounterpartFormat(family.video) == family.full,
          family.video, "full-range twin is not the same family");
    check(wam::macos::fullRangeCounterpartFormat(family.full) == 0, family.full,
          "a full-range format has a further counterpart");
    check(wam::macos::losslessCounterpartFormat(family.video) ==
              family.losslessVideo,
          family.video, "lossless form of the video-range format");
    check(wam::macos::losslessCounterpartFormat(family.full) == family.losslessFull,
          family.full, "lossless form of the full-range twin");
  }
  for (const OSType other :
       {OSType{kCVPixelFormatType_32BGRA}, OSType{kCVPixelFormatType_422YpCbCr8},
        OSType{kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange},
        OSType{kCVPixelFormatType_64RGBALE}, OSType{0}}) {
    check(wam::macos::fullRangeCounterpartFormat(other) == 0 &&
              wam::macos::losslessCounterpartFormat(other) == 0,
          other, "a format outside the families has a counterpart");
  }
  expect(failed == 0, "F-15 full-range twins are the same family: " +
                          std::to_string(failed) + " failing check(s)");
}

}  // namespace

int main() {
  fullRangeTwinsAreTheSameFamily();
  decodeStartNeverPassesTheTarget();
  admittedRatesAreTheProvenSet();
  everyAdmittedSurfaceFitsTheBudget();
  decodePlanSaysTheStageIsNotBuilt();
  quarterTurnsAreClassifiedOnTheLinearPart();
  adtsFramesSurviveAnyPesCut();
  isoColourCodesAgreeWithCoreVideo();
  untaggedDefaultIsOneRule();
  presentationVerdictIsColourAndTurnSafe();
  trackedOutputProtocolKeepsTheContract();
  wakeGateNeverWraps();
  layerPresentationGateCountsOverlaps();
  if (failures != 0) {
    std::cerr << failures << " platform bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "platform bug properties hold\n";
  return EXIT_SUCCESS;
}
