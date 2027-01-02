#include "media/native_audio_benchmark.hpp"
#include "media/native_late_frame_trace.hpp"
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
#include <mach/mach_time.h>
#endif
#include "media/audio_track_admission.hpp"
#include "media/native_seek_progress.hpp"
#include "native_media_session.hpp"

#include "native_presentation_admission.hpp"

#include "native_audio_sample_rates.hpp"
#include "native_silent_timebase.hpp"
#include "native_video_limits.hpp"

#include "media/native_media_dispatcher.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dispatch/dispatch.h>
#include <string>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace wam::macos {
namespace {

using media::MediaGeneration;
namespace protocol = media::native_playback;
using CommitPhase = NativeMediaSessionCommitPhase;

// The two commit edges written under `mutex` (acceptance and Stop's reset)
// cannot take the runtime refusal path, which publishes a failure under that
// same mutex; they are admitted here instead.
static_assert(nativeMediaSessionCommitStepAdmitted(CommitPhase::Idle,
                                                   CommitPhase::PausingSource));
static_assert(!nativeMediaSessionCommitStepAdmitted(CommitPhase::Idle,
                                                    CommitPhase::Idle));

// Bounded work per worker pass for each loop that could otherwise spin on a
// child that keeps reporting progress; the next pass resumes it.
constexpr unsigned kWorkerPassBudget = 32;

// How the worker treats one transport result: proceed, resume on a later
// pass, or fail the operation.
enum class ChildStep : std::uint8_t { Done, Retry, Failed };
[[nodiscard]] constexpr ChildStep classify(
    NativeAudioSessionProgress progress) noexcept {
  switch (progress) {
  case NativeAudioSessionProgress::Done:
    return ChildStep::Done;
  case NativeAudioSessionProgress::Quiescing:
  case NativeAudioSessionProgress::WaitingForData:
    return ChildStep::Retry;
  case NativeAudioSessionProgress::Invalid:
  case NativeAudioSessionProgress::Failed:
    return ChildStep::Failed;
  }
  return ChildStep::Failed;
}

// One always-on stderr line for every terminal native failure, written by
// publishFailure() itself so no failure site can omit it.
//
// protocol::FailureReason is a deliberately small vocabulary: every terminal
// dispatcher failure collapses onto Protocol (open-status Failed) or Decode (a
// Failed step), so the reason alone names neither the seam that refused nor
// why. This line restores the three facts that a single reproduction then
// makes fully diagnostic: which stage of the session ran (open/start/steady),
// which NativeMediaDispatcherFailure class actually fired, and the refusing
// seam's own error text.
//
// It is one line per terminal failure -- a session publishes at most a
// handful in its whole lifetime -- so it is not env-gated. stderr is used
// directly rather than Qt logging because this layer owns no Qt dependency,
// and a plain stderr capture of the process is exactly where it must appear.
void logNativeFailure(const char* stage, protocol::FailureReason reason,
                      const media::NativeMediaDispatcher* dispatcher,
                      std::string_view clockFailure) noexcept {
  try {
    const char* failureClass = "NoDispatcher";
    std::string message;
    bool dispatcherFailed = false;
    if (dispatcher != nullptr) {
      const media::NativeMediaDispatcherStats stats = dispatcher->stats();
      dispatcherFailed =
          stats.failure != media::NativeMediaDispatcherFailure::None ||
          stats.state == media::NativeMediaDispatcherState::Unsupported;
      failureClass = media::nativeMediaDispatcherFailureName(stats);
      message = dispatcher->failureMessage();
    }
    // An empty error field is the one thing this line must never print: it
    // costs a reproduction to learn what a single word would have said. The
    // dispatcher names the refusing step itself, so the remaining empty
    // cases are the ones where the dispatcher is not the failing party at
    // all -- it was never created, or it never failed and the session did.
    // Say which, rather than say nothing.
    if (message.empty()) {
      if (dispatcher == nullptr) {
        message = "no dispatcher was created for this session";
      } else if (!dispatcherFailed && !clockFailure.empty()) {
        // The session failed on a direct child call (the commit walk's
        // transport steps, run state, gain): name that child's reason.
        message = clockFailure;
      } else if (!dispatcherFailed) {
        message =
            "the session failed while the dispatcher reported no failure";
      } else {
        message = "the failing seam published no reason";
      }
    }
    // Keep the record one grep-able line: control characters and quotes in a
    // backend's text must not be able to forge a second line or unbalance the
    // quoted field.
    for (char& character : message) {
      if (character == '"') {
        character = '\'';
      } else if (static_cast<unsigned char>(character) < 0x20U) {
        character = ' ';
      }
    }
    std::fprintf(stderr,
                 "WAM: native failure stage=%s reason=%s class=%s error=\"%s\"\n",
                 stage, protocol::failureReasonName(reason), failureClass,
                 message.c_str());
    std::fflush(stderr);
  } catch (...) {
    // A diagnostic must never be able to fail a playback path.
  }
}

[[nodiscard]] bool validLocalBinding(
    const NativeMediaSessionSourceBinding& binding) noexcept {
  try {
    return protocol::valid(binding.sourceKey) &&
           binding.localPath.is_absolute() && !binding.localPath.empty();
  } catch (...) {
    return false;
  }
}

[[nodiscard]] std::optional<media::MediaTime>
exactFrameTime(CMTime time) noexcept {
  if (!CMTIME_IS_NUMERIC(time) || time.timescale <= 0 || time.epoch != 0 ||
      (time.flags & kCMTimeFlags_HasBeenRounded) != 0) {
    return std::nullopt;
  }
  return media::MediaTime{time.value, time.timescale};
}

// The interval a drawn frame is PRESENTED over, in seconds. A frame that
// straddles the movie origin (a head trim off the frame grid) is presented
// from the origin by every tracked output, so its proof states that interval
// -- start at zero, the frame's own end kept exactly -- rather than the
// negative stamp the decoder reported.
[[nodiscard]] bool presentedFrameInterval(const FrameTiming& timing,
                                          double* startSeconds,
                                          double* durationSeconds) noexcept {
  const auto presentation = exactFrameTime(timing.presentationTime);
  const auto duration = exactFrameTime(timing.duration);
  if (!presentation.has_value() || !duration.has_value() ||
      startSeconds == nullptr || durationSeconds == nullptr) {
    return false;
  }
  if (presentation->value >= 0) {
    const auto start = media::mediaTimeSeconds(*presentation);
    const auto length = media::mediaTimeSeconds(*duration);
    if (!start.has_value() || !length.has_value()) {
      return false;
    }
    *startSeconds = *start;
    *durationSeconds = *length;
    return true;
  }
  const auto end =
      exactFrameTime(CMTimeAdd(timing.presentationTime, timing.duration));
  const auto endSeconds =
      end.has_value() && end->value > 0 ? media::mediaTimeSeconds(*end)
                                        : std::optional<double>{};
  if (!endSeconds.has_value()) {
    return false;
  }
  *startSeconds = 0.0;
  *durationSeconds = *endSeconds;
  return true;
}

[[nodiscard]] const media::MediaTrackDescriptor* selectedTrack(
    const media::MediaSourceDescriptor& descriptor,
    std::optional<media::MediaTrackId> selected) noexcept {
  return selected ? media::findMediaTrack(descriptor, *selected) : nullptr;
}

[[nodiscard]] bool nativeV1Descriptor(
    const media::MediaSourceDescriptor& descriptor) noexcept {
  const media::MediaTrackDescriptor* video =
      selectedTrack(descriptor, descriptor.selectedVideo);
  if (video == nullptr) {
    // Video-less (audio-only) source: a music file. There is no video timeline
    // for the audio clock to cover, and no draw proof to wait for, so the only
    // thing left to state is that the descriptor does not name a selected
    // video track it cannot resolve -- which is still a hard protocol fault --
    // and that a real audio lane exists to be the clock authority.
    if (descriptor.selectedVideo.has_value()) {
      return false;
    }
    const media::MediaTrackDescriptor* audioOnly =
        selectedTrack(descriptor, descriptor.selectedAudio);
    return audioOnly != nullptr && audioOnly->duration.valid() &&
           audioOnly->duration.value >= 0;
  }
  if (!video->duration.valid() || video->duration.value < 0) {
    return false;
  }
  const media::MediaTrackDescriptor* audio =
      selectedTrack(descriptor, descriptor.selectedAudio);
  if (audio == nullptr) {
    // Audio-less (silent) source. There is no audio timeline to cover the
    // video one because the clock is not audio-authoritative for this
    // generation: NativeSilentTimebase publishes media time from the host
    // clock instead. A descriptor that names a selected audio track it cannot
    // resolve is still a hard protocol fault.
    return !descriptor.selectedAudio.has_value();
  }
  if (!audio->duration.valid() || audio->duration.value < 0) {
    return false;
  }
  // An audio-authoritative clock must cover the video timeline apart from a
  // bounded container-artefact shortfall. See native_video_limits.hpp.
  return native_video_limits::acceptsSelectedTrackDurations(audio->duration,
                                                            video->duration);
}

[[nodiscard]] double descriptorDurationSeconds(
    const media::MediaSourceDescriptor& descriptor) noexcept {
  return media::mediaTimeSeconds(descriptor.duration).value_or(0.0);
}


struct NativeMediaSessionCancellation final {
  std::atomic<MediaGeneration> generation{0};
};

// Intercepts the backend source's immutable Ready descriptor before Dispatcher
// can configure either port. Native v1's exact selected A/V and duration
// relation are therefore a pure admission decision: a rejected source never
// reaches a consumer configure() call.
class NativeV1AdmissionSource final : public media::MediaSource {
 public:
  explicit NativeV1AdmissionSource(
      std::unique_ptr<media::MediaSource> source,
      std::shared_ptr<NativeMediaSessionCancellation> cancellation) noexcept
      : source_(std::move(source)),
        cancellation_(std::move(cancellation)) {}

  bool armOperation(MediaGeneration generation) noexcept override {
    if (source_ == nullptr || generation == 0) {
      return false;
    }
    if (cancellation_->generation.load(std::memory_order_acquire) ==
        generation) {
      return false;
    }
    if (!source_->armOperation(generation)) {
      return false;
    }
    if (cancellation_->generation.load(std::memory_order_acquire) ==
        generation) {
      source_->requestCancel(generation);
    }
    return true;
  }

  media::MediaSourceOpenOutcome openLocalFile(
      const std::filesystem::path& path,
      const media::MediaSourceOpenOptions& options,
      MediaGeneration generation) override {
    media::MediaSourceOpenOutcome result =
        source_->openLocalFile(path, options, generation);
    return admit(std::move(result));
  }

  [[nodiscard]] bool supportsAudioTrackRetry() const noexcept override {
    return source_ && source_->supportsAudioTrackRetry();
  }

  media::MediaSourceOpenOutcome retryAudioTrack(
      const std::filesystem::path& path, const media::MediaSourceOpenOptions& options,
      MediaGeneration generation, media::MediaTrackId rejected) override {
    media::MediaSourceOpenOutcome result;
    result.generation = generation;
    if (cancellation_->generation.load(std::memory_order_acquire) == generation) {
      result.status = media::MediaSourceOpenStatus::Cancelled;
      return result;
    }
    return admit(source_->retryAudioTrack(path, options, generation, rejected));
  }

  media::MediaSourceOpenOutcome admit(media::MediaSourceOpenOutcome result) {
    if (result.status != media::MediaSourceOpenStatus::Ready) {
      return result;
    }
    const char* refusal = nullptr;
    if (result.descriptor == nullptr ||
        !nativeV1Descriptor(*result.descriptor)) {
      refusal = "native v1 requires at least one selected lane, and when "
                "the source carries both, an audio duration that covers "
                "the video duration apart from a bounded "
                "container-artefact shortfall";
    } else if (const media::MediaTrackDescriptor* audio = selectedTrack(
                   *result.descriptor, result.descriptor->selectedAudio);
               audio != nullptr && audio->audio &&
               !nativeAudioSampleRateSupported(audio->audio->sampleRate)) {
      // The audio session would refuse this rate at configure, after the
      // generation is armed; refusing it here keeps it an admission verdict.
      refusal = "selected audio sample rate is outside the native audio "
                "envelope";
    }
    if (refusal == nullptr && result.descriptor->selectedVideo) {
      const auto* video = selectedTrack(*result.descriptor,
                                       result.descriptor->selectedVideo);
      if (video != nullptr && video->video) {
        refusal = nativePresentationRefusal(*video->video, video->codec);
      }
    }
    if (refusal != nullptr) {
      source_->close();
      result.status = media::MediaSourceOpenStatus::Unsupported;
      result.descriptor.reset();
      result.error = refusal;
    }
    return result;
  }

  media::MediaSourceSeekOutcome seek(
      const media::MediaSourceSeekRequest& request) override {
    return source_->seek(request);
  }

  media::MediaSourceReadResult readNext(
      MediaGeneration generation) override {
    return source_->readNext(generation);
  }

  void requestCancel(MediaGeneration generation) noexcept override {
    cancellation_->generation.store(generation, std::memory_order_release);
    source_->requestCancel(generation);
  }

  void close() noexcept override {
    if (source_ != nullptr) {
      source_->close();
    }
  }

  media::MediaSourceStats stats() const noexcept override {
    return source_ == nullptr ? media::MediaSourceStats{} : source_->stats();
  }

 private:
  std::unique_ptr<media::MediaSource> source_;
  std::shared_ptr<NativeMediaSessionCancellation> cancellation_;
};

struct NativeMediaSessionChildLifetime final {
  struct ClockControl {
    media::NativeMediaClockSnapshot snapshot{};
  };
  std::shared_ptr<void> caller;
  std::shared_ptr<NativeMediaSessionWake> wake;
  std::shared_ptr<ClockControl> clock;
};

class LanePreviewPort final : public SessionPreviewPort {
 public:
  explicit LanePreviewPort(std::unique_ptr<NativePreviewFrameLane> lane) noexcept
      : lane_(std::move(lane)) {}
  ~LanePreviewPort() override = default;
  NativePreviewFrameRequestStatus request(
      protocol::PreviewFrame command,
      NativePreviewFrameTarget target) noexcept override {
    return lane_->request(command, std::move(target));
  }
  NativePreviewFramePumpProgress pump() noexcept override {
    return lane_->pump();
  }
  std::optional<protocol::PreviewPresented> takePresented() noexcept override {
    return lane_->takePresented();
  }
  NativePreviewFrameCancelProgress stop(
      protocol::Generation generation) noexcept override {
    return lane_->stop(generation);
  }

 private:
  std::unique_ptr<NativePreviewFrameLane> lane_;
};

}  // namespace

struct NativeMediaSessionWake::Impl final {
  // AudioOutput owns outputPending's false->true transition before invoking
  // signal(). workerPending is a distinct capacity-one edge; sharing the same
  // atomic would suppress every audio callback wake.
  std::atomic<bool> outputPending{false};
  std::atomic<bool> workerPending{false};
  std::atomic<std::uint64_t> videoDueHostTicks{0};
  dispatch_semaphore_t semaphore{dispatch_semaphore_create(0)};
  // Deadline state is confined to the session worker.
  bool hostPaced{false};
  bool heartbeat{true};
  media::NativeMediaHostClock hostPacedClock{};
#if defined(WAM_NATIVE_TEST_SEAMS)
  std::atomic<std::uint64_t> consumedTokens{0};
  std::atomic<std::uint64_t> consumeBarrierTarget{0};
  std::atomic<std::atomic<bool>*> consumeBarrierEntered{nullptr};
  std::atomic<std::atomic<bool>*> consumeBarrierRelease{nullptr};
  std::atomic<bool> consumeBarrierConsumed{false};
#endif
};

NativeMediaSessionWake::NativeMediaSessionWake(
    std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

NativeMediaSessionWake::~NativeMediaSessionWake() = default;

std::shared_ptr<NativeMediaSessionWake>
NativeMediaSessionWake::create() noexcept {
  try {
    return std::shared_ptr<NativeMediaSessionWake>(
        new NativeMediaSessionWake(std::make_unique<Impl>()));
  } catch (...) {
    return {};
  }
}

void NativeMediaSessionWake::signal(void* context) noexcept {
  if (context != nullptr) {
    static_cast<NativeMediaSessionWake*>(context)->notify();
  }
}

void NativeMediaSessionWake::notify() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  if (!impl_->workerPending.exchange(true, std::memory_order_acq_rel)) {
    dispatch_semaphore_signal(impl_->semaphore);
  }
}

namespace {

// Bounded floor for the audio-less heartbeat. It matches the ordinary
// CoreAudio device period, so an armed silent generation pays no more worker
// wakes than an AudioUnit callback would deliver, and a
// video due tick that lands sooner still wins.
constexpr std::uint64_t kHostPacedFloorNanos = 10ULL * 1000ULL * 1000ULL;

[[nodiscard]] dispatch_time_t hostPacedDeadline(
    bool hostPaced, bool heartbeat, media::NativeMediaHostClock hostClock,
    std::atomic<std::uint64_t>* dueSlot) noexcept {
  if (!hostPaced || hostClock.readTicks == nullptr ||
      hostClock.ticksPerSecond == 0 || dueSlot == nullptr) {
    return DISPATCH_TIME_FOREVER;
  }
  const std::uint64_t cap = heartbeat ? kHostPacedFloorNanos : std::uint64_t(INT64_MAX);
  std::uint64_t nanos = cap;
  std::uint64_t due = dueSlot->load(std::memory_order_acquire);
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
  if (media::late_trace::enabled) media::late_trace::worker.waitDue = due;
#endif
  if (due == 0 && !heartbeat) return DISPATCH_TIME_FOREVER;
  if (due != 0) {
    const std::uint64_t now = hostClock.readTicks(hostClock.context);
    if (due <= now) {
      // Consume the deadline exactly once, mirroring the audio wake seam's
      // compare-exchange. Without this a due tick that has already passed
      // makes every later wait expire instantly and the worker spins.
      static_cast<void>(dueSlot->compare_exchange_strong(
          due, 0, std::memory_order_acq_rel, std::memory_order_relaxed));
      nanos = 0;
    } else {
      const auto numerator = static_cast<__uint128_t>(due - now) * 1000000000ULL;
      const auto exact = (numerator + hostClock.ticksPerSecond - 1) /
                         hostClock.ticksPerSecond;
      nanos = exact >= cap ? cap : static_cast<std::uint64_t>(exact);
    }
  }
  return dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(nanos));
}

}  // namespace

void NativeMediaSessionWake::setHostPacedDeadlines(
    media::NativeMediaHostClock hostClock, bool heartbeat) noexcept {
  if (impl_ == nullptr) {
    return;
  }
  impl_->hostPacedClock = hostClock;
  impl_->heartbeat = heartbeat;
  impl_->hostPaced =
      hostClock.readTicks != nullptr && hostClock.ticksPerSecond != 0;
}

void NativeMediaSessionWake::wait() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  // An expired deadline leaves the semaphore untouched, so a notification that
  // races the timeout is not lost: its token stays queued and is consumed by
  // the next wait, costing at most one redundant worker pass. Every worker
  // pass is idempotent, which is what makes the timed wait safe here.
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
  if (media::late_trace::enabled) {
    auto& trace = media::late_trace::worker;
    trace.waitBegin = mach_absolute_time();
    trace.waitDue = 0;
    trace.waitHostPaced = impl_->hostPaced;
  }
#endif
  const auto waitResult = dispatch_semaphore_wait(
      impl_->semaphore,
      hostPacedDeadline(impl_->hostPaced, impl_->heartbeat, impl_->hostPacedClock,
                        &impl_->videoDueHostTicks));
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
  if (media::late_trace::enabled) {
    media::late_trace::worker.waitEnd = mach_absolute_time();
    media::late_trace::worker.waitTimedOut = waitResult != 0;
    auto& trace = media::late_trace::worker;
    if (trace.waitDue && trace.waitEnd > trace.waitDue &&
        trace.waitEnd - trace.waitDue > trace.slowWaitEnd - trace.slowWaitDue) {
      trace.slowWaitBegin = trace.waitBegin;
      trace.slowWaitEnd = trace.waitEnd;
      trace.slowWaitDue = trace.waitDue;
      trace.slowWaitTimedOut = trace.waitTimedOut;
    }
  }
#else
  static_cast<void>(waitResult);
#endif
#if defined(WAM_NATIVE_TEST_SEAMS)
  const std::uint64_t token =
      impl_->consumedTokens.fetch_add(1, std::memory_order_acq_rel) + 1;
  const std::uint64_t target =
      impl_->consumeBarrierTarget.load(std::memory_order_acquire);
  std::atomic<bool>* const entered =
      impl_->consumeBarrierEntered.load(std::memory_order_acquire);
  std::atomic<bool>* const release =
      impl_->consumeBarrierRelease.load(std::memory_order_acquire);
  if (target != 0 && token >= target && entered != nullptr &&
      release != nullptr &&
      !impl_->consumeBarrierConsumed.exchange(true,
                                               std::memory_order_acq_rel)) {
    entered->store(true, std::memory_order_release);
    while (!release->load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }
#endif
  // The consumed token covers all publications before these exchanges. A
  // notification before the outer exchange is acquire-absorbed into this
  // drain; one after it observes false and owns a token for the next drain.
  beginDrain();
}

