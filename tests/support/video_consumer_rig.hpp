#pragma once

// The video-consumer fixtures the example test and the bug-property tests
// drive: a fake media clock, a fake tracked video output that draws,
// supersedes and fails on command, CPU-backed frame and timeline builders,
// and a Fixture owning one consumer over them. Shared by
// native_video_consumer_test.mm and bug_properties_session_test.mm. ObjC++.

#include "platform/macos/native_video_consumer.hpp"

#include "expect.hpp"

#include <CoreVideo/CoreVideo.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace wam;
using namespace wam::macos;

void wake(void* context) noexcept {
  static_cast<std::atomic<std::uint64_t>*>(context)->fetch_add(
      1, std::memory_order_relaxed);
}

struct FakeClock {
  media::NativeMediaClockSnapshot snapshot{};

  [[nodiscard]] static media::NativeMediaClockSnapshot sample(
      void* context) noexcept {
    return static_cast<FakeClock*>(context)->snapshot;
  }

  [[nodiscard]] NativeVideoClockSeam seam() noexcept {
    return {&sample, this, 1000, true};
  }
};

class FakeOutput final : public NativeTrackedVideoOutput {
 public:
  explicit FakeOutput(NativeTrackedVideoOutputWakeSeam wake) : wake_(wake) {}

  NativePresentationCapabilities presentationCapabilities()
      const noexcept override {
    return {};
  }
  bool applyPresentationGeometry(wam::media::MediaDisplaySize,
                                 int quarterTurnDegrees) noexcept override {
    return quarterTurnDegrees == 0;
  }

  [[nodiscard]] NativeTrackedVideoCapacity capacity(
      std::uint64_t generation) const noexcept override {
    if (failed_ || closed_) {
      return NativeTrackedVideoCapacity::Failed;
    }
    if (generation != generation_) {
      return NativeTrackedVideoCapacity::StaleGeneration;
    }
    return admitted_.valid() || event_
               ? NativeTrackedVideoCapacity::Backpressure
               : NativeTrackedVideoCapacity::Available;
  }

  [[nodiscard]] NativeTrackedVideoSubmitStatus submit(
      const FrameLease& frame, NativeTrackedFrameSequence sequence,
      std::string*) noexcept override {
    if (failed_ || closed_) {
      return NativeTrackedVideoSubmitStatus::Failed;
    }
    if (frame.timing().generation != generation_) {
      return NativeTrackedVideoSubmitStatus::StaleGeneration;
    }
    if (!frame || !sequence.valid() || admitted_.valid() || event_) {
      return NativeTrackedVideoSubmitStatus::Backpressure;
    }
    lease_ = frame;
    admitted_ = sequence;
    timing_ = frame.timing();
    ++submitted_;
    return NativeTrackedVideoSubmitStatus::Accepted;
  }

  [[nodiscard]] std::optional<NativeTrackedVideoEvent>
  takeEvent() noexcept override {
    std::optional<NativeTrackedVideoEvent> result = std::move(event_);
    event_.reset();
    if (result &&
        (result->kind == NativeTrackedVideoEventKind::FrameDrawn ||
         result->kind == NativeTrackedVideoEventKind::FrameSuperseded ||
         result->kind == NativeTrackedVideoEventKind::Failed)) {
      admitted_ = {};
      timing_ = {};
      lease_.reset();
    }
    return result;
  }

  [[nodiscard]] NativeTrackedVideoOutputProgress flushProgress(
      std::uint64_t retired,
      std::uint64_t next) noexcept override {
    ++flushProgressCalls_;
    if (failed_ || closed_ || next == 0 || next <= retired) {
      return NativeTrackedVideoOutputProgress::Failed;
    }
    if (flushPending_) {
      if (retired != flushRetired_ || next != flushNext_) {
        return NativeTrackedVideoOutputProgress::StaleGeneration;
      }
    } else {
      if (retired != generation_) {
        return NativeTrackedVideoOutputProgress::StaleGeneration;
      }
      flushPending_ = true;
      flushRetired_ = retired;
      flushNext_ = next;
    }
    if (failDuringFlush_ && admitted_.valid() && !event_) {
      failDuringFlush_ = false;
      failFrame();
    }
    if (admitted_.valid() && !event_) {
      supersede();
    }
    if (admitted_.valid() || event_) {
      return NativeTrackedVideoOutputProgress::Quiescing;
    }
    if (flushBlocked_) {
      return NativeTrackedVideoOutputProgress::Quiescing;
    }
    generation_ = next;
    flushPending_ = false;
    flushRetired_ = 0;
    flushNext_ = 0;
    return NativeTrackedVideoOutputProgress::Done;
  }

