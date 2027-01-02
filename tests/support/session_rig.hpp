#pragma once

// The media-session fixtures the example test and the bug-property tests
// drive: GraphState (the shared fake graph's knobs and counters), a fake
// source, fake audio/video consumers and ports, null outputs, a fake clock
// authority and preview port, sessionFor() wiring them into one session, and
// the waitFact/waitUntil/prepare helpers. Shared by
// native_media_session_test.mm and bug_properties_session_test.mm. ObjC++.

#include "platform/macos/avfoundation_asset_context.hpp"
#include "platform/macos/native_media_session.hpp"
#include "platform/macos/native_presentation_admission.hpp"
#include "media/playback_router.hpp"
#include "platform/macos/mpegts_media_source.hpp"

#include "expect.hpp"
#include "process_wait.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>


namespace {

// The owner's seconds -> exact edge: no exact form becomes an invalid time.
wam::media::MediaTime secondsTime(double seconds) {
  return wam::media::exactNonnegativeMediaTime(seconds).value_or(
      wam::media::MediaTime{});
}

using namespace wam;
using namespace wam::macos;
namespace protocol = media::native_playback;

enum class CommitLifecycleEvent : std::uint8_t {
  SourceSeek,
  AudioFlush,
  AudioStart,
  TargetPause,
  ClockProof,
  VideoProof,
};

struct GraphState {
  std::atomic<std::uint64_t> factoryCalls{0};
  std::atomic<std::uint64_t> sourceArms{0};
  std::atomic<std::uint64_t> sourceOpens{0};
  std::atomic<std::uint64_t> sourceSeeks{0};
  bool singleGop{false};
  std::atomic<std::uint64_t> sourceCancels{0};
  std::atomic<std::uint64_t> sourceCloses{0};
  std::atomic<std::uint64_t> videoArms{0};
  std::atomic<std::uint64_t> videoConfigures{0};
  std::atomic<std::uint64_t> audioConfigures{0};
  std::atomic<std::uint64_t> videoRetires{0};
  std::atomic<std::uint64_t> audioRetires{0};
  std::atomic<std::uint64_t> videoCloses{0};
  std::atomic<std::uint64_t> audioCloses{0};
  std::atomic<std::uint64_t> order{0};
  std::atomic<std::uint64_t> sourceCloseOrder{0};
  std::atomic<std::uint64_t> videoRetireOrder{0};
  std::atomic<std::uint64_t> audioRetireOrder{0};
  std::atomic<std::uint64_t> firstVideoRetireEntered{0};
  std::atomic<bool> blockFirstVideoRetire{false};
  std::atomic<bool> releaseFirstVideoRetire{false};
  std::atomic<bool> blockVideoArm{false};
  std::atomic<bool> releaseVideoArm{false};
  std::atomic<bool> blockSourceArm{false};
  std::atomic<bool> sourceArmEntered{false};
  std::atomic<bool> releaseSourceArm{false};
  std::atomic<media::MediaGeneration> cancelledGeneration{0};
  std::atomic<bool> quiesceFirstVideoRetire{false};
  std::atomic<bool> blockFactory{false};
  std::atomic<bool> factoryEntered{false};
  std::atomic<bool> releaseFactory{false};
  std::atomic<std::uint64_t> pauseCalls{0};
  std::atomic<std::uint64_t> audioStartCalls{0};
  std::atomic<std::uint64_t> audioSuspendCalls{0};
  bool observePauseSuspend{false};
  std::atomic<std::uint64_t> gainCalls{0};
  std::atomic<std::uint64_t> muteCalls{0};
  std::atomic<std::uint64_t> audioStopCalls{0};
  std::atomic<std::uint64_t> audioStopsKeepingDevice{0};
  media::MediaTime lastPictureEnd{};  // set before Prepare
  std::atomic<bool> audioPhysicallyStarted{false};
  std::atomic<media::MediaGeneration> audioStartedGeneration{0};
  std::atomic<std::uint64_t> videoFlushes{0};
  std::atomic<std::uint64_t> audioFlushes{0};
  std::atomic<bool> quiesceFirstVideoFlush{false};
  // The preview lane answers its terminal stop with Failed, as a lane that has
  // latched a failure does.
  std::atomic<bool> previewStopFails{false};
  std::atomic<bool> quiesceFirstPreview{false};
  std::atomic<bool> previewQuiesceEntered{false};
  std::atomic<bool> releasePreviewQuiesce{false};
  std::atomic<std::uint64_t> videoTakeCalls{0};
  std::atomic<std::uint64_t> observationQueues{0};
  std::atomic<std::uint64_t> observationQueueAttempts{0};
  std::atomic<std::uint64_t> observationRejectsRemaining{0};
  std::mutex observationMutex;
  std::vector<std::shared_ptr<void>> queuedObservationTickets;
  std::atomic<bool> quiesceFirstPause{false};
  // The 1-based setPaused call that answers Quiescing once; 0 for none.
  std::atomic<std::uint64_t> quiescePauseCall{0};
  std::atomic<bool> blockPause{false};
  std::atomic<bool> pauseEntered{false};
  std::atomic<bool> releasePause{false};
  std::atomic<bool> failPause{false};
  std::atomic<bool> failStart{false};
  std::atomic<bool> quiesceFirstAudioStop{false};
  std::atomic<bool> blockFirstAudioStop{false};
  std::atomic<bool> releaseFirstAudioStop{false};
  std::atomic<bool> failFirstRead{false};
  std::atomic<bool> interruptRead{false}, readEntered{false};
  std::atomic<unsigned> consumerCancels{0};
  std::atomic<bool> blockCapacity{true};
  // The source refuses every seek, as a long-GOP seek whose random-access
  // point is out of reach does.
  std::atomic<bool> refuseSeek{false};
  std::atomic<bool> failCapacity{false};
  std::atomic<float> lastGain{1.0F};
  std::atomic<bool> lastMuted{false};
  std::atomic<std::uint64_t> clockPublication{0};
  std::atomic<double> sampledClockRate{1.0};
  std::atomic<media::MediaGeneration> clockGeneration{0};
  std::atomic<double> clockPosition{0.0};
  media::MediaTime exactTarget{};
  media::MediaTime exactAudioStart{};
  std::atomic<bool> clockValid{false};
  std::atomic<bool> clockCurrent{false};
  std::atomic<bool> clockRunning{false};
  std::atomic<std::uint64_t> lastOutputEventSequence{0};
  std::atomic<std::uint64_t> videoDueHostTicks{0};
  bool expireVideoDeadline{false};
  std::atomic<bool> videoDeadlineExpired{false};
  std::mutex videoEventMutex;
  std::optional<NativeTrackedVideoEvent> videoEvent;
  std::optional<NativeTrackedVideoEvent> pendingVideoEvent;
  std::mutex previewMutex;
  std::optional<protocol::PreviewFrame> previewCommand;
  std::optional<protocol::PreviewPresented> previewPresented;
  std::atomic<std::uint64_t> previewRequests{0};
  std::atomic<std::uint64_t> previewPumps{0};
  std::atomic<std::uint64_t> previewStops{0};
  std::atomic<bool> failPreviewQuiesce{false};
  std::atomic<bool> failPreviewConstruction{false};
  std::atomic<bool> failPreviewRequest{false};
  std::atomic<bool> failPreviewPump{false};
  std::atomic<bool> dropPreviewPresentation{false};
  std::atomic<std::uint64_t> previewQuiesces{0};
  std::atomic<std::uint64_t> previewOrder{0};
  std::atomic<std::uint64_t> firstPreviewPauseOrder{0};
  std::atomic<std::uint64_t> firstPreviewQuiesceOrder{0};
  // pauseCalls as seen by the preview quiesce that answered Done.
  std::atomic<std::uint64_t> pauseCallsAtPreviewQuiesceDone{0};
  std::atomic<std::uint64_t> firstPreviewRequestOrder{0};
  // The prepared context the fake source handed to the session at Ready.
  std::shared_ptr<const media::MediaSourcePreparedContext> assetContext;
  bool observePreviewBinding{false};
  std::atomic<std::uint64_t> previewBindingObservations{0};
  std::atomic<bool> previewBindingExact{false};
  std::atomic<bool> trackCommitLifecycle{false};
  std::atomic<media::MediaGeneration> trackedCommitGeneration{0};
  std::mutex commitLifecycleMutex;
  std::vector<CommitLifecycleEvent> commitLifecycle;
  std::filesystem::path transportPath;
  media::MediaSourceOpenStatus openStatus{
      media::MediaSourceOpenStatus::Ready};
  std::shared_ptr<const media::MediaSourceDescriptor> descriptor;
  std::pair<media::MediaGeneration, media::MediaGeneration> videoPair{};
  std::pair<media::MediaGeneration, media::MediaGeneration> audioPair{};
  media::MediaGeneration videoExposed{0};
  media::MediaGeneration audioExposed{0};
  bool videoRetired{false};
  bool audioRetired{false};