void NativeMediaSessionWake::beginDrain() noexcept {
  if (impl_ != nullptr) {
    // Clear the outer gate first, then acquire-consume the AudioUnit gate. An
    // AudioUnit publication racing between them is absorbed into this owner
    // drain by the second exchange; one after both clears signals a follow-up.
    static_cast<void>(
        impl_->workerPending.exchange(false, std::memory_order_acq_rel));
    static_cast<void>(
        impl_->outputPending.exchange(false, std::memory_order_acq_rel));
  }
}

NativeAudioOutputWakeSeam NativeMediaSessionWake::audio() noexcept {
  return impl_ == nullptr
             ? NativeAudioOutputWakeSeam{}
             : NativeAudioOutputWakeSeam{&impl_->outputPending, &signal, this,
                                         &impl_->videoDueHostTicks};
}

void NativeMediaSessionWake::publishVideoDueHostTicks(
    std::uint64_t hostTicks) noexcept {
  if (impl_ != nullptr) {
    impl_->videoDueHostTicks.store(hostTicks, std::memory_order_release);
  }
}

NativeVideoConsumerWakeSeam NativeMediaSessionWake::video() noexcept {
  return impl_ == nullptr ? NativeVideoConsumerWakeSeam{}
                          : NativeVideoConsumerWakeSeam{&signal, this};
}

NativeTrackedVideoOutputWakeSeam
NativeMediaSessionWake::trackedVideo() noexcept {
  return impl_ == nullptr ? NativeTrackedVideoOutputWakeSeam{}
                          : NativeTrackedVideoOutputWakeSeam{&signal, this};
}

namespace {

// Seeds the process's session epoch sequence. An epoch has to separate counter
// resets across processes as well as within one, because the metrics file is
// opened in append mode and a harness may deliberately point several runs at a
// single file; a sequence restarting at 1 every launch would hand consecutive
// runs the same epochs and so prove nothing about the run boundary that resets
// the counters. Seeding from the wall clock starts each run above every epoch
// an earlier run on this machine could have issued, while leaving the within-
// run sequence a plain +1 step. The value is never 0, so a sampler holding no
// session keeps 0 for "no session open".
std::uint64_t sessionEpochSeed() noexcept {
  const auto since =
      std::chrono::system_clock::now().time_since_epoch();
  const auto nanoseconds =
      std::chrono::duration_cast<std::chrono::nanoseconds>(since).count();
  return nanoseconds > 0 ? static_cast<std::uint64_t>(nanoseconds) : 1;
}

// Read once per session construction and never again, so it costs nothing on
// any hot path, and the seed is not even sampled in a process that never opens
// a session.
std::uint64_t allocateSessionEpoch() noexcept {
  static std::atomic<std::uint64_t> next{sessionEpochSeed()};
  return next.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

struct NativeMediaSession::Impl final {
  struct PublishedFacts {
    NativeMediaSessionOwnershipPhase ownership{
        NativeMediaSessionOwnershipPhase::Empty};
    bool prepared{false};
    bool started{false};
    bool dispatcherObservedVideo{false};
    bool directVideoRetired{false};
    bool directAudioRetired{false};
    bool stopped{false};
    bool ending{false};
    bool ended{false};
    bool liveFailed{false};
    bool appliedPaused{true};
  };

  explicit Impl(NativeMediaSessionSourceBinding sourceBinding,
                NativeMediaSessionDependencies sourceDependencies)
      : binding(std::move(sourceBinding)),
        dependencies(std::move(sourceDependencies)) {
    auto clock =
        std::make_shared<NativeMediaSessionChildLifetime::ClockControl>();
    childLifetime = std::make_shared<NativeMediaSessionChildLifetime>(
        NativeMediaSessionChildLifetime{dependencies.externalLifetime,
                                        dependencies.wake,
                                        std::move(clock)});
    cancellation = std::make_shared<NativeMediaSessionCancellation>();
  }

  ~Impl() { shutdown(); }

  static media::NativeMediaClockSnapshot sampleCachedClock(void* context) noexcept {
    return static_cast<NativeMediaSessionChildLifetime::ClockControl*>(context)
        ->snapshot;
  }

  void shutdown() noexcept {
    MediaGeneration cancel = 0;
    {
      std::lock_guard lock(mutex);
      exitRequested = true;
      if (publishedPrepare.has_value()) {
        cancel = std::max(publishedPrepare->command.reservedGeneration.value,
                          generationHighWater);
      }
      cancellation->generation.store(cancel, std::memory_order_release);
      if (dispatcherObserver != nullptr && cancel != 0) {
        dispatcherObserver->requestCancel(cancel);
      }
    }
    dependencies.wake->publishVideoDueHostTicks(0);
    dependencies.wake->notify();
    if (worker.joinable()) {
      worker.join();
    }
  }

  // The admission state every seek and preview preflight shares.
  [[nodiscard]] bool seekAdmissibleLocked() const noexcept {
    return !exitRequested && !publishedStop.has_value() && !published.liveFailed &&
           !(published.ending && !published.ended) && published.prepared &&
           publicActiveGeneration != 0;
  }

  [[nodiscard]] bool observationsPresentLocked() const noexcept {
    return factMailbox.has_value() || runStateAppliedSlot.has_value() ||
           audioClockSlot.has_value() || videoDrawSlot.has_value() ||
           exactDrawSlot.has_value() || diagnosticSlot.has_value() ||
           previewPresentedSlot.has_value() || previewFailedSlot.has_value() ||
           commitReadySlot.has_value();
  }

  void queueObservations() noexcept {
    NativeMediaSessionQueueObservations queue = nullptr;
    std::shared_ptr<void> lifetime;
    void* context = nullptr;
    std::uint64_t queueSerial = 0;
    {
      std::lock_guard lock(mutex);
      if (!observationsPresentLocked() || observationQueued ||
          observationEdge.queue == nullptr ||
          observationEdge.lifetime == nullptr) {
        return;
      }
      observationQueued = true;
      ++nextObservationQueueSerial;
      if (nextObservationQueueSerial == 0) {
        ++nextObservationQueueSerial;
      }
      queuedObservationQueueSerial = nextObservationQueueSerial;
      queueSerial = queuedObservationQueueSerial;
      queue = observationEdge.queue;
      lifetime = observationEdge.lifetime;
      context = observationEdge.context;
    }
    // The edge is deliberately invoked after releasing mutex. Its contract is
    // queue-only, and this remains safe even if a faulty seam re-enters the
    // public drain synchronously.
    if (queue(std::move(lifetime), context)) {
      return;
    }

    bool scheduleRetry = false;
    {
      std::lock_guard lock(mutex);
      if (observationQueued && queuedObservationQueueSerial == queueSerial) {
        observationQueued = false;
        queuedObservationQueueSerial = 0;
        if (!observationRetryWakeUsed) {
          observationRetryWakeUsed = true;
          scheduleRetry = true;
        }
      }
    }
    if (scheduleRetry) {
      dependencies.wake->notify();
    }
  }

  [[nodiscard]] bool publishLifecycle(
      NativeMediaSessionFact fact) noexcept {
    bool inserted = false;
    {
      std::lock_guard lock(mutex);
      // Stop owns the mailbox once latched. Only its exact terminal Failed or
      // Stopped fact may cross this boundary; late live failures cannot hide
      // the retirement proof.
      if (publishedStop.has_value() &&
          !std::holds_alternative<protocol::Stopped>(fact) &&
          !(std::holds_alternative<protocol::Failed>(fact) &&
            std::get<protocol::Failed>(fact).stamp ==
                publishedStop->stamp &&
            std::get<protocol::Failed>(fact).reason ==
                protocol::FailureReason::Stop)) {
        return false;
      }
      if (factMailbox.has_value()) {
        return false;
      }
      factMailbox.emplace(std::move(fact));
      inserted = true;
    }
    if (inserted) {
      queueObservations();
    }
    return inserted;
  }

  [[nodiscard]] bool publishFailure(
      protocol::FailureReason reason, const char* stage,
      std::optional<protocol::Stamp> exactStamp = std::nullopt) noexcept {
    logNativeFailure(stage, reason, dispatcher.get(),
                     authority != nullptr ? authority->failureText()
                                          : std::string_view{});
    NativeMediaSessionDiagnostic diagnostic;
    diagnostic.reason = reason;
    if (dispatcher) diagnostic.refusal = dispatcher->stats().refusal;
    const char* fallback = protocol::failureReasonName(reason);
    const std::string* detail = dispatcher ? &dispatcher->failureMessage() : nullptr;
    if (detail && !detail->empty()) {
      std::snprintf(diagnostic.detail.data(), diagnostic.detail.size(), "%s", detail->c_str());
      const auto colon = detail->find(':');
      const auto end = colon == std::string::npos ? detail->size() : colon;
      bool named = end > 0 && end < diagnostic.name.size();
      for (std::size_t i = 0; named && i < end; ++i) {
        const char c = (*detail)[i];
        named = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_';
      }
      if (named) std::memcpy(diagnostic.name.data(), detail->data(), end);
      else fallback = media::nativeMediaDispatcherFailureName(dispatcher->stats());
    }
    if (!diagnostic.name[0]) std::snprintf(diagnostic.name.data(), diagnostic.name.size(), "%s", fallback);
    bool inserted = false;
    {
      std::lock_guard lock(mutex);
#if defined(WAM_NATIVE_TEST_SEAMS)
      // This barrier deliberately runs while holding the same lock used by
      // public command admission. It makes the failure stamp and the terminal
      // public latch one linearized transaction in the race test below.
      if (reason == protocol::FailureReason::Decode &&
          failureLatchEntered != nullptr && failureLatchRelease != nullptr) {
        failureLatchEntered->store(true, std::memory_order_release);
        while (!failureLatchRelease->load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
      }
#endif
      protocol::Stamp stamp = exactStamp.value_or(latestAcceptedStamp);
      if (publishedStop.has_value()) {
        if (reason != protocol::FailureReason::Stop) {
          return false;
        }
        stamp = publishedStop->stamp;
      } else if (reason == protocol::FailureReason::Stop || published.ended) {
        return false;
      }
      if (reason != protocol::FailureReason::Stop && published.liveFailed) {
        return false;
      }
      if (!protocol::valid(protocol::Failed{stamp, reason})) {
        return false;
      }
      if (reason != protocol::FailureReason::Stop) {
        liveFailed = true;
        published.liveFailed = true;
        clearForLiveFailureLocked();
      }
      diagnostic.stamp = stamp;
      diagnosticSlot = diagnostic;
      if (factMailbox.has_value()) {
        pendingFailure = protocol::Failed{stamp, reason};
      } else {
        factMailbox.emplace(protocol::Failed{stamp, reason});
        inserted = true;
      }
    }
    dependencies.wake->publishVideoDueHostTicks(0);
    if (inserted) {
      queueObservations();
    }
    return true;
  }

  // A terminal Ended or Failed the owner has not taken yet has not reached the
  // Router either, and the Router has just minted `command` past the stamp it
  // carries, so it would discard the fact as stale. Restamp the held fact with
  // the newer command, as the `ending` branch of setRunState does for
  // endingStamp. Owner commands and takeObservations() both run under `mutex`
  // (and on the main thread), so "still held here" means "not yet seen".
  void restampUndrainedTerminalLocked(
      const protocol::SetRunState &command) noexcept {
    const protocol::Stamp held = latestAcceptedStamp;
    if (!protocol::follows(held, command.stamp)) {
      return;
    }
    bool restamped = false;
    const auto restampFailed = [&](protocol::Failed &failed) noexcept {
      if (failed.stamp == held) {
        failed.stamp = command.stamp;
        restamped = true;
      }
    };
    if (factMailbox.has_value()) {
      if (auto *ended = std::get_if<protocol::Ended>(&*factMailbox)) {
        if (ended->stamp == held && ended->generation == command.generation) {
          ended->stamp = command.stamp;
          endingStamp = command.stamp;
          restamped = true;
        }
      } else if (auto *failed = std::get_if<protocol::Failed>(&*factMailbox)) {
        restampFailed(*failed);
      }
    }
    if (pendingFailure.has_value()) {
      restampFailed(*pendingFailure);
    }
    if (!restamped) {
      return;
    }
    if (diagnosticSlot.has_value() && diagnosticSlot->stamp == held) {
      diagnosticSlot->stamp = command.stamp;
    }
    latestAcceptedStamp = command.stamp;
  }

  void publishPendingFailure() noexcept {
    bool inserted = false;
    {
      std::lock_guard lock(mutex);
      if (!pendingFailure.has_value() || factMailbox.has_value() ||
          publishedStop.has_value()) {
        return;
      }
      factMailbox.emplace(*pendingFailure);
      pendingFailure.reset();
      inserted = true;
    }
    if (inserted) {
      queueObservations();
    }
  }

  void publishAudioClock(protocol::AudioClockProof proof) noexcept {
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || endPhase == EndPhase::Ended ||
          published.ending ||
          proof.stamp != publicRequestedRunStamp ||
          proof.stamp != publicAppliedRunStamp) {
        return;
      }
      audioClockSlot = proof;
    }
    queueObservations();
  }

  void publishVideoDraw(protocol::VideoDrawProof proof) noexcept {
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || published.ending || published.ended ||
          proof.stamp != publicRequestedRunStamp ||
          proof.stamp != publicAppliedRunStamp) {
        return;
      }
      videoDrawSlot = proof;
    }
    queueObservations();
  }

  [[nodiscard]] bool publishCommitReady(
      const protocol::CommitSeek& command, std::uint64_t drawBaseline,
      const protocol::AudioClockProof& audioClock,
      const protocol::VideoDrawProof& videoDraw) noexcept {
    protocol::CommitReady ready = exactCommitProof;
    ready.targetSeconds = command.targetSeconds;
    ready.audioClock = audioClock;
    ready.videoDraw = videoDraw;
    if (!protocol::commitReadyMatches(command, commitTarget, drawBaseline,
                                      ready)) {
      return false;
    }
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || published.ending || published.ended ||
          published.liveFailed || !commitPendingLocked() ||
          generationHighWater != command.targetGeneration.value ||
          commitReadySlot.has_value()) {
        return false;
      }
      requestedRunStamp = command.stamp;
      appliedRunStamp = command.stamp;
      publicRequestedRunStamp = command.stamp;
      publicIssuedRunStamp = command.stamp;
      publicAppliedRunStamp = command.stamp;
      appliedPaused = true;
      published.appliedPaused = true;
      publicCommit = PublicCommit::ReadyAwaitingRun;
      publishedStart.reset();
      publicStartAccepted = true;
      commitReadySlot = ready;
    }
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
    if (media::late_trace::enabled)
      media::late_trace::worker.lastSeekLanding = mach_absolute_time();
#endif
    queueObservations();
    return true;
  }

  [[nodiscard]] bool publishStopped() noexcept {
    {
      std::lock_guard lock(mutex);
      if (factMailbox.has_value()) {
        return false;
      }
      stopPhase = StopPhase::Stopped;
      published = workerFacts();
      factMailbox.emplace(protocol::Stopped{
          stopCommand.stamp, stopCommand.invalidationGeneration});
    }
    queueObservations();
    return true;
  }

  [[nodiscard]] bool factBlocked() const noexcept {
    std::lock_guard lock(mutex);
    return factMailbox.has_value() && !publishedStop.has_value();
  }

  [[nodiscard]] bool stopPublished() const noexcept {
    std::lock_guard lock(mutex);
    return publishedStop.has_value();
  }

  // Linearization permit for every live child mutation. Public Stop and the
  // worker contend on the same mutex: Stop accepted first makes the issue
  // impossible; a permit acquired first proves the child issue preceded Stop
  // even if the child call itself later quiesces or blocks.
  [[nodiscard]] bool beginLiveIssue(
      const protocol::SetRunState* runIssue = nullptr,
      bool allowEnding = false, bool allowCommit = false) noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (liveIssueBarrierEntered != nullptr &&
        liveIssueBarrierRelease != nullptr &&
        !liveIssueBarrierConsumed.exchange(true,
                                           std::memory_order_acq_rel)) {
      liveIssueBarrierEntered->store(true, std::memory_order_release);
      while (!liveIssueBarrierRelease->load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }
#endif
    std::lock_guard lock(mutex);
    if (liveIssueActive || exitRequested || publishedStop.has_value() ||
        liveFailed || (!allowEnding && (published.ending || published.ended)) ||
        (commitPendingLocked() && !allowCommit)) {
      return false;
    }
    liveIssueActive = true;
    if (runIssue != nullptr) {
      publicIssuedRunStamp = runIssue->stamp;
    }
    return true;
  }

  void endLiveIssue() noexcept {
    std::lock_guard lock(mutex);
    liveIssueActive = false;
  }

  // Named terminal transitions. Each runs under `mutex`; the worker-only
  // fields they touch are written by the worker thread alone.
  void dropPublishedCommandsLocked() noexcept {
    publishedStart.reset();
    publishedRun.reset();
    publishedGain.reset();
    publishedMuted.reset();
    publishedPreviewHandoff.reset();
    publishedPreview.reset();
    publishedCommit.reset();
  }

  void dropPendingTransportWork() noexcept {
    if (startPhase == StartPhase::Queued) {
      startPhase = StartPhase::Idle;
    }
    runPending = false;
    gainPending = false;
    mutedPending = false;
    audioProofPending.reset();
  }

  // Every observation a live generation could still answer, and the public
  // preview and commit handshakes they would answer.
  void dropLiveObservationsLocked() noexcept {
    runStateAppliedSlot.reset();
    audioClockSlot.reset();
    videoDrawSlot.reset();
    previewPresentedSlot.reset();
    previewFailedSlot.reset();
    commitReadySlot.reset();
    publicPreviewLane = PublicPreviewLane::Idle;
    publicPreviewPending = false;
    // A terminal state supersedes an open commit handshake; nothing will
    // answer it, and ending must not stay suppressed behind it.
    publicCommit = PublicCommit::Idle;
  }

  void clearForLiveFailureLocked() noexcept {
    dropPublishedCommandsLocked();
    dropPendingTransportWork();
    dropLiveObservationsLocked();
  }

  // The worker's half of Stop; stop() itself drops the public half.
  void clearForStopLatchLocked() noexcept {
    dropPublishedCommandsLocked();
    dropPendingTransportWork();
    retainedVideoEvent.reset();
    // The lane itself is retired by progressStop().
    previewRequest = std::monostate{};
    resetCommitPhase();
    commitAudioProof.reset();
    commitVideoProof.reset();
    pendingFailure.reset();
  }

  // Ending keeps Start, preview and commit admission; it retires only the
  // transport controls and the proofs a running generation would publish.
  void clearForEndingLocked() noexcept {
    publishedRun.reset();
    publishedGain.reset();
    publishedMuted.reset();
    runPending = false;
    gainPending = false;
    mutedPending = false;
    audioProofPending.reset();
    retainedVideoEvent.reset();
    runStateAppliedSlot.reset();
    audioClockSlot.reset();
    videoDrawSlot.reset();
  }

  // One child call under the live-issue permit: begin, call, end. False when
  // the permit was refused (Stop, a live failure, ending or a pending commit
  // owns the worker) and nothing was called.
  template <typename Call>
  [[nodiscard]] bool withLiveIssue(
      Call&& call, const protocol::SetRunState* runIssue = nullptr,
      bool allowEnding = false, bool allowCommit = false) noexcept {
    if (!beginLiveIssue(runIssue, allowEnding, allowCommit)) {
      return false;
    }
    call();
    endLiveIssue();
    return true;
  }

  void publishWorkerFacts() noexcept {
    std::lock_guard lock(mutex);
    published = workerFacts();
  }

  // The worker's lifecycle facts as one value, for publication under mutex.
  [[nodiscard]] PublishedFacts workerFacts() const noexcept {
    return {ownership,
            preparePhase == PreparePhase::Prepared,
            startPhase == StartPhase::Started,
            dispatcherObservedVideo, directVideoRetired, directAudioRetired,
            stopPhase == StopPhase::Stopped, endingLatched(),
            endPhase == EndPhase::Ended, liveFailed, appliedPaused};
  }

  void publishVideoDueHint() noexcept {
    std::uint64_t due = deviceStopsAt;
    if (transportLive() && !commitInFlight() && !previewHoldsMain() &&
        !previewRequestPending() && videoPort != nullptr) {
      const double left = lastPictureSecondsLeft();
      due = left > 0.0 ? hostTicksNow() + hostTicksFor(left / acceptedRate)
                       : videoPort->nextDueHostTicks();
    }
    dependencies.wake->publishVideoDueHostTicks(due);
  }

  // Public methods publish POD commands under mutex. Only this worker copies
  // them into the unsynchronised owner fields below; callbacks and the public
  // threads never read or write worker state directly.
  void acceptPublishedCommands() noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    bool previewPulled = false;
