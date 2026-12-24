// Property tests for fixed bugs in the native state machines (clock, ring,
// router, dispatcher), driven with injected time and fakes. Ledger:
// docs/bug-properties.md.

#include "media/native_media_clock.hpp"
#include "media/native_pcm_ring.hpp"
#include "media/native_seek_progress.hpp"

#include "support/fake_host_clock.hpp"
#include "support/property.hpp"
#include "support/router_environment.hpp"

#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace {

using namespace wam::media;
using wam::test::Random;
using wam::test::forAll;
using Rate = NativeMediaClock::PlaybackRate;

Rate gridRate(Random& random) {
  // Any rate on the 1/64 admission grid from 0.25x to 4x.
  return native_playback::nativeRateRatio(
      static_cast<double>(random.range(16, 256)) / 64.0);
}

// S-01 (f100d26, e3ced2a #15, 9afa2fb): the clock was audio-only, glitched on
// a rate change, and stood still where it should have advanced. Rule: under
// any sequence of pause, run at a new rate, future-tick resume and seek, with
// host time only moving forward, the clock reads exactly the position a
// rational model integrates -- it never jumps at a rate change or a pause and
// never runs backwards within a generation.
void clockIntegratesAnyTransportSequence() {
  forAll("S-01 the clock integrates any pause/run/rate/seek sequence", 0x5101,
         1500, [](Random& random, std::ostream& describe) {
    FakeHostClock host;
    constexpr std::uint64_t kTicksPerSecond[] = {1'000, 44'100, 1'000'000,
                                                 24'000'000, 1'000'000'000};
    const std::uint64_t tps = random.pick(kTicksPerSecond);
    NativeMediaClock clock(host.seam(tps));
    std::uint64_t now = static_cast<std::uint64_t>(random.range(0, 1 << 20));
    host.ticks.store(now);
    std::uint64_t generation = 1;
    // Model: position as an exact rational in seconds over (64 * tps).
    __int128 position = static_cast<__int128>(random.range(0, 7200)) * 64 *
                        static_cast<__int128>(tps);
    Rate rate = gridRate(random);
    bool running = random.chance(1, 2);
    std::uint64_t holdUntil = 0;  // a future-tick resume holds until here
    const auto seconds = [&](__int128 value) {
      return static_cast<double>(value) / (64.0 * static_cast<double>(tps));
    };
    if (!clock.anchor(generation,
                      *mediaTimeFromTicks(position / (64 * static_cast<__int128>(tps)), 1),
                      rate, running)) {
      return false;
    }
    describe << tps << " ticks/s:";
    double last = seconds(position);
    for (int step = 0; step < 40; ++step) {
      const auto advance =
          static_cast<std::uint64_t>(random.range(0, static_cast<std::int64_t>(tps) * 3));
      // Integrate the model over [now, now + advance].
      const std::uint64_t then = now + advance;
      if (running) {
        const std::uint64_t from = std::max(now, holdUntil);
        if (then > from) {
          position += static_cast<__int128>(then - from) * rate.gridNumerator();
        }
      }
      now = then;
      host.ticks.store(now);
      const double read = clock.sample().mediaSeconds;
      const double want = seconds(position);
      if (std::fabs(read - want) > 1e-9 * std::max(1.0, want) ||
          read < last - 1e-9) {
        describe << " step " << step << " reads " << read << ", model " << want
                 << ", previous " << last;
        return false;
      }
      last = read;
      switch (random.range(0, 4)) {
        case 0:
          if (!clock.pause(generation)) return false;
          describe << " pause";
          running = false;
          break;
        case 1:
          rate = gridRate(random);
          if (!clock.run(generation, rate)) return false;
          describe << " run*" << rate.numerator << '/' << rate.denominator;
          running = true;
          holdUntil = 0;
          break;
        case 2:
          if (!running) {
            rate = gridRate(random);
            holdUntil = now + static_cast<std::uint64_t>(
                                  random.range(0, static_cast<std::int64_t>(tps)));
            if (!clock.runAtHostTicks(generation, holdUntil, rate)) return false;
            describe << " resume@+" << holdUntil - now;
            running = true;
          }
          break;
        case 3: {
          const std::int64_t target = random.range(0, 7200);
          if (!clock.seek(generation, generation + 1,
                          *mediaTimeFromTicks(target, 1))) {
            return false;
          }
          ++generation;
          describe << " seek " << target;
          position = static_cast<__int128>(target) * 64 *
                     static_cast<__int128>(tps);
          last = 0.0;
          // A seek keeps the transport's run state but restarts the anchor.
          const NativeMediaClockSnapshot after = clock.sample();
          running = after.running;
          holdUntil = 0;
          break;
        }
        default:
          break;
      }
    }
    return true;
  });
}

// S-02 (9afa2fb, 9d07ceb): interval admission demanded a bit-exact slope and
// rejected CoreAudio's quantized timestamps, which ran playback at 0.6x; and
// the published clock_rate was the measured slope, not the transport rate.
// Rule: audio intervals that follow the requested rate to within timestamp
// quantization are all admitted, the clock tracks them, and the requested
// rate it reports is exactly the transport rate whatever the slope.
void quantizedAudioIntervalsAreAdmitted() {
  forAll("S-02 quantized audio intervals are admitted at the requested rate",
         0x5201, 1500, [](Random& random, std::ostream& describe) {
    FakeHostClock host;
    constexpr std::uint64_t tps = 1'000'000'000;
    NativeMediaClock clock(host.seam(tps));
    const Rate rate = gridRate(random);
    const double speed = rate.toDouble();
    constexpr double kSampleRates[] = {44'100.0, 48'000.0, 96'000.0};
    const double sampleRate = random.pick(kSampleRates);
    const auto quantum = static_cast<std::uint64_t>(
        random.pick((const int[]){256, 471, 512, 1024}));
    describe << "rate " << speed << ", " << quantum << " frames at "
             << sampleRate << " Hz";
    host.ticks.store(0);
    if (!clock.anchor(1, MediaTime{0, 1}, rate, true)) {
      return false;
    }
    std::uint64_t frames = 0;
    std::uint64_t hostStart = 0;
    for (std::uint64_t serial = 1; serial <= 60; ++serial) {
      // Device time: the ideal instant, truncated to a tick and jittered by a
      // few nanoseconds as a HAL timestamp is.
      const auto ideal = [&](std::uint64_t at) {
        return static_cast<std::uint64_t>(static_cast<double>(at) /
                                          sampleRate * 1e9);
      };
      const std::uint64_t hostEnd =
          ideal(frames + quantum) +
          static_cast<std::uint64_t>(random.range(0, 3));
      const double mediaStart = static_cast<double>(frames) / sampleRate * speed;
      const double mediaEnd =
          static_cast<double>(frames + quantum) / sampleRate * speed;
      host.ticks.store(hostStart == 0 ? 0 : hostStart - (hostEnd - hostStart) / 2);
      const NativeMediaSegmentAdmission admission = clock.observeSegment(
          1, {serial, hostStart, hostEnd, mediaStart, mediaEnd,
              serial == 1 ? NativeMediaSegmentContinuity::Discontinuous
                          : NativeMediaSegmentContinuity::Continuous});
      if (!nativeMediaSegmentAccepted(admission)) {
        describe << "; interval " << serial << " refused ("
                 << static_cast<int>(admission) << ")";
        return false;
      }
      host.ticks.store(hostStart + (hostEnd - hostStart) / 2);
      const NativeMediaClockSnapshot sample = clock.sample();
      const double want = (mediaStart + mediaEnd) / 2;
      if (sample.requestedRate != speed ||
          std::fabs(sample.mediaSeconds - want) > 1e-4) {
        describe << "; interval " << serial << " reads " << sample.mediaSeconds
                 << " for " << want << ", requested rate "
                 << sample.requestedRate;
        return false;
      }
      frames += quantum;
      hostStart = hostEnd;
    }
    return true;
  });
}

// S-03 (b271c5c): the PCM ring had four slabs, so at 4x one 1024-frame device
// callback consumed the whole occupancy the producer could guarantee. Rule:
// however the producer cuts its PCM into slabs of at least the stated minimum,
// a ring it has filled feeds at least four 1024-frame device periods at 4x
// (4096 media frames each) without an underrun, and hands the frames back in
// the order they were published.
void aFullRingFeedsFourPeriodsAtFourTimesSpeed() {
  forAll("S-03 a full PCM ring holds four device periods at 4x", 0x5301, 300,
         [](Random& random, std::ostream& describe) {
    auto ring = std::make_unique<NativePcmRing>(1);
    std::vector<float> slab(NativePcmRing::kSamplesPerSlab);
    float next = 1.0F;
    describe << "slabs";
    for (;;) {
      const auto frames = static_cast<std::size_t>(
          random.chance(1, 2)
              ? NativePcmRing::kMinimumFramesPerPublishedSlab
              : random.range(NativePcmRing::kMinimumFramesPerPublishedSlab,
                             NativePcmRing::kFramesPerSlab));
      for (std::size_t i = 0; i < frames * 2; ++i) {
        slab[i] = next + static_cast<float>(i);
      }
      const auto result = ring->publish(
          1, std::span<const float>(slab.data(), frames * 2), frames);
      if (result != NativePcmRing::PublishResult::Published) {
        if (result != NativePcmRing::PublishResult::Full) {
          return false;
        }
        break;
      }
      describe << ' ' << frames;
      next += static_cast<float>(frames * 2);
    }
    std::vector<float> out(4096 * 2);
    float want = 1.0F;
    for (int period = 0; period < 4; ++period) {
      const auto consumed = ring->consume(1, out);
      if (consumed.underrun || consumed.pcmFrames != 4096) {
        describe << "; period " << period << " got " << consumed.pcmFrames
                 << " frames";
        return false;
      }
      for (const float sample : out) {
        if (sample != want) {
          describe << "; period " << period << " is out of order";
          return false;
        }
        want += 1.0F;
      }
    }
    return true;
  });
}

// S-04 (9afa2fb, f1d9f0b #27, 6f9eeb3): unsupported media ended in a protocol
// failure, a retire deadlock and a CPU spin instead of the fallback; and a
// native phase that never answered could only be expired by faking a
// million-tick timeout. Rule: whatever goes wrong on the native side of an
// open -- Unsupported, a failure, or silence the host expires, at prepare or
// at start -- and whatever the user does meanwhile (another open, pause,
// rate, stop), a backend that then answers faithfully brings the router to
// rest in a bounded number of commands, playing the file last opened (natively
// or through the fallback) or idle if the last word was stop.
void anyNativeMisfortuneEndsInPlaybackOrIdle() {
  using wam::test::Misfortune;
  namespace router = wam::media::playback_router;
  forAll("S-04 any native misfortune ends in playback or idle", 0x5401, 3000,
         [](Random& random, std::ostream& describe) {
    router::PlaybackRouter machine;
    wam::test::RouterEnvironment backend(machine);
    std::uint64_t wantSource = 0;  // 0: stopped
    bool nativeHealthy = true;
    const int steps = static_cast<int>(random.range(1, 14));
    for (int step = 0; step < steps; ++step) {
      const auto choice = random.range(0, 9);
      if (choice <= 2 || step == 0) {
        wantSource = static_cast<std::uint64_t>(random.range(1, 5));
        const bool eligible = random.chance(3, 4);
        describe << " open" << wantSource << (eligible ? "n" : "f");
        backend.take(machine.open(
            {{wantSource},
             eligible ? router::Route::NativeEligibleLocal
                      : router::Route::FallbackOnly,
             0.0, random.chance(1, 2)},
            backend.tick()));
      } else if (choice == 3) {
        describe << " stop";
        wantSource = 0;
        backend.take(machine.stop(backend.tick()));
      } else if (choice == 4) {
        backend.take(machine.setPaused(random.chance(1, 2), backend.tick()));
      } else if (choice == 5) {
        backend.take(machine.setRate(random.chance(1, 2) ? 2.0 : 0.5,
                                     backend.tick()));
      } else if (!backend.idle()) {
        constexpr Misfortune kKinds[] = {
            Misfortune::None, Misfortune::None, Misfortune::Unsupported,
            Misfortune::Failed, Misfortune::Silent};
        const Misfortune misfortune = random.pick(kKinds);
        describe << " answer" << static_cast<int>(misfortune);
        nativeHealthy = nativeHealthy && misfortune == Misfortune::None;
        backend.answer(misfortune);
      }
    }
    if (!backend.settle()) {
      describe << "; still issuing commands after 64 answers";
      return false;
    }
    const router::Snapshot rest = machine.snapshot();
    describe << "; rests in state " << static_cast<int>(rest.state)
             << " on source " << rest.sourceKey.value;
    if (rest.hasPendingOpen) {
      return false;
    }
    if (wantSource == 0) {
      return rest.state == router::State::Idle;
    }
    return (rest.state == router::State::NativeActive ||
            rest.state == router::State::FallbackActive) &&
           rest.sourceKey.value == wantSource;
  });
}

// R-01 (B106): the owner faked phase expiry by adding an unreachable
// 1,000,000-tick budget to its tick counter. Rule: from every state the
// router can reach, under any TimeoutPolicy (none, tiny, huge, the maximum),
// expirePhase ends a bounded preparing, starting or seeking phase at once by
// stopping native; a parked stop stays parked and is applied; and in every
// other state it is ignored and changes nothing.
void expirePhaseEndsEveryBoundedPhase() {
  using wam::test::Misfortune;
  namespace router = wam::media::playback_router;
  forAll("R-01 expirePhase ends any bounded phase without tick arithmetic",
         0x6101, 3000, [](Random& random, std::ostream& describe) {
    constexpr std::uint64_t kBudgets[] = {
        0, 1, 3, 1'000'000, std::numeric_limits<std::uint64_t>::max() / 2,
        std::numeric_limits<std::uint64_t>::max()};
    const router::TimeoutPolicy policy{random.pick(kBudgets),
                                       random.pick(kBudgets),
                                       random.pick(kBudgets),
                                       random.pick(kBudgets)};
    router::PlaybackRouter machine(policy);
    wam::test::RouterEnvironment backend(machine);
    std::uint64_t request = 1;
    const int steps = static_cast<int>(random.range(0, 12));
    describe << "budgets " << policy.prepareTicks << "/" << policy.startTicks
             << "/" << policy.seekTicks << "/" << policy.stopTicks << ":";
    for (int step = 0; step < steps; ++step) {
      const auto choice = random.range(0, 9);
      if (choice <= 1) {
        describe << " open";
        backend.take(machine.open(
            {{static_cast<std::uint64_t>(random.range(1, 3))},
             random.chance(4, 5) ? router::Route::NativeEligibleLocal
                                 : router::Route::FallbackOnly,
             0.0, random.chance(1, 2)},
            backend.tick()));
      } else if (choice == 2) {
        describe << " stop";
        backend.take(machine.stop(backend.tick()));
      } else if (choice == 3) {
        describe << " seek";
        ++request;
        backend.take(machine.commitSeek(
            {wam::media::native_playback::GestureId{request},
             wam::media::native_playback::RequestId{request},
             MediaTime{random.range(0, 100), 1}, 0},
            backend.tick()));
      } else if (!backend.idle()) {
        constexpr Misfortune kKinds[] = {Misfortune::None, Misfortune::None,
                                         Misfortune::Unsupported,
                                         Misfortune::Failed};
        const Misfortune misfortune = random.pick(kKinds);
        describe << " answer" << static_cast<int>(misfortune);
        backend.answer(misfortune);
      }
    }
    const router::Snapshot before = machine.snapshot();
    const router::Transition expired = machine.expirePhase(backend.tick());
    const router::Snapshot after = machine.snapshot();
    describe << "; state " << static_cast<int>(before.state) << " -> "
             << static_cast<int>(after.state) << " status "
             << static_cast<int>(expired.status);
    const bool unchanged = after.state == before.state &&
                           after.sourceKey == before.sourceKey &&
                           after.serial == before.serial &&
                           after.generation == before.generation &&
                           after.hasPendingOpen == before.hasPendingOpen;
    switch (before.state) {
      case router::State::NativePreparing:
      case router::State::NativeStarting:
      case router::State::NativeSeeking:
        return expired.status == router::Status::Applied &&
               after.state == router::State::NativeStopping &&
               expired.action &&
               expired.action->kind == router::ActionKind::NativeStop;
      case router::State::NativeStopping:
        return expired.status == router::Status::Applied && unchanged;
      default:
        return expired.status == router::Status::Ignored && unchanged;
    }
  });
}


// S-05 (B391, 9afa2fb): interval admission required bit-exact slope equality
// and rejected CoreAudio's quantized timestamps (0.6x slow motion). S-02
// publishes each interval as the host reaches it, so the clock never has to
// coalesce and a zero displacement tolerance survives it. Rule: when the
// producer runs ahead of the host (a stretch stage's group delay, many
// callbacks), every interval whose slope differs from the nominal rate only
// by tick truncation, a few ticks of timestamp jitter and the carried
// one-frame media budget is admitted, and the clock over the admitted span
// reads the nominal position to within the 100 us boundary bound.
void runAheadQuantizedIntervalsCoalesce() {
  forAll("S-05 run-ahead quantized intervals coalesce at the nominal rate",
         0xB4501, 1500, [](Random& random, std::ostream& describe) {
    FakeHostClock host;
    constexpr std::uint64_t kTicksPerSecond[] = {24'000'000, 1'000'000'000};
    const std::uint64_t tps = random.pick(kTicksPerSecond);
    NativeMediaClock clock(host.seam(tps));
    const std::uint64_t grid =
        static_cast<std::uint64_t>(random.range(16, 256));
    const Rate rate = native_playback::nativeRateRatio(
        static_cast<double>(grid) / 64.0);
    constexpr std::uint32_t kSampleRates[] = {44'100, 48'000, 96'000};
    const std::uint32_t sampleRate = random.pick(kSampleRates);
    constexpr std::int64_t kQuanta[] = {256, 471, 512, 940, 1024};
    const auto quantum = static_cast<std::uint64_t>(random.pick(kQuanta));
    const auto lead = static_cast<std::uint64_t>(random.range(2, 24));
    const std::uint64_t jitter = tps / 300'000'000U + 1U;  // ~3 ns, >= 1 tick
    describe << grid << "/64x, " << quantum << " frames at " << sampleRate
             << " Hz, " << tps << " ticks/s, " << lead << " callbacks ahead";
    host.ticks.store(0);
    if (!clock.anchor(1, MediaTime{0, 1}, rate, true)) {
      return false;
    }
    const auto hostAt = [&](std::uint64_t outputFrames) {
      return static_cast<std::uint64_t>(
          static_cast<__uint128_t>(outputFrames) * tps / sampleRate);
    };
    const auto mediaAt = [&](std::uint64_t outputFrames) {
      return *mediaTimeSecondsAtFrame(MediaTime{0, 1},
                                      outputFrames * grid / 64U, sampleRate);
    };
    std::uint64_t hostStart = 0;
    const int intervals = 60;
    for (int serial = 1; serial <= intervals; ++serial) {
      const std::uint64_t first = (serial - 1) * quantum;
      const std::uint64_t end = first + quantum;
      const std::uint64_t hostEnd =
          hostAt(end) + static_cast<std::uint64_t>(random.range(
                            0, static_cast<std::int64_t>(jitter)));
      const std::uint64_t leadTicks = hostAt(lead * quantum);
      host.ticks.store(hostStart > leadTicks ? hostStart - leadTicks : 0);
      const NativeMediaSegmentAdmission admission = clock.observeSegment(
          1, {static_cast<std::uint64_t>(serial), hostStart, hostEnd,
              mediaAt(first), mediaAt(end),
              serial == 1 ? NativeMediaSegmentContinuity::Discontinuous
                          : NativeMediaSegmentContinuity::Continuous});
      if (!nativeMediaSegmentAccepted(admission)) {
        describe << "; interval " << serial << " refused ("
                 << static_cast<int>(admission) << ")";
        return false;
      }
      hostStart = hostEnd;
    }
    // Read the admitted span back at increasing instants from where the host
    // stood at the last admission (the clock is never read in the past).
    std::uint64_t at = intervals > static_cast<int>(lead)
                           ? (intervals - lead) * quantum
                           : 0;
    for (int probe = 0; probe < 20; ++probe) {
      at += static_cast<std::uint64_t>(
          random.range(0, static_cast<std::int64_t>(quantum * lead / 20)));
      host.ticks.store(hostAt(at));
      const double want = static_cast<double>(at) * static_cast<double>(grid) /
                          64.0 / sampleRate;
      const double got = clock.sample().mediaSeconds;
      if (std::fabs(got - want) > 1e-4) {
        describe << "; at output frame " << at << " reads " << got << " for "
                 << want;
        return false;
      }
    }
    return true;
  });
}


// S-06 (B109, f1d9f0b): host-tick evaluation re-derived the rate's 64ths
// from a double. Rule: anchored at any exact origin on any timescale and
// running at any rate on the 1/64 grid, the clock reads, at any host tick
// span, the correctly rounded binary64 of the exact rational
// origin + ticks * gridNumerator / (64 * ticksPerSecond) -- bit for bit,
// with no residual from evaluating through a double rate.
void hostTickEvaluationIsExactOnTheGrid() {
  forAll("S-06 host-tick evaluation is the exact rational for grid rates",
         0xB4601, 3000, [](Random& random, std::ostream& describe) {
    FakeHostClock host;
    // 64 * ticksPerSecond must fit the frame-rate oracle's uint32.
    const std::uint64_t tps =
        random.chance(1, 2) ? 24'000'000
                            : static_cast<std::uint64_t>(
                                  random.range(1'000, 67'108'863));
    NativeMediaClock clock(host.seam(tps));
    const auto grid = static_cast<std::uint64_t>(random.range(16, 256));
    const Rate rate = native_playback::nativeRateRatio(
        static_cast<double>(grid) / 64.0);
    constexpr std::int32_t kTimescales[] = {1,     600,   1000,  1001,
                                            24000, 30000, 44100, 48000,
                                            90000, 1'000'000};
    const MediaTime origin{random.range(0, 10'000'000),
                           random.pick(kTimescales)};
    const auto start = static_cast<std::uint64_t>(random.range(0, 1LL << 40));
    describe << grid << "/64x from " << origin.value << '/' << origin.timescale
             << " at " << tps << " ticks/s, host " << start;
    host.ticks.store(start);
    if (!clock.anchor(1, origin, rate, true)) {
      describe << " (anchor refused)";
      return false;
    }
    for (int probe = 0; probe < 8; ++probe) {
      // Spans from one tick to about ten hours.
      const auto span = static_cast<std::uint64_t>(random.range(
          1, static_cast<std::int64_t>(tps) * 36'000));
      host.ticks.store(start + span);
      const auto want = mediaTimeSecondsAtFrame(
          origin, span * grid, static_cast<std::uint32_t>(64U * tps));
      const double got = clock.sample().mediaSeconds;
      if (!want || got != *want) {
        describe << "; after " << span << " ticks reads " << got << " for "
                 << (want ? *want : -1.0);
        return false;
      }
    }
    return true;
  });
}


// W-01 (B395, 9afa2fb): a seek whose settle never produced its proofs parked
// the route forever (no watchdog bounded NativeSeeking). Rule: for any
// pattern of decode progress during a seek that the backend never commits,
// polling the seek deadline every pollMilliseconds expires it exactly
// inactivity/poll polls after the last progress -- never earlier, and the
// elapsed seek duration never extends it -- and expiring the router phase
// then retires the seek, so the route comes to rest in compatibility
// playback of the same source.
//
// Scope: the pure deadline and the router; the owner's dispatch_after
// polling loop (native_playback_owner.mm) that joins them is not driven.
void stalledSeekSettleTerminates() {
  namespace router = wam::media::playback_router;
  constexpr unsigned kIdlePolls = SeekProgressDeadline::inactivityMilliseconds /
                                  SeekProgressDeadline::pollMilliseconds;
  static_assert(kIdlePolls * SeekProgressDeadline::pollMilliseconds ==
                SeekProgressDeadline::inactivityMilliseconds);
  forAll("W-01 a stalled seek settle expires and retires", 0xB4701, 1000,
         [](Random& random, std::ostream& describe) {
    router::PlaybackRouter machine;
    wam::test::RouterEnvironment backend(machine);
    const auto source = static_cast<std::uint64_t>(random.range(1, 9));
    backend.take(machine.open(
        {{source}, router::Route::NativeEligibleLocal, 0.0, false},
        backend.tick()));
    if (!backend.settle()) {
      return false;
    }
    backend.take(machine.commitSeek(
        {native_playback::GestureId{1}, native_playback::RequestId{1},
         MediaTime{random.range(0, 100), 1}, 0},
        backend.tick()));
    if (machine.snapshot().state != router::State::NativeSeeking) {
      describe << "seek did not reach NativeSeeking";
      return false;
    }
    SeekProgressDeadline deadline;
    std::uint64_t frames = 0;
    unsigned idle = 0;
    std::uint64_t polls = 0;
    const auto bursts = random.range(0, 30);
    describe << bursts << " progress bursts:";
    for (std::int64_t burst = 0;; ++burst) {
      // Progress for a while, then (on the last burst) stall for good.
      const bool progressing = burst < bursts && random.chance(1, 2);
      const unsigned gap = burst < bursts ? static_cast<unsigned>(random.range(
                                                0, kIdlePolls + 3))
                                          : 4 * kIdlePolls;
      describe << ' ' << (progressing ? '+' : '.') << gap;
      bool expired = false;
      for (unsigned poll = 0; poll < gap && !expired; ++poll) {
        if (progressing && poll % 2 == 0) {
          frames += static_cast<std::uint64_t>(random.range(1, 4));
          idle = 0;
        } else {
          ++idle;
        }
        ++polls;
        expired = deadline.expired(frames);
        if (expired != (idle >= kIdlePolls)) {
          describe << " -> poll " << polls << " expired " << expired
                   << " after " << idle << " idle polls";
          return false;
        }
      }
      if (expired) {
        break;
      }
      if (burst >= bursts) {
        describe << " -> never expired";
        return false;
      }
    }
    const router::Transition retired = machine.expirePhase(backend.tick());
    if (retired.status != router::Status::Applied || !retired.action ||
        retired.action->kind != router::ActionKind::NativeStop) {
      describe << " -> expirePhase did not retire the seek";
      return false;
    }
    backend.take(retired);
    if (!backend.settle()) {
      return false;
    }
    const router::Snapshot rest = machine.snapshot();
    describe << "; rests in " << static_cast<int>(rest.state);
    return rest.state == router::State::FallbackActive &&
           rest.sourceKey.value == source;
  });
}

}  // namespace

int main() {
  expirePhaseEndsEveryBoundedPhase();
  anyNativeMisfortuneEndsInPlaybackOrIdle();
  aFullRingFeedsFourPeriodsAtFourTimesSpeed();
  clockIntegratesAnyTransportSequence();
  quantizedAudioIntervalsAreAdmitted();
  runAheadQuantizedIntervalsCoalesce();
  hostTickEvaluationIsExactOnTheGrid();
  stalledSeekSettleTerminates();
  if (failures != 0) {
    std::cerr << failures << " state-machine bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "state-machine bug properties hold\n";
  return EXIT_SUCCESS;
}