  void beginCommitLifecycle(media::MediaGeneration generation) {
    std::lock_guard lock(commitLifecycleMutex);
    commitLifecycle.clear();
    trackedCommitGeneration.store(generation, std::memory_order_release);
    trackCommitLifecycle.store(true, std::memory_order_release);
  }

  void recordCommitLifecycle(CommitLifecycleEvent event,
                             media::MediaGeneration generation) {
    if (!trackCommitLifecycle.load(std::memory_order_acquire) ||
        generation !=
            trackedCommitGeneration.load(std::memory_order_acquire)) {
      return;
    }
    std::lock_guard lock(commitLifecycleMutex);
    // The first real target-generation video proof is the final physical
    // prerequisite for CommitReady. Ignore ordinary clock refreshes that may
    // race the GUI-side observation drain after that proof is published.
    if (!commitLifecycle.empty() &&
        commitLifecycle.back() == CommitLifecycleEvent::VideoProof) {
      return;
    }
    commitLifecycle.push_back(event);
  }

  std::vector<CommitLifecycleEvent> finishCommitLifecycle() {
    trackCommitLifecycle.store(false, std::memory_order_release);
    std::lock_guard lock(commitLifecycleMutex);
    return commitLifecycle;
  }
};

media::MediaTrackDescriptor videoTrack(media::MediaTime duration = {10, 1}) {
  media::MediaVideoFormat format;
  format.codedWidth = 640;
  format.codedHeight = 360;
  format.displayWidth = 640;
  format.displayHeight = 360;
  format.bitsPerComponent = 8;
  format.sampleFormat = media::MediaVideoSampleFormat::Yuv420EightBit;
  media::MediaTrackDescriptor track;
  track.id = 1;
  track.kind = media::MediaTrackKind::Video;
  track.codec = media::MediaCodec::H264;
  track.timeBase = {1, 1000};
  track.duration = duration;
  track.video = format;
  return track;
}

media::MediaTrackDescriptor audioTrack(media::MediaTime duration = {10, 1}) {
  media::MediaAudioFormat format;
  format.sampleRate = 48'000.0;
  format.channels = 2;
  format.formatTag = 0x61616320U;
  format.framesPerPacket = 1024;
  media::MediaTrackDescriptor track;
  track.id = 2;
  track.kind = media::MediaTrackKind::Audio;
  track.codec = media::MediaCodec::Aac;
  track.timeBase = {1, 48'000};
  track.duration = duration;
  track.audio = format;
  return track;
}

std::shared_ptr<const media::MediaSourceDescriptor> descriptor(
    media::MediaTime audioDuration = {10, 1},
    bool includeAudio = true) {
  auto value = std::make_shared<media::MediaSourceDescriptor>();
  value->duration = {10, 1};
  value->inventory.video = 1;
  value->tracks.push_back(videoTrack());
  value->selectedVideo = 1;
  if (includeAudio) {
    value->inventory.audio = 1;
    value->tracks.push_back(audioTrack(audioDuration));
    value->selectedAudio = 2;
  }
  value->inventory.total = includeAudio ? 2 : 1;
  return value;
}

void installExactAssetContext(GraphState& state) {
  state.observePreviewBinding = true;
}

class FakeSource final : public media::MediaSource {
 public:
  explicit FakeSource(std::shared_ptr<GraphState> state) noexcept
      : state_(std::move(state)) {}

  bool armOperation(media::MediaGeneration generation) noexcept override {
    state_->sourceArms.fetch_add(1, std::memory_order_relaxed);
    if (generation == 0 || generation <= generation_) {
      return false;
    }
    generation_ = generation;
    operation_.store(generation, std::memory_order_release);
    state_->sourceArmEntered.store(true, std::memory_order_release);
    while (state_->blockSourceArm.load(std::memory_order_acquire) &&
           !state_->releaseSourceArm.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    return true;
  }

  media::MediaSourceOpenOutcome openLocalFile(
      const std::filesystem::path& path,
      const media::MediaSourceOpenOptions& options,
      media::MediaGeneration generation) override {
    state_->sourceOpens.fetch_add(1, std::memory_order_relaxed);
    operation_.store(0, std::memory_order_release);
    if (state_->cancelledGeneration.load(std::memory_order_acquire) ==
        generation) {
      return {media::MediaSourceOpenStatus::Cancelled, generation, {0, 1},
              {}, {}, {}, {}};
    }
    media::MediaAudioGenerationWindow audioWindow;
    if (state_->descriptor && state_->descriptor->selectedAudio) {
      audioWindow.decodeStart = {0, 1};
      const media::MediaTime target = options.initialPosition
                                          ? options.initialPosition->target
                                          : media::MediaTime{0, 1};
      const media::MediaSeekMode mode = options.initialPosition
                                            ? options.initialPosition->mode
                                            : media::MediaSeekMode::Accurate;
      audioWindow.presentationStart =
          mode == media::MediaSeekMode::KeyFrame
              ? audioWindow.decodeStart
              : media::audioFrameAtOrAfter(target, 48'000)
                    .value_or(media::MediaTime{});
      audioWindow.startsAtStreamOrigin = true;
    }
    if (state_->openStatus == media::MediaSourceOpenStatus::Ready) {
      context_ = makeAVFoundationAssetContextForTesting(
          path, options, state_->descriptor, std::make_shared<int>(1));
      state_->assetContext = context_;
    }
    return {state_->openStatus, generation, {0, 1}, state_->descriptor, {},
            context_, audioWindow};
  }

  media::MediaSourceSeekOutcome seek(
      const media::MediaSourceSeekRequest& request) override {
    state_->sourceSeeks.fetch_add(1, std::memory_order_relaxed);
    if (state_->refuseSeek.load(std::memory_order_acquire)) {
      media::MediaSourceSeekOutcome refused{};
      refused.error = "fake source refuses the seek";
      return refused;
    }
    state_->recordCommitLifecycle(CommitLifecycleEvent::SourceSeek,
                                  request.generation);
    operation_.store(0, std::memory_order_release);
    generation_ = request.generation;
    state_->clockGeneration.store(request.generation,
                                  std::memory_order_release);
    state_->exactTarget = request.target;
    state_->exactAudioStart = media::audioFrameAtOrAfter(request.target, 48000).value_or(media::MediaTime{});
    state_->clockPosition.store(
        media::mediaTimeSeconds(request.target).value_or(-1.0),
        std::memory_order_release);
    state_->clockValid.store(true, std::memory_order_release);
    state_->clockCurrent.store(true, std::memory_order_release);
    state_->clockRunning.store(false, std::memory_order_release);
    state_->clockPublication.fetch_add(1, std::memory_order_acq_rel);
    media::MediaAudioGenerationWindow audioWindow;
    if (state_->descriptor && state_->descriptor->selectedAudio) {
      const auto boundary =
          media::audioFrameAtOrAfter(request.target, 48'000);
      if (boundary) {
        audioWindow.decodeStart = request.mode == media::MediaSeekMode::Accurate
                                      ? *boundary
                                      : request.target;
        audioWindow.presentationStart = audioWindow.decodeStart;
        audioWindow.startsAtStreamOrigin =
            audioWindow.decodeStart == media::MediaTime{0, 1};
      }
    }
    return {true, request.generation, state_->singleGop ? media::MediaTime{0, 1} : request.target, {}, context_, audioWindow};
  }

  media::MediaSourceReadResult readNext(
      media::MediaGeneration generation) override {
    if (state_->interruptRead.load()) {
      operation_.store(generation);
      state_->readEntered.store(true);
      while (state_->cancelledGeneration.load() != generation) std::this_thread::yield();
      return media::MediaSourceCancelled{generation};
    }
    const std::uint64_t index = read_++;
    if (index == 0 &&
        state_->failFirstRead.load(std::memory_order_acquire)) {
      return media::MediaSourceFailure{generation, "injected read failure"};
    }
    if (index == 0) {
      return media::MediaEndOfStream{generation, 1};
    }
    if (index == 1 && state_->descriptor->selectedAudio) {
      return media::MediaEndOfStream{generation, 2};
    }
    return media::MediaSourceExhausted{generation};
  }

  void requestCancel(media::MediaGeneration generation) noexcept override {
    if (operation_.load(std::memory_order_acquire) == generation) {
      state_->sourceCancels.fetch_add(1, std::memory_order_relaxed);
      state_->cancelledGeneration.store(generation,
                                        std::memory_order_release);
      operation_.store(0, std::memory_order_release);
    }
  }

  void close() noexcept override {
    state_->sourceCloses.fetch_add(1, std::memory_order_relaxed);
    state_->sourceCloseOrder.store(
        state_->order.fetch_add(1, std::memory_order_relaxed) + 1,
        std::memory_order_release);
    operation_.store(0, std::memory_order_release);
  }

  media::MediaSourceStats stats() const noexcept override {
    media::MediaSourceStats result;
    result.generation = generation_;
    result.operationGeneration =
        operation_.load(std::memory_order_acquire);
    return result;
  }

 private:
  std::shared_ptr<GraphState> state_;
  std::shared_ptr<const media::MediaSourcePreparedContext> context_;
  std::atomic<media::MediaGeneration> operation_{0};
  media::MediaGeneration generation_{0};
  std::uint64_t read_{0};
};

template <typename Base>
class FakeConsumer : public Base {
 public:
  FakeConsumer(std::shared_ptr<GraphState> state, bool video) noexcept
      : state_(std::move(state)), video_(video) {}

  media::NativeMediaConsumeResult configure(
      const media::MediaTrackDescriptor&, media::MediaGeneration generation,
      const media::NativeMediaGenerationTimeline&,
      std::string*) override {
    if (video_) {
      state_->videoConfigures.fetch_add(1, std::memory_order_relaxed);
      state_->videoExposed = generation;
    } else {
      state_->audioConfigures.fetch_add(1, std::memory_order_relaxed);
      state_->audioExposed = generation;
    }
    return media::NativeMediaConsumeResult::Accepted;
  }

  media::NativeMediaConsumeResult capacity(
      media::MediaGeneration) override {
    if (state_->failCapacity.load(std::memory_order_acquire)) {
      return media::NativeMediaConsumeResult::Failed;
    }
    if (state_->blockCapacity.load(std::memory_order_acquire)) {
      return media::NativeMediaConsumeResult::Backpressure;
    }
    return media::NativeMediaConsumeResult::Accepted;
  }

  media::NativeMediaConsumeResult trySample(
      media::NativeMediaSampleDelivery&, std::string*) override {
    return media::NativeMediaConsumeResult::Accepted;
  }

  media::NativeMediaConsumeResult discontinuity(
      const media::MediaDiscontinuity&, std::string*) override {
    return media::NativeMediaConsumeResult::Accepted;
  }

  media::NativeMediaConsumeResult endOfStream(
      const media::MediaEndOfStream&, std::string*) override {
    return media::NativeMediaConsumeResult::Drained;
  }

  media::NativeMediaConsumerProgress drain(
      media::MediaGeneration, std::string*) override {
    return media::NativeMediaConsumerProgress::Done;
  }

  media::NativeMediaConsumerProgress cancel(
      media::MediaGeneration) noexcept override {
    state_->consumerCancels.fetch_add(1);
    return media::NativeMediaConsumerProgress::Done;
  }

  media::NativeMediaConsumerProgress flush(
      media::MediaGeneration, media::MediaGeneration next,
      const media::NativeMediaGenerationTimeline&) noexcept override {
    if (video_) {
      const std::uint64_t call =
          state_->videoFlushes.fetch_add(1, std::memory_order_relaxed) + 1;
      state_->videoExposed = next;
      if (state_->quiesceFirstVideoFlush.load(std::memory_order_acquire) &&
          call == 1) {
        return media::NativeMediaConsumerProgress::Quiescing;
      }
    } else {
      state_->audioFlushes.fetch_add(1, std::memory_order_relaxed);
      state_->audioExposed = next;
      state_->audioPhysicallyStarted.store(false,
                                           std::memory_order_release);
      state_->recordCommitLifecycle(CommitLifecycleEvent::AudioFlush, next);
    }
    return media::NativeMediaConsumerProgress::Done;
  }

  media::NativeMediaConsumerProgress retire(
      media::MediaGeneration retired,
      media::MediaGeneration invalidation) noexcept override {
    if (video_) {
      const std::uint64_t call =
          state_->videoRetires.fetch_add(1, std::memory_order_relaxed) + 1;
      state_->firstVideoRetireEntered.store(call, std::memory_order_release);
      state_->videoPair = {retired, invalidation};
      while (state_->blockFirstVideoRetire.load(std::memory_order_acquire) &&
             call == 1 &&
             !state_->releaseFirstVideoRetire.load(
                 std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      if (state_->quiesceFirstVideoRetire.load(std::memory_order_acquire) &&
          call == 1) {
        return media::NativeMediaConsumerProgress::Quiescing;
      }
      state_->videoRetired = true;
      state_->videoRetireOrder.store(
          state_->order.fetch_add(1, std::memory_order_relaxed) + 1,
          std::memory_order_release);
    } else {
      state_->audioRetires.fetch_add(1, std::memory_order_relaxed);
      state_->audioPair = {retired, invalidation};
      state_->audioRetired = true;
      state_->audioRetireOrder.store(
          state_->order.fetch_add(1, std::memory_order_relaxed) + 1,
          std::memory_order_release);
    }
    return media::NativeMediaConsumerProgress::Done;
  }

  media::NativeMediaConsumerProgress close() noexcept override {
    if (video_) {
      state_->videoCloses.fetch_add(1, std::memory_order_relaxed);
    } else {
      state_->audioCloses.fetch_add(1, std::memory_order_relaxed);
    }
    return media::NativeMediaConsumerProgress::Done;
  }

 private:
  std::shared_ptr<GraphState> state_;
  bool video_{false};
};

class NullOutput final : public NativeTrackedVideoOutput {
 public:
  bool applyPresentationGeometry(wam::media::MediaDisplaySize,
                                 int) noexcept override {
    return true;
  }
  NativeTrackedVideoCapacity capacity(std::uint64_t) const noexcept override {
    return NativeTrackedVideoCapacity::Available;
  }
  NativeTrackedVideoSubmitStatus submit(
      const FrameLease&, NativeTrackedFrameSequence,
      std::string*) noexcept override {
    return NativeTrackedVideoSubmitStatus::Accepted;
  }
  std::optional<NativeTrackedVideoEvent> takeEvent() noexcept override {
    return std::nullopt;
  }
  NativeTrackedVideoOutputProgress flushProgress(
      std::uint64_t, std::uint64_t next) noexcept override {
    generation_ = next;
    return NativeTrackedVideoOutputProgress::Done;
  }
  NativeTrackedVideoOutputProgress closeProgress(
      std::uint64_t next) noexcept override {
    generation_ = next;
    closed_ = true;
    return NativeTrackedVideoOutputProgress::Done;
  }
  NativeTrackedVideoOutputFacts facts() const noexcept override {
    NativeTrackedVideoOutputFacts result;
    result.generation = generation_;
    result.lastEventSequence = lastEventSequence_;
    result.closed = closed_;
    return result;
  }

 private:
  std::uint64_t generation_{0};
  std::uint64_t lastEventSequence_{0};
  bool closed_{false};
};

class NullPreviewOutput final : public NativeTrackedVideoPreviewPort {
 public:
  NativeTrackedVideoCapacity capacity(std::uint64_t) const noexcept override {
    return NativeTrackedVideoCapacity::Available;
  }
  NativeTrackedVideoPreviewSubmitResult submit(
      std::uint64_t, const FrameLease&, std::string*) noexcept override {
    return {NativeTrackedVideoSubmitStatus::Accepted, {1}};
  }
  std::optional<NativeTrackedVideoPreviewEvent> takeEvent() noexcept override {
    return std::nullopt;
  }
  void abandon() noexcept override {}
  NativeTrackedVideoPreviewCancelProgress cancel() noexcept override {
    return NativeTrackedVideoPreviewCancelProgress::Done;
  }
};

NativeVideoConsumerArmProgress armVideo(
    void* context, media::MediaGeneration generation) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.videoArms.fetch_add(1, std::memory_order_relaxed);
  state.videoExposed = generation;
  if (state.blockVideoArm.load(std::memory_order_acquire) &&
      !state.releaseVideoArm.load(std::memory_order_acquire)) {
    return NativeVideoConsumerArmProgress::Quiescing;
  }
  return NativeVideoConsumerArmProgress::Done;
}

media::MediaGeneration videoHigh(void* context) noexcept {
  return static_cast<GraphState*>(context)->videoExposed;
}

media::MediaGeneration audioHigh(void* context) noexcept {
  return static_cast<GraphState*>(context)->audioExposed;
}

std::uint64_t lastOutputEventSequence(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  std::lock_guard lock(state.videoEventMutex);
  const std::uint64_t consumed =
      state.lastOutputEventSequence.load(std::memory_order_acquire);
  return state.pendingVideoEvent.has_value()
             ? std::max(consumed,
                        state.pendingVideoEvent->eventSequence)
             : consumed;
}

std::uint64_t nextVideoDueHostTicks(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  const auto due = state.videoDueHostTicks.load(std::memory_order_acquire);
  const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  if (state.expireVideoDeadline && due && std::uint64_t(now) >= due) {
    state.videoDeadlineExpired.store(true, std::memory_order_release);
    return 0;
  }
  return due;
}

std::optional<NativeTrackedVideoEvent> takeOutputEvent(
    void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.videoTakeCalls.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard lock(state.videoEventMutex);
  std::optional<NativeTrackedVideoEvent> result;
  if (state.pendingVideoEvent.has_value()) {
    result = std::move(state.pendingVideoEvent);
    state.pendingVideoEvent.reset();
  } else {
    result = std::move(state.videoEvent);
    state.videoEvent.reset();
  }
  if (result.has_value()) {
    state.lastOutputEventSequence.store(result->eventSequence,
                                        std::memory_order_release);
    state.recordCommitLifecycle(CommitLifecycleEvent::VideoProof,
                                result->generation);
  }
  return result;
}

NativeVideoConsumerPreviewProgress quiesceForPreview(
    void* context, media::MediaGeneration generation) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  const std::uint64_t call =
      state.previewQuiesces.fetch_add(1, std::memory_order_relaxed) + 1;
  if (call == 1) {
    state.firstPreviewQuiesceOrder.store(
        state.previewOrder.fetch_add(1, std::memory_order_relaxed) + 1,
        std::memory_order_release);
    state.previewQuiesceEntered.store(true, std::memory_order_release);
    if (state.quiesceFirstPreview.load(std::memory_order_acquire) &&
        !state.releasePreviewQuiesce.load(std::memory_order_acquire)) {
      return NativeVideoConsumerPreviewProgress::Quiescing;
    }
  }
  if (state.failPreviewQuiesce.load(std::memory_order_acquire)) {
    return NativeVideoConsumerPreviewProgress::Failed;
  }
  if (generation != state.videoExposed) {
    return NativeVideoConsumerPreviewProgress::StaleGeneration;
  }
  state.pauseCallsAtPreviewQuiesceDone.store(
      state.pauseCalls.load(std::memory_order_acquire),
      std::memory_order_release);
  return NativeVideoConsumerPreviewProgress::Done;
}

NativePreviewFrameRequestStatus previewRequest(
    void* context, protocol::PreviewFrame command,
    NativePreviewFrameTarget target) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  if (command.targetSeconds != target.seconds()) {
    return NativePreviewFrameRequestStatus::Invalid;
  }
  if (state.failPreviewRequest.load(std::memory_order_acquire)) {
    state.previewRequests.fetch_add(1, std::memory_order_relaxed);
    return NativePreviewFrameRequestStatus::Failed;
  }
  std::lock_guard lock(state.previewMutex);
  const bool replaced = state.previewCommand.has_value();
  state.previewCommand = command;
  state.previewPresented.reset();
  const std::uint64_t call =
      state.previewRequests.fetch_add(1, std::memory_order_relaxed) + 1;
  if (call == 1) {
    state.firstPreviewRequestOrder.store(
        state.previewOrder.fetch_add(1, std::memory_order_relaxed) + 1,
        std::memory_order_release);
  }
  return replaced ? NativePreviewFrameRequestStatus::Replaced
                  : NativePreviewFrameRequestStatus::Accepted;
}

NativePreviewFramePumpProgress previewPump(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  std::lock_guard lock(state.previewMutex);
  state.previewPumps.fetch_add(1, std::memory_order_relaxed);
  if (state.failPreviewPump.load(std::memory_order_acquire)) {
    return NativePreviewFramePumpProgress::Failed;
  }
  if (!state.previewCommand.has_value()) {
    return NativePreviewFramePumpProgress::Idle;
  }
  const protocol::PreviewFrame command = *state.previewCommand;
  state.previewCommand.reset();
  if (state.dropPreviewPresentation.load(std::memory_order_acquire)) {
    state.previewPresented.reset();
    return NativePreviewFramePumpProgress::Idle;
  }
  state.previewPresented = protocol::PreviewPresented{
      command.stamp, command.generation, command.gesture, command.request,
      command.targetSeconds};
  return NativePreviewFramePumpProgress::Progress;
}

std::optional<protocol::PreviewPresented> takePreviewPresented(
    void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  std::lock_guard lock(state.previewMutex);
  auto result = state.previewPresented;
  state.previewPresented.reset();
  return result;
}

NativePreviewFrameCancelProgress stopPreview(
    void* context, protocol::Generation) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  std::lock_guard lock(state.previewMutex);
  state.previewCommand.reset();
  state.previewPresented.reset();
  state.previewStops.fetch_add(1, std::memory_order_relaxed);
  return state.previewStopFails.load(std::memory_order_acquire)
             ? NativePreviewFrameCancelProgress::Failed
             : NativePreviewFrameCancelProgress::Done;
}

NativeAudioSessionProgress audioStart(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.audioStartCalls.fetch_add(1, std::memory_order_relaxed);
  if (state.failStart.load(std::memory_order_acquire)) {
    return NativeAudioSessionProgress::Failed;
  }
  state.audioPhysicallyStarted.store(true, std::memory_order_release);
  state.audioStartedGeneration.store(state.audioExposed,
                                     std::memory_order_release);
  state.recordCommitLifecycle(CommitLifecycleEvent::AudioStart,
                              state.audioExposed);
  return NativeAudioSessionProgress::Done;
}

NativeAudioSessionProgress audioPaused(void* context, bool paused) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  const std::uint64_t call =
      state.pauseCalls.fetch_add(1, std::memory_order_relaxed) + 1;
  if (call == 1) {
    state.firstPreviewPauseOrder.store(
        state.previewOrder.fetch_add(1, std::memory_order_relaxed) + 1,
        std::memory_order_release);
  }
  state.pauseEntered.store(true, std::memory_order_release);
  while (state.blockPause.load(std::memory_order_acquire) &&
         !state.releasePause.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  if (state.failPause.load(std::memory_order_acquire)) {
    return NativeAudioSessionProgress::Failed;
  }
  if (state.quiesceFirstPause.load(std::memory_order_acquire) && call == 1) {
    return NativeAudioSessionProgress::Quiescing;
  }
  if (state.quiescePauseCall.load(std::memory_order_acquire) == call) {
    return NativeAudioSessionProgress::Quiescing;
  }
  state.clockGeneration.store(state.audioExposed, std::memory_order_release);
  state.clockValid.store(true, std::memory_order_release);
  state.clockCurrent.store(true, std::memory_order_release);
  state.clockRunning.store(!paused, std::memory_order_release);
  state.clockPublication.fetch_add(1, std::memory_order_acq_rel);
  if (paused) {
    state.recordCommitLifecycle(CommitLifecycleEvent::TargetPause,
                                state.audioExposed);
  }
  return NativeAudioSessionProgress::Done;
}

NativeAudioSessionProgress audioGain(void* context, float gain) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.gainCalls.fetch_add(1, std::memory_order_relaxed);
  state.lastGain.store(gain, std::memory_order_release);
  return NativeAudioSessionProgress::Done;
}

NativeAudioSessionProgress audioMuted(void* context, bool muted) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.muteCalls.fetch_add(1, std::memory_order_relaxed);
  state.lastMuted.store(muted, std::memory_order_release);
  return NativeAudioSessionProgress::Done;
}

NativeAudioSessionProgress audioStop(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  const std::uint64_t call =
      state.audioStopCalls.fetch_add(1, std::memory_order_relaxed) + 1;
  while (state.blockFirstAudioStop.load(std::memory_order_acquire) &&
         call == 1 &&
         !state.releaseFirstAudioStop.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  if (state.quiesceFirstAudioStop.load(std::memory_order_acquire) &&
      call == 1) {
    return NativeAudioSessionProgress::Quiescing;
  }
  state.clockRunning.store(false, std::memory_order_release);
  state.clockCurrent.store(true, std::memory_order_release);
  state.clockValid.store(true, std::memory_order_release);
  state.clockGeneration.store(state.audioExposed,
                              std::memory_order_release);
  state.clockPublication.fetch_add(1, std::memory_order_acq_rel);
  state.audioPhysicallyStarted.store(false, std::memory_order_release);
  return NativeAudioSessionProgress::Done;
}

media::NativeMediaClockSnapshot testClock(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  media::NativeMediaClockSnapshot result;
  result.publicationSerial =
      state.clockPublication.load(std::memory_order_acquire);
  result.generation =
      state.clockGeneration.load(std::memory_order_acquire);
  result.mediaSeconds =
      state.clockPosition.load(std::memory_order_acquire);
  result.exactPausedTarget = state.exactTarget;
  result.exactAudioPresentationStart = state.exactAudioStart;
  result.rate = state.sampledClockRate.load();
  result.requestedRate = 1.0;
  result.valid = state.clockValid.load(std::memory_order_acquire);
  result.running = state.clockRunning.load(std::memory_order_acquire);
  result.publicationCurrent =
      state.clockCurrent.load(std::memory_order_acquire);
  state.recordCommitLifecycle(CommitLifecycleEvent::ClockProof,
                              result.generation);
  return result;
}

bool queueObservations(std::shared_ptr<void> lifetime,
                       void* context) noexcept {
  require(lifetime != nullptr,
         "queued observation owns a lifetime ticket");
  auto& state = *static_cast<GraphState*>(context);
  state.observationQueueAttempts.fetch_add(1, std::memory_order_release);
  std::uint64_t remaining =
      state.observationRejectsRemaining.load(std::memory_order_acquire);
  while (remaining != 0 &&
         !state.observationRejectsRemaining.compare_exchange_weak(
             remaining, remaining - 1, std::memory_order_acq_rel,
             std::memory_order_acquire)) {
  }
  if (remaining != 0)
    return false;
  {
    std::lock_guard lock(state.observationMutex);
    state.queuedObservationTickets.emplace_back(std::move(lifetime));
  }
  state.observationQueues.fetch_add(1, std::memory_order_release);
  return true;
}

bool observePreviewBinding(
    void* context,
    const NativePreviewBinding& binding) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  const bool exact = state.assetContext != nullptr &&
                     binding.assetContext.get() ==
                         state.assetContext.get() &&
                     binding.descriptor.get() == state.descriptor.get() &&
                     binding.assetContext->descriptor().get() ==
                         state.descriptor.get() &&
                     binding.localPath ==
                         std::filesystem::path(
                             "/tmp/native-session-test.mov");
  const bool accepted =
      exact && !state.failPreviewConstruction.load(std::memory_order_acquire);
  state.previewBindingExact.store(exact, std::memory_order_release);
  state.previewBindingObservations.fetch_add(1,
                                             std::memory_order_release);
  return accepted;
}

NativeAudioSessionProgress audioSuspend(void* context) noexcept {
  auto& state = *static_cast<GraphState*>(context);
  state.audioSuspendCalls.fetch_add(1, std::memory_order_release);
  return NativeAudioSessionProgress::Done;
}

class FakeVideoPort final : public SessionVideoPort {
 public:
  explicit FakeVideoPort(GraphState* state) noexcept : state_(state) {}
  NativeVideoConsumerArmProgress armFirstGeneration(
      media::MediaGeneration generation) noexcept override {
    return armVideo(state_, generation);
  }
  media::MediaGeneration highestExposedGeneration() noexcept override {
    return videoHigh(state_);
  }
  std::uint64_t lastOutputEventSequence() noexcept override {
    return ::lastOutputEventSequence(state_);
  }
  std::uint64_t nextDueHostTicks() noexcept override {
    return nextVideoDueHostTicks(state_);
  }
  media::MediaTime lastPictureEnd() noexcept override {
    return state_->lastPictureEnd;
  }
  std::optional<NativeTrackedVideoEvent> takeOutputEvent() noexcept override {
    return ::takeOutputEvent(state_);
  }
  NativeVideoConsumerPreviewProgress quiesceForPreview(
      media::MediaGeneration generation) noexcept override {
    return ::quiesceForPreview(state_, generation);
  }