#endif
    {
      std::lock_guard lock(mutex);
    if (publishedStop.has_value()) {
      if (stopPhase == StopPhase::None) {
        stopCommand = *publishedStop;
        stopPhase = StopPhase::Retiring;
        clearForStopLatchLocked();
      }
      return;
    }
    if (publishedPrepare.has_value() && preparePhase == PreparePhase::None) {
      prepareCommand = publishedPrepare->command;
      reservedGeneration = prepareCommand.reservedGeneration.value;
      initialPosition = publishedPrepare->initialPosition;
      preparePhase = PreparePhase::Preparing;
    }
    if (publishedStart.has_value() && startPhase != StartPhase::Queued) {
      if (startPhase == StartPhase::Idle) {
        startCommand = *publishedStart;
        startPhase = StartPhase::Queued;
      }
      publishedStart.reset();
    }
    if (publishedRun.has_value() &&
        (!runPending ||
         protocol::follows(runCommand.stamp, publishedRun->stamp))) {
      runCommand = *publishedRun;
      publishedRun.reset();
      runPending = true;
      requestedRunStamp = runCommand.stamp;
      publicRequestedRunStamp = requestedRunStamp;
    }
    if (publishedPreviewHandoff.has_value() &&
        previewLane != PreviewLane::Ready &&
        previewLane != PreviewLane::Failed) {
      previewLaneAcceptedThrough = *publishedPreviewHandoff;
      publishedPreviewHandoff.reset();
      if (previewLane == PreviewLane::Idle) {
        previewLane = PreviewLane::HandoffRequested;
      }
    }
    if (publishedPreview.has_value()) {
      previewCommand = publishedPreview->command;
      previewRequest = PreviewQueued{std::move(publishedPreview->target)};
      if (previewPort == nullptr) {
        previewLaneAcceptedThrough = publishedPreview->acceptedThrough;
      }
      publishedPreview.reset();
#if defined(WAM_NATIVE_TEST_SEAMS)
      previewPulled = true;
#endif
    }
    if (publishedCommit.has_value() &&
        (!commitInFlight() || commitPhase == CommitPhase::AwaitingProofs)) {
      commitCommand = publishedCommit->command;
      commitTarget = publishedCommit->target;
      exactCommitProof = {};
      exactCommitProof.stamp = commitCommand.stamp;
      exactCommitProof.generation = commitCommand.targetGeneration;
      exactCommitProof.gesture = commitCommand.gesture;
      exactCommitProof.request = commitCommand.request;
      exactCommitProof.target = commitTarget;
      commitDrawBaseline = publishedCommit->drawBaseline;
      if (publishedCommit->reviveFromEnded) {
        endPhase = EndPhase::Live;
        endingStamp = {};
        deviceStopsAt = 0;  // It plays on, or a pause stops it.
      }
      publishedCommit.reset();
      commitPhase = CommitPhase::PausingSource;
      recordCommitPhase();
      commitAudioProof.reset();
      commitVideoProof.reset();
      retainedVideoEvent.reset();
      publishedPreviewHandoff.reset();
      // The commit walk retires the lane before it seeks.
      previewRequest = std::monostate{};
    }
    if (publishedGain.has_value()) {
      requestedGain = *publishedGain;
      publishedGain.reset();
      gainPending = true;
    }
    if (publishedMuted.has_value()) {
      requestedMuted = *publishedMuted;
      publishedMuted.reset();
      mutedPending = true;
    }
    }
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (previewPulled) {
      std::atomic<bool>* const entered =
          previewPullBarrierEntered.load(std::memory_order_acquire);
      std::atomic<bool>* const release =
          previewPullBarrierRelease.load(std::memory_order_acquire);
      if (entered != nullptr && release != nullptr &&
          !previewPullBarrierConsumed.exchange(true,
                                                std::memory_order_acq_rel)) {
        entered->store(true, std::memory_order_release);
        while (!release->load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
      }
    }
#endif
  }

  [[nodiscard]] bool buildGraph() noexcept {
    if (videoObserver != nullptr || audioObserver != nullptr || dispatcher) {
      return true;
    }
    if (dependencies.graphFactory == nullptr) {
      return false;
    }
    NativeMediaSessionGraph graph = dependencies.graphFactory(
        dependencies.graphFactoryContext,
        {binding.localPath, reservedGeneration, childLifetime,
         NativeVideoClockSeam{&sampleCachedClock, childLifetime->clock.get(),
                              dependencies.hostClock.ticksPerSecond, true},
         binding.output.pinned ? binding.output.device : 0, dependencies});
    if (graph.source == nullptr || graph.video == nullptr ||
        graph.audio == nullptr || graph.videoPort == nullptr ||
        graph.audioPort == nullptr) {
      return false;
    }
    try {
      sourceOwned = std::make_unique<NativeV1AdmissionSource>(
          std::move(graph.source), cancellation);
    } catch (...) {
      return false;
    }
    videoPort = std::move(graph.videoPort);
    audioPort = std::move(graph.audioPort);
    authority = audioPort.get();
    videoOwned = std::move(graph.video);
    audioOwned = std::move(graph.audio);
    videoObserver = videoOwned.get();
    audioObserver = audioOwned.get();
    return true;
  }

  [[nodiscard]] bool transferToDispatcher() noexcept {
    if (dispatcher != nullptr || sourceOwned == nullptr ||
        videoOwned == nullptr || audioOwned == nullptr) {
      return dispatcher != nullptr;
    }
    try {
      dispatcher = std::make_unique<media::NativeMediaDispatcher>(
          std::move(sourceOwned), std::move(videoOwned),
          std::move(audioOwned));
    } catch (...) {
      return false;
    }
    // Typed observers are non-owning and are dereferenced only while this
    // dispatcher remains retained. shutdown() joins the worker before the
    // dispatcher (and therefore either observed port) is destroyed.
    ownership = NativeMediaSessionOwnershipPhase::DispatcherUnobserved;
    {
      std::lock_guard lock(mutex);
      dispatcherObserver = dispatcher.get();
    }
    return true;
  }

  [[nodiscard]] bool ensurePreviewLane() noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (previewPort != nullptr && previewBindingObserver == nullptr) {
      return true;
    }
#endif
    if (descriptorSnapshot == nullptr || dependencies.previewOutput == nullptr ||
        !protocol::validLive(previewLaneAcceptedThrough) ||
        activeGeneration == 0) {
      return false;
    }
    // Every backend that admitted a main generation can also be previewed:
    // the binding carries the neutral prepared context, and
    // createNativePreviewSource() selects the reader from its backendKind().
    // A context this build cannot preview yields a null source below, and the
    // scrub lane simply stays inactive without disturbing main playback.
    NativePreviewBinding sourceBinding{
        binding.localPath, descriptorSnapshot, {}, assetContextSnapshot};
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (previewBindingObserver != nullptr &&
        !previewBindingObserver(previewBindingObserverContext,
                                sourceBinding)) {
      return false;
    }
#endif
    if (previewPort != nullptr) {
      return true;
    }
    if (assetContextSnapshot == nullptr) {
      return false;
    }
    auto previewSource = createNativePreviewSource(sourceBinding);
    if (previewSource == nullptr) {
      return false;
    }
    const NativeTrackedVideoOutputWakeSeam edge =
        dependencies.wake->trackedVideo();
    NativePreviewFrameLaneBinding laneBinding{
        std::move(sourceBinding),
        protocol::Generation{activeGeneration}, previewLaneAcceptedThrough};
    auto lane = NativePreviewFrameLane::create(
        std::move(laneBinding), dependencies.previewOutput,
        NativePreviewFrameLaneWakeSeam{childLifetime, edge.signal,
                                       edge.context},
        std::move(previewSource));
    if (lane == nullptr) {
      return false;
    }
    try {
      previewPort = std::make_unique<LanePreviewPort>(std::move(lane));
    } catch (...) {
      return false;
    }
    return true;
  }

  [[nodiscard]] NativePreviewFrameCancelProgress
  stopPreviewLaneForTerminal() noexcept {
    if (previewPort == nullptr) {
      previewLane = PreviewLane::Idle;
      return NativePreviewFrameCancelProgress::Done;
    }
    const NativePreviewFrameCancelProgress progress = previewPort->stop(protocol::Generation{activeGeneration});
    if (progress == NativePreviewFrameCancelProgress::Quiescing) {
      return progress;
    }
    // A lane that has latched a failure cannot be stopped through its own
    // protocol, but it holds nothing the terminal command needs: the commit
    // flush and the exact stop ARE the recovery from a preview failure, and
    // the lane's destructor retires its graph. A thumbnail lane must never
    // veto the transport, so a failed lane is torn down here and the terminal
    // proceeds exactly as if the stop had completed.
    if (progress != NativePreviewFrameCancelProgress::Done &&
        progress != NativePreviewFrameCancelProgress::Failed) {
      return progress;
    }
    previewLane = PreviewLane::Idle;
    if (!previewPortInjected) {
      previewPort.reset();
    }
    return NativePreviewFrameCancelProgress::Done;
  }

  [[nodiscard]] bool previewTerminalLocked(
      bool allowPublishedEnded = false) const noexcept {
    // published.ending remains latched together with published.ended. Only that fully
    // published state is reusable: the preceding audio-stop/drain interval is
    // still terminal to preview, as are Stop, Commit, and live failure.
    const bool endingIsTerminal =
        (published.ending || published.ended) &&
        !(allowPublishedEnded && published.ended);
    return exitRequested || publishedStop.has_value() ||
           commitPendingLocked() || published.liveFailed || endingIsTerminal;
  }

  // Caller owns mutex. Preview child completion and its public result must be
  // one transaction with Stop/Commit admission; otherwise a terminal command
  // can clear these facts only for a late child failure to resurrect them.
  [[nodiscard]] bool failPreviewHandoffLocked() noexcept {
    bool publishedFailure = false;
    if (publicPreviewPending && latestPreview.has_value()) {
      const protocol::PreviewFrame &command = *latestPreview;
      const protocol::PreviewFailed failed{
          command.stamp, command.generation, command.gesture, command.request,
          command.targetSeconds};
      if (protocol::valid(failed)) {
        previewFailedSlot = failed;
        publishedFailure = true;
      }
    }
    // Once quiescence has begun, keep normal dispatcher admission closed.
    // Commit's generation flush or exact Stop retirement is the only safe
    // recovery when the preview graph itself cannot finish the handoff.
    previewLane = PreviewLane::Failed;
    previewRequest = std::monostate{};
    publishedPreviewHandoff.reset();
    publishedPreview.reset();
    previewPresentedSlot.reset();
    publicPreviewLane = PublicPreviewLane::Failed;
    publicPreviewPending = false;
    return publishedFailure;
  }

  enum class PreviewChildCompletionPoint : std::uint8_t {
    Quiesce,
    Construction,
    Request,
    Pump,
    TakePresented,
  };

