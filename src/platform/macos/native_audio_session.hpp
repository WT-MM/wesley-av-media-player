#pragma once

#include "media/native_media_dispatcher.hpp"
#include "native_audio_converter.hpp"
#include "native_audio_output.hpp"
#include "media/native_media_clock.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace wam::macos {

// All opaque pointers in hostClock, outputCalls, and outputWake are borrowed
// from externalLifetime. Keeping one mandatory shared lifetime token makes a
// quiescing session safe to recover even after its original UI owner is gone.
// The token must own outputWake.pending as well as every referenced context.
struct NativeAudioSessionDependencies {
  std::shared_ptr<void> externalLifetime;
  media::NativeMediaHostClock hostClock{};
  NativeAudioUnitCallTable outputCalls{};
  NativeAudioOutputWakeSeam outputWake{};
  std::unique_ptr<NativeAudioConverterBackend> converterBackend;
  // NativeAudioOutputConfiguration::outputDevice
  AudioDeviceID outputDevice{0};
};

enum class NativeAudioSessionProgress : std::uint8_t {
  Done,
  WaitingForData,
  Quiescing,
  Invalid,
  Failed,
};

enum class NativeAudioSessionState : std::uint8_t {
  Fresh,
  Configuring,
  Ready,
  Started,
  Stopping,
  Flushing,
  Retiring,
  Cancelling,
  Cancelled,
  Closing,
  Unsupported,
  Failed,
  Closed,
};

enum class NativeAudioSessionFailure : std::uint8_t {
  None,
  InvalidDependency,
  OutputUnavailable,
  ConverterConfiguration,
  ClockActivation,
  OutputConfiguration,
  Converter,
  Output,
  Discontinuity,
  ConsumerProtocol,
  RingTransition,
  ClockTransition,
  OutputActivation,
  TerminalPublication,
};

struct NativeAudioSessionQuarantineFacts {
  std::uint64_t rejectedCreates{0};
  std::uint64_t transfers{0};
  std::uint64_t recoveries{0};
  // claimed: at least one session is charged against the process envelope,
  // live or quarantined. quarantined: at least one quarantine slot is
  // occupied, so a graph still owes a Done close. recoveries counts close
  // attempts made on quarantined graphs, whatever their outcome.
  bool claimed{false};
  bool quarantined{false};
};

struct NativeAudioSessionFacts {
  NativeAudioSessionState state{NativeAudioSessionState::Fresh};
  NativeAudioSessionFailure failure{NativeAudioSessionFailure::None};
  media::MediaGeneration generation{0};
  media::MediaTrackId track{0};
  std::uint32_t sampleRate{0};
  std::int64_t presentationFloorFrame{0};
  media::MediaGeneration ringGeneration{0};
  std::size_t queuedSlabs{0};
  bool resourceEntered{false};
  bool configured{false};
  bool requestedPaused{true};
  // Normalized owner requests; each is published to the render core's
  // lock-free callback controls as it is accepted.
  float requestedGain{1.0F};
  bool requestedMuted{false};
  std::uint64_t controlRevision{0};
  bool endOfStreamRequested{false};
  bool terminalPublished{false};
  bool terminalObserved{false};
  media::MediaGeneration clockGeneration{0};
  bool clockValid{false};
  media::MediaGeneration highestExposedGeneration{0};
  media::MediaGeneration retiredGeneration{0};
  media::MediaGeneration invalidationGeneration{0};
  bool retireDone{false};
  bool closeDone{false};
  NativeAudioConverterStats converter{};
  NativeAudioOutputFacts output{};
};

struct NativeAudioSessionControl;
#if defined(WAM_NATIVE_TEST_SEAMS)
struct NativeAudioSessionTestAccess;
#endif

// One serialized owner composes the bounded decoder/ring/render/output graph.
// It creates no thread, queue, or timer. Producer progress is driven by the
// dispatcher's bounded step() calls; consumer progress is driven by the
// injected capacity-one output wake. All methods are serialized owner-thread
// operations and must not overlap. A UI owner publishes its sampled
// visibleClock() result through its own thread-safe state boundary.
//
// Native capability rejection is possible only during the pure configure()
// preflight, before an AudioConverter or AudioUnit resource is entered. Once
// resourceEntered is true, every fault fails closed; Router-authorized
// retire() or emergency close() may then tear the epoch down. A destructor
// that cannot prove a Done close transfers the complete graph to a
// process-wide quarantine registry of kMaximumConcurrentPlayerWindows slots --
// one per admissible player window. Every create() first gives each
// quarantined graph another close attempt, so a graph whose callbacks have
// since drained gives its slot back.
//
// A session occupies one slot of that same envelope from create() until it
// proves a Done close, quarantine included: a quarantined graph still owns its
// AudioUnit, converter, ring and callback contexts, so it keeps being charged
// exactly as a live one is. create() number kMaximumConcurrentPlayerWindows + 1
// is refused, quietly and deterministically, rather than admitted.
class NativeAudioSession final : public media::NativeAudioConsumer {
 public:
  [[nodiscard]] static std::unique_ptr<NativeAudioSession> create(
      media::MediaGeneration initialGeneration,
      NativeAudioSessionDependencies dependencies) noexcept;
  ~NativeAudioSession() override;