 private:
  GraphState* state_;
};

class FakeClockAuthority final : public SessionClockAuthority {
 public:
  explicit FakeClockAuthority(GraphState* state) noexcept : state_(state) {}
  NativeAudioSessionProgress start() noexcept override {
    return audioStart(state_);
  }
  NativeAudioSessionProgress setPaused(bool paused) noexcept override {
    return audioPaused(state_, paused);
  }
  NativeAudioSessionProgress setGain(float gain) noexcept override {
    return audioGain(state_, gain);
  }
  NativeAudioSessionProgress setMuted(bool muted) noexcept override {
    return audioMuted(state_, muted);
  }
  NativeAudioSessionProgress setRate(media::NativePlaybackRate,
                                     bool) noexcept override {
    return NativeAudioSessionProgress::Done;
  }
  NativeAudioSessionProgress stop() noexcept override {
    return audioStop(state_);
  }
  NativeAudioSessionProgress stopKeepingDevice() noexcept override {
    state_->audioStopsKeepingDevice.fetch_add(1, std::memory_order_relaxed);
    return audioStop(state_);
  }
  media::NativeMediaClockSnapshot visibleClock() const noexcept override {
    return testClock(state_);
  }
  media::MediaGeneration highestExposedGeneration() const noexcept override {
    return audioHigh(state_);
  }
  bool suspendsForPause() const noexcept override {
    return state_->observePauseSuspend;
  }
  NativeAudioSessionProgress suspendForPause() noexcept override {
    return audioSuspend(state_);
  }

