// COUNTEREXAMPLES: implicit invariants the code once did NOT uphold,
// catalogued in docs/invariants.md under the same ids. Every defect is now
// fixed and each case runs as an ordinary regression test; a new
// counterexample is registered WILL_FAIL until its fix lands.
//
// Each case is written to be memory-safe to run even though the defect may
// not be: hostile buffers are embedded in larger owned storage, and the
// non-terminating case runs under an in-process watchdog.
//
// Usage: wam_invariants_counterexamples_test <case>

#include "media/matroska_subtitles.hpp"
#include "media/matroska_vorbis.hpp"
#include "media/mp4_subtitles.hpp"
#include "media/mpegts_packet.hpp"
#include "media/native_media_clock.hpp"
#include "media/native_playback_contract.hpp"
#include "media/playback_router.hpp"
#include "media/subtitle_text.hpp"
#include "media/tx3g_text.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "support/ebml_builder.hpp"
#include "support/expect.hpp"
#include "support/fake_host_clock.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using namespace wam::media;

// P1. parseVorbisCodecPrivate must decide from the bytes of its span alone.
// A CodecPrivate of 33..254 bytes whose Xiph lacing byte exceeds the blob
// size wraps `bytes.size() - part` (matroska_vorbis.cpp:151,159,165), so the
// setup header is looked up 133 bytes PAST the span. The 100-byte blob sits
// at the front of a 512-byte array; only bytes outside the blob differ
// between the two calls, and the verdict changes with them.
void vorbisLacingReadsPastSpan() {
  std::array<std::byte, 512> storage{};
  const auto put = [&](std::size_t at, std::string_view text) {
    std::memcpy(storage.data() + at, text.data(), text.size());
  };
  storage[0] = std::byte{0x02};  // two laced lengths follow
  storage[1] = std::byte{30};    // identification header: 30 bytes
  storage[2] = std::byte{200};   // comment header: 200 bytes of a 100-byte blob
  put(3, std::string_view("\x01vorbis", 7));
  storage[3 + 11] = std::byte{2};     // channels
  storage[3 + 13] = std::byte{0x7D};  // 32000 Hz, little endian
  storage[3 + 28] = std::byte{0x88};  // blocksize 256 / 256
  storage[3 + 29] = std::byte{0x01};  // framing bit
  put(33, std::string_view("\x03vorbis", 7));
  const std::span<const std::byte> blob(storage.data(), 100);

  const auto inside = matroska::parseVorbisCodecPrivate(blob);
  put(233, std::string_view("\x05vorbis", 7));  // 133 bytes past the blob
  const auto outside = matroska::parseVorbisCodecPrivate(blob);
  CHECK(inside.error == outside.error);
  // Stronger: a blob whose lacing overruns it must never be admitted.
  CHECK(!outside.admitted());
}

// P2. Every box walk terminates. A 64-bit largesize of 2^64 - 16 at offset 16
// wraps `offset + size` to 0 (mp4_subtitles.cpp:57), passes the bound check
// and rewinds the walk to the first box: an unbounded loop with no
// cancellation probe, in a noexcept function.
void mp4LargesizeWrapNeverTerminates() {
  static const unsigned char kBytes[32] = {
      0, 0, 0, 16, 'f', 'r', 'e', 'e', 0, 0, 0, 0, 0, 0, 0, 0,
      0, 0, 0, 1,  'f', 'r', 'e', 'e', 0xFF, 0xFF, 0xFF, 0xFF,
      0xFF, 0xFF, 0xFF, 0xF0};
  static std::atomic<bool> finished{false};
  std::thread worker([] {
    const auto inventory = mp4::inspectMp4SubtitleTracksInMemory(
        std::string_view(reinterpret_cast<const char*>(kBytes), sizeof kBytes));
    static_cast<void>(inventory);
    finished.store(true);
  });
  worker.detach();
  for (int poll = 0; poll < 300 && !finished.load(); ++poll) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!finished.load()) {
    // The worker is still spinning; leave without joining it.
    std::cerr << "FAIL: inspectMp4SubtitleTracksInMemory did not return "
                 "within 3 s on a 32-byte input\n";
    std::_Exit(EXIT_FAILURE);
  }
}