  NativeAudioSession(const NativeAudioSession&) = delete;
  NativeAudioSession& operator=(const NativeAudioSession&) = delete;
  NativeAudioSession(NativeAudioSession&&) = delete;
  NativeAudioSession& operator=(NativeAudioSession&&) = delete;

  [[nodiscard]] static NativeAudioSessionQuarantineFacts
  quarantineFacts() noexcept;

  [[nodiscard]] bool resetRejectedConfiguration(
      media::MediaGeneration generation) noexcept override;

  [[nodiscard]] media::NativeMediaConsumeResult configure(
      const media::MediaTrackDescriptor& track,
      media::MediaGeneration generation,
      const media::NativeMediaGenerationTimeline& timeline,
      std::string* error) override;
  [[nodiscard]] media::NativeMediaConsumeResult capacity(
      media::MediaGeneration generation) override;
  [[nodiscard]] media::NativeMediaConsumeResult trySample(
      media::NativeMediaSampleDelivery& delivery,
      std::string* error) override;
  [[nodiscard]] media::NativeMediaConsumeResult discontinuity(
      const media::MediaDiscontinuity& discontinuity,
      std::string* error) override;
  [[nodiscard]] media::NativeMediaConsumeResult endOfStream(
      const media::MediaEndOfStream& end,
      std::string* error) override;
  [[nodiscard]] media::NativeMediaConsumerProgress drain(
      media::MediaGeneration generation,
      std::string* error) override;

  [[nodiscard]] media::NativeMediaConsumerProgress cancel(
      media::MediaGeneration generation) noexcept override;
  [[nodiscard]] media::NativeMediaConsumerProgress flush(
      media::MediaGeneration retiredGeneration,
      media::MediaGeneration nextGeneration,
      const media::NativeMediaGenerationTimeline& timeline) noexcept override;
  // Router-authorized terminal proof. The first valid pair is latched and
  // permanently supersedes Flush; only that exact pair can make progress or
  // observe Done. retiredGeneration is zero only when configure() was never
  // called, otherwise it is the highest configure/flush generation exposed
  // to the Router. Done proves an empty invalidation-tagged ring, an invalid
  // clock publication at the same generation when the clock was activated,
  // no converter lease, and a detached/quiescent output.
  [[nodiscard]] media::NativeMediaConsumerProgress retire(
      media::MediaGeneration retiredGeneration,
      media::MediaGeneration invalidationGeneration) noexcept override;
  // Emergency/quarantine teardown only; this never creates retirement proof.
  [[nodiscard]] media::NativeMediaConsumerProgress close() noexcept override;
  // Names the leaf and gate that refused, e.g. "audio output:
  // DeviceRateMismatch (osStatus -10868)". Empty until a failure is latched.
  [[nodiscard]] const std::string& failureText() const noexcept override;
  [[nodiscard]] bool writesSilence() const noexcept override;