  [[nodiscard]] NativeTrackedVideoOutputProgress closeProgress(
      std::uint64_t finalGeneration) noexcept override {
    if (finalGeneration <= generation_) {
      return NativeTrackedVideoOutputProgress::Failed;
    }
    if (closeGeneration_ != 0 && closeGeneration_ != finalGeneration) {
      return NativeTrackedVideoOutputProgress::StaleGeneration;
    }
    closeGeneration_ = finalGeneration;
    if (closeBlocked_) {
      return NativeTrackedVideoOutputProgress::Quiescing;
    }
    if (admitted_.valid() && !event_) {
      supersede();
    }
    if (admitted_.valid() || event_) {
      return NativeTrackedVideoOutputProgress::Quiescing;
    }
    generation_ = finalGeneration;
    // Terminal close supersedes any nonterminal arm/seek invalidation only
    // after it has retired the tracked frame and proved the stronger final
    // generation, matching the production tracked adapter.
    flushPending_ = false;
    flushRetired_ = 0;
    flushNext_ = 0;
    closed_ = true;
    return NativeTrackedVideoOutputProgress::Done;
  }

  [[nodiscard]] NativeTrackedVideoOutputFacts facts()
      const noexcept override {
    NativeTrackedVideoOutputFacts result;
    result.generation = generation_;
    // The claimed delivery identity and the retained lease are separate facts.
    // Only claimStaleAdmittedIdentity() can make them disagree, which is what
    // the reconciled post-operation audit exists to catch.
    result.admittedFrame = admitted_.valid() ? admitted_ : staleAdmitted_;
    result.submittedFrames = submitted_;
    result.drawnFrames = drawn_;
    result.supersededFrames = superseded_;
    result.lastEventSequence = eventSequence_;
    result.retainedFrames = admitted_.valid() ? 1U : 0U;
    result.eventPending = event_.has_value();
    result.invalidationPending =
        flushPending_ || (closeGeneration_ != 0 && !closed_);
    result.closed = closed_;
    result.fatal = failed_;
    return result;
  }

  void draw() noexcept {
    expect(admitted_.valid() && !event_, "fake draw needs one admission");
    event_ = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameDrawn,
        ++eventSequence_, admitted_, generation_, timing_};
    ++drawn_;
    wake_.signal(wake_.context);
  }

  void supersede() noexcept {
    expect(admitted_.valid() && !event_,
           "fake supersede needs one admission");
    event_ = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameSuperseded,
        ++eventSequence_, admitted_, generation_, timing_};
    ++superseded_;
    wake_.signal(wake_.context);
  }

  void failFrame() noexcept {
    expect(admitted_.valid() && !event_,
           "fake failure needs one admission");
    event_ = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::Failed,
        ++eventSequence_, admitted_, generation_, timing_};
    failed_ = true;
    wake_.signal(wake_.context);
  }

  void malformedFailureWithoutCredit() noexcept {
    expect(!admitted_.valid() && !event_,
           "malformed failure fixture must have no admitted frame");
    event_ = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::Failed,
        ++eventSequence_, {}, generation_, {}};
    failed_ = true;
    wake_.signal(wake_.context);
  }

  // Reports a delivery identity the output no longer holds a lease for, which
  // is the one way an output can answer Done while still contradicting the
  // "no terminal fact outstanding" precondition of that Done.
  void claimStaleAdmittedIdentity(std::uint64_t value) noexcept {
    staleAdmitted_ = NativeTrackedFrameSequence{value};
  }

  void setCloseBlocked(bool value) noexcept { closeBlocked_ = value; }
  void setFlushBlocked(bool value) noexcept { flushBlocked_ = value; }
  void failNextFlushWithAdmittedFrame() noexcept {
    failDuringFlush_ = true;
  }
  [[nodiscard]] std::uint64_t flushProgressCalls() const noexcept {
    return flushProgressCalls_;
  }

 private:
  NativeTrackedVideoOutputWakeSeam wake_{};
  FrameLease lease_;
  FrameTiming timing_{};
  std::optional<NativeTrackedVideoEvent> event_;
  NativeTrackedFrameSequence admitted_{};
  NativeTrackedFrameSequence staleAdmitted_{};
  std::uint64_t generation_{0};
  std::uint64_t eventSequence_{0};
  std::uint64_t submitted_{0};
  std::uint64_t drawn_{0};
  std::uint64_t superseded_{0};
  std::uint64_t flushProgressCalls_{0};
  std::uint64_t flushRetired_{0};
  std::uint64_t flushNext_{0};
  std::uint64_t closeGeneration_{0};
  bool flushPending_{false};
  bool failed_{false};
  bool closed_{false};
  bool closeBlocked_{false};
  bool flushBlocked_{false};
  bool failDuringFlush_{false};
};

