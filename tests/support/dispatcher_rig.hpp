#pragma once

// The fake source, fake consumers and rig the dispatcher tests drive, shared
// by native_media_dispatcher_test.cpp and the bug-property tests.

#include "media/audio_track_admission.hpp"
#include "media/native_media_dispatcher.hpp"

#include "expect.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace wam::media;

class TestPayload final : public MediaPayloadStorage {
 public:
  TestPayload(std::uint8_t value,
              std::shared_ptr<std::atomic<std::uint64_t>> destructions,
              std::shared_ptr<std::atomic<std::uint64_t>> byteSizeCalls =
                  nullptr)
      : bytes_{std::byte{value}, std::byte{value}, std::byte{value},
               std::byte{value}},
        destructions_(std::move(destructions)),
        byte_size_calls_(std::move(byteSizeCalls)) {}

  ~TestPayload() override {
    destructions_->fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] std::size_t byteSize() const noexcept override {
    if (byte_size_calls_ != nullptr) {
      byte_size_calls_->fetch_add(1, std::memory_order_relaxed);
    }
    return bytes_.size();
  }

  [[nodiscard]] std::span<const std::byte>
  contiguousBytes() const noexcept override {
    return bytes_;
  }

  [[nodiscard]] bool copyBytes(
      std::size_t offset,
      std::span<std::byte> destination) const noexcept override {
    if (offset > bytes_.size() ||
        destination.size() > bytes_.size() - offset) {
      return false;
    }
    for (std::size_t index = 0; index < destination.size(); ++index) {
      destination[index] = bytes_[offset + index];
    }
    return true;
  }

 protected:
  [[nodiscard]] std::optional<NativePayloadKind>
  nativePayloadKind() const noexcept override {
    return std::nullopt;
  }

  [[nodiscard]] const void* borrowedNativePayload() const noexcept override {
    return nullptr;
  }

 private:
  std::array<std::byte, 4> bytes_{};
  std::shared_ptr<std::atomic<std::uint64_t>> destructions_;
  std::shared_ptr<std::atomic<std::uint64_t>> byte_size_calls_;
};

MediaTrackDescriptor videoTrack() {
  MediaVideoFormat format;
  format.codedWidth = 640;
  format.codedHeight = 360;
  format.displayWidth = 640;
  format.displayHeight = 360;
  format.bitsPerComponent = 8;
  format.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;

  MediaTrackDescriptor track;
  track.id = 1;
  track.kind = MediaTrackKind::Video;
  track.codec = MediaCodec::H264;
  track.timeBase = {1, 1000};
  track.duration = {10, 1};
  track.video = format;
  return track;
}

MediaTrackDescriptor audioTrack(double sampleRate = 48'000.0) {
  MediaAudioFormat format;
  format.sampleRate = sampleRate;
  format.channels = 2;
  format.formatTag = 0x61616320U;
  format.framesPerPacket = 1024;

  MediaTrackDescriptor track;
  track.id = 2;
  track.kind = MediaTrackKind::Audio;
  track.codec = MediaCodec::Aac;
  track.timeBase = {1, static_cast<std::int32_t>(sampleRate)};
  track.duration = {10, 1};
  track.audio = format;
  return track;
}

std::shared_ptr<const MediaSourceDescriptor> descriptor() {
  auto value = std::make_shared<MediaSourceDescriptor>();
  value->duration = {10, 1};
  value->inventory.video = 1;
  value->inventory.audio = 1;
  value->inventory.total = 2;
  value->tracks.push_back(videoTrack());
  value->tracks.push_back(audioTrack());
  value->selectedVideo = 1;
  value->selectedAudio = 2;
  return value;
}

class TestPreparedContext final : public MediaSourcePreparedContext {
 public:
  TestPreparedContext(
      MediaSourceBackendKind backendKind, std::filesystem::path path,
      const MediaSourceOpenOptions& options,
      std::shared_ptr<const MediaSourceDescriptor> descriptor) noexcept
      : MediaSourcePreparedContext(backendKind, std::move(path), options,
                                   std::move(descriptor)) {}
};