#if defined(WAM_NATIVE_TEST_SEAMS)
  void waitPreviewCompletionBarrier(
      PreviewChildCompletionPoint point) noexcept {
    NativeMediaSessionTestPreviewCompletionPoint expected =
        NativeMediaSessionTestPreviewCompletionPoint::None;
    switch (point) {
    case PreviewChildCompletionPoint::Quiesce:
      expected = NativeMediaSessionTestPreviewCompletionPoint::Quiesce;
      break;
    case PreviewChildCompletionPoint::Construction:
      expected = NativeMediaSessionTestPreviewCompletionPoint::Construction;
      break;
    case PreviewChildCompletionPoint::Request:
      expected = NativeMediaSessionTestPreviewCompletionPoint::Request;
      break;
    case PreviewChildCompletionPoint::Pump:
      expected = NativeMediaSessionTestPreviewCompletionPoint::Pump;
      break;
    case PreviewChildCompletionPoint::TakePresented:
      expected = NativeMediaSessionTestPreviewCompletionPoint::TakePresented;
      break;
    }
    if (previewCompletionBarrierPoint.load(std::memory_order_acquire) !=
        expected) {
      return;
    }
    std::atomic<bool>* const entered =
        previewCompletionBarrierEntered.load(std::memory_order_acquire);
    std::atomic<bool>* const release =
        previewCompletionBarrierRelease.load(std::memory_order_acquire);
    if (entered == nullptr || release == nullptr ||
        previewCompletionBarrierConsumed.exchange(
            true, std::memory_order_acq_rel)) {
      return;
    }
    entered->store(true, std::memory_order_release);
    while (!release->load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }
#endif

  // The child call returns while its live-issue permit is still held. This
  // transaction then releases the permit, observes any public Stop/Commit,
  // and commits the child result under the same mutex. Consequently a public
  // terminal accepted during the child call or its deterministic test barrier
  // can never be overwritten by a late success, failure, or presentation.
  template <typename Commit>
  [[nodiscard]] bool completePreviewChild(
      PreviewChildCompletionPoint point, bool allowPublishedEnded,
      Commit&& commit) noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    waitPreviewCompletionBarrier(point);
#else
    static_cast<void>(point);
#endif
    bool terminalWon = false;
    {
      std::lock_guard lock(mutex);
      liveIssueActive = false;
      terminalWon = previewTerminalLocked(allowPublishedEnded);
      if (!terminalWon) {
        std::forward<Commit>(commit)();
      }
    }
    if (terminalWon) {
      acceptPublishedCommands();
    }
    return !terminalWon;
  }

  void progressPreview() noexcept {
    if ((!previewHandoffInProgress() && !previewRequestPending()) ||
        previewLane == PreviewLane::Failed || stopPhase != StopPhase::None ||
        liveFailed || commitInFlight() || videoPort == nullptr) {
      return;
    }
    if (previewLane == PreviewLane::Idle ||
        previewLane == PreviewLane::HandoffRequested) {
      previewLane = PreviewLane::Quiescing;
    }
    // Dispatcher Exhausted is published only after both selected consumers
    // report EOS drained; Ended follows only after audio Stop Done. The main
    // video lane therefore owns no decoder/scheduler/output credit here and
    // must not be asked to enter its pre-EOS quiesce contract again.
    // A silent file that is paused on its last picture is as drained, and has
    // not ended.
    const bool previewFromPublishedEnd = endPhase == EndPhase::Ended;
    if ((previewFromPublishedEnd || endPhase == EndPhase::Exhausted) &&
        previewLane == PreviewLane::Quiescing) {
      previewLane = PreviewLane::Constructing;
    }
    if (previewLane == PreviewLane::Quiescing) {
      if (!beginLiveIssue(nullptr, previewFromPublishedEnd)) {
        acceptPublishedCommands();
        return;
      }
      const NativeVideoConsumerPreviewProgress progress =
          videoPort->quiesceForPreview(activeGeneration);
      bool continuePreview = true;
      bool requestWake = false;
      bool previewFailurePublished = false;
      if (!completePreviewChild(
              PreviewChildCompletionPoint::Quiesce,
              previewFromPublishedEnd, [&] {
                switch (progress) {
                case NativeVideoConsumerPreviewProgress::Done:
                  previewLane = PreviewLane::Constructing;
                  break;
                case NativeVideoConsumerPreviewProgress::Progress:
                  requestWake = true;
                  continuePreview = false;
                  break;
                case NativeVideoConsumerPreviewProgress::Quiescing:
                  continuePreview = false;
                  break;
                case NativeVideoConsumerPreviewProgress::StaleGeneration:
                case NativeVideoConsumerPreviewProgress::Failed:
                  previewFailurePublished = failPreviewHandoffLocked();
                  continuePreview = false;
                  break;
                }
              })) {
        return;
      }
      if (previewFailurePublished) {
        queueObservations();
      }
      if (requestWake) {
        dependencies.wake->notify();
      }
      if (!continuePreview) {
        return;
      }
    }
    if (!beginLiveIssue(nullptr, previewFromPublishedEnd)) {
      acceptPublishedCommands();
      return;
    }
    const bool laneReady = ensurePreviewLane();
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (std::atomic<bool>* const entered =
            previewConstructionBarrierEntered.load(
                std::memory_order_acquire)) {
      std::atomic<bool>* const release =
          previewConstructionBarrierRelease.load(std::memory_order_acquire);
      if (release != nullptr &&
          !previewConstructionBarrierConsumed.exchange(
              true, std::memory_order_acq_rel)) {
        entered->store(true, std::memory_order_release);
        while (!release->load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
      }
    }
#endif
    bool constructionFailed = false;
    bool constructionFailurePublished = false;
    if (!completePreviewChild(
            PreviewChildCompletionPoint::Construction,
            previewFromPublishedEnd, [&] {
              if (!laneReady) {
                constructionFailurePublished = failPreviewHandoffLocked();
                constructionFailed = true;
              } else if (previewLane != PreviewLane::Ready) {
                previewLane = PreviewLane::Ready;
                publicPreviewLane = PublicPreviewLane::Ready;
              }
            })) {
      return;
    }
    if (constructionFailurePublished) {
      queueObservations();
    }
    if (constructionFailed) {
      return;
    }
    if (!previewRequestPending()) {
      return;
    }
    if (auto* const queued = std::get_if<PreviewQueued>(&previewRequest)) {
      // The live-issue permit linearizes this child mutation against public
      // Stop/Commit admission. A terminal command accepted after the permit
      // owns the immediately following cleanup, never a second preview issue.
      if (!beginLiveIssue(nullptr, previewFromPublishedEnd, false)) {
        acceptPublishedCommands();
        return;
      }
      const NativePreviewFrameRequestStatus status = previewPort->request(previewCommand,
          std::move(queued->target));
      bool requestFailed = false;
      bool requestFailurePublished = false;
      if (!completePreviewChild(
              PreviewChildCompletionPoint::Request,
              previewFromPublishedEnd, [&] {
                if (status != NativePreviewFrameRequestStatus::Accepted &&
                    status != NativePreviewFrameRequestStatus::Replaced) {
                  requestFailurePublished = failPreviewHandoffLocked();
                  requestFailed = true;
                } else {
                  previewRequest = PreviewIssued{};
                }
              })) {
        return;
      }
      if (requestFailurePublished) {
        queueObservations();
      }
      if (requestFailed) {
        return;
      }
    }
    for (unsigned count = 0; count != kWorkerPassBudget; ++count) {
      if (!beginLiveIssue(nullptr, previewFromPublishedEnd)) {
        acceptPublishedCommands();
        return;
      }
      const NativePreviewFramePumpProgress progress =
          previewPort->pump();
      bool pumpFailed = false;
      bool pumpFailurePublished = false;
      if (!completePreviewChild(
              PreviewChildCompletionPoint::Pump,
              previewFromPublishedEnd, [&] {
                if (progress == NativePreviewFramePumpProgress::Failed ||
                    progress == NativePreviewFramePumpProgress::Stopped) {
                  pumpFailurePublished = failPreviewHandoffLocked();
                  pumpFailed = true;
                }
              })) {
        return;
      }
      if (pumpFailurePublished) {
        queueObservations();
      }
      if (pumpFailed) {
        return;
      }
      if (!beginLiveIssue(nullptr, previewFromPublishedEnd)) {
        acceptPublishedCommands();
        return;
      }
      std::optional<protocol::PreviewPresented> presented =
          previewPort->takePresented();
      bool tookPresentation = false;
      bool publish = false;
      bool invalidPresentation = false;
      bool presentationFailurePublished = false;
      if (!completePreviewChild(
              PreviewChildCompletionPoint::TakePresented,
              previewFromPublishedEnd, [&] {
                if (!presented.has_value()) {
                  return;
                }
                tookPresentation = true;
                if (latestPreview.has_value() &&
                    protocol::previewPresentedMatches(*latestPreview,
                                                      *presented)) {
                  previewPresentedSlot = *presented;
                  publicPreviewPending = false;
                  publish = true;
                } else if (!publishedPreview.has_value()) {
                  invalidPresentation = true;
                  presentationFailurePublished = failPreviewHandoffLocked();
                }
                previewRequest = std::monostate{};
              })) {
        return;
      }
      if (presentationFailurePublished) {
        queueObservations();
      }
      if (tookPresentation) {
        if (publish) {
          queueObservations();
        }
        if (invalidPresentation) {
          return;
        }
        // A newer preview can be accepted while the just-completed request is
        // being pumped. Pull it before returning so its already-coalesced wake
        // cannot be lost behind completion of the superseded presentation.
        acceptPublishedCommands();
        if (previewRequestPending()) {
          dependencies.wake->notify();
        }
        return;
      }
      if (progress == NativePreviewFramePumpProgress::Progress) {
        continue;
      }
      return;
    }
    dependencies.wake->notify();
  }

  [[nodiscard]] bool directRetire() noexcept {
    ownership = NativeMediaSessionOwnershipPhase::DirectRetiring;
    if (!directVideoRetired) {
      if (directVideoRetiredGeneration == 0) {
        directVideoRetiredGeneration =
            videoPort->highestExposedGeneration();
      }
      const auto progress =
          videoObserver->retire(directVideoRetiredGeneration,
                                stopCommand.invalidationGeneration.value);
      if (progress == media::NativeMediaConsumerProgress::Done) {
        directVideoRetired = true;
      } else if (progress == media::NativeMediaConsumerProgress::Progress) {
        dependencies.wake->notify();
        return false;
      } else if (progress ==
                 media::NativeMediaConsumerProgress::Quiescing) {
        return false;
      } else {
        stopPhase = StopPhase::Failed;
        return false;
      }
    }
    if (!directAudioRetired) {
      if (directAudioRetiredGeneration == 0) {
        // Never authority here: an audio-less generation has rebound it to
        // the silent timebase, whose generation is not the audio consumer's
        // exposure high water.
        directAudioRetiredGeneration = audioPort->highestExposedGeneration();
      }
      const auto progress =
          audioObserver->retire(directAudioRetiredGeneration,
                                stopCommand.invalidationGeneration.value);
      if (progress == media::NativeMediaConsumerProgress::Done) {
        directAudioRetired = true;
      } else if (progress == media::NativeMediaConsumerProgress::Progress) {
        dependencies.wake->notify();
        return false;
      } else if (progress ==
                 media::NativeMediaConsumerProgress::Quiescing) {
        return false;
      } else {
        stopPhase = StopPhase::Failed;
        return false;
      }
    }
    if (dispatcher != nullptr) {
      const MediaGeneration current = dispatcher->stats().generation;
      const auto closed = dispatcher->close(current);
      if (closed.status ==
          media::NativeMediaDispatcherLifecycleStatus::Pending) {
        if (dispatcher->stats().lastWait ==
            media::NativeMediaDispatcherWait::CallAgain) {
          dependencies.wake->notify();
        }
        return false;
      }
      if (closed.status != media::NativeMediaDispatcherLifecycleStatus::Done) {
        stopPhase = StopPhase::Failed;
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] bool retireObserved() noexcept {
    ownership = NativeMediaSessionOwnershipPhase::DispatcherRetiring;
    const auto result = dispatcher->retire(
        dispatcher->stats().generation,
        stopCommand.invalidationGeneration.value);
    if (result.status == media::NativeMediaDispatcherLifecycleStatus::Done) {
      return true;
    }
    if (result.status ==
            media::NativeMediaDispatcherLifecycleStatus::Pending &&
        dispatcher->stats().lastWait ==
            media::NativeMediaDispatcherWait::CallAgain) {
      dependencies.wake->notify();
    }
    if (result.status !=
        media::NativeMediaDispatcherLifecycleStatus::Pending) {
      stopPhase = StopPhase::Failed;
    }
    return false;
  }

  void progressStop() noexcept {
    // A published Stop failure is terminal: the router has already moved to
    // NativeStopFailed and no further port progress can change the outcome.
    // Re-entering retirement afterwards is not merely useless, it is a live
    // spin: every retirement pass observes the tracked video output, and an
    // output with a close still pending re-signals this worker's wake on each
    // observation, so wait() would never block again.
    if (stopPhase != StopPhase::Retiring) {
      return;
    }
    const NativePreviewFrameCancelProgress previewStopped =
        stopPreviewLaneForTerminal();
    if (previewStopped == NativePreviewFrameCancelProgress::Quiescing) {
      return;
    }
    if (previewStopped != NativePreviewFrameCancelProgress::Done) {
      stopPhase = StopPhase::Failed;
    }
    bool done = false;
    if (ownership == NativeMediaSessionOwnershipPhase::PrearmOwned ||
        ownership ==
            NativeMediaSessionOwnershipPhase::DispatcherUnobserved ||
        ownership == NativeMediaSessionOwnershipPhase::DirectRetiring) {
      if (videoObserver == nullptr || audioObserver == nullptr) {
        stopPhase = StopPhase::Failed;
      } else {
        done = directRetire();
      }
    } else if (ownership ==
                   NativeMediaSessionOwnershipPhase::DispatcherObserved ||
               ownership ==
                   NativeMediaSessionOwnershipPhase::DispatcherRetiring) {
      done = dispatcher != nullptr && retireObserved();
    } else if (ownership == NativeMediaSessionOwnershipPhase::Empty) {
      done = true;
    }
    if (stopPhase == StopPhase::Failed) {
      publishWorkerFacts();
      static_cast<void>(publishFailure(protocol::FailureReason::Stop, "stop",
                                       stopCommand.stamp));
      return;
    }
    if (done) {
      ownership = NativeMediaSessionOwnershipPhase::Closed;
      static_cast<void>(publishStopped());
    }
  }

  void progressPrepare() noexcept {
    if (stopPhase != StopPhase::None ||
        preparePhase != PreparePhase::Preparing) {
      return;
    }
    bool graphBuilt{};
    if (!withLiveIssue([&] { graphBuilt = buildGraph(); })) {
      acceptPublishedCommands();
      return;
    }
    if (!graphBuilt) {
      preparePhase = PreparePhase::Failed;
      static_cast<void>(publishFailure(protocol::FailureReason::Preparation, "open/graph",
                                       prepareCommand.stamp));
      return;
    }
    // From this point both concrete ports exist and exact retirement owns
    // them, even if Stop won during factory construction before video prearm.
    ownership = NativeMediaSessionOwnershipPhase::PrearmOwned;
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    NativeVideoConsumerArmProgress armed{};
    if (!withLiveIssue(
            [&] {
              armed = videoPort->armFirstGeneration(reservedGeneration);
            })) {
      acceptPublishedCommands();
      return;
    }
    switch (armed) {
    case NativeVideoConsumerArmProgress::Quiescing:
      return;
    case NativeVideoConsumerArmProgress::Done:
      break;
    case NativeVideoConsumerArmProgress::StaleGeneration:
case NativeVideoConsumerArmProgress::Failed:
      preparePhase = PreparePhase::Failed;
      static_cast<void>(publishFailure(protocol::FailureReason::Startup, "open/arm"));
      return;
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (stopPhase != StopPhase::None) {
      return;
    }
    bool transferred{};
    if (!withLiveIssue([&] { transferred = transferToDispatcher(); })) {
      acceptPublishedCommands();
      return;
    }
if (!transferred) {
      preparePhase = PreparePhase::Failed;
      static_cast<void>(publishFailure(protocol::FailureReason::Startup, "open/transfer"));
      return;
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    media::MediaSourceOpenOptions options;
    // Neither lane is individually required; the dispatcher still refuses a
    // descriptor that selects neither. A source with no audio track at all is
    // admitted and driven by NativeSilentTimebase; a source with no video
    // track at all is admitted audio-only and driven by the audio clock, which
    // is the authority in every other generation anyway. A source that carries
    // a lane the backend cannot select still fails its own admission (each
    // demuxer refuses the WHOLE FILE in that case), so relaxing these flags
    // never silently drops a real track.
    options.selection.requireVideo = false;
    options.selection.requireAudio = false;
    options.initialPosition = media::MediaSourceInitialPosition{
        initialPosition, media::MediaSeekMode::Accurate};
    options.bufferedStorage = binding.bufferedStorage;
    options.selection.preferredAudio = binding.preferredAudio;
    if (!beginLiveIssue()) {
      acceptPublishedCommands();
      return;
    }
    const auto opened = dispatcher->openLocalFile(
        binding.localPath, options, reservedGeneration);
    endLiveIssue();
    {
      const auto stats = dispatcher->stats();
      dispatcherObservedVideo = stats.videoExposedGeneration != 0;
      // Ownership tracks the VIDEO surfaces specifically -- an audio-only
      // generation has none, so it stays direct-retired, which is correct.
      // The clock refresh below must not ride that flag: it only needs to know
      // that the dispatcher has exposed this generation on SOME lane.
      dispatcherExposedGeneration =
          dispatcherObservedVideo || stats.audioExposedGeneration != 0;
      if (dispatcherObservedVideo) {
        ownership = NativeMediaSessionOwnershipPhase::DispatcherObserved;
      }
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (opened.status != media::NativeMediaDispatcherOpenStatus::Ready) {
      // Output prearm already exposed reservedGeneration. Therefore even a
      // source-level Unsupported result is a Startup failure requiring exact
      // Stop; UnsupportedSource would be a false generation-free proof.
      preparePhase = PreparePhase::Failed;
      {
        std::lock_guard lock(mutex);
        admissionRouteChoice =
            opened.status == media::NativeMediaDispatcherOpenStatus::Unsupported;
      }
      {
        const auto reason =
            opened.status == media::NativeMediaDispatcherOpenStatus::Failed
                ? protocol::FailureReason::Protocol
                : protocol::FailureReason::Startup;
        static_cast<void>(publishFailure(reason, "open"));
      }
      return;
    }
    const auto descriptor = dispatcher->descriptor();
if (descriptor == nullptr || !nativeV1Descriptor(*descriptor)) {
      preparePhase = PreparePhase::Failed;
      static_cast<void>(publishFailure(protocol::FailureReason::Protocol, "open/descriptor"));
      return;
    }
    // Backend-neutral admission proof. The dispatcher republishes the exact
    // immutable context the source admitted at Ready, so the session needs no
    // concrete backend observer to state this identity and the same check
    // covers every backend.
    std::shared_ptr<const media::MediaSourcePreparedContext>
        admittedAssetContext = dispatcher->preparedContext();
    if (admittedAssetContext == nullptr ||
        admittedAssetContext->descriptor().get() != descriptor.get() ||
        !admittedAssetContext->matchesPreviewBinding(binding.localPath,
                                                     descriptor)) {
      preparePhase = PreparePhase::Failed;
      static_cast<void>(publishFailure(protocol::FailureReason::Protocol, "open/context"));
      return;
    }
    assetContextSnapshot = std::move(admittedAssetContext);
    descriptorSnapshot = descriptor;
    // Bind the generation's timebase before anything can publish Prepared.
    // From here the Start / SetRunState / CommitSeek / Ended chains address
    // whichever authority this generation owns, with no further branching.
    if (!descriptor->selectedAudio.has_value()) {
      if (silentTimebase == nullptr) {
        silentTimebase = NativeSilentTimebase::create(dependencies.hostClock);
      }
      if (silentTimebase == nullptr ||
          !silentTimebase->activate(reservedGeneration, initialPosition)) {
        preparePhase = PreparePhase::Failed;
        static_cast<void>(publishFailure(protocol::FailureReason::Clock, "open/clock"));
        return;
      }
      authority = silentTimebase.get();
      dependencies.wake->setHostPacedDeadlines(dependencies.hostClock);
    }
    bool committed = false;
    {
      std::lock_guard lock(mutex);
      if (!publishedStop.has_value() && !published.liveFailed &&
          !commitPendingLocked() &&
          !factMailbox.has_value()) {
        activeGeneration = reservedGeneration;
        preparePhase = PreparePhase::Prepared;
        published.prepared = true;
        // Seek admission is bounded by the presentable ceiling, not the
        // source duration: the two differ exactly when audio outlives the last
        // picture, and a target in that tail would pass here only to be
        // refused by the video port's seek flush after the transport had
        // already been committed to it (the route then fails closed).
        publicDescriptor = descriptor;
        publicSeekCeiling = media::presentableSeekCeiling(*descriptor);
        publicSeekCeilingSeconds =
            media::mediaTimeSeconds(media::presentableSeekCeiling(*descriptor))
                .value_or(0.0);
        // A generation with no selected video track has no frame to preview
        // and never will: there is no thumbnail to decode, so every scrub
        // gesture would arm the lane, fail construction, and publish one
        // PreviewFailed per motion sample. State the absence ONCE, here, where
        // the descriptor is first known, and let preparePreviewHandoff() give
        // the quiet refusal its contract already promises.
        publicPreviewUnavailable = !descriptor->selectedVideo.has_value();
        published.ownership = ownership;
        published.dispatcherObservedVideo = dispatcherObservedVideo;
        // The selected video track's on-screen rectangle and HDR transfer,
        // carried on Prepared so window geometry and the Vivid gate come from
        // the container that was actually demuxed. Empty size for an
        // audio-only source, which the contract reads as "unknown".
        const media::MediaDisplaySize displaySize =
            media::mediaSourceDisplaySize(*descriptor);
        factMailbox.emplace(protocol::Prepared{
            prepareCommand.stamp, prepareCommand.sourceKey,
            {descriptorDurationSeconds(*descriptor),
             descriptor->selectedAudio.has_value(),
             descriptor->selectedVideo.has_value(), displaySize.width,
             displaySize.height,
             media::mediaSourceHighDynamicRange(*descriptor)},
            prepareCommand.reservedGeneration});
        committed = true;
      }
    }
    if (committed) {
      queueObservations();
    } else {
      acceptPublishedCommands();
    }
  }

  void progressStart() noexcept {
    if (stopPhase != StopPhase::None ||
        preparePhase != PreparePhase::Prepared ||
        startPhase != StartPhase::Queued ||
        startCommand.preparedGeneration.value != reservedGeneration) {
      return;
    }
if (authority == nullptr) {
      static_cast<void>(publishFailure(protocol::FailureReason::Startup, "start"));
      startPhase = StartPhase::Idle;
      return;
    }
    NativeAudioSessionProgress result{};
    if (!withLiveIssue([&] { result = authority->start(); })) {
      acceptPublishedCommands();
      return;
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (classify(result) == ChildStep::Retry) {
      return;
    }
if (result != NativeAudioSessionProgress::Done) {
      static_cast<void>(publishFailure(protocol::FailureReason::Startup, "start/audio"));
      startPhase = StartPhase::Idle;
      return;
    }
    // facts() includes any output event already published but not yet
    // consumed, so this baseline is linearized against render publication.
    std::uint64_t drawBaseline{};
    if (!withLiveIssue(
            [&] { drawBaseline = videoPort->lastOutputEventSequence(); })) {
      acceptPublishedCommands();
      return;
    }
    bool committed = false;
    {
      std::lock_guard lock(mutex);
      if (!publishedStop.has_value() && !published.liveFailed &&
          !commitPendingLocked() &&
          !factMailbox.has_value()) {
        startedDrawBaseline = drawBaseline;
        publicLastOutputEventSequence = drawBaseline;
        startPhase = StartPhase::Started;
        published.started = true;
        factMailbox.emplace(protocol::Started{
            startCommand.stamp, startCommand.preparedGeneration,
            drawBaseline});
        committed = true;
      }
    }
    if (committed) {
      queueObservations();
    } else {
      acceptPublishedCommands();
    }
  }

  void progressRunState() noexcept {
    if (!transportLive() || startPhase != StartPhase::Started || !runPending ||
        authority == nullptr) {
      return;
    }
    for (unsigned issueCount = 0; issueCount != kWorkerPassBudget; ++issueCount) {
      const protocol::SetRunState issued = runCommand;
      if (!beginLiveIssue(&issued)) {
        acceptPublishedCommands();
        return;
      }
      // Rate is a soft control, exactly like gain: it is snapped onto the
      // exact admission grid and published to the audio route, and a refusal
      // (no time-stretch unit on this machine) leaves the previous rate in
      // force rather than failing the transport. The clock's own authority is
      // unaffected either way -- it derives its rate from the intervals the
      // render callback publishes, not from this command. The live
      // preserve-pitch preference rides on the same command because it is
      // part of the same decision, and it is equally soft.
      // The metric reports this accepted intent. The clock's own state rate
      // is only refreshed on anchor/run, so after a rate change while running
      // it would keep naming the previous speed.
      if (authority->setRate(protocol::nativeRateRatio(issued.rate),
                             issued.preservePitch) ==
          NativeAudioSessionProgress::Done) {
        acceptedRate = protocol::nativeRateRatio(issued.rate).toDouble();
      }
      const NativeAudioSessionProgress result = authority->setPaused(issued.paused);
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY)
      if (!issued.paused && silentTimebase == nullptr &&
          result == NativeAudioSessionProgress::Done)
        media::audioBenchmarkStamp(media::AudioBenchmarkEvent::Play, activeGeneration);
#endif
      endLiveIssue();
      bool superseded = false;
      bool acknowledgementInserted = false;
      bool failed = false;
      {
        std::lock_guard lock(mutex);
        if (publishedStop.has_value()) {
          return;
        }
        if (publishedRun.has_value() &&
            protocol::follows(issued.stamp, publishedRun->stamp)) {
          runCommand = *publishedRun;
          publishedRun.reset();
          requestedRunStamp = runCommand.stamp;
          publicRequestedRunStamp = requestedRunStamp;
          superseded = true;
        } else if (result == NativeAudioSessionProgress::Done) {
          appliedRunStamp = issued.stamp;
          appliedPaused = issued.paused;
          publicAppliedRunStamp = appliedRunStamp;
          published.appliedPaused = appliedPaused;
          runPending = false;
          if (endPhase == EndPhase::Live) {
            runStateAppliedSlot =
                NativeMediaSessionRunStateApplied{issued};
            acknowledgementInserted = true;
          }
          if (issued.paused) {
            audioProofPending = issued;
          } else {
            audioProofPending.reset();
          }
        } else if (classify(result) != ChildStep::Retry) {
          failed = true;
        }
      }
      if (superseded) {
        continue;
      }
      if (failed) {
        static_cast<void>(
            publishFailure(protocol::FailureReason::AudioOutput, "run/audio"));
        return;
      }
      if (classify(result) == ChildStep::Retry) {
        return;
      }
      if (acknowledgementInserted) {
        queueObservations();
      }
      return;
    }
    dependencies.wake->notify();
  }

  void progressAudioClockProof() noexcept {
    if (!audioProofPending.has_value() || !transportLive() ||
        authority == nullptr) {
      return;
    }
    const protocol::SetRunState command = *audioProofPending;
    if (!command.paused || command.stamp != appliedRunStamp ||
        command.generation.value != activeGeneration) {
      audioProofPending.reset();
      return;
    }
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || published.ending || published.ended ||
          requestedRunStamp != appliedRunStamp ||
          publicRequestedRunStamp != appliedRunStamp) {
        return;
      }
    }
    media::NativeMediaClockSnapshot clock{};
    if (!withLiveIssue([&] { clock = authority->visibleClock(); })) {
      return;
    }
    const protocol::AudioClockProof proof{
        command.stamp,
        command.generation,
        protocol::AudioClockAnchorId{clock.publicationSerial},
        clock.mediaSeconds,
        true,
        clock.rate};
    // protocol::valid(proof) decides the rate: it admits exactly the
    // advertised pitch-preserved window and nothing else. Pinning the literal
    // unit rate here would refuse every non-unit proof, and a paused clock
    // reports the DECLARED rate, which is the playback rate.
    if (!clock.publicationCurrent || !clock.valid || clock.running ||
        clock.generation != command.generation.value ||
        !protocol::valid(proof)) {
      return;
    }
    audioProofPending.reset();
    publishAudioClock(proof);
  }

  // Idles the output AudioUnit once a pause has fully settled. Every render
  // callback is a real-time-thread wake, and a paused callback does nothing
  // but memset zeroes, so a paused session with a running output pays ~47
  // wakes/s to produce silence. NativeAudioSession::suspendOutputForPause() stops the
  // device without touching generation, stream cursor, ring or clock;
  // setPaused(false) restarts it on exactly the retained PCM.
  //
  // Deliberately not done inside setPaused(true). Measured on a built-in
  // output at a 1024-frame period, AudioOutputUnitStop blocks its
  // caller for ~16 ms and AudioOutputUnitStart for ~11 ms; that is free once
  // per user-initiated pause and is not free per committed scrub position,
  // where progressCommitSeek() pauses, seeks, starts and re-pauses the output
  // for every target. So the gate below is a full "nothing else wants the
  // output" proof. A commit or preview in flight would start the output again
  // within milliseconds, and progressEnded() and progressDeviceStop() own the stop after an end.
  // !audioProofPending means the paused clock proof has already been
  // published, so the render callback's own pause boundary already froze the
  // clock. That is what makes the stop exactly clock-neutral:
  // settleStopped()'s clock.pause() then takes NativeMediaClock's
  // already-paused early return and moves nothing.
  //
  // Quiescing and Invalid are both benign: the output re-arms the wake seam
  // before returning Quiescing, so the exiting callback brings the worker
  // straight back here, and Invalid only means the precondition moved.
  //
  // Start, like CommitReady below, is a paused landing and not a user pause:
  // the host answers Started with the run state it wants, and to stop the
  // output before that would cost a playing open a stop and a second start.
  void progressAudioSuspend() noexcept {
    if (authority == nullptr || !authority->suspendsForPause() ||
        startPhase != StartPhase::Started || !transportLive() ||
        !protocol::validLive(appliedRunStamp) || commitInFlight() ||
        previewRequestPending() || previewLane != PreviewLane::Idle ||
        runPending || !appliedPaused ||
        audioProofPending.has_value()) {
      return;
    }
    if (!beginLiveIssue()) {
      return;
    }
    {
      std::lock_guard lock(mutex);
      // CommitReady is a paused landing, not a user pause. Keep the already
      // primed output running silently until its mandatory SetRunState arrives.
      // Include the accepted mailbox command: it may not yet be in runPending.
      // The live-issue permit orders a later command after this suspension.
      if (publicCommit == PublicCommit::ReadyAwaitingRun ||
          publishedRun.has_value()) {
        liveIssueActive = false;
        return;
      }
    }
    const NativeAudioSessionProgress progress =
        authority->suspendForPause();
    endLiveIssue();
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (progress == NativeAudioSessionProgress::Failed) {
      static_cast<void>(publishFailure(protocol::FailureReason::AudioOutput, "pause-suspend/audio"));
    }
  }

  void progressAudioControls() noexcept {
    if (!transportLive() || authority == nullptr) {
      return;
    }
    if (gainPending) {
      NativeAudioSessionProgress result{};
      if (!withLiveIssue([&] { result = authority->setGain(requestedGain); })) {
        acceptPublishedCommands();
        return;
      }
      if (stopPublished()) {
        acceptPublishedCommands();
        return;
      }
      if (result == NativeAudioSessionProgress::Done) {
        gainPending = false;
      } else if (classify(result) != ChildStep::Retry) {
        static_cast<void>(
            publishFailure(protocol::FailureReason::AudioOutput, "gain/audio"));
        return;
      }
    }
    if (mutedPending && transportLive()) {
      NativeAudioSessionProgress result{};
      if (!withLiveIssue(
              [&] { result = authority->setMuted(requestedMuted); })) {
        acceptPublishedCommands();
        return;
      }
      if (stopPublished()) {
        acceptPublishedCommands();
        return;
      }
      if (result == NativeAudioSessionProgress::Done) {
        mutedPending = false;
      } else if (classify(result) != ChildStep::Retry) {
        static_cast<void>(
            publishFailure(protocol::FailureReason::AudioOutput, "mute/audio"));
      }
    }
  }

  [[nodiscard]] bool commitInFlight() const noexcept {
    return commitPhase != CommitPhase::Idle;
  }

  void recordCommitPhase() noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    const auto phase = static_cast<std::uint8_t>(commitPhase);
    const std::uint32_t length =
        commitPhaseTraceLength.load(std::memory_order_acquire);
    if (length < commitPhaseTrace.size()) {
      commitPhaseTrace[length].store(phase, std::memory_order_release);
      commitPhaseTraceLength.store(length + 1, std::memory_order_release);
    }
    commitPhaseObserved.store(phase, std::memory_order_release);
#endif
  }

  // Terminal reset on the Stop latch: not a step of the walk, so it is not in
  // the table. Called under `mutex`.
  void resetCommitPhase() noexcept {
    if (!commitInFlight()) {
      return;
    }
    commitPhase = CommitPhase::Idle;
    recordCommitPhase();
  }

  void failCommitSeek(const char* stage) noexcept {
    static_cast<void>(publishFailure(protocol::FailureReason::CommitSeek, stage,
                                     commitCommand.stamp));
  }

  // True only when a transport mutation of the commit walk completed and the
  // walk may take its next step. A Stop that won the permit race, a Quiescing
  // or WaitingForData child (retried on its own wake) and a failure published
  // by name all leave the phase where it is; the caller returns on each.
  [[nodiscard]] bool commitTransportDone(NativeAudioSessionProgress progress,
                                         const char* stage) noexcept {
    if (stopPublished()) {
      acceptPublishedCommands();
      return false;
    }
    if (classify(progress) == ChildStep::Retry) {
      return false;
    }
    if (progress != NativeAudioSessionProgress::Done) {
      char named[96];
      std::snprintf(named, sizeof named, "%s %s", stage,
                    progress == NativeAudioSessionProgress::Invalid
                        ? "refused"
                        : "failed");
      failCommitSeek(named);
      return false;
    }
    return true;
  }

  [[nodiscard]] bool commitTransportPaused(const char* stage) noexcept {
    NativeAudioSessionProgress paused{};
    if (!withLiveIssue(
            [&] {
              paused = authority->setPaused(true);
            }, nullptr, false, true)) {
      acceptPublishedCommands();
      return false;
    }
    return commitTransportDone(paused, stage);
  }

  // The one runtime step of the commit walk. A step the table refuses is a
  // session defect, not a media condition: it is named on stderr, latched as a
  // CommitSeek live failure, and never applied. Must not run under `mutex`.
  [[nodiscard]] bool enterCommitPhase(CommitPhase next) noexcept {
#if defined(WAM_NATIVE_TEST_SEAMS)
    if (commitPhaseFault != nullptr &&
        commitPhaseFault->exchange(false, std::memory_order_acq_rel)) {
      next = commitPhase;
    }
#endif
    if (!nativeMediaSessionCommitStepAdmitted(commitPhase, next)) {
      char stage[64];
      std::snprintf(stage, sizeof stage, "commit-seek/phase %s->%s",
                    nativeMediaSessionCommitPhaseName(commitPhase),
                    nativeMediaSessionCommitPhaseName(next));
      failCommitSeek(stage);
      return false;
    }
    commitPhase = next;
    recordCommitPhase();
    return true;
  }

  void progressCommitSeek() noexcept {
    if (!commitInFlight() || stopPhase != StopPhase::None || liveFailed ||
        dispatcher == nullptr || authority == nullptr) {
      return;
    }

    const NativePreviewFrameCancelProgress previewStopped =
        stopPreviewLaneForTerminal();
    if (previewStopped == NativePreviewFrameCancelProgress::Quiescing) {
      return;
    }
    if (previewStopped != NativePreviewFrameCancelProgress::Done) {
      failCommitSeek("commit-seek/preview-stop");
      return;
    }

    // Pause the retired generation before source/consumer seek. Pointer
    // scrubs normally arrive already paused, while direct seeks and Starting
    // reentrancy still need this explicit physical barrier.
    if (commitPhase == CommitPhase::PausingSource) {
      if (!commitTransportPaused("commit-seek/source-pause") ||
          !enterCommitPhase(CommitPhase::IssuingSeek)) {
        return;
      }
    }

    if (commitPhase == CommitPhase::IssuingSeek) {
      media::NativeMediaDispatcherSeekOutcome sought{};
      if (!withLiveIssue(
              [&] {
                sought = dispatcher->seek(
                    {commitCommand.targetGeneration.value, commitTarget,
                     media::MediaSeekMode::Accurate});
              }, nullptr, false, true)) {
        acceptPublishedCommands();
        return;
      }
      if (stopPublished()) {
        acceptPublishedCommands();
        return;
      }
      if (sought.status == media::NativeMediaDispatcherSeekStatus::Failed ||
          sought.status == media::NativeMediaDispatcherSeekStatus::Rejected) {
        failCommitSeek("commit-seek/dispatcher-seek");
        return;
      }
      if (!enterCommitPhase(CommitPhase::AwaitingSeekCommit)) {
        return;
      }
      endPhase = EndPhase::Live;
      if (sought.status == media::NativeMediaDispatcherSeekStatus::Accepted) {
        if (!enterCommitPhase(CommitPhase::ActivatingTimebase)) {
          return;
        }
      } else if (dispatcher->stats().lastWait ==
                 media::NativeMediaDispatcherWait::CallAgain) {
        dependencies.wake->notify();
      }
    }

    if (commitPhase == CommitPhase::AwaitingSeekCommit) {
      if (!beginLiveIssue(nullptr, false, true)) {
        acceptPublishedCommands();
        return;
      }
      const media::NativeMediaDispatcherStep step = dispatcher->step();
      endLiveIssue();
      publishVideoDueHint();
      if (stopPublished()) {
        acceptPublishedCommands();
        return;
      }
      if (step.action == media::NativeMediaDispatcherAction::SeekCommitted) {
        if (!enterCommitPhase(CommitPhase::ActivatingTimebase)) {
          return;
        }
      } else if (step.state == media::NativeMediaDispatcherState::Failed ||
                 step.action == media::NativeMediaDispatcherAction::Failed) {
        failCommitSeek("commit-seek/seek-commit");
        return;
      } else {
        if (step.wait == media::NativeMediaDispatcherWait::CallAgain) {
          dependencies.wake->notify();
        }
        return;
      }
    }

    activeGeneration = commitCommand.targetGeneration.value;
    // An audio-less generation has no consumer for the dispatcher to flush, so
    // nothing has moved its timebase onto the committed generation. Do that
    // here, at the same point the dispatcher's flush would have reactivated
    // NativeAudioSession, and land it paused at the exact commit target so
    // refreshClockForCommit() matches it exactly.
    if (commitPhase == CommitPhase::ActivatingTimebase) {
      if (silentTimebase != nullptr &&
          !silentTimebase->activate(commitCommand.targetGeneration.value,
                                    commitTarget)) {
        failCommitSeek("commit-seek/timebase-activate");
        return;
      }
      if (!enterCommitPhase(CommitPhase::StartingAudio)) {
        return;
      }
    }
    // Dispatcher seek flushes NativeAudioSession and leaves the target
    // generation activated but Ready (render admission closed). Start must therefore
    // follow SeekCommitted for every commit, not only replay from Ended.
    if (commitPhase == CommitPhase::StartingAudio) {
      NativeAudioSessionProgress started{};
      if (!withLiveIssue(
              [&] { started = authority->start(); }, nullptr, false, true)) {
        acceptPublishedCommands();
        return;
      }
      if (!commitTransportDone(started, "commit-seek/audio-start")) {
        return;
      }
      {
        std::lock_guard lock(mutex);
        if (publishedStop.has_value()) {
          return;
        }
        startPhase = StartPhase::Started;
        published.started = true;
        publicStartAccepted = true;
        publishedStart.reset();
        startedDrawBaseline = commitDrawBaseline;
      }
      if (!enterCommitPhase(CommitPhase::PausingTarget)) {
        return;
      }
    }
    // Reassert the target-generation pause after Start. NativeAudioSession
    // starts with the flush-retained paused intent; this call makes that clock
    // state an explicit completed child mutation before readiness proofs.
    if (commitPhase == CommitPhase::PausingTarget) {
      if (!commitTransportPaused("commit-seek/target-pause") ||
          !enterCommitPhase(CommitPhase::AwaitingProofs)) {
        return;
      }
    }
    progressCommitProofs();
  }

  // AwaitingProofs: gather the paused-clock and covering-frame proofs, then
  // publish CommitReady and close the walk.
  void progressCommitProofs() noexcept {
    refreshClockForCommit();
    captureCommitProofs();
    // Match the ordinary playback work budget. CallAgain is immediately
    // runnable work, not a reason to round-trip the worker semaphore for each
    // demux packet. The exact same covering-frame proof remains mandatory.
    for (unsigned stepCount = 0; !commitVideoProof.has_value() && stepCount != kWorkerPassBudget;
         ++stepCount) {
      if (!beginLiveIssue(nullptr, false, true)) {
        acceptPublishedCommands();
        return;
      }
      // The audio route is now paused at the target with a primed ring and
      // only this loop's video draw can release it, so a full audio buffer can
      // no longer mean "the pipeline is ahead". Name the window for the
      // dispatcher: audio backpressure must stop closing the merged read while
      // the video decoder still needs access units to emit the covering frame.
      const media::NativeMediaDispatcherStep step =
          dispatcher->step(/*seekSettleReadAhead=*/true);
      endLiveIssue();
      publishVideoDueHint();
      if (stopPublished()) {
        acceptPublishedCommands();
        return;
      }
      if (step.state == media::NativeMediaDispatcherState::Failed ||
          step.action == media::NativeMediaDispatcherAction::Failed) {
        failCommitSeek("commit-seek/proof");
        return;
      }
      captureCommitProofs();
      if (step.wait != media::NativeMediaDispatcherWait::CallAgain) break;
      if (!commitVideoProof.has_value() && stepCount + 1 == kWorkerPassBudget) {
        dependencies.wake->notify();
      }
    }
    if (commitAudioProof.has_value() && commitVideoProof.has_value() &&
        publishCommitReady(commitCommand, commitDrawBaseline,
                           *commitAudioProof, *commitVideoProof)) {
      if (!enterCommitPhase(CommitPhase::Idle)) {
        return;
      }
      commitAudioProof.reset();
      commitVideoProof.reset();
    }
  }

  void refreshClockForCommit() noexcept {
    if (commitPhase != CommitPhase::AwaitingProofs ||
        commitAudioProof.has_value()) {
      return;
    }
    media::NativeMediaClockSnapshot clock{};
    if (!withLiveIssue(
            [&] { clock = authority->visibleClock(); }, nullptr, false, true)) {
      return;
    }
    const protocol::AudioClockProof proof{
        commitCommand.stamp, commitCommand.targetGeneration,
        protocol::AudioClockAnchorId{clock.publicationSerial},
        clock.mediaSeconds, true, clock.rate};
    if (clock.publicationCurrent && clock.valid && !clock.running &&
        clock.generation == commitCommand.targetGeneration.value &&
        media::compareMediaTime(clock.exactPausedTarget, commitTarget) ==
            media::MediaTimeOrder::Equal &&
        protocol::valid(proof)) {
      childLifetime->clock->snapshot = clock;
      commitAudioProof = proof;
      exactCommitProof.audioPresentationStart = clock.exactAudioPresentationStart;
      exactCommitProof.audioLaneAbsent = silentTimebase != nullptr;
      if (dispatcher) {
        const auto timeline = dispatcher->timeline();
        if (timeline) exactCommitProof.actualDecodeStart = timeline->actualDecodeStart;
      }
    }
  }

  // True for a generation this session admitted with no selected video track:
  // an audio-only file. Read from the descriptor the session already retained,
  // so it can never disagree with what the dispatcher configured.
  [[nodiscard]] bool videoLessGeneration() const noexcept {
    return descriptorSnapshot != nullptr &&
           !descriptorSnapshot->selectedVideo.has_value();
  }

  void captureCommitProofs() noexcept {
    if (commitPhase != CommitPhase::AwaitingProofs ||
        commitVideoProof.has_value()) {
      return;
    }
    if (videoLessGeneration()) {
      // There is no covering frame to wait for, and none to forge: state the
      // absence and let the audio clock carry the whole commit proof. See
      // VideoDrawProof::videoLaneAbsent in native_playback_contract.hpp.
      protocol::VideoDrawProof absent;
      absent.stamp = commitCommand.stamp;
      absent.generation = commitCommand.targetGeneration;
      absent.videoLaneAbsent = true;
      if (protocol::valid(absent)) {
        commitVideoProof = absent;
      }
      return;
    }
    if (videoPort == nullptr) {
      return;
    }
    std::optional<NativeTrackedVideoEvent> event{};
    if (!withLiveIssue(
            [&] {
              event = videoPort->takeOutputEvent();
            }, nullptr, false, true)) {
      return;
    }
    if (!event.has_value() ||
        event->kind != NativeTrackedVideoEventKind::FrameDrawn ||
        event->eventSequence == 0 ||
        event->eventSequence <= commitDrawBaseline ||
        event->generation != commitCommand.targetGeneration.value ||
        event->timing.generation != commitCommand.targetGeneration.value) {
      return;
    }
    double presentationSeconds = 0.0;
    double durationSeconds = 0.0;
    if (!presentedFrameInterval(event->timing, &presentationSeconds,
                                &durationSeconds)) {
      return;
    }
    const protocol::VideoDrawProof proof{
        commitCommand.stamp, commitCommand.targetGeneration,
        event->eventSequence, presentationSeconds, durationSeconds};
    const auto exactStart = exactFrameTime(event->timing.presentationTime);
    const auto exactDuration = exactFrameTime(event->timing.duration);
    if (!protocol::valid(proof) || !exactStart || !exactDuration ||
        !media::exactFrameCovers(*exactStart, *exactDuration, commitTarget)) {
      return;
    }
    {
      std::lock_guard lock(mutex);
      publicLastOutputEventSequence =
          std::max(publicLastOutputEventSequence, event->eventSequence);
    }
    lastVideoDrawProofSequence = event->eventSequence;
    commitVideoProof = proof;
    exactCommitProof.videoStart = *exactStart;
    exactCommitProof.videoDuration = *exactDuration;
  }

  void captureVideoDrawProof() noexcept {
    if (!transportLive() || videoPort == nullptr) {
      return;
    }
    // A frame drawn before Start is kept until something newer is drawn: if
    // the session then stays paused, it is the picture on screen.
    if (!retainedVideoEvent.has_value() ||
        retainedVideoEvent->eventSequence <= startedDrawBaseline) {
      if (!beginLiveIssue()) {
        return;
      }
      if (auto next = videoPort->takeOutputEvent()) retainedVideoEvent = next;
      endLiveIssue();
    }
    const std::optional<NativeTrackedVideoEvent>& event = retainedVideoEvent;
    if (!event.has_value() ||
        event->eventSequence == 0) {
      return;
    }
    if (event->kind != NativeTrackedVideoEventKind::FrameDrawn ||
        event->eventSequence <= lastVideoDrawProofSequence ||
        event->generation != activeGeneration) {
      retainedVideoEvent.reset();
      return;
    }
    {
      std::lock_guard lock(mutex);
      if (startPhase != StartPhase::Started ||
          !protocol::validLive(appliedRunStamp) ||
          requestedRunStamp != appliedRunStamp ||
          publicRequestedRunStamp != appliedRunStamp ||
          publishedStop.has_value() || published.ending || published.ended) {
        return;
      }
    }
    // A running session draws again, and that frame is its first proof.
    if (event->eventSequence <= startedDrawBaseline && !appliedPaused) {
      retainedVideoEvent.reset();
      return;
    }
    double presentationSeconds = 0.0;
    double durationSeconds = 0.0;
    if (event->timing.generation != activeGeneration ||
        !presentedFrameInterval(event->timing, &presentationSeconds,
                                &durationSeconds)) {
      retainedVideoEvent.reset();
      return;
    }
    const protocol::VideoDrawProof proof{
        appliedRunStamp,
        protocol::Generation{activeGeneration},
        event->eventSequence,
        presentationSeconds,
        durationSeconds};
    if (!protocol::valid(proof)) {
      retainedVideoEvent.reset();
      return;
    }
    lastVideoDrawProofSequence = event->eventSequence;
    {
      std::lock_guard lock(mutex);
      publicLastOutputEventSequence =
          std::max(publicLastOutputEventSequence, event->eventSequence);
    }
    if (!firstExactDrawCaptured) {
      const auto sampled = videoPort->metrics();
      if (sampled && sampled->firstDrawPts.valid()) {
        std::lock_guard lock(mutex);
        exactDrawSlot = NativeMediaSessionExactDraw{proof.stamp, proof.generation,
            proof.drawSequence, sampled->firstDrawPts, {}};
        firstExactDrawCaptured = true;
      }
    }
    retainedVideoEvent.reset();
    publishVideoDraw(proof);
  }

  [[nodiscard]] bool publishEnded(double finalPositionSeconds) noexcept {
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || liveFailed ||
          endPhase == EndPhase::Ended ||
          !protocol::validPosition(finalPositionSeconds)) {
        return false;
      }
      if (factMailbox.has_value()) {
        return false;
      }
      endPhase = EndPhase::Ended;
      published.ending = true;
      published.ended = true;
      runStateAppliedSlot.reset();
      audioClockSlot.reset();
      videoDrawSlot.reset();
      factMailbox.emplace(protocol::Ended{
          endingStamp, protocol::Generation{activeGeneration},
          finalPositionSeconds});
    }
    queueObservations();
    return true;
  }

  // Exhaustion closes live admission before any further proof capture. The
  // stamp remains mutex-owned so a late SetRunState accepted while audio Stop
  // is quiescing can atomically replace it without racing the worker.
  [[nodiscard]] bool latchEnding() noexcept {
    if (endPhase == EndPhase::Exhausted && lastPictureSecondsLeft() > 0.0) {
      return false;
    }
    std::lock_guard lock(mutex);
    if (endPhase != EndPhase::Exhausted || liveFailed ||
        publishedStop.has_value() || publicCommit != PublicCommit::Idle ||
        startPhase != StartPhase::Started ||
        !protocol::validLive(latestAcceptedStamp)) {
      return endingLatched();
    }
    endingStamp = latestAcceptedStamp;
    endPhase = EndPhase::Ending;
    published.ending = true;
    dependencies.wake->publishVideoDueHostTicks(0);
    clearForEndingLocked();
    return true;
  }

  void progressEnded() noexcept {
    if ((endPhase != EndPhase::Exhausted && endPhase != EndPhase::Ending) ||
        liveFailed || stopPhase != StopPhase::None ||
        startPhase != StartPhase::Started || authority == nullptr) {
      return;
    }
    if (endPhase == EndPhase::Exhausted && !latchEnding()) {
      return;
    }
    NativeAudioSessionProgress stopped{};
    if (!withLiveIssue([&] { stopped = authority->stopKeepingDevice(); }, nullptr, true)) {
      return;
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (classify(stopped) == ChildStep::Retry) {
      return;
    }
    if (stopped != NativeAudioSessionProgress::Done) {
      static_cast<void>(publishFailure(protocol::FailureReason::AudioOutput, "ended/audio-stop"));
      return;
    }
    media::NativeMediaClockSnapshot clock{};
    if (!withLiveIssue(
            [&] { clock = authority->visibleClock(); }, nullptr, true)) {
      return;
    }
    if (stopPublished()) {
      acceptPublishedCommands();
      return;
    }
    if (!clock.publicationCurrent || !clock.valid || clock.running ||
        clock.generation != activeGeneration ||
        protocol::routeForRate(clock.rate) !=
            protocol::RateRoute::NativeVersion1 ||
        !protocol::validPosition(clock.mediaSeconds)) {
      static_cast<void>(publishFailure(protocol::FailureReason::Clock, "ended/clock"));
      return;
    }
    // The worker wakes a little after the last picture of a silent file ends.
    if (silentTimebase != nullptr) {
      clock.mediaSeconds = std::min(
          clock.mediaSeconds, media::mediaTimeSeconds(videoPort->lastPictureEnd())
                                  .value_or(clock.mediaSeconds));
    }
    if (publishEnded(clock.mediaSeconds) && authority->suspendsForPause()) {
      deviceStopsAt = hostTicksNow() + silentTicksAfter(clock.mediaSeconds);
      publishVideoDueHint();
    }
  }

  [[nodiscard]] std::uint64_t hostTicksNow() const noexcept {
    return dependencies.hostClock.readTicks(dependencies.hostClock.context);
  }
  [[nodiscard]] std::uint64_t hostTicksFor(double seconds) const noexcept {
    return static_cast<std::uint64_t>(
        std::ceil(seconds * static_cast<double>(dependencies.hostClock.ticksPerSecond)));
  }

  // Sound has ended when the last of it was heard. Without sound, a file ends
  // when its last picture has been on screen for as long as it lasts, and no
  // picture that follows says so. This is how much of it is left.
  [[nodiscard]] double lastPictureSecondsLeft() const noexcept {
    if (endPhase != EndPhase::Exhausted || silentTimebase == nullptr) {
      return 0.0;
    }
    const auto end = media::mediaTimeSeconds(videoPort->lastPictureEnd());
    return end ? *end - silentTimebase->visibleClock().mediaSeconds : 0.0;
  }

  // How long the device goes on in silence after an end at `position`. Stopping
  // it and starting it again takes 60 ms, which a file that plays over and over
  // pays at each end. Half a second after the last sound is enough for
  // whatever plays it again; silence at the end of the file counts.
  [[nodiscard]] std::uint64_t silentTicksAfter(double position) const noexcept {
    constexpr double kSeconds = 0.5;
    const auto* sound = selectedTrack(*descriptorSnapshot, descriptorSnapshot->selectedAudio);
    const double soundEnd =
        sound ? media::mediaTimeSeconds(sound->duration).value_or(position) : position;
    return hostTicksFor(std::max(0.0, kSeconds - std::max(0.0, position - soundEnd) / acceptedRate));
  }

  void progressDeviceStop() noexcept {
    if (deviceStopsAt == 0 || hostTicksNow() < deviceStopsAt) {
      return;
    }
    NativeAudioSessionProgress stopped{};
    if (!withLiveIssue([&] { stopped = authority->stop(); }, nullptr, true)) {
      return;
    }
    // A callback still in flight wakes the worker when it is out.
    if (classify(stopped) != ChildStep::Retry) {
      deviceStopsAt = 0;
    }
    dependencies.wake->publishVideoDueHostTicks(0);
  }

  // Out-of-band diagnostic publication. Runs only while a host metrics stream
  // or the owner's seek watchdog has armed it, so a build with no metrics stream attached pays exactly one
  // relaxed atomic load per worker pass and never samples a child at all.
  //
  // Every counter it publishes is worker-confined at its source: the video
  // consumer's facts() is owner-serialized and the cached clock snapshot is
  // plain memory that refreshClock() writes. Sampling them here and storing
  // relaxed atomics is what lets a GUI sampler read them without a data race.
  // The individual slots are not published as one transaction; a reader can
  // observe a video counter from this pass beside an audio counter from the
  // previous one. That is deliberate and harmless for a rate metric whose
  // window is orders of magnitude longer than a worker pass.
  void publishMetrics() noexcept {
    if (!metricsHostArmed.load(std::memory_order_relaxed) &&
        !metricsSeekArmed.load(std::memory_order_relaxed)) {
      return;
    }
    if (const auto sampled = videoPort ? videoPort->metrics() : std::nullopt) {
      const auto timeline = dispatcher ? dispatcher->timeline() : std::nullopt;
      metricsSlowSeek.store(commitInFlight() && timeline &&
          media::isSlowVideoSeek(timeline->requestedTarget, timeline->actualDecodeStart),
          std::memory_order_relaxed);
      metricsDrawnFrames.store(sampled->drawnFrames, std::memory_order_relaxed);
      metricsDecodedPrerollFrames.store(sampled->decodedPrerollFrames, std::memory_order_relaxed);
      metricsSubmittedFrames.store(sampled->submittedFrames,
                                   std::memory_order_relaxed);
      metricsSupersededFrames.store(sampled->supersededFrames,
                                    std::memory_order_relaxed);
      metricsDiscardedLateFrames.store(sampled->discardedLateFrames,
                                       std::memory_order_relaxed);
      metricsVideoValid.store(true, std::memory_order_relaxed);
    }
    if (const auto stats =
            authority ? authority->renderStats() : std::nullopt) {
      metricsAudioUnderrunCallbacks.store(stats->underrunCallbacks,
                                          std::memory_order_relaxed);
      metricsAudioClockAdvancedUnderruns.store(
          stats->clockAdvancedUnderruns, std::memory_order_relaxed);
      metricsAudioRetiredLateFrames.store(stats->retiredLateFrames,
                                          std::memory_order_relaxed);
      metricsAudioCallbacks.store(stats->callbacks,
                                  std::memory_order_relaxed);
      metricsAudioRenderedFrames.store(stats->renderedFrames,
                                       std::memory_order_relaxed);
      metricsAudioValid.store(true, std::memory_order_relaxed);
    }
    // The cached snapshot is the same value the video consumer schedules
    // against, so it needs no second live clock sample and no live-issue
    // permit. refreshClock() only replaces it with a publicationCurrent
    // sample, so a stale value here is always a real earlier observation.
    const media::NativeMediaClockSnapshot clock = childLifetime->clock->snapshot;
    if (clock.valid) {
      std::uint64_t mediaSecondsBits = 0;
      std::uint64_t rateBits = 0;
      static_assert(sizeof(mediaSecondsBits) == sizeof(clock.mediaSeconds));
      std::memcpy(&mediaSecondsBits, &clock.mediaSeconds,
                  sizeof(mediaSecondsBits));
      std::memcpy(&rateBits, &acceptedRate, sizeof(rateBits));
      metricsMediaSecondsBits.store(mediaSecondsBits,
                                    std::memory_order_relaxed);
      metricsClockRateBits.store(rateBits, std::memory_order_relaxed);
      metricsClockValid.store(true, std::memory_order_relaxed);
    }
  }

  // The UI playhead for a RUNNING generation is normally the exact presentation
  // time of the frame that was just drawn (see
  // NativePlaybackOwner::consumeVideoDraw). An audio-only generation draws no
  // frames, so that observation never arrives and the scrubber would sit at the
  // seek target for the whole song. Publish the running audio clock instead --
  // the same clock the drawn-frame PTS is scheduled against, and the position
  // authority in every generation. It is coalesced into the capacity-one
  // audioClock slot exactly like a draw proof, so it costs one latest-value
  // store per worker pass and no extra wake.
  void publishRunningPositionForVideoLessGeneration() noexcept {
    if (!videoLessGeneration() || authority == nullptr ||
        !transportLive() || appliedPaused || commitInFlight()) {
      return;
    }
    protocol::Stamp runStamp{};
    protocol::Generation runGeneration{activeGeneration};
    {
      std::lock_guard lock(mutex);
      if (publishedStop.has_value() || published.ending || published.ended ||
          requestedRunStamp != appliedRunStamp ||
          publicRequestedRunStamp != appliedRunStamp) {
        return;
      }
      runStamp = appliedRunStamp;
    }
    if (!protocol::validLive(runStamp) || !protocol::validLive(runGeneration)) {
      return;
    }
    const media::NativeMediaClockSnapshot clock = childLifetime->clock->snapshot;
    if (!clock.valid || clock.generation != runGeneration.value) {
      return;
    }
    // The proof states the transport rate, as a paused proof does. A running
    // snapshot's `rate` is the measured slope of a whole-tick host span, which
    // can land just outside the admitted window at exactly 0.25x or 4x.
    const protocol::AudioClockProof proof{
        runStamp, runGeneration,
        protocol::AudioClockAnchorId{clock.publicationSerial},
        clock.mediaSeconds, false, clock.requestedRate};
    if (!protocol::valid(proof)) {
      return;
    }
    publishAudioClock(proof);
  }

  void refreshClock() noexcept {
    if (authority != nullptr && dispatcherExposedGeneration) {
      media::NativeMediaClockSnapshot sampled{};
      if (!withLiveIssue([&] { sampled = authority->visibleClock(); })) {
        return;
      }
      if (stopPublished()) {
        return;
      }
      if (sampled.publicationCurrent) {
        childLifetime->clock->snapshot = sampled;
      }
    }
  }

#if defined(WAM_NATIVE_TEST_SEAMS)
  struct WorkerAutoreleasePoolProbe final {
    explicit WorkerAutoreleasePoolProbe(Impl* owner) noexcept : owner(owner) {
      owner->workerAutoreleasePoolsEntered.fetch_add(1,
                                                     std::memory_order_acq_rel);
      const std::uint64_t active =
          owner->workerAutoreleasePoolsActive.fetch_add(
              1, std::memory_order_acq_rel) +
          1;
      std::uint64_t peak =
          owner->workerAutoreleasePoolsPeak.load(std::memory_order_acquire);
      while (peak < active &&
             !owner->workerAutoreleasePoolsPeak.compare_exchange_weak(
                 peak, active, std::memory_order_acq_rel,
                 std::memory_order_acquire)) {
      }
    }

    ~WorkerAutoreleasePoolProbe() {
      owner->workerAutoreleasePoolsActive.fetch_sub(1,
                                                    std::memory_order_acq_rel);
      owner->workerAutoreleasePoolsDrained.fetch_add(1,
                                                     std::memory_order_release);
    }

    Impl* owner;
  };
#endif

  void syncHostPacedDeadlines() noexcept {
    const bool active = deviceStopsAt != 0 ||
                        (transportLive() &&
                         (commitInFlight() || previewRequestPending() ||
                          !appliedPaused));
    dependencies.wake->setHostPacedDeadlines(
        active ? dependencies.hostClock : media::NativeMediaHostClock{},
        silentTimebase != nullptr);
  }

  void work() noexcept {
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
    // Materialize diagnostic TLS before any presentation deadline can be armed.
    if (media::late_trace::enabled) media::late_trace::worker = {};
#endif
    while (true) {
      syncHostPacedDeadlines();
      dependencies.wake->wait();
      // std::thread has no run-loop-owned autorelease boundary. Establish one
      // only after a wake is consumed and drain it before the worker blocks
      // again, bounding Foundation/AVFoundation temporaries to one pass.
      @autoreleasepool {
#if defined(WAM_NATIVE_TEST_SEAMS)
        WorkerAutoreleasePoolProbe workerAutoreleasePoolProbe{this};
#endif
        {
          std::lock_guard lock(mutex);
          if (exitRequested) {
            break;
          }
        }
        acceptPublishedCommands();
        // A rejected GUI enqueue retains its observations. Retry once through
        // the event-driven wake, then again only when real session
        // work wakes this worker; never poll or invoke the controller inline.
        queueObservations();
#if defined(WAM_NATIVE_TEST_SEAMS)
        if (commandDrainBarrierEntered != nullptr &&
            commandDrainBarrierRelease != nullptr &&
            !commandDrainBarrierConsumed.exchange(true,
                                                  std::memory_order_acq_rel)) {
          commandDrainBarrierEntered->store(true, std::memory_order_release);
          while (!commandDrainBarrierRelease->load(std::memory_order_acquire)) {
            std::this_thread::yield();
          }
        }
#endif
        publishPendingFailure();
        if (factBlocked()) {
          continue;
        }
        if (stopPhase != StopPhase::None) {
          progressStop();
          continue;
        }
        if (liveFailed) {
          continue;
        }
        if (commitInFlight()) {
          progressCommitSeek();
          publishMetrics();
          if (stopPhase != StopPhase::None) {
            progressStop();
          }
          continue;
        }
        refreshClock();
        publishRunningPositionForVideoLessGeneration();
        publishMetrics();
        if (preparePhase == PreparePhase::Preparing) {
          progressPrepare();
        }
        if (stopPhase != StopPhase::None) {
          progressStop();
          continue;
        }
        if (factBlocked()) {
          continue;
        }
        if (commitInFlight()) {
          progressCommitSeek();
          publishMetrics();
          continue;
        }
        progressAudioControls();
        if (liveFailed) {
          continue;
        }
        // beginScrub publishes its physical pause immediately before the
        // identity-free handoff. Apply that pending run command first so main
        // video never relinquishes surfaces while the authoritative audio clock
        // is still advancing. A quiescing audio mutation owns the next wake.
        if (previewHandoffInProgress() && runPending) {
          progressRunState();
          if (liveFailed || runPending) {
            continue;
          }
        }
        progressPreview();
        if (liveFailed) {
          continue;
        }
        if (dispatcher != nullptr && preparePhase == PreparePhase::Prepared &&
            endPhase == EndPhase::Live && !previewHoldsMain() &&
            !previewRequestPending()) {
          bool callAgain = false;
          bool terminalFailure = false;
          for (unsigned stepCount = 0; stepCount != kWorkerPassBudget; ++stepCount) {
            if (!beginLiveIssue()) {
              acceptPublishedCommands();
              break;
            }
            const auto step = dispatcher->step();
            endLiveIssue();
            if (stopPublished()) {
              acceptPublishedCommands();
              break;
            }
            if (step.state == media::NativeMediaDispatcherState::Failed ||
                step.action == media::NativeMediaDispatcherAction::Failed) {
              terminalFailure = true;
              break;
            }
            if (step.state == media::NativeMediaDispatcherState::Exhausted ||
                step.action == media::NativeMediaDispatcherAction::Exhausted) {
              endPhase = EndPhase::Exhausted;
              static_cast<void>(latchEnding());
              callAgain = false;
              break;
            }
            captureVideoDrawProof();
            callAgain =
                step.wait == media::NativeMediaDispatcherWait::CallAgain;
            if (!callAgain) {
              break;
            }
          }
          if (callAgain) {
            dependencies.wake->notify();
          }
          // publishFailure() latches liveFailed, or a published Stop refused
          // it; either way the dispatcher is never stepped again.
          if (terminalFailure) {
#if defined(WAM_NATIVE_TEST_SEAMS)
            if (failureDetectionEntered != nullptr &&
                failureDetectionRelease != nullptr) {
              failureDetectionEntered->store(true, std::memory_order_release);
              while (
                  !failureDetectionRelease->load(std::memory_order_acquire)) {
                std::this_thread::yield();
              }
            }
#endif
            static_cast<void>(publishFailure(protocol::FailureReason::Decode, "steady"));
            continue;
          }
        }
        if (liveFailed) {
          continue;
        }
        publishVideoDueHint();
        progressStart();
        if (factBlocked()) {
          continue;
        }
        if (endPhase == EndPhase::Exhausted) {
          static_cast<void>(latchEnding());
        }
        progressRunState();
        progressAudioClockProof();
        captureVideoDrawProof();
        progressEnded();
        progressDeviceStop();
        progressAudioSuspend();
      }
    }
  }

  NativeMediaSessionSourceBinding binding;
  NativeMediaSessionDependencies dependencies;
  std::shared_ptr<NativeMediaSessionChildLifetime> childLifetime;
  std::shared_ptr<NativeMediaSessionCancellation> cancellation;
  mutable std::mutex mutex;
  std::thread worker;
  std::optional<NativeMediaSessionFact> factMailbox;
  std::optional<NativeMediaSessionDiagnostic> diagnosticSlot;
  std::optional<protocol::Failed> pendingFailure;
  std::optional<NativeMediaSessionRunStateApplied> runStateAppliedSlot;
  std::optional<protocol::AudioClockProof> audioClockSlot;
  std::optional<protocol::VideoDrawProof> videoDrawSlot;
  std::optional<NativeMediaSessionExactDraw> exactDrawSlot;
  bool firstExactDrawCaptured{false};
  std::shared_ptr<const media::MediaSourceDescriptor> publicDescriptor;
  std::optional<protocol::PreviewPresented> previewPresentedSlot;
  std::optional<protocol::PreviewFailed> previewFailedSlot;
  std::optional<protocol::CommitReady> commitReadySlot;
  NativeMediaSessionObservationEdge observationEdge{};
  bool observationQueued{false};
  bool observationRetryWakeUsed{false};
  std::uint64_t nextObservationQueueSerial{0};
  std::uint64_t queuedObservationQueueSerial{0};
  struct PublishedPrepare {
    protocol::Prepare command{};
    media::MediaTime initialPosition{};
  };
  struct PublishedCommit {
    protocol::CommitSeek command{};
    media::MediaTime target{};
    std::uint64_t drawBaseline{0};
    bool reviveFromEnded{false};
  };
  struct PublishedPreview {
    protocol::PreviewFrame command{};
    NativePreviewFrameTarget target;
    protocol::Stamp acceptedThrough{};
  };
  std::optional<PublishedPrepare> publishedPrepare;
  std::optional<protocol::Start> publishedStart;
  std::optional<protocol::SetRunState> publishedRun;
  std::optional<PublishedCommit> publishedCommit;
  std::optional<protocol::Stamp> publishedPreviewHandoff;
  std::optional<PublishedPreview> publishedPreview;
  std::optional<protocol::PreviewFrame> latestPreview;
  std::optional<float> publishedGain;
  std::optional<bool> publishedMuted;
  std::optional<protocol::Stop> publishedStop;
  protocol::Stamp latestAcceptedStamp{};
  MediaGeneration publicActiveGeneration{0};
  MediaGeneration generationHighWater{0};
  std::uint64_t publicLastOutputEventSequence{0};
  double publicSeekCeilingSeconds{0.0};
  media::MediaTime publicSeekCeiling{};
  // True once Prepared has published a generation with no selected video
  // track. Guarded by `mutex` like every other public fact; read by
  // preparePreviewHandoff() and previewFrame() to refuse the scrub lane
  // quietly instead of failing it once per pointer sample.
  bool publicPreviewUnavailable{false};
  media::NativeMediaDispatcher* dispatcherObserver{nullptr};
  // The worker's lifecycle facts as last published; guarded by `mutex`.
  // Individual facts are also latched here directly where a public command
  // or a fact publication must linearize with them.
  PublishedFacts published;
  protocol::Stamp publicRequestedRunStamp{};
  protocol::Stamp publicIssuedRunStamp{};
  protocol::Stamp publicAppliedRunStamp{};
  // The public half of the commit handshake; the worker half is commitPhase.
  // ReadyAwaitingRun: CommitReady is published and the promoted generation's
  // authoritative SetRunState has not arrived yet. The Router issues that
  // command synchronously from onNativeCommitReady, so the handshake is
  // complete only when it lands. Ending must not latch inside that window: it
  // would capture the CommitSeek stamp as endingStamp while the Router has
  // already reserved a newer serial for the run command, so the Ended fact
  // would be dropped by endedMatches, and the run command itself would be
  // refused with Ignored and retire the whole native route.
  enum class PublicCommit : std::uint8_t { Idle, Pending, ReadyAwaitingRun };
  PublicCommit publicCommit{PublicCommit::Idle};
  [[nodiscard]] bool commitPendingLocked() const noexcept {
    return publicCommit == PublicCommit::Pending;
  }
  [[nodiscard]] bool endingLatched() const noexcept {
    switch (endPhase) {
    case EndPhase::Live:
    case EndPhase::Exhausted:
      return false;
    case EndPhase::Ending:
    case EndPhase::Ended:
      return true;
    }
    return true;
  }
  // Main video has released (or is releasing) its surfaces to the lane, so the
  // dispatcher must not step it.
  [[nodiscard]] bool previewHoldsMain() const noexcept {
    switch (previewLane) {
    case PreviewLane::Idle:
    case PreviewLane::HandoffRequested:
      return false;
    case PreviewLane::Quiescing:
    case PreviewLane::Constructing:
    case PreviewLane::Ready:
    case PreviewLane::Failed:
      return true;
    }
    return true;
  }
  [[nodiscard]] bool previewHandoffInProgress() const noexcept {
    switch (previewLane) {
    case PreviewLane::HandoffRequested:
    case PreviewLane::Quiescing:
    case PreviewLane::Constructing:
      return true;
    case PreviewLane::Idle:
    case PreviewLane::Ready:
    case PreviewLane::Failed:
      return false;
    }
    return false;
  }
  [[nodiscard]] bool previewRequestPending() const noexcept {
    return !std::holds_alternative<std::monostate>(previewRequest);
  }
  // The generation may still take transport, audio-control and proof work.
  [[nodiscard]] bool transportLive() const noexcept {
    return stopPhase == StopPhase::None && !liveFailed && !endingLatched();
  }
  // The preview lane as public admission sees it, projected from the worker's
  // PreviewLane at the transitions that publish it.
  enum class PublicPreviewLane : std::uint8_t {
    Idle,
    HandoffPending,
    Ready,
    Failed,
  };
  PublicPreviewLane publicPreviewLane{PublicPreviewLane::Idle};
  bool publicPreviewPending{false};
  bool publicStartAccepted{false};
  std::unique_ptr<media::MediaSource> sourceOwned;
  std::unique_ptr<media::NativeVideoConsumer> videoOwned;
  std::unique_ptr<media::NativeAudioConsumer> audioOwned;
  std::unique_ptr<media::NativeMediaDispatcher> dispatcher;
  // Valid from graph construction through dispatcher destruction only.
  media::NativeVideoConsumer* videoObserver{nullptr};
  media::NativeAudioConsumer* audioObserver{nullptr};
  std::shared_ptr<const media::MediaSourceDescriptor> descriptorSnapshot;
  // Neutral backend identity. Native v1 admits several demux backends, so the
  // session holds the contract's prepared context rather than one backend's
  // concrete asset context; createNativePreviewSource() selects the preview
  // reader from its backendKind().
  std::shared_ptr<const media::MediaSourcePreparedContext> assetContextSnapshot;
#if defined(WAM_NATIVE_TEST_SEAMS)
  bool (*previewBindingObserver)(
      void*, const NativePreviewBinding&) noexcept{nullptr};
  void* previewBindingObserverContext{nullptr};
#endif
  std::unique_ptr<SessionVideoPort> videoPort;
  // The audio consumer's own authority. Retirement must pair
  // audioObserver->retire() with that consumer's highest exposed generation,
  // never with a timebase generation, so this is never rebound.
  std::unique_ptr<SessionClockAuthority> audioPort;
  // Transport and clock authority for the active generation: audioPort for
  // an ordinary A/V generation, silentTimebase for an audio-less one, which
  // publishes the same proofs from the host clock.
  SessionClockAuthority* authority{nullptr};
  // Present only while the active generation has no selected audio track.
  std::unique_ptr<NativeSilentTimebase> silentTimebase;
  std::unique_ptr<SessionPreviewPort> previewPort;
  // An injected preview port outlives terminal stops; a constructed lane is
  // rebuilt for the next gesture.
  bool previewPortInjected{false};
  // Names this session's counter epoch. Assigned once at construction and
  // immutable thereafter, so metrics() may read it from any thread without
  // synchronisation, and it is the only metrics field already valid before the
  // worker has published anything.
  const std::uint64_t sessionEpoch{allocateSessionEpoch()};
  // Out-of-band diagnostic publication slots. The worker is the only writer;
  // metrics() is the only reader and may run on any thread. These deliberately
  // sit outside `mutex` so an idle metrics sampler never contends with command
  // admission, and outside the worker's unsynchronised owner fields so no
  // single-threaded invariant is weakened. Two independent reasons arm
  // publication: a host metrics stream (setMetricsEnabled) and the owner's
  // seek watchdog (setSeekMetricsEnabled), so a host that turns its stream
  // off cannot starve the watchdog's progress counter. Until either is set
  // the worker skips publishMetrics() entirely, which is what keeps a
  // metrics-free run bit-for-bit unchanged.
  std::atomic<bool> metricsHostArmed{false};
  std::atomic<bool> metricsSeekArmed{false};
  std::atomic<bool> metricsVideoValid{false};
  std::atomic<bool> metricsAudioValid{false};
  std::atomic<bool> metricsClockValid{false};
  std::atomic<std::uint64_t> metricsDrawnFrames{0};
  std::atomic<std::uint64_t> metricsDecodedPrerollFrames{0};
  std::atomic<bool> metricsSlowSeek{false};
  std::atomic<std::uint64_t> metricsSubmittedFrames{0};
  std::atomic<std::uint64_t> metricsSupersededFrames{0};
  std::atomic<std::uint64_t> metricsDiscardedLateFrames{0};
  std::atomic<std::uint64_t> metricsAudioUnderrunCallbacks{0};
  std::atomic<std::uint64_t> metricsAudioClockAdvancedUnderruns{0};
  std::atomic<std::uint64_t> metricsAudioRetiredLateFrames{0};
  std::atomic<std::uint64_t> metricsAudioCallbacks{0};
  std::atomic<std::uint64_t> metricsAudioRenderedFrames{0};
  std::atomic<std::uint64_t> metricsMediaSecondsBits{0};
  std::atomic<std::uint64_t> metricsClockRateBits{0};
  // Worker only: the transport rate the audio route last accepted.
  double acceptedRate{1.0};
  protocol::Prepare prepareCommand{};
  protocol::Start startCommand{};
  protocol::SetRunState runCommand{};
  protocol::CommitSeek commitCommand{};
  protocol::PreviewFrame previewCommand{};
  protocol::Stop stopCommand{};
  media::MediaTime initialPosition{};
  media::MediaTime commitTarget{};
  protocol::CommitReady exactCommitProof{};
  // The latest accepted preview request: queued with its target until the
  // lane takes it, then issued until its presentation or failure.
  struct PreviewQueued {
    NativePreviewFrameTarget target;
  };
  struct PreviewIssued {};
  std::variant<std::monostate, PreviewQueued, PreviewIssued> previewRequest;
  MediaGeneration reservedGeneration{0};
  MediaGeneration activeGeneration{0};
  NativeMediaSessionOwnershipPhase ownership{
      NativeMediaSessionOwnershipPhase::Empty};
  enum class PreparePhase : std::uint8_t { None, Preparing, Prepared, Failed };
  PreparePhase preparePhase{PreparePhase::None};
  bool admissionRouteChoice{false};
  // Queued: a Start command is accepted and not yet applied. Started: the
  // Started fact (or a commit's audio start) has been published.
  enum class StartPhase : std::uint8_t { Idle, Queued, Started };
  StartPhase startPhase{StartPhase::Idle};
  bool runPending{false};
  // Worker-private like every owner field below. Written by enterCommitPhase()
  // (runtime-refused against the step table), by resetCommitPhase() on the
  // Stop latch, and by acceptance -- the last two under `mutex`, where the
  // refusal path cannot run, so those edges are admitted at compile time.
  CommitPhase commitPhase{CommitPhase::Idle};
  // The preview lane's hold on main video. HandoffRequested: a handoff was
  // accepted and main video still owns its surfaces. Quiescing: main video is
  // releasing them. Constructing: main video is quiesced and the lane is being
  // built. Ready: the lane owns the surfaces. Failed: the lane cannot finish;
  // main video stays released and the dispatcher stays gated. The only way
  // back to Idle is stopPreviewLaneForTerminal(), run by Commit and Stop.
  enum class PreviewLane : std::uint8_t {
    Idle,
    HandoffRequested,
    Quiescing,
    Constructing,
    Ready,
    Failed,
  };
  PreviewLane previewLane{PreviewLane::Idle};
  bool gainPending{false};
  bool mutedPending{false};
  // Stop retirement. Failed is set by the retirement step that failed and is
  // published once, at the end of that same progressStop() pass; Failed and
  // Stopped are both final.
  enum class StopPhase : std::uint8_t { None, Retiring, Failed, Stopped };
  StopPhase stopPhase{StopPhase::None};
  // End of media for the active generation. Exhausted: the dispatcher has
  // drained every selected lane but ending has not latched yet (a commit
  // handshake is open, Start has not published, or no live stamp exists).
  // Ending: audio Stop is draining. Ended: the Ended fact is published. A
  // commit returns any phase to Live.
  enum class EndPhase : std::uint8_t { Live, Exhausted, Ending, Ended };
  EndPhase endPhase{EndPhase::Live};
  // Host time at which the device that an end left running is stopped; zero
  // when there is none.
  std::uint64_t deviceStopsAt{0};
  // Absorbing and orthogonal to both phases above: a live failure may land
  // while ending drains, and Stop still retires a failed generation.
  bool liveFailed{false};
  bool dispatcherObservedVideo{false};
  // True once the dispatcher has exposed this generation on either lane. It is
  // the clock-publication gate; dispatcherObservedVideo above is the video
  // SURFACE ownership gate and the two differ exactly for audio-only media.
  bool dispatcherExposedGeneration{false};
  bool directVideoRetired{false};
  bool directAudioRetired{false};
  // NativeMediaConsumer::retire() is an exact operation: the first accepted
  // (retiredGeneration, invalidationGeneration) pair owns the retirement and
  // only that pair may be retried. The very first pass installs the
  // invalidation generation into the decoder, the frame sink and the tracked
  // output, so the port's "highest exposed" generation legitimately advances
  // while the operation is still Quiescing. Recomputing the retired half on
  // every pass would therefore hand the port a different pair and be rejected
  // as StaleGeneration. Latch each half once and replay it verbatim.
  MediaGeneration directVideoRetiredGeneration{0};
  MediaGeneration directAudioRetiredGeneration{0};
  protocol::Stamp requestedRunStamp{};
  protocol::Stamp appliedRunStamp{};
  protocol::Stamp endingStamp{};
  std::optional<protocol::SetRunState> audioProofPending;
  std::optional<protocol::AudioClockProof> commitAudioProof;
  std::optional<protocol::VideoDrawProof> commitVideoProof;
  std::optional<NativeTrackedVideoEvent> retainedVideoEvent;
  std::uint64_t startedDrawBaseline{0};
  std::uint64_t commitDrawBaseline{0};
  std::uint64_t lastVideoDrawProofSequence{0};
  float requestedGain{1.0F};
  bool requestedMuted{false};
  bool appliedPaused{true};
  protocol::Stamp previewLaneAcceptedThrough{};
  bool liveIssueActive{false};
  bool exitRequested{false};
#if defined(WAM_NATIVE_TEST_SEAMS)
  std::atomic<bool>* failureLatchEntered{nullptr};
  std::atomic<bool>* failureLatchRelease{nullptr};
  std::atomic<bool>* failureDetectionEntered{nullptr};
  std::atomic<bool>* failureDetectionRelease{nullptr};
  std::atomic<bool>* liveIssueBarrierEntered{nullptr};
  std::atomic<bool>* liveIssueBarrierRelease{nullptr};
  std::atomic<bool> liveIssueBarrierConsumed{false};
  std::atomic<bool>* commandDrainBarrierEntered{nullptr};
  std::atomic<bool>* commandDrainBarrierRelease{nullptr};
  std::atomic<bool> commandDrainBarrierConsumed{false};
  std::atomic<std::atomic<bool>*> previewPullBarrierEntered{nullptr};
  std::atomic<std::atomic<bool>*> previewPullBarrierRelease{nullptr};
  std::atomic<bool> previewPullBarrierConsumed{false};
  std::atomic<std::atomic<bool>*> previewConstructionBarrierEntered{nullptr};
  std::atomic<std::atomic<bool>*> previewConstructionBarrierRelease{nullptr};
  std::atomic<bool> previewConstructionBarrierConsumed{false};
  std::atomic<NativeMediaSessionTestPreviewCompletionPoint>
      previewCompletionBarrierPoint{
          NativeMediaSessionTestPreviewCompletionPoint::None};
  std::atomic<std::atomic<bool>*> previewCompletionBarrierEntered{nullptr};
  std::atomic<std::atomic<bool>*> previewCompletionBarrierRelease{nullptr};
  std::atomic<bool> previewCompletionBarrierConsumed{false};
  std::atomic<std::uint64_t> workerAutoreleasePoolsEntered{0};
  std::atomic<std::uint64_t> workerAutoreleasePoolsDrained{0};
  std::atomic<std::uint64_t> workerAutoreleasePoolsActive{0};
  std::atomic<std::uint64_t> workerAutoreleasePoolsPeak{0};
  std::atomic<std::uint8_t> commitPhaseObserved{0};
  std::array<std::atomic<std::uint8_t>,
             NativeMediaSessionTestCommitPhaseTrace::kCapacity>
      commitPhaseTrace{};
  std::atomic<std::uint32_t> commitPhaseTraceLength{0};
  std::atomic<bool>* commitPhaseFault{nullptr};
#endif
};

NativeMediaSession::NativeMediaSession(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

std::unique_ptr<NativeMediaSession> NativeMediaSession::create(
    NativeMediaSessionSourceBinding binding,
    NativeMediaSessionDependencies dependencies) noexcept {
  if (!validLocalBinding(binding) || dependencies.externalLifetime == nullptr ||
      dependencies.wake == nullptr || dependencies.videoOutput == nullptr ||
      dependencies.previewOutput == nullptr ||
      dependencies.hostClock.readTicks == nullptr ||
      dependencies.hostClock.ticksPerSecond == 0) {
    return {};
  }
  try {
    auto impl = std::make_unique<Impl>(std::move(binding),
                                      std::move(dependencies));
    auto result = std::unique_ptr<NativeMediaSession>(
        new NativeMediaSession(std::move(impl)));
    result->impl_->worker =
        std::thread([owner = result->impl_.get()] { owner->work(); });
    return result;
  } catch (...) {
    return {};
  }
}

NativeMediaSession::~NativeMediaSession() = default;

std::optional<NativeMediaSessionInitialPosition>
NativeMediaSession::preflightInitialPosition(media::MediaTime target) noexcept {
  const auto exact = media::canonicalNonnegativeTime(target);
  const auto seconds = exact ? media::mediaTimeSeconds(*exact) : std::nullopt;
  if (!seconds) return {};
  return NativeMediaSessionInitialPosition{*seconds, *exact};
}

std::optional<NativeMediaSessionCommitTarget>
NativeMediaSession::preflightCommitTarget(media::MediaTime target) noexcept {
  const auto exact = media::canonicalNonnegativeTime(target);
  const auto seconds = exact ? media::mediaTimeSeconds(*exact) : std::nullopt;
  if (!impl_ || !seconds) return {};
  std::lock_guard lock(impl_->mutex);
  if (!impl_->seekAdmissibleLocked() ||
      impl_->publicLastOutputEventSequence == std::numeric_limits<std::uint64_t>::max() ||
      media::compareMediaTime(*exact, impl_->publicSeekCeiling) != media::MediaTimeOrder::Less)
    return {};
  return NativeMediaSessionCommitTarget{*seconds, *exact,
      impl_->publicLastOutputEventSequence, impl_->publicActiveGeneration};
}

protocol::OutputDevice NativeMediaSession::outputDevice() const noexcept {
  return impl_ != nullptr ? impl_->binding.output : protocol::OutputDevice{};
}

double NativeMediaSession::seekCeilingSeconds() const noexcept {
  if (impl_ == nullptr) {
    return 0.0;
  }
  std::lock_guard lock(impl_->mutex);
  return impl_->published.prepared ? impl_->publicSeekCeilingSeconds : 0.0;
}

std::optional<NativePreviewFrameTarget>
NativeMediaSession::preflightPreviewTarget(double seconds) noexcept {
  if (impl_ == nullptr) {
    return std::nullopt;
  }
  std::optional<NativePreviewFrameTarget> target =
      NativePreviewFrameLane::preflightTarget(seconds);
  if (!target.has_value()) {
    return std::nullopt;
  }
  std::lock_guard lock(impl_->mutex);
  if (!impl_->seekAdmissibleLocked() || impl_->commitPendingLocked() ||
      impl_->publicPreviewLane == Impl::PublicPreviewLane::Failed ||
      !(seconds < impl_->publicSeekCeilingSeconds)) {
    return std::nullopt;
  }
  return target;
}

bool NativeMediaSession::bindObservationEdge(
    NativeMediaSessionObservationEdge edge) noexcept {
  if (impl_ == nullptr || edge.lifetime == nullptr || edge.queue == nullptr) {
    return false;
  }
  std::lock_guard lock(impl_->mutex);
  if (impl_->exitRequested || impl_->publishedPrepare.has_value() ||
      impl_->observationEdge.lifetime != nullptr ||
      impl_->observationEdge.queue != nullptr) {
    return false;
  }
  impl_->observationEdge = std::move(edge);
  return true;
}

NativeMediaSessionCommandStatus NativeMediaSession::prepare(
    protocol::Prepare command,
    NativeMediaSessionInitialPosition initialPositionToken) noexcept {
  if (impl_ == nullptr || !protocol::valid(command) ||
      command.sourceKey != impl_->binding.sourceKey) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  if (command.initialPositionSeconds != initialPositionToken.seconds() ||
      !initialPositionToken.exact().valid() ||
      initialPositionToken.exact().value < 0) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativeMediaSessionCommandStatus::Closed;
    }
    if (impl_->observationEdge.lifetime == nullptr ||
        impl_->observationEdge.queue == nullptr) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    if (impl_->publishedStop.has_value()) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (impl_->published.liveFailed || impl_->published.ending ||
        impl_->published.ended) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (impl_->publishedPrepare.has_value()) {
      return command.stamp == impl_->publishedPrepare->command.stamp
                 ? NativeMediaSessionCommandStatus::Ignored
                 : NativeMediaSessionCommandStatus::Invalid;
    }
    impl_->publishedPrepare.emplace(
        Impl::PublishedPrepare{command, initialPositionToken.exact()});
    impl_->previewPresentedSlot.reset();
    impl_->previewFailedSlot.reset();
    impl_->publicActiveGeneration = command.reservedGeneration.value;
    impl_->generationHighWater = command.reservedGeneration.value;
    impl_->latestAcceptedStamp = command.stamp;
  }
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus NativeMediaSession::start(
    protocol::Start command) noexcept {
  if (impl_ == nullptr || !protocol::valid(command)) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->publishedStop.has_value()) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (impl_->published.liveFailed || impl_->published.ending ||
        impl_->published.ended) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    // A durationChanged reentrant seek may advance the Router from
    // NativeStarting to NativeSeeking before its already-created Start action
    // returns to the owner. Admit that exact older Start as a subordinate
    // physical-start request without rolling back the accepted commit stamp.
    if (impl_->commitPendingLocked() && impl_->publishedPrepare.has_value() &&
        command.preparedGeneration ==
            impl_->publishedPrepare->command.reservedGeneration &&
        protocol::sameAttempt(command.stamp, impl_->latestAcceptedStamp) &&
        command.stamp.serial.value < impl_->latestAcceptedStamp.serial.value) {
      if (!impl_->publicStartAccepted) {
        impl_->publicStartAccepted = true;
        if (!impl_->published.started) {
          impl_->publishedStart = command;
        }
      }
      return NativeMediaSessionCommandStatus::Accepted;
    }
    if (!impl_->published.prepared || impl_->publicStartAccepted ||
        !impl_->publishedPrepare.has_value() ||
        command.preparedGeneration !=
            impl_->publishedPrepare->command.reservedGeneration ||
        !protocol::follows(impl_->latestAcceptedStamp, command.stamp)) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    impl_->publishedStart = command;
    impl_->publicStartAccepted = true;
    impl_->latestAcceptedStamp = command.stamp;
  }
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus NativeMediaSession::setRunState(
    protocol::SetRunState command) noexcept {
  if (impl_ == nullptr || !protocol::valid(command)) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->publishedStop.has_value()) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (impl_->published.liveFailed || impl_->published.ended) {
      impl_->restampUndrainedTerminalLocked(command);
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (impl_->commitPendingLocked() || impl_->commitReadySlot.has_value()) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    // Main video has released its surfaces to the preview lane, and only a
    // commit's generation flush or Stop gives them back. Playing now would run
    // audio over a frozen picture with the dispatcher gated, so a scrub that
    // ends without a landed commit cannot resume here: the refusal fails the
    // route closed instead of stalling it.
    if (!command.paused &&
        (impl_->publicPreviewLane != Impl::PublicPreviewLane::Idle ||
         impl_->publicPreviewPending)) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    if (impl_->published.ending) {
      if (!impl_->publishedPrepare.has_value() ||
          !protocol::runStateFollows(impl_->latestAcceptedStamp,
                                     protocol::Generation{
                                         impl_->publicActiveGeneration},
                                     command)) {
        return NativeMediaSessionCommandStatus::Invalid;
      }
      impl_->runStateAppliedSlot.reset();
      impl_->audioClockSlot.reset();
      impl_->videoDrawSlot.reset();
      impl_->latestAcceptedStamp = command.stamp;
      impl_->endingStamp = command.stamp;
      impl_->publicRequestedRunStamp = command.stamp;
      impl_->publicCommit = Impl::PublicCommit::Idle;
      return NativeMediaSessionCommandStatus::Accepted;
    }
    // A child issue that already owns the live permit linearized before this
    // request. The next intent is still accepted and will supersede its
    // completion proof; an Ended latch cannot begin until the permit closes.
    if (!impl_->published.started || !impl_->publishedPrepare.has_value() ||
        !protocol::runStateFollows(impl_->latestAcceptedStamp,
                                   protocol::Generation{
                                       impl_->publicActiveGeneration},
                                   command)) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    // Capacity one stores the latest same-generation intent. A newer serial
    // may replace a not-yet-consumed run command; the worker still applies at
    // most one command per wake.
    impl_->runStateAppliedSlot.reset();
    impl_->audioClockSlot.reset();
    impl_->videoDrawSlot.reset();
    impl_->observationRetryWakeUsed = false;
    impl_->publishedRun = command;
    impl_->publicRequestedRunStamp = command.stamp;
    impl_->latestAcceptedStamp = command.stamp;
    // The commit handshake is complete: endingStamp captured from here on is
    // the stamp the Router is actually waiting on.
    impl_->publicCommit = Impl::PublicCommit::Idle;
  }
  if (command.paused) {
    impl_->dependencies.wake->publishVideoDueHostTicks(0);
  }
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus
NativeMediaSession::preparePreviewHandoff() noexcept {
  if (impl_ == nullptr) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativeMediaSessionCommandStatus::Closed;
    }
    if (impl_->publishedStop.has_value() || impl_->published.liveFailed ||
        (impl_->published.ending && !impl_->published.ended) ||
        impl_->commitPendingLocked()) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (!impl_->published.prepared || impl_->publicActiveGeneration == 0 ||
        !protocol::validLive(impl_->latestAcceptedStamp) ||
        impl_->publicPreviewLane == Impl::PublicPreviewLane::Failed) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    // Audio-only: there is no frame to preview. Refuse the whole gesture's
    // preview here, at bind time, rather than admitting motion samples the
    // lane can only fail. Unsupported is distinct from Ignored on purpose --
    // Ignored means "not right now", this means "not for this source" -- and
    // the owner maps it to a quiet false, which the controller reads as
    // "this gesture has no preview" for its whole lifetime.
    if (impl_->publicPreviewUnavailable) {
      return NativeMediaSessionCommandStatus::Unsupported;
    }
    if (impl_->publicPreviewLane != Impl::PublicPreviewLane::Idle ||
        impl_->publicPreviewPending) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    impl_->publishedPreviewHandoff = impl_->latestAcceptedStamp;
    impl_->publicPreviewLane = Impl::PublicPreviewLane::HandoffPending;
  }
  impl_->dependencies.wake->publishVideoDueHostTicks(0);
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus NativeMediaSession::commitSeek(
    protocol::CommitSeek command,
    NativeMediaSessionCommitTarget targetToken) noexcept {
  if (impl_ == nullptr || !protocol::valid(command) ||
      command.targetSeconds != targetToken.seconds() ||
      !targetToken.exact().valid() || targetToken.exact().value < 0) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativeMediaSessionCommandStatus::Closed;
    }
    if (impl_->publishedStop.has_value() || impl_->published.liveFailed ||
        (impl_->published.ending && !impl_->published.ended)) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    if (!impl_->published.prepared || !impl_->publishedPrepare.has_value() ||
        command.sourceGeneration.value != targetToken.sourceGeneration_ ||
        targetToken.sourceGeneration_ != impl_->publicActiveGeneration ||
        !(impl_->latestPreview.has_value()
              ? protocol::commitFollowsLatestPreview(
                    impl_->latestAcceptedStamp,
                    protocol::Generation{impl_->publicActiveGeneration},
                    *impl_->latestPreview,
                    protocol::GenerationHighWater{impl_->generationHighWater},
                    command)
              : protocol::commitFollows(
                    impl_->latestAcceptedStamp,
                    protocol::Generation{impl_->publicActiveGeneration},
                    protocol::GenerationHighWater{impl_->generationHighWater},
                    command))) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    const bool reviveFromEnded = impl_->published.ended;
    impl_->publishedCommit = Impl::PublishedCommit{
        command, targetToken.exact(), targetToken.drawBaseline(),
        reviveFromEnded};
    impl_->generationHighWater = command.targetGeneration.value;
    // A newer commit supersedes any handshake the previous one left open.
    impl_->publicCommit = Impl::PublicCommit::Pending;
    impl_->publishedPreviewHandoff.reset();
    impl_->publicPreviewLane = Impl::PublicPreviewLane::Idle;
    impl_->publicPreviewPending = false;
    impl_->publishedPreview.reset();
    impl_->previewPresentedSlot.reset();
    impl_->previewFailedSlot.reset();
    impl_->latestPreview.reset();
    if (reviveFromEnded) {
      impl_->published.ending = false;
      impl_->published.ended = false;
    }
    impl_->runStateAppliedSlot.reset();
    impl_->audioClockSlot.reset();
    impl_->videoDrawSlot.reset();
    impl_->commitReadySlot.reset();
    impl_->observationRetryWakeUsed = false;
    impl_->latestAcceptedStamp = command.stamp;
  }
  impl_->dependencies.wake->publishVideoDueHostTicks(0);
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativePreviewFrameRequestStatus NativeMediaSession::previewFrame(
    protocol::PreviewFrame command,
    NativePreviewFrameTarget target) noexcept {
  if (impl_ == nullptr || !protocol::valid(command) ||
      command.targetSeconds != target.seconds() || !target.exact().valid()) {
    return NativePreviewFrameRequestStatus::Invalid;
  }
  NativePreviewFrameRequestStatus result =
      NativePreviewFrameRequestStatus::Accepted;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativePreviewFrameRequestStatus::Closed;
    }
    if (impl_->publishedStop.has_value() || impl_->published.liveFailed ||
        (impl_->published.ending && !impl_->published.ended) ||
        impl_->commitPendingLocked()) {
      return NativePreviewFrameRequestStatus::Closed;
    }
    if (impl_->publicPreviewLane == Impl::PublicPreviewLane::Failed) {
      return NativePreviewFrameRequestStatus::Failed;
    }
    // An audio-only source refuses the whole gesture at preparePreviewHandoff.
    // A request that still reaches here (a caller that ignored that refusal,
    // or a race against Prepared) is refused the same way, so the lane can
    // never be armed for a generation that has no frame to give -- and, being
    // a refusal rather than an admission, it publishes no PreviewFailed.
    if (impl_->publicPreviewUnavailable) {
      return NativePreviewFrameRequestStatus::Invalid;
    }
    if (!impl_->published.prepared ||
        command.generation.value != impl_->publicActiveGeneration ||
        !(command.targetSeconds < impl_->publicSeekCeilingSeconds)) {
      return NativePreviewFrameRequestStatus::Invalid;
    }
    if (!protocol::previewFollows(
            impl_->latestAcceptedStamp,
            protocol::Generation{impl_->publicActiveGeneration}, command)) {
      return NativePreviewFrameRequestStatus::Stale;
    }
    if (impl_->latestPreview.has_value()) {
      if (!protocol::previewSupersedes(*impl_->latestPreview, command)) {
        return NativePreviewFrameRequestStatus::Stale;
      }
      result = NativePreviewFrameRequestStatus::Replaced;
    }
    impl_->publishedPreview.emplace(
        Impl::PublishedPreview{command, std::move(target),
                               impl_->latestAcceptedStamp});
    impl_->latestPreview = command;
    impl_->latestAcceptedStamp = command.stamp;
    impl_->previewPresentedSlot.reset();
    impl_->previewFailedSlot.reset();
    impl_->publicPreviewPending = true;
    impl_->observationRetryWakeUsed = false;
  }
  impl_->dependencies.wake->publishVideoDueHostTicks(0);
  impl_->dependencies.wake->notify();
  return result;
}