 private:
  GraphState* state_;
};

class FakePreviewPort final : public SessionPreviewPort {
 public:
  explicit FakePreviewPort(GraphState* state) noexcept : state_(state) {}
  NativePreviewFrameRequestStatus request(
      protocol::PreviewFrame command,
      NativePreviewFrameTarget target) noexcept override {
    return previewRequest(state_, command, std::move(target));
  }
  NativePreviewFramePumpProgress pump() noexcept override {
    return previewPump(state_);
  }
  std::optional<protocol::PreviewPresented> takePresented() noexcept override {
    return takePreviewPresented(state_);
  }
  NativePreviewFrameCancelProgress stop(
      protocol::Generation generation) noexcept override {
    return stopPreview(state_, generation);
  }

 private:
  GraphState* state_;
};

NativeMediaSessionGraph makeGraph(void* context,
                                  NativeMediaSessionGraphRequest) noexcept {
  auto* holder = static_cast<std::shared_ptr<GraphState>*>(context);
  const auto state = *holder;
  state->factoryCalls.fetch_add(1, std::memory_order_relaxed);
  state->factoryEntered.store(true, std::memory_order_release);
  while (state->blockFactory.load(std::memory_order_acquire) &&
         !state->releaseFactory.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  NativeMediaSessionGraph graph;
  if (state->transportPath.empty()) graph.source = std::make_unique<FakeSource>(state);
  else graph.source = std::make_unique<MpegTsMediaSource>();
  graph.video =
      std::make_unique<FakeConsumer<media::NativeVideoConsumer>>(state, true);
  graph.audio =
      std::make_unique<FakeConsumer<media::NativeAudioConsumer>>(state, false);
  graph.videoPort = std::make_unique<FakeVideoPort>(state.get());
  graph.audioPort = std::make_unique<FakeClockAuthority>(state.get());
  return graph;
}

std::uint64_t ticks(void*) noexcept { return 1; }

std::unique_ptr<NativeMediaSession> sessionFor(
    std::shared_ptr<GraphState>* state,
    std::shared_ptr<NativeMediaSessionWake>* wakeOut = nullptr,
    bool bindObservations = true, bool realtimeDeadline = false) {
  auto wake = NativeMediaSessionWake::create();
  NativeMediaSessionDependencies dependencies;
  dependencies.graphFactory = &makeGraph;
  dependencies.graphFactoryContext = state;
  dependencies.externalLifetime = *state;
  dependencies.wake = wake;
  dependencies.videoOutput = std::make_shared<NullOutput>();
  dependencies.previewOutput = std::make_shared<NullPreviewOutput>();
  dependencies.hostClock = {&ticks, nullptr, 1'000};
  if (realtimeDeadline) dependencies.hostClock = {
      [](void*) noexcept -> std::uint64_t {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
      }, nullptr, 1'000'000'000};
  auto result = NativeMediaSession::create(
      {{1}, (*state)->transportPath.empty()
                ? std::filesystem::path("/tmp/native-session-test.mov")
                : (*state)->transportPath},
      std::move(dependencies));
  require(result != nullptr, "test session creates");
  NativeMediaSessionTestPreview preview;
  preview.port = std::make_unique<FakePreviewPort>(state->get());
  if ((*state)->observePreviewBinding) {
    preview.observeBinding = &observePreviewBinding;
    preview.observerContext = state->get();
  }
  NativeMediaSessionTestAccess::installPreview(*result, std::move(preview));
  if (bindObservations) {
    expect(result->bindObservationEdge(
               {std::make_shared<int>(1), &queueObservations,
                state->get()}),
           "test observation edge binds before Prepare");
  }
  if (wakeOut != nullptr) {
    *wakeOut = std::move(wake);
  }
  return result;
}

template <typename Fact>
Fact waitFact(NativeMediaSession& session, const char* message,
              bool* admissionRouteChoice = nullptr) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(session);
    bool ready = false;
    if constexpr (std::is_same_v<Fact,
                                 NativeMediaSessionRunStateApplied>) {
      ready = facts.observationPending;
    } else if constexpr (std::is_same_v<Fact, protocol::CommitReady>) {
      ready = facts.commitReadyPending;
    } else {
      ready = facts.factPending;
    }
    if (!ready) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      continue;
    }
    NativeMediaSessionObservations observations = session.takeObservations();
    if (admissionRouteChoice) *admissionRouteChoice = observations.admissionRouteChoice;
    if constexpr (std::is_same_v<Fact,
                                 NativeMediaSessionRunStateApplied>) {
      if (observations.runStateApplied.has_value()) {
        return *observations.runStateApplied;
      }
    } else if constexpr (std::is_same_v<Fact, protocol::CommitReady>) {
      if (observations.commitReady.has_value()) {
        return *observations.commitReady;
      }
    } else {
      if (observations.lifecycle.has_value()) {
        if (auto* expected = std::get_if<Fact>(&*observations.lifecycle)) {
          return *expected;
        }
        fail(message);
      }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  fail(message);
}

template <typename Predicate>
NativeMediaSessionObservations waitObservations(
    NativeMediaSession& session, Predicate predicate,
    const char* message) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (!NativeMediaSessionTestAccess::facts(session).observationPending) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
      continue;
    }
    NativeMediaSessionObservations observations =
        session.takeObservations();
    if (predicate(observations)) {
      return observations;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  fail(message);
}

template <typename Predicate>
void waitUntil(Predicate predicate, const char* message) {
  if (!::waitUntil(predicate, std::chrono::seconds(5), [] {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      })) {
    fail(message);
  }
}

protocol::Prepare prepareCommand(double seconds = 0.5) {
  return {{{1}, {1}}, {1}, {7}, seconds};
}

NativeMediaSessionCommandStatus prepare(
    NativeMediaSession& session, protocol::Prepare command) {
  const auto preflight = NativeMediaSession::preflightInitialPosition(secondsTime(
      command.initialPositionSeconds));
  if (!preflight.has_value()) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  return session.prepare(command, *preflight);
}

protocol::Stop stopCommand(std::uint64_t serial = 2) {
  return {{{1}, {serial}}, {9}};
}

protocol::CommitSeek commitCommand(std::uint64_t serial = 3,
                                   std::uint64_t targetGeneration = 8,
                                   double seconds = 2.0) {
  return {{{1}, {serial}}, {7}, {targetGeneration}, {1}, {1}, seconds};
}

void publishCommitDraw(GraphState& state, std::uint64_t generation,
                       std::uint64_t sequence, double seconds) {
  std::lock_guard lock(state.videoEventMutex);
  NativeTrackedVideoEvent event;
  event.kind = NativeTrackedVideoEventKind::FrameDrawn;
  event.generation = generation;
  event.eventSequence = sequence;
  event.timing.generation = generation;
  event.timing.presentationTime = CMTimeMakeWithSeconds(seconds, 600);
  event.timing.duration = CMTimeMake(20, 600);
  state.videoEvent = event;
}

}  // namespace