MediaSample sample(
    MediaSampleKind kind, MediaTrackId track, std::uint8_t value,
    const std::shared_ptr<std::atomic<std::uint64_t>>& destructions,
    MediaGeneration generation = 1,
    std::shared_ptr<std::atomic<std::uint64_t>> byteSizeCalls = nullptr) {
  MediaSample result;
  result.generation = generation;
  result.track = track;
  result.kind = kind;
  result.presentationTime = {0, 1000};
  result.decodeTime = {0, 1000};
  result.duration = {40, 1000};
  result.keyFrame = kind == MediaSampleKind::EncodedVideo;
  result.sampleCount = 1;
  result.payload = MediaPayloadLease(
      std::make_shared<TestPayload>(value, destructions,
                                    std::move(byteSizeCalls)));
  return result;
}

class FakeSource final : public MediaSource {
 public:
  FakeSource(std::shared_ptr<const MediaSourceDescriptor> descriptor,
             std::vector<MediaSourceReadResult> events)
      : descriptor_(std::move(descriptor)), events_(std::move(events)) {}

  [[nodiscard]] bool
  armOperation(MediaGeneration generation) noexcept override {
    ++armCalls;
    armAttempts.push_back(generation);
    if (generation == 0 || armedGeneration != 0 ||
        generation <= generationHighWater) {
      return false;
    }
    generationHighWater = generation;
    cancelledGeneration.store(0, std::memory_order_release);
    armedGeneration = generation;
    sourceOperationGeneration.store(generation, std::memory_order_release);
    if (observedDispatcher != nullptr) {
      dispatcherOperationAtArmCommit =
          observedDispatcher->stats().operationGeneration;
    }
    if (cancelAtArmCommit && observedDispatcher != nullptr) {
      // Deterministic interleaving: the source arm is fully committed and
      // externally cancellable, but the matching operation has not entered.
      observedDispatcher->requestCancel(generation - 1);
      observedDispatcher->requestCancel(generation + 1);
      observedDispatcher->requestCancel(0);
      observedDispatcher->requestCancel(generation);
    }
    return true;
  }

  [[nodiscard]] MediaSourceOpenOutcome openLocalFile(
      const std::filesystem::path& path,
      const MediaSourceOpenOptions& options,
      MediaGeneration generation) override {
    ++openCalls;
    if (observedDispatcher != nullptr) {
      dispatcherOperationAtOpenEntry =
          observedDispatcher->stats().operationGeneration;
    }
    if (!consumeArm(generation)) {
      ++unarmedOperationEntries;
      return {};
    }
    if (operationCancelled(generation)) {
      currentGeneration = generation;
      open = false;
      sourceOperationGeneration.store(0, std::memory_order_release);
      MediaSourceOpenOutcome cancelled;
      cancelled.status = MediaSourceOpenStatus::Cancelled;
      cancelled.generation = generation;
      return cancelled;
    }
    currentGeneration = generation;
    open = openStatus == MediaSourceOpenStatus::Ready;
    MediaSourceOpenOutcome result;
    result.status = openStatus;
    result.generation = generation;
    result.actualDecodeStart = openActualDecodeStart;
    if (!open) {
      result.error = openError;
      result.refusal = openRefusal;
    }
    lastOpenOptions = options;
    lastOpenPath = path;
    if (open) {
      result.descriptor = descriptor_;
      std::shared_ptr<const MediaSourceDescriptor> contextDescriptor =
          contextUsesClonedDescriptor
              ? std::make_shared<const MediaSourceDescriptor>(*descriptor_)
              : descriptor_;
      preparedContext = std::make_shared<const TestPreparedContext>(
          MediaSourceBackendKind::AVFoundation, path, options,
          std::move(contextDescriptor));
      if (!omitPreparedContext) {
        result.preparedContext = preparedContext;
      }
      if (!omitOpenAudioWindow) {
        const MediaTime target = options.initialPosition
                                     ? options.initialPosition->target
                                     : MediaTime{0, 1};
        const MediaSeekMode mode = options.initialPosition
                                       ? options.initialPosition->mode
                                       : MediaSeekMode::Accurate;
        result.audioWindow = openAudioWindow.value_or(
            defaultAudioWindow(target, mode, result.actualDecodeStart));
      }
    } else {
      sourceOperationGeneration.store(0, std::memory_order_release);
    }
    return result;
  }

