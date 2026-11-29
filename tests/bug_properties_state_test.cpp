// Property tests for fixed bugs in the native state machines (clock, ring,
// router, dispatcher), driven with injected time and fakes. Ledger:
// docs/bug-properties.md.

#include "media/native_media_clock.hpp"
#include "media/native_pcm_ring.hpp"

#include "support/fake_host_clock.hpp"
#include "support/property.hpp"
#include "support/router_environment.hpp"

#include <cmath>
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

}  // namespace

int main() {
  anyNativeMisfortuneEndsInPlaybackOrIdle();
  aFullRingFeedsFourPeriodsAtFourTimesSpeed();
  clockIntegratesAnyTransportSequence();
  quantizedAudioIntervalsAreAdmitted();
  if (failures != 0) {
    std::cerr << failures << " state-machine bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "state-machine bug properties hold\n";
  return EXIT_SUCCESS;
}
