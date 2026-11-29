// Implicit invariants of NativePcmRing, catalogued in docs/invariants.md
// (ids R1..R5). A seeded single-threaded model check: every operation the
// three owners may perform is interleaved at random and compared against a
// trivially correct deque model. TESTED, not proved -- and single-threaded,
// so it says nothing about the SPSC memory ordering (R6, argued in the
// catalogue).

#include "media/native_pcm_ring.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <vector>

#include "support/expect.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

using wam::media::NativePcmRing;

struct Random {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    std::uint64_t z = (state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30U)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31U);
  }
  std::size_t below(std::size_t bound) noexcept {
    return static_cast<std::size_t>(next() % bound);
  }
};

struct Model {
  std::uint64_t generation{1};
  std::deque<std::vector<float>> slabs;  // interleaved, unread remainder
  [[nodiscard]] std::size_t frames() const {
    std::size_t total = 0;
    for (const auto& slab : slabs) total += slab.size() / 2U;
    return total;
  }
};

void run(std::uint64_t seed, std::size_t steps) {
  // 512 KiB of slabs plus cache-line padding: keep it off the stack.
  const auto ring = std::make_unique<NativePcmRing>(1);
  Model model;
  Random random{seed};
  float nextSample = 1.0F;
  std::vector<float> scratch;
  std::size_t peakBytes = 0;
  for (std::size_t step = 0; step < steps; ++step) {
    switch (random.below(16)) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 5: {  // producer
      const std::size_t frames =
          random.below(8) == 0 ? NativePcmRing::kFramesPerSlab
                               : 1 + random.below(NativePcmRing::kFramesPerSlab);
      scratch.resize(frames * 2U);
      for (auto& sample : scratch) sample = nextSample++;
      const bool stale = random.below(12) == 0;
      const auto result =
          ring->publish(stale ? model.generation + 1 : model.generation, scratch,
                        frames);
      if (stale) {
        CHECK(result == NativePcmRing::PublishResult::StaleGeneration);
      } else if (model.slabs.size() == NativePcmRing::kSlabCount) {
        CHECK(result == NativePcmRing::PublishResult::Full);
      } else {
        CHECK(result == NativePcmRing::PublishResult::Published);
        model.slabs.push_back(scratch);
      }
      break;
    }
    case 6: {  // producer, malformed
      scratch.assign(64, 0.0F);
      CHECK(ring->publish(model.generation, scratch, 31) ==
            NativePcmRing::PublishResult::Invalid);
      CHECK(ring->publish(model.generation, {}, 0) ==
            NativePcmRing::PublishResult::Invalid);
      CHECK(ring->publish(0, scratch, 32) == NativePcmRing::PublishResult::Invalid);
      scratch.assign((NativePcmRing::kFramesPerSlab + 1U) * 2U, 0.0F);
      CHECK(ring->publish(model.generation, scratch,
                          NativePcmRing::kFramesPerSlab + 1U) ==
            NativePcmRing::PublishResult::Invalid);
      break;
    }
    case 7:
    case 8:
    case 9:
    case 10:
    case 11: {  // consumer
      const std::size_t frames = 1 + random.below(NativePcmRing::kFramesPerSlab);
      const bool stale = random.below(16) == 0;
      const auto readable = ring->readableFrames(model.generation);
      CHECK(!readable.staleConsumer && readable.frames == model.frames());
      scratch.assign(frames * 2U, -7.0F);
      const auto result =
          ring->consume(stale ? model.generation - 1 : model.generation, scratch);
      CHECK(!result.invalidInput);
      CHECK(result.pcmFrames + result.silentFrames == frames);
      if (stale) {
        CHECK(result.staleConsumer && result.pcmFrames == 0);
        for (const float sample : scratch) CHECK(sample == 0.0F);
        break;
      }
      const std::size_t expected = std::min(frames, model.frames());
      CHECK(result.pcmFrames == expected);
      CHECK(result.underrun == (expected < frames));
      // The preflight's promise: a request it covered cannot underrun.
      if (frames <= readable.frames) CHECK(!result.underrun);
      std::size_t at = 0;
      bool intact = true;
      while (at < expected * 2U) {
        auto& front = model.slabs.front();
        const std::size_t count = std::min(front.size(), expected * 2U - at);
        intact = intact && std::equal(front.begin(), front.begin() + count,
                                      scratch.begin() + at);
        front.erase(front.begin(), front.begin() + count);
        if (front.empty()) model.slabs.pop_front();
        at += count;
      }
      for (; at < scratch.size(); ++at) intact = intact && scratch[at] == 0.0F;
      CHECK(intact);  // FIFO, no loss, no duplication, exact silent tail
      break;
    }
    case 12: {  // consumer, malformed: the buffer must come back untouched
      scratch.assign(3, -7.0F);
      CHECK(ring->consume(model.generation, scratch).invalidInput);
      CHECK(scratch[0] == -7.0F && scratch[2] == -7.0F);
      CHECK(ring->consume(model.generation, {}).invalidInput);
      scratch.assign((NativePcmRing::kFramesPerSlab + 1U) * 2U, -7.0F);
      CHECK(ring->consume(model.generation, scratch).invalidInput);
      break;
    }
    case 13: {  // consumer discard
      const std::size_t frames = random.below(3 * NativePcmRing::kFramesPerSlab);
      const std::size_t expected = std::min(frames, model.frames());
      CHECK(ring->discard(model.generation, frames) == expected);
      CHECK(ring->discard(model.generation + 1, 10) == 0);
      std::size_t remaining = expected * 2U;
      while (remaining != 0) {
        auto& front = model.slabs.front();
        const std::size_t count = std::min(front.size(), remaining);
        front.erase(front.begin(), front.begin() + count);
        if (front.empty()) model.slabs.pop_front();
        remaining -= count;
      }
      break;
    }
    case 14: {  // control owner
      if (random.below(4) != 0) break;
      CHECK(!ring->flush(model.generation));      // not strictly greater
      CHECK(!ring->flush(0));
      CHECK(!ring->flush(model.generation - 1));
      model.generation += 1 + random.below(3);
      CHECK(ring->flush(model.generation));
      model.slabs.clear();
      peakBytes = 0;
      break;
    }
    default:
      break;
    }
    // Invariants after every operation.
    const auto stats = ring->stats();
    const std::size_t bytes = model.frames() * 2U * sizeof(float);
    peakBytes = std::max(peakBytes, bytes);
    if (stats.generation != model.generation ||
        stats.unreadPcmBytes != bytes ||
        stats.queuedSlabs > NativePcmRing::kSlabCount ||
        stats.unreadPcmBytes > NativePcmRing::kPcmPayloadBytes ||
        stats.peakUnreadPcmBytes < stats.unreadPcmBytes ||
        stats.peakUnreadPcmBytes > NativePcmRing::kPcmPayloadBytes) {
      CHECK(stats.generation == model.generation);
      CHECK(stats.unreadPcmBytes == bytes);
      CHECK(stats.queuedSlabs <= NativePcmRing::kSlabCount);
      CHECK(stats.peakUnreadPcmBytes >= stats.unreadPcmBytes);
      CHECK(stats.peakUnreadPcmBytes <= NativePcmRing::kPcmPayloadBytes);
      return;
    }
    // A partially read front slab still occupies its slot.
    CHECK(stats.queuedSlabs == model.slabs.size());
    CHECK(stats.publishedFrames - stats.consumedFrames >= model.frames());
  }
}

// R5: the ring never accepts generation zero as live, at either end.
void testGenerationZero() {
  const auto ring = std::make_unique<NativePcmRing>(0);
  CHECK(ring->generation() == 1);
  std::array<float, 4> pcm{1, 2, 3, 4};
  CHECK(ring->publish(0, pcm, 2) == NativePcmRing::PublishResult::Invalid);
  CHECK(ring->readableFrames(0).staleConsumer);
  CHECK(ring->consume(0, pcm).staleConsumer);
  CHECK(ring->discard(0, 1) == 0);
  CHECK(!ring->resetUnreadPcmByteHighWater(0));
  CHECK(!ring->flush(1) && ring->flush(UINT64_MAX) && !ring->flush(UINT64_MAX));
  CHECK(ring->generation() == UINT64_MAX);  // the last generation is terminal
}

}  // namespace

int main() {
  for (std::uint64_t seed = 1; seed <= 24; ++seed) run(seed, 20'000);
  testGenerationZero();
  if (failures != 0) {
    std::cerr << failures << " ring invariant expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "ring invariants: all expectations passed\n";
  return EXIT_SUCCESS;
}