  std::vector<std::shared_ptr<const MediaSourceDescriptor>> retryDescriptors;
  std::vector<MediaTrackId> rejectedTracks;
  bool retrySupported{true};
  [[nodiscard]] bool supportsAudioTrackRetry() const noexcept override {
    return retrySupported;
  }
  MediaSourceOpenOutcome retryAudioTrack(
      const std::filesystem::path& path, const MediaSourceOpenOptions& options,
      MediaGeneration generation, MediaTrackId rejected) override {
    expect(!options.selection.preferredAudio, "explicit requests never retry source");
    rejectedTracks.push_back(rejected);
    close();
    if (rejectedTracks.size() > retryDescriptors.size()) {
      MediaSourceOpenOutcome out;
      out.status = MediaSourceOpenStatus::Unsupported;
      out.generation = generation;
      out.error = "all candidates exhausted";
      out.refusal = MediaRefusalClass::AudioTrackRetryExhausted;
      return out;
    }
    descriptor_ = retryDescriptors[rejectedTracks.size()-1];
    armedGeneration = generation;
    sourceOperationGeneration.store(generation, std::memory_order_release);
    return openLocalFile(path, options, generation);
  }

  [[nodiscard]] MediaSourceSeekOutcome seek(
      const MediaSourceSeekRequest& request) override {
    ++seekCalls;
    if (observedDispatcher != nullptr) {
      dispatcherOperationAtSeekEntry =
          observedDispatcher->stats().operationGeneration;
    }
    if (!consumeArm(request.generation)) {
      ++unarmedOperationEntries;
      return {};
    }
    if (order != nullptr) {
      seekOrder = ++*order;
    }
    if (operationCancelled(request.generation)) {
      currentGeneration = request.generation;
      open = false;
      sourceOperationGeneration.store(0, std::memory_order_release);
      MediaSourceSeekOutcome cancelled;
      cancelled.generation = request.generation;
      return cancelled;
    }
    if (!seekAccepted) {
      sourceOperationGeneration.store(currentGeneration,
                                      std::memory_order_release);
      MediaSourceSeekOutcome rejected;
      rejected.generation = request.generation;
      rejected.actualDecodeStart = request.target;
      return rejected;
    }
    currentGeneration = request.generation;
    MediaSourceSeekOutcome result;
    result.accepted = true;
    result.generation = request.generation;
    result.actualDecodeStart = seekActualDecodeStart.value_or(request.target);
    if (replacePreparedContextOnSeek) {
      preparedContext = std::make_shared<const TestPreparedContext>(
          MediaSourceBackendKind::AVFoundation, lastOpenPath,
          *lastOpenOptions, descriptor_);
    }
    if (!omitPreparedContextOnSeek) {
      result.preparedContext = preparedContext;
    }
    if (!omitSeekAudioWindow) {
      result.audioWindow = seekAudioWindow.value_or(defaultAudioWindow(
          request.target, request.mode, result.actualDecodeStart));
    }
    return result;
  }

  [[nodiscard]] MediaSourceReadResult readNext(
      MediaGeneration expectedGeneration) override {
    ++readCalls;
    if (duringRead) duringRead();
    if (expectedGeneration != currentGeneration) {
      return MediaSourceCancelled{expectedGeneration};
    }
    if (nextEvent == events_.size()) {
      return MediaSourceExhausted{expectedGeneration};
    }
    return std::move(events_[nextEvent++]);
  }