NativeMediaSessionCommandStatus NativeMediaSession::setGain(
    float gain) noexcept {
  if (impl_ == nullptr) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativeMediaSessionCommandStatus::Closed;
    }
    if (impl_->publishedStop.has_value() || impl_->published.ending ||
        impl_->published.ended || impl_->published.liveFailed) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    impl_->publishedGain = gain;
  }
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus NativeMediaSession::setMuted(
    bool muted) noexcept {
  if (impl_ == nullptr) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->exitRequested) {
      return NativeMediaSessionCommandStatus::Closed;
    }
    if (impl_->publishedStop.has_value() || impl_->published.ending ||
        impl_->published.ended || impl_->published.liveFailed) {
      return NativeMediaSessionCommandStatus::Ignored;
    }
    impl_->publishedMuted = muted;
  }
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionCommandStatus NativeMediaSession::stop(
    protocol::Stop command) noexcept {
  if (impl_ == nullptr || !protocol::valid(command)) {
    return NativeMediaSessionCommandStatus::Invalid;
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->publishedStop.has_value()) {
      return command.stamp == impl_->publishedStop->stamp &&
                     command.invalidationGeneration ==
                         impl_->publishedStop->invalidationGeneration
                 ? NativeMediaSessionCommandStatus::Ignored
                 : NativeMediaSessionCommandStatus::Invalid;
    }
    const MediaGeneration reserved =
        impl_->publishedPrepare.has_value()
            ? impl_->publishedPrepare->command.reservedGeneration.value
            : 0;
    if (reserved == 0 ||
        !protocol::stopFollows(
            impl_->latestAcceptedStamp,
            protocol::GenerationHighWater{impl_->generationHighWater},
            command)) {
      return NativeMediaSessionCommandStatus::Invalid;
    }
    // If true, that mutation already linearized before this Stop. Nothing can
    // begin a second live issue until the permit holder returns and clears it.
    impl_->publishedStop = command;
    const MediaGeneration cancellationGeneration =
        std::max(reserved, impl_->generationHighWater);
    impl_->cancellation->generation.store(cancellationGeneration,
                                          std::memory_order_release);
    impl_->dropPublishedCommandsLocked();
    // This latch closes cancel-before-source-arm: if the worker has not yet
    // built the source, it observes Stop before arm; if it is blocked in open,
    // requestCancel sees the dispatcher's published exact operation slot.
    if (impl_->dispatcherObserver != nullptr) {
      impl_->dispatcherObserver->requestRetirementCancellation(cancellationGeneration);
    }
    impl_->latestAcceptedStamp = command.stamp;
    impl_->factMailbox.reset();
    impl_->pendingFailure.reset();
    impl_->dropLiveObservationsLocked();
    impl_->observationRetryWakeUsed = false;
  }
  impl_->dependencies.wake->publishVideoDueHostTicks(0);
  impl_->dependencies.wake->notify();
  return NativeMediaSessionCommandStatus::Accepted;
}

