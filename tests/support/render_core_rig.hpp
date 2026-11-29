#pragma once

// The render-core fixtures the example tests and the bug-property tests drive:
// a ring, a clock on an injected host clock and a core, activated at
// generation 1 and accepting, plus exact callback-input builders. Shared by
// native_audio_render_core_test.cpp and bug_properties_render_test.cpp.

#include "media/native_audio_render_core.hpp"

#include "fake_host_clock.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace {

using wam::media::MediaTime;
using wam::media::NativeAudioDeclaredSilence;
using wam::media::NativeAudioRenderCore;
using wam::media::NativeAudioRenderInput;
using wam::media::NativeMediaClock;
using wam::media::NativePcmRing;
using wam::media::addMediaTime;
using wam::media::mediaTimeFromTicks;

constexpr std::uint32_t kSampleRate = 48000;

struct Fixture {
  FakeHostClock host;
  // The 512 KiB PCM payload belongs on the heap, before callbacks run.
  std::unique_ptr<NativePcmRing> ringStorage =
      std::make_unique<NativePcmRing>(1);
  NativePcmRing &ring = *ringStorage;
  NativeMediaClock clock{host.seam(kSampleRate)};
  NativeAudioRenderCore core{ring, clock, kSampleRate};
  bool ready{false};

  explicit Fixture(MediaTime origin = {0, 1},
                   std::uint64_t streamFrameCursor = 0,
                   MediaTime pausedClockPosition = {0, 1}) {
    const auto initialPosition = addMediaTime(
        origin, *mediaTimeFromTicks(streamFrameCursor, kSampleRate));
    ready = initialPosition &&
            clock.anchor(1, *initialPosition, {}, false) &&
            core.activate(1, streamFrameCursor, origin,
                          pausedClockPosition, kSampleRate);
    core.setPaused(false);
    core.setAccepting(true);
  }
};

[[nodiscard]] NativeAudioRenderInput hostInput(
    std::uint64_t streamFrameStart, std::uint32_t frameCount,
    std::uint64_t firstHostTicks, std::uint64_t generation = 1) noexcept {
  NativeAudioRenderInput input;
  input.generation = generation;
  input.streamFrameStart = streamFrameStart;
  input.firstHostTicks = firstHostTicks;
  input.endHostTicks = firstHostTicks + frameCount;
  input.hostTickNumeratorPerFrame = 1;
  input.hostTickDenominator = 1;
  input.hostTickRemainderAtStart = 0;
  input.sampleRate = kSampleRate;
  input.frameCount = frameCount;
  input.timing = NativeAudioRenderInput::Timing::HostTicks;
  return input;
}

[[nodiscard]] NativeAudioRenderInput sampleInput(
    std::uint64_t streamFrameStart, std::uint32_t frameCount,
    std::uint64_t firstHostTicks, std::uint64_t endHostTicks,
    std::int64_t firstSampleTime, std::uint64_t generation = 1) noexcept {
  NativeAudioRenderInput input;
  input.generation = generation;
  input.streamFrameStart = streamFrameStart;
  input.firstHostTicks = firstHostTicks;
  input.endHostTicks = endHostTicks;
  input.hostTickNumeratorPerFrame =
      static_cast<__uint128_t>(endHostTicks - firstHostTicks);
  input.hostTickDenominator = frameCount;
  input.hostTickRemainderAtStart = 0;
  input.firstSampleTime = firstSampleTime;
  input.endSampleTime =
      firstSampleTime + static_cast<std::int64_t>(frameCount);
  input.sampleRate = kSampleRate;
  input.frameCount = frameCount;
  input.timing = NativeAudioRenderInput::Timing::SampleTime;
  return input;
}

[[nodiscard]] bool publishConstant(NativePcmRing &ring,
                                   std::uint64_t generation,
                                   std::size_t frameCount,
                                   float value) noexcept {
  std::array<float, NativePcmRing::kSamplesPerSlab> samples{};
  std::fill_n(samples.begin(), frameCount * NativePcmRing::kChannels,
              value);
  return ring.publish(
             generation,
             std::span<const float>(samples).first(
                 frameCount * NativePcmRing::kChannels),
             frameCount) == NativePcmRing::PublishResult::Published;
}

// Rate-parameterized fixture. The host clock runs at the stream rate so one
// host tick is exactly one stream frame, matching the fixed-rate Fixture.
struct RateFixture {
  FakeHostClock host;
  // The 512 KiB PCM payload belongs on the heap, before callbacks run.
  std::unique_ptr<NativePcmRing> ringStorage =
      std::make_unique<NativePcmRing>(1);
  NativePcmRing &ring = *ringStorage;
  NativeMediaClock clock;
  NativeAudioRenderCore core;
  std::uint32_t rate;
  bool ready{false};

  explicit RateFixture(std::uint32_t sampleRate,
                       NativeAudioDeclaredSilence declared = {})
      : clock(host.seam(sampleRate)),
        core(ring, clock, sampleRate),
        rate(sampleRate) {
    ready = clock.anchor(1, MediaTime{0, 1}, {}, false) &&
            core.activate(1, 0, MediaTime{0, 1}, MediaTime{0, 1}, sampleRate,
                          declared);
    core.setPaused(false);
    core.setAccepting(true);
  }
};

[[nodiscard]] NativeAudioRenderInput rateInput(
    std::uint64_t streamFrameStart, std::uint32_t frameCount,
    std::uint64_t firstHostTicks, std::uint32_t sampleRate) noexcept {
  NativeAudioRenderInput input = hostInput(streamFrameStart, frameCount,
                                           firstHostTicks);
  input.sampleRate = sampleRate;
  return input;
}

}  // namespace