  void requestCancel(MediaGeneration generation) noexcept override {
    if (order != nullptr && firstCancelOrder == 0) {
      firstCancelOrder = ++*order;
    }
    cancelGenerations.push_back(generation);
    if (generation != 0 &&
        sourceOperationGeneration.load(std::memory_order_acquire) ==
            generation) {
      cancelledGeneration.store(generation, std::memory_order_release);
      effectiveCancelGenerations.push_back(generation);
    }
  }

  void close() noexcept override {
    if (order != nullptr && firstCloseOrder == 0) {
      firstCloseOrder = ++*order;
    }
    ++closeCalls;
    open = false;
    preparedContext.reset();
    armedGeneration = 0;
    sourceOperationGeneration.store(0, std::memory_order_release);
  }

  [[nodiscard]] MediaSourceStats stats() const noexcept override {
    MediaSourceStats result;
    result.open = open;
    result.cancelled = operationCancelled(
        sourceOperationGeneration.load(std::memory_order_acquire));
    result.generation = generationHighWater;
    result.operationGeneration =
        sourceOperationGeneration.load(std::memory_order_acquire);
    result.samplesEmitted = readCalls;
    return result;
  }

  [[nodiscard]] const std::shared_ptr<const MediaSourceDescriptor>&
  admittedDescriptor() const noexcept {
    return descriptor_;
  }

  MediaSourceOpenStatus openStatus{MediaSourceOpenStatus::Ready};
  std::string openError;  // returned with a non-Ready openStatus
  MediaRefusalClass openRefusal{MediaRefusalClass::None};
  bool seekAccepted{true};
  MediaTime openActualDecodeStart{0, 1000};
  std::optional<MediaTime> seekActualDecodeStart;
  std::optional<MediaSourceOpenOptions> lastOpenOptions;
  std::filesystem::path lastOpenPath;
  std::shared_ptr<const MediaSourcePreparedContext> preparedContext;
  bool omitPreparedContext{false};
  bool contextUsesClonedDescriptor{false};
  bool omitPreparedContextOnSeek{false};
  bool replacePreparedContextOnSeek{false};
  bool omitOpenAudioWindow{false};
  bool omitSeekAudioWindow{false};
  std::optional<MediaAudioGenerationWindow> openAudioWindow;
  std::optional<MediaAudioGenerationWindow> seekAudioWindow;
  bool open{false};
  MediaGeneration currentGeneration{0};
  MediaGeneration generationHighWater{0};
  MediaGeneration armedGeneration{0};
  std::atomic<MediaGeneration> sourceOperationGeneration{0};
  std::atomic<MediaGeneration> cancelledGeneration{0};
  std::uint64_t armCalls{0};
  std::uint64_t openCalls{0};
  std::uint64_t seekCalls{0};
  std::function<void()> duringRead;
  std::uint64_t readCalls{0};
  std::uint64_t closeCalls{0};
  std::uint64_t unarmedOperationEntries{0};
  std::vector<MediaGeneration> armAttempts;
  std::vector<MediaGeneration> cancelGenerations;
  std::vector<MediaGeneration> effectiveCancelGenerations;
  NativeMediaDispatcher* observedDispatcher{nullptr};
  bool cancelAtArmCommit{false};
  MediaGeneration dispatcherOperationAtArmCommit{0};
  MediaGeneration dispatcherOperationAtOpenEntry{0};
  MediaGeneration dispatcherOperationAtSeekEntry{0};
  int* order{nullptr};
  int seekOrder{0};
  int firstCancelOrder{0};
  int firstCloseOrder{0};

