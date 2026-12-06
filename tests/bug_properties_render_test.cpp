// Property tests for fixed bugs in the native audio render core, driven
// through the shared fixtures in support/render_core_rig.hpp with an injected
// host clock and generated callback sequences. Ledger: docs/bug-properties.md
// (RC-xx).

#include "support/expect.hpp"
#include "support/property.hpp"
#include "support/render_core_rig.hpp"

#include <cmath>
#include <vector>

namespace {

using wam::media::NativeAudioRenderResult;
using wam::test::forAll;
using wam::test::Random;

constexpr std::uint32_t kRates[] = {8'000,  11'025, 16'000, 22'050, 24'000,
                                    32'000, 44'100, 48'000, 88'200, 96'000};

// Publishes up to `slabs` slabs of generated sizes; stops when the ring is
// full. Returns the frames published.
std::uint64_t feed(Random& random, NativePcmRing& ring, int slabs) {
  std::uint64_t published = 0;
  for (int slab = 0; slab < slabs; ++slab) {
    const auto frames = static_cast<std::size_t>(
        random.range(1, NativePcmRing::kFramesPerSlab));
    if (!publishConstant(ring, 1, frames, 0.25F)) {
      break;
    }
    published += frames;
  }
  return published;
}

struct Callback {
  NativeAudioRenderInput input;
  NativeAudioRenderResult result;
};

// RC-01 (B220, B151): the underrun path was missing the SampleTime continuity
// arm, and audio timing was not driven from the output cursor. Rule: over any
// sequence of callback sizes, producer feast and famine, and device sample
// times that sometimes jump or drop back to host timing, (a) a callback is
// reported continuous only if its host ticks, frame cursor and -- when sample
// timed -- device sample time all abut the previous committed callback, which
// must have used the same timing, whichever path (rendered or clock-advanced
// underrun) either took; and (b) once a segment has committed, every callback
// commits one -- rendered or clock-advanced, the clock never freezes -- and
// each ends exactly at the adapter's frame cursor over the rate.
void continuityAndPositionFollowTheCursor() {
  forAll("RC-01 continuity is one rule on every path; position is the cursor",
         0xC101, 400, [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.pick(kRates);
    RateFixture fixture(rate);
    if (!fixture.ready) {
      describe << "fixture did not activate at " << rate;
      return false;
    }
    describe << rate << " Hz:";
    std::uint64_t cursor = 0;      // adapter's input cursor
    std::uint64_t host = 0;        // one host tick per stream frame
    std::int64_t sampleTime = random.range(0, 1 << 20);
    bool feast = true;
    bool prevCommitted = false;
    bool everCommitted = false;
    bool prevSampleTimed = false;
    std::uint64_t prevEndHost = 0;
    std::uint64_t prevEndFrame = 0;
    std::int64_t prevEndSample = 0;
    std::vector<float> output;
    const int callbacks = static_cast<int>(random.range(10, 120));
    for (int index = 0; index < callbacks; ++index) {
      if (random.chance(1, 6)) {
        feast = !feast;
      }
      // A producer that runs just ahead of or behind the device, so both the
      // rendered path and the clock-advanced underrun path are taken often.
      if ((feast && random.chance(2, 3)) || index == 0) {
        static_cast<void>(publishConstant(
            fixture.ring, 1, static_cast<std::size_t>(random.range(1, 2048)),
            0.25F));
      }
      const auto frames = static_cast<std::uint32_t>(random.range(1, 1024));
      const bool sampleTimed = random.chance(3, 4);
      if (random.chance(1, 8)) {
        sampleTime += random.range(1, 5000);  // device discontinuity
      }
      NativeAudioRenderInput input = rateInput(cursor, frames, host, rate);
      if (sampleTimed) {
        input.timing = NativeAudioRenderInput::Timing::SampleTime;
        input.firstSampleTime = sampleTime;
        input.endSampleTime = sampleTime + frames;
      }
      fixture.host.ticks.store(host, std::memory_order_relaxed);
      output.assign(static_cast<std::size_t>(frames) * NativePcmRing::kChannels,
                    0.0F);
      const NativeAudioRenderResult result =
          fixture.core.render(input, std::span<float>(output));
      describe << " [" << frames << (sampleTimed ? "s" : "h")
               << (input.firstSampleTime == prevEndSample ? "" : "j") << " pcm "
               << result.pcmFrames << " adv " << result.advancedSilentFrames
               << (result.continuous ? " C" : "") << "]";
      const bool mayContinue =
          prevCommitted && prevEndHost == host && prevEndFrame == cursor &&
          (sampleTimed ? prevSampleTimed && prevEndSample == input.firstSampleTime
                       : !prevSampleTimed);
      if (result.failure != wam::media::NativeAudioRenderFailure::None) {
        describe << " failure " << static_cast<int>(result.failure);
        return false;
      }
      if (everCommitted && !result.committed) {
        describe << " <- a running generation stopped committing (clock froze)";
        return false;
      }
      everCommitted = everCommitted || result.committed;
      if (result.continuous && !mayContinue) {
        describe << " <- continuous without abutting the previous callback";
        return false;
      }
      cursor += result.pcmFrames + result.advancedSilentFrames;
      host += frames;
      sampleTime += frames;
      if (result.committed) {
        fixture.host.ticks.store(host, std::memory_order_relaxed);
        const double end = fixture.core.visibleClock().segmentEndMediaSeconds;
        const double want =
            static_cast<double>(cursor) / static_cast<double>(rate);
        if (std::fabs(end - want) > 1e-9 * std::max(1.0, want)) {
          describe << " <- clock segment ends at " << end << ", cursor says "
                   << want;
          return false;
        }
        prevEndFrame = cursor;
        prevEndHost = host;
        prevEndSample = input.endSampleTime;
        prevSampleTimed = sampleTimed;
      }
      prevCommitted = result.committed;
    }
    describe << " (" << fixture.core.stats().clockAdvancedUnderruns
             << " clock-advanced underruns)";
    return true;
  });
}

// RC-02 (B380): late-frame retirement could strip the ring to exactly the
// current callback's needs, guaranteeing the next underrun. Rule: at any
// stream rate, device quantum, starvation length and recovery size, a
// callback that retires late frames leaves at least the rate-scaled 40 ms
// refill floor (capped at one slab) buffered after it, and still renders its
// whole prefix.
void retirementKeepsTheRefillFloor() {
  forAll("RC-02 late-frame retirement keeps a 40 ms refill floor", 0xC201, 600,
         [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.pick(kRates);
    const auto quantum = static_cast<std::uint32_t>(random.range(64, 1024));
    RateFixture fixture(rate);
    std::vector<float> output(static_cast<std::size_t>(quantum) *
                              NativePcmRing::kChannels);
    const auto call = [&](std::uint64_t at) {
      fixture.host.ticks.store(at, std::memory_order_relaxed);
      return fixture.core.render(rateInput(at, quantum, at, rate),
                                 std::span<float>(output));
    };
    if (!fixture.ready || !publishConstant(fixture.ring, 1, quantum, 0.5F) ||
        !call(0).committed) {
      describe << "first segment did not commit";
      return false;
    }
    // Starve for a generated debt, past the resync threshold or not.
    std::uint64_t cursor = quantum;
    const auto starved = random.range(1, 3 * NativePcmRing::kFramesPerSlab / quantum + 2);
    for (std::int64_t index = 0; index < starved; ++index) {
      cursor += call(cursor).advancedSilentFrames;
    }
    const std::uint64_t floor = std::min<std::uint64_t>(
        static_cast<std::uint64_t>(rate) * 40U / 1000U,
        NativePcmRing::kFramesPerSlab);
    describe << rate << " Hz, quantum " << quantum << ", starved " << starved
             << " callbacks, floor " << floor << ":";
    // Recovery in generated bursts; every retiring callback is checked.
    for (int burst = 0; burst < 6; ++burst) {
      const std::uint64_t published = feed(
          random, fixture.ring, static_cast<int>(random.range(1, 16)));
      for (int index = 0; index < 4; ++index) {
        const std::uint64_t retiredBefore = fixture.core.stats().retiredLateFrames;
        const NativeAudioRenderResult result = call(cursor);
        const std::uint64_t retired =
            fixture.core.stats().retiredLateFrames - retiredBefore;
        describe << " [+" << published << " pcm " << result.pcmFrames
                 << " retired " << retired << " left "
                 << result.bufferedPcmFramesAfter << "]";
        if (retired != 0 &&
            (!result.bufferedPcmFramesKnown ||
             result.bufferedPcmFramesAfter < floor ||
             result.pcmFrames != quantum)) {
          return false;
        }
        cursor += result.pcmFrames + result.advancedSilentFrames;
      }
    }
    return true;
  });
}

// RC-03 (B259, B261): declared silence emitted no wake edge, and with audio
// shorter than video the clock froze at the audio end. Rule: for any declared
// lead-in, PCM span and trailing silence, and any callback sizes, every
// callback reports exactly the frames it spends in declared silence (the wake
// reason the output keys on) and advances through them; the clock's segments
// reach the declared presentation end exactly; and the terminal frame at that
// end is observed once a callback begins there.
void declaredSilenceAdvancesToTheEnd() {
  forAll("RC-03 declared silence wakes and carries the clock to the end",
         0xC301, 600, [](Random& random, std::ostream& describe) {
    const std::uint32_t rate = random.pick(kRates);
    const auto leadIn = static_cast<std::uint64_t>(
        random.chance(1, 3) ? 0 : random.range(1, rate));
    const auto pcm = static_cast<std::uint64_t>(
        random.range(1, 12 * NativePcmRing::kFramesPerSlab));
    const auto tail = static_cast<std::uint64_t>(
        random.chance(1, 4) ? 0 : random.range(1, 2 * rate));
    const std::uint64_t pcmEnd = leadIn + pcm;
    const std::uint64_t end = pcmEnd + tail;
    NativeAudioDeclaredSilence declared;
    declared.leadInFrames = leadIn;
    if (tail != 0) {
      declared.pcmEndFrame = pcmEnd;
      declared.presentationEndFrame = end;
    }
    RateFixture fixture(rate, declared);
    describe << rate << " Hz, lead-in " << leadIn << ", pcm " << pcm
             << ", tail " << tail << ":";
    if (!fixture.ready || !fixture.core.publishTerminalFrame(1, end)) {
      describe << " fixture refused";
      return false;
    }
    std::uint64_t remaining = pcm;
    while (remaining != 0) {
      const auto frames = std::min<std::uint64_t>(
          remaining, NativePcmRing::kFramesPerSlab);
      if (!publishConstant(fixture.ring, 1, frames, 0.5F)) {
        describe << " ring refused PCM";
        return false;
      }
      remaining -= frames;
    }
    std::uint64_t cursor = 0;
    std::uint64_t host = 0;
    std::vector<float> output;
    for (int index = 0; index < 4000 && cursor < end; ++index) {
      const auto frames = static_cast<std::uint32_t>(random.range(1, 1024));
      fixture.host.ticks.store(host, std::memory_order_relaxed);
      output.assign(static_cast<std::size_t>(frames) * NativePcmRing::kChannels,
                    0.0F);
      const NativeAudioRenderResult result = fixture.core.render(
          rateInput(cursor, frames, host, rate), std::span<float>(output));
      // Frames of [cursor, cursor + frames) inside declared silence.
      const auto overlap = [&](std::uint64_t from, std::uint64_t to) {
        const std::uint64_t first = std::max(from, cursor);
        const std::uint64_t last = std::min<std::uint64_t>(to, cursor + frames);
        return last > first ? last - first : 0;
      };
      const std::uint64_t want = overlap(0, leadIn) + overlap(pcmEnd, end);
      if (!result.committed || result.declaredSilenceFrames != want ||
          result.pcmFrames + result.advancedSilentFrames !=
              std::min<std::uint64_t>(frames, end - cursor)) {
        describe << " callback at " << cursor << " of " << frames
                 << ": committed " << result.committed << " pcm "
                 << result.pcmFrames << " advanced "
                 << result.advancedSilentFrames << " declared "
                 << result.declaredSilenceFrames << ", want declared " << want;
        return false;
      }
      cursor += result.pcmFrames + result.advancedSilentFrames;
      host += frames;
    }
    fixture.host.ticks.store(host, std::memory_order_relaxed);
    const double reached = fixture.core.visibleClock().segmentEndMediaSeconds;
    const double want = static_cast<double>(end) / static_cast<double>(rate);
    describe << " clock reaches " << reached << " of " << want;
    if (cursor != end || std::fabs(reached - want) > 1e-9 * std::max(1.0, want)) {
      return false;
    }
    output.assign(64 * NativePcmRing::kChannels, 0.0F);
    const NativeAudioRenderResult after = fixture.core.render(
        rateInput(cursor, 64, host, rate), std::span<float>(output));
    describe << "; then EOF " << after.endOfStream;
    return after.endOfStream && fixture.core.terminalObservation().observed();
  });
}


// One generated run of the render core under a stretch stage at a grid rate;
// shared by RC-04 (no read-ahead) and RC-05 (read-ahead).
bool stretchedRunIsExact(Random& random, std::ostream& describe,
                         bool readAhead) {
  const std::uint32_t rate = random.pick(kRates);
  std::uint32_t grid = 64;
  while (grid == 64) {  // unity bypasses the stretch stage
    grid = static_cast<std::uint32_t>(random.range(16, 256));
  }
  std::uint32_t denominator = 64;
  std::uint32_t numerator = grid;
  while (numerator % 2 == 0 && denominator % 2 == 0) {
    numerator /= 2;
    denominator /= 2;
  }
  describe << "rate " << rate << " Hz, speed " << numerator << '/'
           << denominator << ", blocks";
  RateFixture fixture(rate);
  FakeStretchStage stage;
  if (readAhead) {
    // The stage buffers input ahead of what it renders, as the real unit
    // does: ring consumption (the input cursor) runs ahead of the budget.
    stage.pullBias = random.range(1, 600);
    describe << " (read-ahead " << stage.pullBias << ")";
  }
  fixture.core.setAccepting(false);
  if (!fixture.ready || !fixture.core.attachStretchStage(stage.seam()) ||
      !fixture.core.setRate({numerator, denominator})) {
    describe << " (fixture refused)";
    return false;
  }
  fixture.core.setAccepting(true);
  std::uint64_t output = 0;
  std::uint64_t consumed = 0;
  const int blocks = static_cast<int>(random.range(20, 80));
  for (int block = 0; block < blocks; ++block) {
    while (fixture.ring.readableFrames(1).frames < 2 * 4096) {
      if (!publishConstant(fixture.ring, 1, 4096, 0.25F)) {
        break;
      }
    }
    // Up to 1024 output frames keeps a 4x budget within one slab pull.
    constexpr std::int64_t kDeviceBlocks[] = {1, 64, 512, 940, 941, 1024};
    const auto frames = static_cast<std::uint32_t>(
        random.chance(1, 3) ? random.pick(kDeviceBlocks)
                            : random.range(1, 1024));
    describe << ' ' << frames;
    std::vector<float> samples(frames * NativePcmRing::kChannels);
    fixture.host.ticks.store(output);
    stage.lastPull = 0;
    const NativeAudioRenderResult result = fixture.core.render(
        rateInput(consumed, frames, output, rate), samples);
    const std::uint64_t before = output * grid / 64U;
    output += frames;
    const std::uint64_t exact = output * grid / 64U;
    // A block whose carried budget is zero media frames (one output frame
    // at a slow rate) legitimately publishes nothing; the frames it covers
    // stay in the carry.
    if ((exact != before && !result.committed) ||
        result.silentFrames != 0 || stage.lastPull != result.pcmFrames) {
      describe << " -> not committed, silent or pull mismatch";
      return false;
    }
    consumed += result.pcmFrames;
    if ((readAhead ? consumed < exact : consumed != exact) ||
        stage.pulledFrames != consumed) {
      describe << " -> consumed " << consumed << ", exact " << exact;
      return false;
    }
    const auto end = wam::media::mediaTimeSecondsAtFrame(MediaTime{0, 1},
                                                         exact, rate);
    if (!end ||
        fixture.clock.sample().segmentEndMediaSeconds != *end) {
      describe << " -> clock end is not the exact frame " << exact;
      return false;
    }
  }
  return true;
}

// RC-04 (B152, e3ced2a): rate frame budgets were rounded per block, so a
// stream rate or block size off the assumed grid accumulated drift.
// Rule: for any stream rate, any rate on the 1/64 grid and any sequence of
// output block sizes, the media frames consumed after N blocks are exactly
// floor(totalOutputFrames * gridNumerator / 64) -- the carried remainder makes
// the cumulative error < 1 frame at every block, never growing -- and the
// stretch stage pulls exactly each block's budget.
void rateBudgetsCarryTheirRemainder() {
  forAll("RC-04 rate frame budgets track the exact rational total", 0xB4001,
         300, [](Random& random, std::ostream& describe) {
    return stretchedRunIsExact(random, describe, false);
  });
}

// RC-05 (B151, 5f1843e): native audio timing was not driven from the output
// media cursor. Rule: when the stretch stage reads input ahead of what it has
// rendered, the published clock still ends every block exactly at the output
// cursor floor(totalOutputFrames * gridNumerator / 64), while the input
// cursor the caller passes back is the ring consumption, ahead of it.
void positionIsTheOutputCursorUnderReadAhead() {
  forAll("RC-05 the clock follows the output cursor, not the input cursor",
         0xB4101, 300, [](Random& random, std::ostream& describe) {
    return stretchedRunIsExact(random, describe, true);
  });
}
}  // namespace

int main() {
  continuityAndPositionFollowTheCursor();
  retirementKeepsTheRefillFloor();
  declaredSilenceAdvancesToTheEnd();
  rateBudgetsCarryTheirRemainder();
  positionIsTheOutputCursorUnderReadAhead();
  if (failures != 0) {
    std::cerr << failures << " render-core bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "render-core bug properties hold\n";
  return EXIT_SUCCESS;
}
