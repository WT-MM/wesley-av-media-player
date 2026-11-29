// Property tests for fixed bugs in the macOS native backend's pure helpers
// (byte framing and predicates; no device, decoder or window is touched).
// Ledger: docs/bug-properties.md.

#include "media/media_iso_color.hpp"
#include "platform/macos/mpegts_sample_builder.hpp"
#include "platform/macos/native_layer_presentation_state.hpp"
#include "platform/macos/native_presentation_admission.hpp"
#include "platform/macos/native_tracked_video_output.hpp"
#include "platform/macos/native_video_color.hpp"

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
}  // namespace

int main() {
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