 private:
  [[nodiscard]] MediaAudioGenerationWindow defaultAudioWindow(
      MediaTime target, MediaSeekMode mode,
      MediaTime actualDecodeStart) const noexcept {
    if (descriptor_ == nullptr || !descriptor_->selectedAudio) {
      return {};
    }
    const MediaTrackDescriptor* track =
        findMediaTrack(*descriptor_, *descriptor_->selectedAudio);
    if (track == nullptr || !track->audio ||
        track->audio->sampleRate != 48'000.0) {
      return {};
    }
    MediaAudioGenerationWindow result;
    if (mode == MediaSeekMode::Accurate) {
      const auto boundary = audioFrameAtOrAfter(target, 48'000);
      if (!boundary) {
        return {};
      }
      result.decodeStart = *boundary;
      result.presentationStart = *boundary;
    } else {
      result.decodeStart = actualDecodeStart;
      result.presentationStart = actualDecodeStart;
    }
    result.startsAtStreamOrigin =
        result.decodeStart == MediaTime{0, 1};
    return result;
  }

  [[nodiscard]] bool consumeArm(MediaGeneration generation) noexcept {
    if (armedGeneration != generation ||
        sourceOperationGeneration.load(std::memory_order_acquire) !=
            generation) {
      return false;
    }
    armedGeneration = 0;
    return true;
  }

  [[nodiscard]] bool
  operationCancelled(MediaGeneration generation) const noexcept {
    return generation != 0 &&
           cancelledGeneration.load(std::memory_order_acquire) == generation;
  }

  std::shared_ptr<const MediaSourceDescriptor> descriptor_;
  std::vector<MediaSourceReadResult> events_;
  std::size_t nextEvent{0};
};

template <typename Result>
Result scripted(const std::vector<Result>& values, std::size_t& cursor,
                Result fallback) {
  // A test may clear the script after the cursor advanced; past the end
  // means the fallback, never an out-of-bounds read.
  if (cursor >= values.size()) {
    return fallback;
  }
  return values[cursor++];
}

struct FakeConsumerState {
  bool allowOpenReset{false};
  bool writesSilence{false};
  unsigned openResets{0};
  NativeMediaConsumeResult configureResult{NativeMediaConsumeResult::Accepted};
  NativeMediaConsumeResult capacityResult{NativeMediaConsumeResult::Accepted};
  NativeMediaConsumeResult discontinuityResult{
      NativeMediaConsumeResult::Accepted};
  NativeMediaConsumeResult endResult{NativeMediaConsumeResult::Drained};
  std::vector<NativeMediaConsumeResult> sampleResults;
  std::vector<NativeMediaConsumerProgress> drainResults;
  std::vector<NativeMediaConsumerProgress> flushResults;
  std::vector<NativeMediaConsumerProgress> cancelResults;
  std::vector<NativeMediaConsumerProgress> retireResults;
  std::vector<NativeMediaConsumerProgress> closeResults;
  std::size_t sampleCursor{0};
  std::size_t drainCursor{0};
  std::size_t flushCursor{0};
  std::size_t cancelCursor{0};
  std::size_t retireCursor{0};
  std::size_t closeCursor{0};
  bool takeOnBackpressure{false};
  bool acceptWithoutTake{false};
  MediaTrackId configuredTrack{0};
  MediaGeneration configuredGeneration{0};
  std::optional<NativeMediaGenerationTimeline> configuredTimeline;
  std::uint64_t configureCalls{0};
  std::uint64_t capacityCalls{0};
  std::uint64_t sampleCalls{0};
  std::uint64_t discontinuityCalls{0};
  std::uint64_t endCalls{0};
  std::uint64_t drainCalls{0};
  std::uint64_t flushCalls{0};
  std::uint64_t cancelCalls{0};
  std::uint64_t retireCalls{0};
  std::uint64_t closeCalls{0};
  std::vector<std::uint8_t> acceptedBytes;
  std::vector<std::pair<MediaGeneration, MediaGeneration>> flushGenerations;
  std::vector<NativeMediaGenerationTimeline> flushTimelines;
  std::vector<MediaGeneration> cancelGenerations;
  std::vector<std::pair<MediaGeneration, MediaGeneration>> retireGenerations;
  int* order{nullptr};
  int firstFlushOrder{0};
  int firstRetireOrder{0};
  std::shared_ptr<std::atomic<std::uint64_t>> observedDestructions;
  bool payloadReleasedAtFirstRetire{false};
  // Runs inside configure(), on whichever thread the dispatcher configured
  // this port from. It exists to hold one port inside configure() while the
  // peer port is configured concurrently, so a test can land an owner-visible
  // event in the middle of the parallel configure window.
  std::function<void()> configureHook;
  // Written to the error out-parameter of a configure() or trySample() that
  // refuses (anything but Accepted or Backpressure), when non-empty.
  std::string refusalText;
  // What the port's failureText() reports (its own latched gate text).
  std::string latchedFailureText;
};

void reportRefusal(const FakeConsumerState& state,
                   NativeMediaConsumeResult result, std::string* error) {
  if (error != nullptr && !state.refusalText.empty() &&
      result != NativeMediaConsumeResult::Accepted &&
      result != NativeMediaConsumeResult::Backpressure) {
    *error = state.refusalText;
  }
}

NativeMediaConsumeResult configureConsumer(
    FakeConsumerState& state, const MediaTrackDescriptor& track,
    MediaGeneration generation,
    const NativeMediaGenerationTimeline& timeline,
    std::string* error = nullptr) {
  ++state.configureCalls;
  state.configuredTrack = track.id;
  state.configuredGeneration = generation;
  state.configuredTimeline = timeline;
  if (state.configureHook) {
    state.configureHook();
  }
  reportRefusal(state, state.configureResult, error);
  return state.configureResult;
}

NativeMediaConsumeResult capacityConsumer(FakeConsumerState& state) {
  ++state.capacityCalls;
  return state.capacityResult;
}

NativeMediaConsumeResult sampleConsumer(
    FakeConsumerState& state, NativeMediaSampleDelivery& delivery,
    std::string* error = nullptr) {
  ++state.sampleCalls;
  const NativeMediaConsumeResult result =
      scripted(state.sampleResults, state.sampleCursor,
               NativeMediaConsumeResult::Accepted);
  reportRefusal(state, result, error);
  if (result == NativeMediaConsumeResult::Backpressure &&
      state.takeOnBackpressure) {
    static_cast<void>(delivery.take());
    return result;
  }
  if (result == NativeMediaConsumeResult::Accepted &&
      !state.acceptWithoutTake) {
    MediaSample owned = delivery.take();
    const auto bytes = owned.payload.contiguousBytes();
    if (!bytes.empty()) {
      state.acceptedBytes.push_back(std::to_integer<std::uint8_t>(bytes[0]));
    }
  }
  return result;
}

NativeMediaConsumerProgress drainConsumer(FakeConsumerState& state) {
  ++state.drainCalls;
  return scripted(state.drainResults, state.drainCursor,
                   NativeMediaConsumerProgress::Done);
}

NativeMediaConsumerProgress flushConsumer(
    FakeConsumerState& state, MediaGeneration retired,
    MediaGeneration next, const NativeMediaGenerationTimeline& timeline) {
  ++state.flushCalls;
  state.flushGenerations.emplace_back(retired, next);
  state.flushTimelines.push_back(timeline);
  if (state.order != nullptr && state.firstFlushOrder == 0) {
    state.firstFlushOrder = ++*state.order;
  }
  return scripted(state.flushResults, state.flushCursor,
                   NativeMediaConsumerProgress::Done);
}

NativeMediaConsumerProgress cancelConsumer(FakeConsumerState& state,
                                           MediaGeneration generation) {
  ++state.cancelCalls;
  state.cancelGenerations.push_back(generation);
  return scripted(state.cancelResults, state.cancelCursor,
                   NativeMediaConsumerProgress::Done);
}

NativeMediaConsumerProgress retireConsumer(
    FakeConsumerState& state, MediaGeneration retired,
    MediaGeneration invalidation) {
  ++state.retireCalls;
  state.retireGenerations.emplace_back(retired, invalidation);
  if (state.order != nullptr && state.firstRetireOrder == 0) {
    state.firstRetireOrder = ++*state.order;
  }
  if (state.retireCalls == 1 && state.observedDestructions != nullptr) {
    state.payloadReleasedAtFirstRetire =
        state.observedDestructions->load(std::memory_order_relaxed) != 0;
  }
  return scripted(state.retireResults, state.retireCursor,
                   NativeMediaConsumerProgress::Done);
}

NativeMediaConsumerProgress closeConsumer(FakeConsumerState& state) {
  ++state.closeCalls;
  return scripted(state.closeResults, state.closeCursor,
                   NativeMediaConsumerProgress::Done);
}

class FakeVideoConsumer final : public NativeVideoConsumer {
 public:
  explicit FakeVideoConsumer(std::shared_ptr<FakeConsumerState> state)
      : state_(std::move(state)) {}