media::NativeMediaGenerationTimeline timeline(std::uint64_t generation,
                                              media::MediaTime floor) {
  media::NativeMediaGenerationTimeline result;
  result.generation = generation;
  result.mode = media::MediaSeekMode::Accurate;
  result.requestedTarget = floor;
  result.actualDecodeStart = {0, 1};
  result.presentationFloor = floor;
  result.startsAtStreamOrigin = true;
  return result;
}

FrameLease frame(std::uint64_t generation, std::int64_t pts,
                 std::int64_t duration, std::vector<std::byte>* pixels, std::int32_t scale = 1000) {
  constexpr std::size_t kWidth = 4;
  constexpr std::size_t kHeight = 4;
  constexpr std::size_t kBytesPerRow = kWidth * 4;
  pixels->assign(kBytesPerRow * kHeight, std::byte{0});
  CVPixelBufferRef buffer = nullptr;
  const CVReturn created = CVPixelBufferCreateWithBytes(
      kCFAllocatorDefault, kWidth, kHeight, kCVPixelFormatType_32BGRA,
      pixels->data(), kBytesPerRow, nullptr, nullptr, nullptr, &buffer);
  require(created == kCVReturnSuccess && buffer != nullptr,
         "CPU-backed pixel buffer creation succeeds");
  FrameLease result(buffer,
                    {CMTimeMake(pts, scale), CMTimeMake(duration, scale),
                     generation, true});
  CVPixelBufferRelease(buffer);
  require(static_cast<bool>(result), "CPU-backed frame lease succeeds");
  return result;
}

struct Fixture {
  Fixture() {
    clock.snapshot.publicationSerial = 1;
    clock.snapshot.generation = 7;
    clock.snapshot.sampledHostTicks = 100;
    clock.snapshot.mediaSeconds = 1.0;
    clock.snapshot.rate = 1.0;
    clock.snapshot.valid = true;
    clock.snapshot.publicationCurrent = true;
    output = std::make_shared<FakeOutput>(
        NativeTrackedVideoOutputWakeSeam{&wake, &wakes});
    consumer = NativeVideoConsumer::create(
        lifetime, clock.seam(), output,
        NativeVideoConsumerWakeSeam{&wake, &wakes});
    require(consumer != nullptr, "consumer accepts complete dependencies");
  }

  ~Fixture() {
    if (consumer != nullptr) {
      for (unsigned attempt = 0; attempt != 4; ++attempt) {
        if (consumer->close() == media::NativeMediaConsumerProgress::Done) {
          break;
        }
      }
    }
  }

  std::shared_ptr<void> lifetime = std::make_shared<int>(1);
  FakeClock clock;
  std::atomic<std::uint64_t> wakes{0};
  std::shared_ptr<FakeOutput> output;
  std::unique_ptr<NativeVideoConsumer> consumer;
};

}  // namespace
