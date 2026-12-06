#pragma once

// The render-core fixtures the example tests and the bug-property tests drive:
// a ring, a clock on an injected host clock and a core, activated at
// generation 1 and accepting, exact callback-input builders, and a fake
// stretch stage (AUNewTimePitch's pull contract). Shared by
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
using wam::media::NativeAudioStretchPull;
using wam::media::NativeAudioStretchStage;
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

// Stands in for AUNewTimePitch with the one property the render core actually
// depends on: it pulls exactly outputFrames * p / q media frames per render.
// That is not an idealisation -- the real unit was measured doing precisely
// this, with zero cumulative error, at every rate on the admission grid whose
// denominator divides the output block.
struct FakeStretchStage {
  std::uint32_t numerator{1};
  std::uint32_t denominator{1};
  std::uint32_t latencyOutputFrames{0};
  std::uint64_t renders{0};
  std::uint64_t pulledFrames{0};
  std::uint64_t lastPull{0};
  std::uint64_t rateChanges{0};
  bool preservePitch{true};
  std::uint64_t pitchChanges{0};
  bool rejectSetRate{false};
  bool modelLatency{false};
  bool failRender{false};
  std::uint64_t resets{0};
  bool chunked{false};
  bool checkPcm{false};
  bool receivedSilence{false};
  std::uint64_t budgetTotal{0};
  // Deliberate contract violations, for the defensive paths.
  std::int64_t pullBias{0};
  NativeAudioStretchPull pull{nullptr};
  void *pullContext{nullptr};
  std::array<float, NativePcmRing::kSamplesPerSlab> scratch{};

  [[nodiscard]] NativeAudioStretchStage seam() noexcept {
    NativeAudioStretchStage stage;
    stage.context = this;
    stage.configure = [](void *context, NativeAudioStretchPull pull,
                         void *pullContext) noexcept {
      auto &self = *static_cast<FakeStretchStage *>(context);
      self.pull = pull;
      self.pullContext = pullContext;
      return true;
    };
    stage.setRate = [](void *context, std::uint32_t numerator,
                       std::uint32_t denominator,
                       bool preservePitch) noexcept {
      auto &self = *static_cast<FakeStretchStage *>(context);
      if (self.rejectSetRate) {
        return false;
      }
      self.numerator = numerator;
      self.denominator = denominator;
      if (self.modelLatency)
        self.latencyOutputFrames = 2048 + 2048 * denominator / numerator;
      if (self.preservePitch != preservePitch) {
        self.preservePitch = preservePitch;
        ++self.pitchChanges;
      }
      ++self.rateChanges;
      return true;
    };
    stage.latencyOutputFrames = [](void *context) noexcept {
      return static_cast<FakeStretchStage *>(context)->latencyOutputFrames;
    };
    stage.render = [](void *context, std::uint32_t outputFrames,
                      std::uint32_t mediaFrames,
                      float *interleavedOutput) noexcept {
      auto &self = *static_cast<FakeStretchStage *>(context);
      ++self.renders;
      if (self.failRender) {
        return false;
      }
      self.budgetTotal += mediaFrames;
      std::int64_t demand = static_cast<std::int64_t>(mediaFrames) + self.pullBias;
      if (self.chunked) {
        constexpr std::array<unsigned, 8> initial{1410, 1285, 1160, 1521, 1536, 1536, 768, 1536};
        demand = self.renders <= initial.size()
                     ? initial[self.renders - 1]
                     : (self.budgetTotal - self.pulledFrames) / 768 * 768;
      }
      const std::uint32_t bounded = static_cast<std::uint32_t>(
          std::clamp<std::int64_t>(
              demand, 0,
              static_cast<std::int64_t>(NativePcmRing::kFramesPerSlab)));
      const std::uint32_t taken =
          bounded == 0 ? 0U
                       : self.pull(self.pullContext, self.scratch.data(),
                                   bounded);
      if (self.checkPcm) {
        for (unsigned i = 0; i < taken * 2; ++i)
          self.receivedSilence |= self.scratch[i] == 0.0F;
      }
      self.lastPull = taken;
      self.pulledFrames += taken;
      // The stretched output is a marker, not real audio: the core only cares
      // that exactly outputFrames stereo frames were written.
      for (std::uint32_t frame = 0; frame < outputFrames; ++frame) {
        interleavedOutput[frame * NativePcmRing::kChannels] = 0.5F;
        interleavedOutput[frame * NativePcmRing::kChannels + 1U] = 0.5F;
      }
      return true;
    };
    stage.reset = [](void *context) noexcept {
      ++static_cast<FakeStretchStage *>(context)->resets;
    };
    return stage;
  }
};

}  // namespace