  NativeMediaConsumeResult configure(const MediaTrackDescriptor& track,
                                     MediaGeneration generation,
                                     const NativeMediaGenerationTimeline&
                                         timeline,
                                     std::string* error) override {
    return configureConsumer(*state_, track, generation, timeline, error);
  }
  NativeMediaConsumeResult capacity(MediaGeneration) override {
    return capacityConsumer(*state_);
  }
  NativeMediaConsumeResult trySample(NativeMediaSampleDelivery& delivery,
                                     std::string* error) override {
    return sampleConsumer(*state_, delivery, error);
  }
  NativeMediaConsumeResult discontinuity(const MediaDiscontinuity&,
                                          std::string*) override {
    ++state_->discontinuityCalls;
    return state_->discontinuityResult;
  }
  NativeMediaConsumeResult endOfStream(const MediaEndOfStream&,
                                       std::string*) override {
    ++state_->endCalls;
    return state_->endResult;
  }
  NativeMediaConsumerProgress drain(MediaGeneration, std::string*) override {
    return drainConsumer(*state_);
  }
  NativeMediaConsumerProgress cancel(MediaGeneration generation) noexcept
      override {
    return cancelConsumer(*state_, generation);
  }
  NativeMediaConsumerProgress flush(MediaGeneration retired,
                                    MediaGeneration next,
                                    const NativeMediaGenerationTimeline&
                                        timeline) noexcept override {
    return flushConsumer(*state_, retired, next, timeline);
  }
  NativeMediaConsumerProgress retire(MediaGeneration retired,
                                     MediaGeneration invalidation) noexcept
      override {
    return retireConsumer(*state_, retired, invalidation);
  }
  NativeMediaConsumerProgress close() noexcept override {
    return closeConsumer(*state_);
  }
  [[nodiscard]] const std::string& failureText() const noexcept override {
    return state_->latchedFailureText;
  }