NativeMediaSessionObservations
NativeMediaSession::takeObservations() noexcept {
  NativeMediaSessionObservations result;
  if (impl_ == nullptr) {
    return result;
  }
  {
    std::lock_guard lock(impl_->mutex);
    result.lifecycle = std::exchange(impl_->factMailbox, std::nullopt);
    result.admissionRouteChoice = impl_->admissionRouteChoice &&
        result.lifecycle && std::holds_alternative<protocol::Failed>(*result.lifecycle);
    result.runStateApplied =
        std::exchange(impl_->runStateAppliedSlot, std::nullopt);
    result.audioClock = std::exchange(impl_->audioClockSlot, std::nullopt);
    result.videoDraw = std::exchange(impl_->videoDrawSlot, std::nullopt);
    result.exactDraw = std::exchange(impl_->exactDrawSlot, std::nullopt);
    result.previewPresented =
        std::exchange(impl_->previewPresentedSlot, std::nullopt);
    result.previewFailed =
        std::exchange(impl_->previewFailedSlot, std::nullopt);
    result.diagnostic = std::exchange(impl_->diagnosticSlot, std::nullopt);
    result.commitReady = std::exchange(impl_->commitReadySlot, std::nullopt);
    // Until the owner takes this proof, its router can still supersede the
    // seek from the previous generation. Promote both sides at handoff.
    if (result.commitReady)
      impl_->publicActiveGeneration = result.commitReady->generation.value;
    impl_->observationQueued = false;
    impl_->observationRetryWakeUsed = false;
    impl_->queuedObservationQueueSerial = 0;
  }
  impl_->dependencies.wake->notify();
  return result;
}