  // start() opens output admission only after at least one exact PCM frame is
  // prebuffered, or after an empty generation has published its terminal. A
  // paused start may open immediately because it cannot consume the ring. While
  // a pause has suspended the output it does nothing: setPaused(false) opens it.
  [[nodiscard]] NativeAudioSessionProgress start() noexcept;
  [[nodiscard]] NativeAudioSessionProgress
  setPaused(bool paused) noexcept;
  // Owner-thread controls are accepted before configure and throughout a
  // live/reversible lifecycle. Gain uses the render core's fail-safe policy:
  // finite values are clamped to [0, NativeAudioRenderCore::kMaximumGain],
  // while non-finite values become zero. Mute is independent and never
  // overwrites the cached gain. Terminal teardown states reject both calls
  // without changing the cached request or callback-visible control revision.
  [[nodiscard]] NativeAudioSessionProgress setGain(float gain) noexcept;
  [[nodiscard]] NativeAudioSessionProgress setMuted(bool muted) noexcept;
  // Pitch-preserved playback rate as an exact rational. Cached like gain, so
  // a rate set before configure survives into the configured session and a
  // rate set during playback is latched by the render callback at its next
  // boundary without any lifecycle transition. Rejects a rate the output
  // cannot serve (outside the admitted window, or no time-stretch unit
  // available) and leaves the previous rate in force.
  // preservePitch travels with the rate rather than as a control of its own,
  // because the two are one decision: the stage's pitch offset is a pure
  // function of the pair, so they can never be seen to disagree. True keeps
  // the original pitch at every speed; false is classic varispeed.
  [[nodiscard]] NativeAudioSessionProgress
  setRate(media::NativePlaybackRate rate, bool preservePitch) noexcept;
  // Stops the output AudioUnit for a pause that has already settled, so a
  // paused session pays no periodic real-time wake at all. Every render
  // callback is such a wake, and a paused callback does nothing but memset
  // zeroes: it never advances the stream cursor, never commits a segment,
  // never touches the ring and never touches the gain ramp. Stopping the
  // device therefore removes work, not state.
  //
  // Legal only from Started with requestedPaused true, no lifecycle in
  // flight, and an authoritative clock that is already paused at this
  // generation. That last precondition is what keeps the transition exactly
  // clock-neutral: the render callback's own pause boundary has already
  // published the paused position, so the clock.pause() inside the stop
  // settlement takes NativeMediaClock's already-paused early return and
  // cannot move it. Anything else returns Invalid and changes nothing.
  //
  // Done leaves the session in Ready with the output stopped and still
  // activated at the same generation and stream cursor, so setPaused(false)
  // resumes on exactly the retained PCM. A flush keeps it stopped. Quiescing
  // means a callback was still in flight; the output has already re-armed the
  // wake seam and the owner must retry. The suspend owns the output from its
  // first stop attempt until that Done proof: start(), setPaused() and stop()
  // all drive an in-flight suspend to completion before doing anything else,
  // because the AudioUnit is physically stopped and admission revoked from
  // the first attempt onward.
  [[nodiscard]] NativeAudioSessionProgress suspendOutputForPause() noexcept;
  // `keepDevice`: the device goes on in silence, as it does through a seek,
  // until a start() takes it over or another stop() stops it.
  [[nodiscard]] NativeAudioSessionProgress stop(bool keepDevice = false) noexcept;
  [[nodiscard]] media::NativeMediaClockSnapshot visibleClock() const noexcept;
  // Diagnostic-only view of the render callback's cumulative counters. Every
  // field is a plain relaxed atomic owned by the callback, so this read is
  // allocation-, lock- and wait-free and may race render() exactly like
  // visibleClock(). It exists so an owner can sample underrun/late-frame
  // facts without adding any work to the real-time callback itself.
  [[nodiscard]] media::NativeAudioRenderStats renderStats() const noexcept;
  [[nodiscard]] NativeAudioSessionFacts facts() const noexcept;

 private:
  explicit NativeAudioSession(
      std::shared_ptr<NativeAudioSessionControl> control) noexcept;
  static void drainQuarantine() noexcept;

  std::shared_ptr<NativeAudioSessionControl> control_;

#if defined(WAM_NATIVE_TEST_SEAMS)
  friend struct NativeAudioSessionTestAccess;
#endif
};

#if defined(WAM_NATIVE_TEST_SEAMS)
// Source-only deterministic lifecycle seam used by the focused injected test.
// Production code must not bypass flush() through this type.
struct NativeAudioSessionTestAccess {
  using CallbackHook = void (*)(void* context) noexcept;

  // Returns ownership of one quarantined graph, if any slot holds one.
  // Releasing a still-quiescing recovered owner returns it to quarantine.
  [[nodiscard]] static std::unique_ptr<NativeAudioSession>
  recoverQuarantined() noexcept;
  [[nodiscard]] static NativeAudioSubmitResult occupyConverter(
      NativeAudioSession& session, media::MediaSample&& sample) noexcept;
  static void setAfterRenderPreflightHook(
      NativeAudioSession& session, CallbackHook hook,
      void* context) noexcept;
  // Stages a flush whose Stop stage already completed, with the plan the real
  // flush() would compute for timeline. False when that plan is refused.
  [[nodiscard]] static bool stageFlushAfterStop(
      NativeAudioSession& session,
      media::MediaGeneration retiredGeneration,
      media::MediaGeneration nextGeneration,
      const media::NativeMediaGenerationTimeline& timeline) noexcept;
  static void forceCloseQuiescing(
      NativeAudioSession& session, bool enabled) noexcept;
};
#endif

} // namespace wam::macos