 private:
  std::shared_ptr<FakeConsumerState> state_;
};

class FakeAudioConsumer final : public NativeAudioConsumer {
 public:
  explicit FakeAudioConsumer(std::shared_ptr<FakeConsumerState> state)
      : state_(std::move(state)) {}

  NativeMediaConsumeResult configure(const MediaTrackDescriptor& track,
                                     MediaGeneration generation,
                                     const NativeMediaGenerationTimeline&
                                         timeline,
                                     std::string* error) override {
    return configureConsumer(*state_, track, generation, timeline, error);
  }
  bool resetRejectedConfiguration(MediaGeneration generation) noexcept override {
    expect(state_->configuredGeneration == generation, "retry retires exact configured generation");
    if (!state_->allowOpenReset) return false;
    ++state_->openResets;
    return closeConsumer(*state_) == NativeMediaConsumerProgress::Done;
  }
  NativeMediaConsumeResult capacity(MediaGeneration) override {
    return capacityConsumer(*state_);
  }
  NativeMediaConsumeResult trySample(NativeMediaSampleDelivery& delivery,
                                     std::string* error) override {
    return sampleConsumer(*state_, delivery, error);
  }
  NativeMediaConsumeResult discontinuity(const MediaDiscontinuity&,
                                          std::string*) override {
    ++state_->discontinuityCalls;
    return state_->discontinuityResult;
  }
  NativeMediaConsumeResult endOfStream(const MediaEndOfStream&,
                                       std::string*) override {
    ++state_->endCalls;
    return state_->endResult;
  }
  NativeMediaConsumerProgress drain(MediaGeneration, std::string*) override {
    return drainConsumer(*state_);
  }
  NativeMediaConsumerProgress cancel(MediaGeneration generation) noexcept
      override {
    return cancelConsumer(*state_, generation);
  }
  NativeMediaConsumerProgress flush(MediaGeneration retired,
                                    MediaGeneration next,
                                    const NativeMediaGenerationTimeline&
                                        timeline) noexcept override {
    return flushConsumer(*state_, retired, next, timeline);
  }
  NativeMediaConsumerProgress retire(MediaGeneration retired,
                                     MediaGeneration invalidation) noexcept
      override {
    return retireConsumer(*state_, retired, invalidation);
  }
  NativeMediaConsumerProgress close() noexcept override {
    return closeConsumer(*state_);
  }
  [[nodiscard]] const std::string& failureText() const noexcept override {
    return state_->latchedFailureText;
  }
  [[nodiscard]] bool writesSilence() const noexcept override {
    return state_->writesSilence;
  }