void NativeMediaSession::setMetricsEnabled(bool enabled) noexcept {
  if (impl_) impl_->metricsHostArmed.store(enabled, std::memory_order_relaxed);
}
void NativeMediaSession::setSeekMetricsEnabled(bool enabled) noexcept {
  if (impl_) impl_->metricsSeekArmed.store(enabled, std::memory_order_relaxed);
}
std::shared_ptr<const media::MediaSourceDescriptor> NativeMediaSession::descriptor() const noexcept {
  if (!impl_) return {};
  std::lock_guard lock(impl_->mutex);
  return impl_->publicDescriptor;
}

NativeMediaSessionMetrics NativeMediaSession::metrics() const noexcept {
  NativeMediaSessionMetrics result;
  if (impl_ == nullptr) {
    return result;
  }
  // Reading never arms publication; until an armed worker pass has run, every
  // group legitimately reports unavailable. The epoch is always reported: it
  // names the epoch the counters will belong to, not a counter of its own.
  result.sessionEpoch = impl_->sessionEpoch;
  result.videoValid = impl_->metricsVideoValid.load(std::memory_order_relaxed);
  if (result.videoValid) {
    result.drawnFrames =
        impl_->metricsDrawnFrames.load(std::memory_order_relaxed);
    result.slowSeek = impl_->metricsSlowSeek.load(std::memory_order_relaxed);
    result.decodedPrerollFrames =
        impl_->metricsDecodedPrerollFrames.load(std::memory_order_relaxed);
    result.submittedFrames =
        impl_->metricsSubmittedFrames.load(std::memory_order_relaxed);
    result.supersededFrames =
        impl_->metricsSupersededFrames.load(std::memory_order_relaxed);
    result.discardedLateFrames =
        impl_->metricsDiscardedLateFrames.load(std::memory_order_relaxed);
  }
  result.audioValid = impl_->metricsAudioValid.load(std::memory_order_relaxed);
  if (result.audioValid) {
    result.audioUnderrunCallbacks =
        impl_->metricsAudioUnderrunCallbacks.load(std::memory_order_relaxed);
    result.audioClockAdvancedUnderruns =
        impl_->metricsAudioClockAdvancedUnderruns.load(
            std::memory_order_relaxed);
    result.audioRetiredLateFrames =
        impl_->metricsAudioRetiredLateFrames.load(std::memory_order_relaxed);
    result.audioCallbacks =
        impl_->metricsAudioCallbacks.load(std::memory_order_relaxed);
    result.audioRenderedFrames =
        impl_->metricsAudioRenderedFrames.load(std::memory_order_relaxed);
  }
  result.clockValid = impl_->metricsClockValid.load(std::memory_order_relaxed);
  if (result.clockValid) {
    const std::uint64_t mediaSecondsBits =
        impl_->metricsMediaSecondsBits.load(std::memory_order_relaxed);
    const std::uint64_t rateBits =
        impl_->metricsClockRateBits.load(std::memory_order_relaxed);
    std::memcpy(&result.mediaSeconds, &mediaSecondsBits,
                sizeof(result.mediaSeconds));
    std::memcpy(&result.clockRate, &rateBits, sizeof(result.clockRate));
  }
  {
    std::lock_guard lock(impl_->mutex);
    result.paused = impl_->published.appliedPaused;
  }
  return result;
}