// P3. cueIndexAt's hint is documented as an accelerator ("any value is
// safe"), so the answer must not depend on it. With overlapping cues it does:
// a still-covering hint wins over the later-starting cue the search prefers.
// During sequential playback the short line is never shown; after a seek it
// is.
void cueLookupDependsOnHint() {
  const std::vector<subtitles::Cue> cues{
      {1'000'000'000, 6'000'000'000, "long"},
      {2'000'000'000, 3'000'000'000, "short"},
  };
  const auto fresh = subtitles::cueIndexAt(cues, 2'500'000'000, -1);
  const auto sequential = subtitles::cueIndexAt(cues, 2'500'000'000, 0);
  CHECK(fresh == sequential);
}

// P4. cueIndexAt returns a covering cue whenever one exists. The backward
// walk is capped at eight cues, so a long line under eight or more later
// short lines is not found once they have ended.
void cueLookupMissesCoveringCue() {
  std::vector<subtitles::Cue> cues{{0, 100'000'000'000, "sign"}};
  for (std::int64_t second = 1; second <= 8; ++second) {
    cues.push_back({second * 1'000'000'000, second * 1'000'000'000 + 500'000'000,
                    "line"});
  }
  CHECK(cues.front().covers(50'000'000'000));
  CHECK(subtitles::cueIndexAt(cues, 50'000'000'000, -1) == 0);
}

std::string tx3gSample(std::string_view text, std::size_t stylBoxes,
                       std::uint16_t recordsPerBox, std::uint16_t firstStart) {
  std::string sample;
  const auto u16 = [&](std::uint16_t value) {
    sample.push_back(static_cast<char>(value >> 8U));
    sample.push_back(static_cast<char>(value & 0xFFU));
  };
  u16(static_cast<std::uint16_t>(text.size()));
  sample.append(text);
  std::uint16_t start = firstStart;
  for (std::size_t box = 0; box < stylBoxes; ++box) {
    const std::uint32_t size = 8U + 2U + 12U * recordsPerBox;
    sample.push_back(static_cast<char>(size >> 24U));
    sample.push_back(static_cast<char>((size >> 16U) & 0xFFU));
    sample.push_back(static_cast<char>((size >> 8U) & 0xFFU));
    sample.push_back(static_cast<char>(size & 0xFFU));
    sample.append("styl");
    u16(recordsPerBox);
    for (std::uint16_t record = 0; record < recordsPerBox; ++record) {
      u16(start);
      u16(static_cast<std::uint16_t>(start + 1U));
      u16(1);                     // font id
      sample.push_back('\x01');   // bold
      sample.push_back('\x12');   // font size
      sample.append("\xFF\xFF\xFF\xFF", 4);
      start = static_cast<std::uint16_t>(start + 2U);
    }
  }
  return sample;
}

// P5. tx3g style spans are "UTF-8 byte offsets into `text`". They are
// computed against the raw sample text and not shifted when normalisation
// trims leading bytes, so they select the wrong characters.
void tx3gSpansIgnoreTrimmedPrefix() {
  // " Hello" with characters [1, 2) bold: the 'H'.
  subtitles::Tx3gSample sample;
  REQUIRE(subtitles::decodeTx3gSample(tx3gSample(" Hello", 1, 1, 1), &sample));
  REQUIRE(sample.text == "Hello" && sample.styles.size() == 1);
  const auto& span = sample.styles.front();
  CHECK(sample.text.substr(span.startByte, span.endByte - span.startByte) == "H");
}

// P6. "A sample carrying more style records than [64] keeps the first
// kMaximumStyleRecords and sets `malformed`" -- the cap is applied per styl
// box, not per sample.
void tx3gStyleCapIsPerBox() {
  std::string text(300, 'a');
  subtitles::Tx3gSample sample;
  REQUIRE(subtitles::decodeTx3gSample(tx3gSample(text, 2, 64, 0), &sample));
  CHECK(sample.styles.size() <= subtitles::kMaximumStyleRecords ||
        sample.malformed);
}

class MemoryReader final : public SeekableByteReader {
 public:
  explicit MemoryReader(Bytes bytes) : bytes_(std::move(bytes)) {}
  [[nodiscard]] std::uint64_t size() const noexcept override {
    return bytes_.size();
  }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (offset > bytes_.size() || destination.size() > bytes_.size() - offset) {
      return false;
    }
    std::memcpy(destination.data(), bytes_.data() + offset, destination.size());
    return true;
  }

 private:
  Bytes bytes_;
};

Bytes textSubtitleFile(std::uint64_t clusterTimestamp,
                       std::uint64_t blockDuration) {
  Bytes entry;
  append(entry, uintElement(0xD7, 1));         // TrackNumber
  append(entry, uintElement(0x73C5, 7));       // TrackUID
  append(entry, uintElement(0x83, 0x11));      // TrackType: subtitle
  append(entry, asciiElement(0x86, "S_TEXT/UTF8"));
  Bytes block{std::byte{0x81}, std::byte{0}, std::byte{0}, std::byte{0}};
  for (const char character : std::string_view("line")) {
    block.push_back(static_cast<std::byte>(character));
  }
  Bytes group;
  append(group, element(0xA1, block));
  append(group, uintElement(0x9B, blockDuration));
  Bytes cluster;
  append(cluster, uintElement(0xE7, clusterTimestamp));
  append(cluster, element(0xA0, group));
  Bytes segment;
  append(segment, element(0x1549A966, uintElement(0x2AD7B1, 1'000'000)));
  append(segment, element(0x1654AE6B, element(0xAE, entry)));
  append(segment, element(0x1F43B675, cluster));
  Bytes file = ebmlHeader();
  append(file, element(0x18538067, segment));
  return file;
}

// P7. A Matroska text cue's times are tick * TimestampScale in nanoseconds,
// nonnegative, with end after start. The multiply is unchecked int64
// (matroska_subtitles.cpp:180,188): a Cluster Timestamp of 10^13 at the
// default 1 ms scale is 10^19 ns, which wraps negative (and is signed
// overflow, undefined behaviour; the sanitizer build aborts here).
void matroskaSubtitleTimeOverflows() {
  {
    // Control: the same file with an ordinary timestamp loads one sane cue.
    MemoryReader reader(textSubtitleFile(1'000, 500));
    const auto load = matroska::loadMatroskaSubtitleTrack(
        reader, 1, subtitles::TextCodec::SubRip);
    REQUIRE(load.ok && load.cues.size() == 1);
    REQUIRE(load.cues.front().startNanoseconds == 1'000'000'000 &&
            load.cues.front().endNanoseconds == 1'500'000'000);
  }
  MemoryReader reader(textSubtitleFile(UINT64_C(10'000'000'000'000), 500));
  const auto load =
      matroska::loadMatroskaSubtitleTrack(reader, 1, subtitles::TextCodec::SubRip);
  for (const auto& cue : load.cues) {
    CHECK(cue.startNanoseconds >= 0 && cue.endNanoseconds > cue.startNanoseconds);
  }
  // Either refuse the cue or state it exactly; never a wrapped time.
  CHECK(load.cues.empty());
}

namespace router = playback_router;
namespace native = native_playback;

// Drives a fresh router to NativeActive and returns the run-state command
// the backend is executing.
native::SetRunState activate(router::PlaybackRouter& machine) {
  const auto prepare = machine.open(
      {{7}, router::Route::NativeEligibleLocal, 0.0, false}, {1});
  REQUIRE(prepare.action);
  const auto start = machine.onNativePrepared(
      {prepare.action->prepare.stamp, prepare.action->prepare.sourceKey,
       {120.0, true, true}, prepare.action->prepare.reservedGeneration},
      {2});
  REQUIRE(start.action);
  const auto run = machine.onNativeStarted(
      {start.action->start.stamp, start.action->start.preparedGeneration, 0},
      {3});
  REQUIRE(run.action && machine.snapshot().state == router::State::NativeActive);
  return run.action->runState;
}

// M7. An Ended the backend has published is never lost. The session stamps
// Ended with the run-state command it observed (serial S). If the host
// changes the rate before that fact is drained, the router moves to S + 1.
// The fix is on the session side: an Ended (or Failed) the owner has not
// taken yet is restamped with the newer command (native_media_session_test.mm,
// testUndrainedEndedTakesNewerRunStamp, is the case that fails without it).
// This case pins the router half of that protocol: the router keeps its
// exact-match rule, so the restamped Ended{S + 1} ends the route and the
// stale Ended{S} is still refused.
void routerDropsEndedAfterRateChange() {
  router::PlaybackRouter machine;
  const auto running = activate(machine);
  // The backend reaches end of stream while executing `running`...
  const native::Ended stale{running.stamp, running.generation, 120.0};
  // ...and the user nudges the speed before the main thread drains it.
  const auto rated = machine.setRate(1.5, {4});
  REQUIRE(rated.status == router::Status::Applied && rated.action &&
          rated.action->kind == router::ActionKind::NativeSetRunState);
  CHECK(machine.onNativeEnded(stale, {5}).status == router::Status::Ignored);
  const native::Ended restamped{rated.action->runState.stamp,
                                rated.action->runState.generation, 120.0};
  const auto delivered = machine.onNativeEnded(restamped, {6});
  CHECK(delivered.status == router::Status::Applied);
  CHECK(machine.snapshot().state == router::State::NativeEnded);
}

// M8. An open the router reports as Applied is eventually started. In
// NativeStopFailed it is queued; the owner now retires the session whose Stop
// failed and calls retireStoppingAfterSynchronousTeardown, which releases a
// failed Stop without a deadline and routes the queued open. The emergency
// surface-teardown exit, abandonNativeAfterSynchronousRetirement, still
// discards the queue (native_playback_owner_contract_test relies on that).
void routerSwallowsOpenAfterFailedStop() {
  router::PlaybackRouter machine;
  static_cast<void>(activate(machine));
  const auto stop = machine.stop({4});
  REQUIRE(stop.action && stop.action->kind == router::ActionKind::NativeStop);
  REQUIRE(machine.onNativeFailed(
              {stop.action->stop.stamp, native::FailureReason::Stop}, {5})
              .status == router::Status::Applied);
  REQUIRE(machine.snapshot().state == router::State::NativeStopFailed);
  const auto open = machine.open(
      {{8}, router::Route::NativeEligibleLocal, 0.0, false}, {6});
  REQUIRE(open.status == router::Status::Applied &&
          machine.snapshot().hasPendingOpen);
  // What the owner does after retiring the failed session.
  const auto released = machine.retireStoppingAfterSynchronousTeardown({7});
  CHECK(released.status == router::Status::Applied && released.action &&
        released.action->kind == router::ActionKind::NativePrepare &&
        released.action->prepare.sourceKey == native::SourceKey{8});
  CHECK(!machine.snapshot().hasPendingOpen &&
        machine.snapshot().state == router::State::NativePreparing);
}

// M9. A running clock snapshot is a valid AudioClockProof. valid() requires
// routeForRate(rate) == NativeVersion1 with no tolerance, but a running
// snapshot's rate is the measured slope of a segment whose host span is
// quantised to whole ticks, so at exactly 4.0x it can read 4.00000025 and
// the session dropped the position proof. The proof is built here exactly as
// publishRunningPositionForVideoLessGeneration builds it.
void runningClockRateFailsItsOwnProof() {
  FakeHostClock host;
  NativeMediaClock clock(host.seam(1'000'000'000));
  const native::PlaybackRateRatio fourTimes{4, 1};
  REQUIRE(clock.anchor(1, {0, 1}, fourTimes, false));
  REQUIRE(clock.runAtHostTicks(1, 1000, fourTimes));
  // 2048 media frames at 48 kHz played at 4x last 10'666'666.67 ns.
  const auto mediaEnd = mediaTimeSecondsAtFrame({0, 1}, 2048, 48000);
  REQUIRE(mediaEnd);
  const auto admission = clock.observeSegment(
      1, {1, 1000, 1000 + 10'666'666, 0.0, *mediaEnd,
          NativeMediaSegmentContinuity::Discontinuous});
  REQUIRE(nativeMediaSegmentAccepted(admission));
  host.ticks.store(5'001'000);
  const auto snapshot = clock.sample();
  REQUIRE(snapshot.valid && snapshot.running);
  const native::AudioClockProof proof{
      {native::AttemptId{1}, native::Serial{2}}, native::Generation{1},
      native::AudioClockAnchorId{snapshot.publicationSerial},
      snapshot.mediaSeconds, false, snapshot.requestedRate};
  CHECK(native::valid(proof));
}

using namespace wam::media::mpegts;

std::vector<std::byte> bytesOf(std::initializer_list<unsigned> values) {
  std::vector<std::byte> bytes;
  for (const auto value : values) bytes.push_back(static_cast<std::byte>(value));
  return bytes;
}

// P8. A NAL ends where the next start code's zero run begins. Annex B allows
// any number of trailing_zero_8bits before a start code; only one is trimmed
// (mpegts_packet.cpp:688), so a parameter set followed by `00 00 00 00 01`
// keeps a trailing zero and the strict RBSP check later refuses the stream.
void annexBKeepsTrailingZeros() {
  const auto unit = bytesOf({0x00, 0x00, 0x01, 0x67, 0xAA, 0x00, 0x00, 0x00,
                             0x00, 0x01, 0x68, 0xBB});
  AnnexBNal nal;
  REQUIRE(nextAnnexBNal(unit, 0, MediaCodec::H264, nal));
  CHECK(nal.size == 2);  // 67 AA
}

// P9. The key-frame verdict and the converted sample agree on which NALs an
// access unit holds. An empty NAL (`00 00 01` directly followed by another
// start code) stops the converter but not the scanner, so a unit reported as
// a key frame converts to a sample without its IDR slice.
void annexBZeroLengthNalDropsSlice() {
  const auto unit = bytesOf({0x00, 0x00, 0x01, 0x09, 0xF0, 0x00, 0x00, 0x01,
                             0x00, 0x00, 0x01, 0x65, 0x88, 0x80});
  const auto scan = scanAccessUnit(unit, MediaCodec::H264);
  const auto converted = annexBToAvccSize(unit, MediaCodec::H264);
  // AUD (4 + 2) plus IDR slice (4 + 3) when the slice is kept.
  CHECK(!scan.keyFrame || converted >= 13);
}

// P10. Every legal PES header is decoded. PES_header_data_length is an
// eight-bit field (0..255); values above 246 are refused as Malformed
// because the total header size is stored in a uint8.
void pesHeaderLengthAbove246Refused() {
  std::vector<std::byte> pes = bytesOf({0x00, 0x00, 0x01, 0xE0, 0x00, 0x00,
                                        0x80, 0x80, 250, 0x21, 0x00, 0x01,
                                        0x00, 0x01});
  pes.resize(9 + 250 + 4, std::byte{0xFF});  // stuffing, then payload
  PesHeader header;
  CHECK(decodePesHeader(pes, header) == PesStatus::Ok);
}

struct Case {
  const char* name;
  void (*run)();
};

constexpr Case kCases[] = {
    {"vorbis-lacing-reads-past-span", vorbisLacingReadsPastSpan},
    {"mp4-largesize-wrap-never-terminates", mp4LargesizeWrapNeverTerminates},
    {"cue-lookup-depends-on-hint", cueLookupDependsOnHint},
    {"cue-lookup-misses-covering-cue", cueLookupMissesCoveringCue},
    {"tx3g-spans-ignore-trimmed-prefix", tx3gSpansIgnoreTrimmedPrefix},
    {"tx3g-style-cap-is-per-box", tx3gStyleCapIsPerBox},
    {"matroska-subtitle-time-overflows", matroskaSubtitleTimeOverflows},
    {"router-drops-ended-after-rate-change", routerDropsEndedAfterRateChange},
    {"router-swallows-open-after-failed-stop", routerSwallowsOpenAfterFailedStop},
    {"running-clock-rate-fails-its-own-proof", runningClockRateFailsItsOwnProof},
    {"annexb-keeps-trailing-zeros", annexBKeepsTrailingZeros},
    {"annexb-zero-length-nal-drops-slice", annexBZeroLengthNalDropsSlice},
    {"pes-header-length-above-246-refused", pesHeaderLengthAbove246Refused},
};

}  // namespace

int main(int argc, char** argv) {
  REQUIRE(argc == 2);
  for (const auto& entry : kCases) {
    if (std::string_view(argv[1]) == entry.name) {
      entry.run();
      if (failures == 0) {
        std::cout << entry.name
                  << ": invariant holds -- the counterexample is fixed; move "
                     "it to the passing set and update docs/invariants.md\n";
      }
      return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }
  }
  fail("unknown counterexample case");
}