 private:
  std::shared_ptr<FakeConsumerState> state_;
};

struct TestRig {
  std::unique_ptr<NativeMediaDispatcher> dispatcher;
  FakeSource* source{nullptr};
  std::shared_ptr<FakeConsumerState> video;
  std::shared_ptr<FakeConsumerState> audio;
};

TestRig makeRigWithDescriptor(
    std::shared_ptr<const MediaSourceDescriptor> sourceDescriptor,
    std::vector<MediaSourceReadResult> events) {
  auto source = std::make_unique<FakeSource>(std::move(sourceDescriptor),
                                             std::move(events));
  FakeSource* sourcePointer = source.get();
  auto video = std::make_shared<FakeConsumerState>();
  auto audio = std::make_shared<FakeConsumerState>();
  auto dispatcher = std::make_unique<NativeMediaDispatcher>(
      std::move(source), std::make_unique<FakeVideoConsumer>(video),
      std::make_unique<FakeAudioConsumer>(audio));
  return {std::move(dispatcher), sourcePointer, std::move(video),
          std::move(audio)};
}

TestRig makeRig(std::vector<MediaSourceReadResult> events) {
  return makeRigWithDescriptor(descriptor(), std::move(events));
}

MediaSourceOpenOptions requiredAvOptions() {
  MediaSourceOpenOptions options;
  options.selection.requireVideo = true;
  options.selection.requireAudio = true;
  return options;
}

void openRig(TestRig& rig) {
  const NativeMediaDispatcherOpenOutcome opened = rig.dispatcher->openLocalFile(
      "fixture.mp4", requiredAvOptions(), 1);
  const NativeMediaGenerationTimeline expected{
      1, MediaSeekMode::Accurate, {0, 1}, {0, 1000}, {0, 1}, true,
      {{0, 1}, {0, 1}, true}};
  require(opened.status == NativeMediaDispatcherOpenStatus::Ready &&
             opened.generation == 1 && opened.timeline == expected &&
             rig.dispatcher->timeline() == expected &&
             rig.dispatcher->preparedContext() != nullptr &&
             rig.dispatcher->preparedContext().get() ==
                 rig.source->preparedContext.get() &&
             rig.dispatcher->preparedContext()->descriptor().get() ==
                 rig.dispatcher->descriptor().get(),
         "dispatcher opens one exact source generation and retains its "
         "prepared identity");
  expect(rig.video->configuredTrack == 1 &&
             rig.audio->configuredTrack == 2 &&
             rig.video->configuredGeneration == 1 &&
             rig.audio->configuredGeneration == 1 &&
             rig.video->configuredTimeline == expected &&
             rig.audio->configuredTimeline == expected,
         "selected descriptors and exact generation reach typed consumers");
}

}  // namespace