#if defined(WAM_NATIVE_TEST_SEAMS)
NativeMediaSessionFacts NativeMediaSessionTestAccess::facts(
    const NativeMediaSession& session) noexcept {
  const auto& impl_ = session.impl_;
  NativeMediaSessionFacts result;
  if (impl_ == nullptr) {
    result.ownership = NativeMediaSessionOwnershipPhase::Closed;
    return result;
  }
  std::lock_guard lock(impl_->mutex);
  result.ownership = impl_->published.ownership;
  result.generation = impl_->publicActiveGeneration;
  result.generationHighWater = impl_->generationHighWater;
  result.invalidationGeneration =
      impl_->publishedStop.has_value()
          ? impl_->publishedStop->invalidationGeneration.value
          : 0;
  result.prepared = impl_->published.prepared;
  result.started = impl_->published.started;
  result.dispatcherObservedVideo = impl_->published.dispatcherObservedVideo;
  result.directVideoRetired = impl_->published.directVideoRetired;
  result.directAudioRetired = impl_->published.directAudioRetired;
  result.factPending = impl_->factMailbox.has_value();
  result.stoppedProofPublished = impl_->published.stopped;
  result.ending = impl_->published.ending;
  result.endedProofPublished = impl_->published.ended;
  result.liveFailed = impl_->published.liveFailed;
  result.previewHandoffPending =
      impl_->publicPreviewLane ==
      NativeMediaSession::Impl::PublicPreviewLane::HandoffPending;
  result.previewHandoffReady =
      impl_->publicPreviewLane ==
      NativeMediaSession::Impl::PublicPreviewLane::Ready;
  result.previewPending = impl_->publicPreviewPending;
  result.previewPresentedPending = impl_->previewPresentedSlot.has_value();
  result.previewFailedPending = impl_->previewFailedSlot.has_value();
  result.commitPending =
      impl_->commitPendingLocked();
  result.commitReadyPending = impl_->commitReadySlot.has_value();
  result.requestedRunStateStamp = impl_->publicRequestedRunStamp;
  result.issuedRunStateStamp = impl_->publicIssuedRunStamp;
  result.appliedRunStateStamp = impl_->publicAppliedRunStamp;
  result.appliedPaused = impl_->published.appliedPaused;
  result.observationPending = impl_->observationsPresentLocked();
  return result;
}

void NativeMediaSessionTestAccess::installPreview(
    NativeMediaSession& session, NativeMediaSessionTestPreview preview) noexcept {
  if (session.impl_ == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  if (!session.impl_->publishedPrepare.has_value() &&
      session.impl_->published.ownership ==
          NativeMediaSessionOwnershipPhase::Empty) {
    session.impl_->previewPort = std::move(preview.port);
    session.impl_->previewPortInjected = session.impl_->previewPort != nullptr;
    session.impl_->previewBindingObserver = preview.observeBinding;
    session.impl_->previewBindingObserverContext = preview.observerContext;
  }
}

void NativeMediaSessionTestAccess::installFailureLatchBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  session.impl_->failureLatchEntered = entered;
  session.impl_->failureLatchRelease = release;
}

void NativeMediaSessionTestAccess::installFailureDetectionBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  session.impl_->failureDetectionEntered = entered;
  session.impl_->failureDetectionRelease = release;
}

void NativeMediaSessionTestAccess::installLiveIssueBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  session.impl_->liveIssueBarrierEntered = entered;
  session.impl_->liveIssueBarrierRelease = release;
  session.impl_->liveIssueBarrierConsumed.store(false,
                                                 std::memory_order_release);
}

void NativeMediaSessionTestAccess::installCommandDrainBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr || entered == nullptr || release == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  session.impl_->commandDrainBarrierEntered = entered;
  session.impl_->commandDrainBarrierRelease = release;
  session.impl_->commandDrainBarrierConsumed.store(
      false, std::memory_order_release);
}

void NativeMediaSessionTestAccess::installPreviewPullBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr || entered == nullptr || release == nullptr) {
    return;
  }
  session.impl_->previewPullBarrierEntered.store(entered,
                                                  std::memory_order_release);
  session.impl_->previewPullBarrierRelease.store(release,
                                                  std::memory_order_release);
  session.impl_->previewPullBarrierConsumed.store(false,
                                                   std::memory_order_release);
}

void NativeMediaSessionTestAccess::installPreviewConstructionBarrier(
    NativeMediaSession& session,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr || entered == nullptr || release == nullptr) {
    return;
  }
  session.impl_->previewConstructionBarrierEntered.store(
      entered, std::memory_order_release);
  session.impl_->previewConstructionBarrierRelease.store(
      release, std::memory_order_release);
  session.impl_->previewConstructionBarrierConsumed.store(
      false, std::memory_order_release);
}

void NativeMediaSessionTestAccess::installPreviewCompletionBarrier(
    NativeMediaSession& session,
    NativeMediaSessionTestPreviewCompletionPoint point,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (session.impl_ == nullptr ||
      point == NativeMediaSessionTestPreviewCompletionPoint::None ||
      entered == nullptr || release == nullptr) {
    return;
  }
  session.impl_->previewCompletionBarrierEntered.store(
      entered, std::memory_order_release);
  session.impl_->previewCompletionBarrierRelease.store(
      release, std::memory_order_release);
  session.impl_->previewCompletionBarrierConsumed.store(
      false, std::memory_order_release);
  session.impl_->previewCompletionBarrierPoint.store(
      point, std::memory_order_release);
}

void NativeMediaSessionTestAccess::installWakeConsumeBarrier(
    NativeMediaSessionWake& wake,
    std::atomic<bool>* entered,
    std::atomic<bool>* release) noexcept {
  if (wake.impl_ == nullptr || entered == nullptr || release == nullptr) {
    return;
  }
  wake.impl_->consumeBarrierEntered.store(entered,
                                          std::memory_order_release);
  wake.impl_->consumeBarrierRelease.store(release,
                                          std::memory_order_release);
  wake.impl_->consumeBarrierConsumed.store(false,
                                            std::memory_order_release);
  const std::uint64_t current =
      wake.impl_->consumedTokens.load(std::memory_order_acquire);
  wake.impl_->consumeBarrierTarget.store(current + 1,
                                         std::memory_order_release);
}

std::uint64_t NativeMediaSessionTestAccess::videoDueHostTicks(
    const NativeMediaSessionWake& wake) noexcept {
  return wake.impl_ == nullptr
             ? 0
             : wake.impl_->videoDueHostTicks.load(
                   std::memory_order_acquire);
}

NativeMediaSessionTestWorkerPoolFacts
NativeMediaSessionTestAccess::workerPoolFacts(
    const NativeMediaSession& session) noexcept {
  if (session.impl_ == nullptr) {
    return {};
  }
  NativeMediaSessionTestWorkerPoolFacts result;
  result.entered = session.impl_->workerAutoreleasePoolsEntered.load(
      std::memory_order_acquire);
  result.drained = session.impl_->workerAutoreleasePoolsDrained.load(
      std::memory_order_acquire);
  result.active = session.impl_->workerAutoreleasePoolsActive.load(
      std::memory_order_acquire);
  result.peakActive = session.impl_->workerAutoreleasePoolsPeak.load(
      std::memory_order_acquire);
  return result;
}

NativeMediaSessionCommitPhase NativeMediaSessionTestAccess::commitPhase(
    const NativeMediaSession& session) noexcept {
  if (session.impl_ == nullptr) {
    return NativeMediaSessionCommitPhase::Idle;
  }
  return static_cast<NativeMediaSessionCommitPhase>(
      session.impl_->commitPhaseObserved.load(std::memory_order_acquire));
}

NativeMediaSessionTestCommitPhaseTrace
NativeMediaSessionTestAccess::commitPhaseTrace(
    const NativeMediaSession& session) noexcept {
  NativeMediaSessionTestCommitPhaseTrace result;
  if (session.impl_ == nullptr) {
    return result;
  }
  const std::uint32_t length =
      session.impl_->commitPhaseTraceLength.load(std::memory_order_acquire);
  result.length = std::min<std::size_t>(length, result.phases.size());
  for (std::size_t index = 0; index < result.length; ++index) {
    result.phases[index] = static_cast<NativeMediaSessionCommitPhase>(
        session.impl_->commitPhaseTrace[index].load(
            std::memory_order_acquire));
  }
  return result;
}

void NativeMediaSessionTestAccess::installCommitPhaseFault(
    NativeMediaSession& session, std::atomic<bool>* armed) noexcept {
  if (session.impl_ == nullptr) {
    return;
  }
  std::lock_guard lock(session.impl_->mutex);
  session.impl_->commitPhaseFault = armed;
}
#endif

}  // namespace wam::macos
