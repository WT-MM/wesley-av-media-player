#include "media/startup_benchmark.hpp"
#include "native_playback_owner.hpp"

#include "mpv_video_item.hpp"
#include "macos/qt_gl_video_item.hpp"
#include "native_benchmark_telemetry.hpp"
#include "native_playback_metrics.hpp"
#include "native_media_session_adapter.hpp"
#include "platform/macos/native_embedding_support.hpp"
#include "player_controller.hpp"
#include "test_seams.hpp"

#import <Foundation/Foundation.h>

#include "media/native_video_admission.hpp"
#include <CoreImage/CoreImage.h>
#include <QColorSpace>
#include <QCoreApplication>
#include <QFileInfo>
#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace wam::qt {
namespace {

constexpr unsigned kMaximumFallbackStopSubmissions = 2;
constexpr int kFallbackStopWatchdogMilliseconds = 2'000;
bool applied(const playback_router::Transition &transition) noexcept {
  return transition.status == playback_router::Status::Applied;
}

// The single retained activity token, and the count of windows currently
// asking for it.
//
// WAM is a multi-window player: two windows can be playing at once, and one of
// them pausing must NOT end the assertion the other still needs, or the
// display could idle-sleep and App Nap could throttle the process mid-playback
// in the window that was still running. One assertion, reference counted over
// the windows holding it, is the ownership; every caller edge-triggers (PlayerController tracks
// its own hold), so the count is a count of windows, not of signals.
//
// GUI-thread-owned: every caller is on it, so no synchronisation is implied.
id gPlaybackActivityToken = nil;
int gPlaybackActivityHolders = 0;

} // namespace

void setMacosPlaybackActivityHeld(bool held) noexcept {
  if (held) {
    if (++gPlaybackActivityHolders != 1) {
      return;
    }
    const NSActivityOptions options = static_cast<NSActivityOptions>(
        NSActivityUserInitiated | NSActivityIdleDisplaySleepDisabled);
    id token = [[NSProcessInfo processInfo]
        beginActivityWithOptions:options
                          reason:@"WAM is playing media"];
#if __has_feature(objc_arc)
    gPlaybackActivityToken = token;
#else
    gPlaybackActivityToken = [token retain];
#endif
    return;
  }
  if (gPlaybackActivityHolders == 0 || --gPlaybackActivityHolders != 0) {
    return;
  }
  id token = gPlaybackActivityToken;
  gPlaybackActivityToken = nil;
  [[NSProcessInfo processInfo] endActivity:token];
#if !__has_feature(objc_arc)
  [token release];
#endif
}

NativePlaybackOwner::NativePlaybackOwner(PlayerController &controller,
                                         NativeEngineHost &host)
    : controller_(controller),
      host_(host),
      openPreflight_(
          [this](::wam::macos::NativeOpenPreflightResult result) {
            if (const TestSeams *seams = testSeams(); seams != nullptr && seams->openDelayMilliseconds > 0) {
              QTimer::singleShot(seams->openDelayMilliseconds, &controller_,
                  [this, result = std::move(result)]() mutable { completeOpenPreflight(std::move(result)); });
              return;
            }
            completeOpenPreflight(std::move(result));
          },
          {.queueCompletion =
               [](std::function<void()> completion) {
                 // Cocoa's main dispatch queue can wait behind Qt's first GL
                 // scene draw, so deliver through the owning Qt event loop.
                 // The edge still validates request and lifetime at delivery.
                 QMetaObject::invokeMethod(QCoreApplication::instance(),
                                           std::move(completion),
                                           Qt::QueuedConnection);
               }}) {
  Q_ASSERT(QThread::currentThread() == controller_.thread());
  NativeBenchmarkTelemetry &telemetry = NativeBenchmarkTelemetry::instance();
  if (telemetry.enabled()) {
    telemetry_ = &telemetry;
  }
  startPlaybackMetrics();
  // Playing media is a user-initiated activity even when WAM is not the
  // frontmost application. Track the transport with the platform assertion so
  // the display never idle-sleeps into the screen saver over playing video and
  // so App Nap never throttles an occluded or background playback session. The
  // signal is the single choke point for every transport source: native route,
  // compatibility route, end of file and idle. Edge-triggering on this
  // window's own hold is what makes each window contribute at most one to the
  // process-wide reference count.
  activityConnection_ = QObject::connect(
      &controller_, &PlayerController::playingChanged, &controller_, [this] {
        const bool holding = controller_.playing();
        if (holding == activityHeld_)
          return;
        activityHeld_ = holding;
        setMacosPlaybackActivityHeld(holding);
      });
}

NativePlaybackOwner::SeekDisposition
NativePlaybackOwner::commitSeek(double targetSeconds, std::uint64_t gesture,
                                std::uint64_t request, bool paused) {
  // The one seconds -> exact conversion on the native seek path. A value with
  // no exact form reaches the router as an invalid time and is refused there,
  // after the route-ownership check.
  return macos::NativePlaybackOwner::commitSeek(
      ::wam::media::exactNonnegativeMediaTime(targetSeconds)
          .value_or(::wam::media::MediaTime{}),
      gesture, request, paused);
}

bool NativePlaybackOwner::presentsOutsideScene() const noexcept {
  return ::wam::macos::NativeEmbeddingSupport::layerActive() &&
         nativeOwnsTransport();
}

void NativePlaybackOwner::noteFallbackSeek(bool submitted) noexcept {
  if (telemetry_)
    telemetry_->fallbackSeek(submitted);
}

void NativePlaybackOwner::notePreviewDemanded(std::uint64_t gesture,
                                              std::uint64_t request,
                                              double target,
                                              bool fallbackInitialized) noexcept {
  if (telemetry_)
    telemetry_->previewDemanded(native_protocol::GestureId{gesture},
                                native_protocol::RequestId{request}, target,
                                fallbackInitialized);
}

// Sampling is driven from the GUI thread on purpose. This owner is the only
// object that knows which native session is current, and a GUI-thread timer
// linearizes the snapshot against every session swap performed here, so a
// sample can never straddle two epochs. It creates no thread of its own and
// adds nothing to the audio render callback or the Qt render thread. When
// WAM_PLAYBACK_METRICS_PATH is unset the singleton is disabled, no QTimer is
// constructed, and nothing below ever runs.
void NativePlaybackOwner::startPlaybackMetrics() {
  NativePlaybackMetrics &metrics = NativePlaybackMetrics::instance();
  if (!metrics.enabled()) {
    return;
  }
  setNativeMetricsEnabled(true);
  metricsTimer_ = std::make_unique<QTimer>();
  metricsTimer_->setTimerType(Qt::CoarseTimer);
  metricsTimer_->setInterval(
      static_cast<int>(metrics.intervalMilliseconds()));
  // The timer is the connection's context object as well as its sender, so
  // destroying it with this owner also severs the lambda's `this` capture.
  QObject::connect(metricsTimer_.get(), &QTimer::timeout, metricsTimer_.get(),
                   [this] { samplePlaybackMetrics(); });
  metricsTimer_->start();
}

void NativePlaybackOwner::samplePlaybackMetrics() {
  NativePlaybackMetrics &metrics = NativePlaybackMetrics::instance();
  NativePlaybackMetricsSample sample;
  if (hasNativeSession()) {
    const ::wam::macos::NativeMediaSessionMetrics sampled =
        nativeMetrics();
    sample.sessionEpoch = sampled.sessionEpoch;
    sample.drawnFrames = sampled.drawnFrames;
    sample.submittedFrames = sampled.submittedFrames;
    sample.supersededFrames = sampled.supersededFrames;
    sample.discardedLateFrames = sampled.discardedLateFrames;
    sample.audioUnderrunCallbacks = sampled.audioUnderrunCallbacks;
    sample.audioClockAdvancedUnderruns = sampled.audioClockAdvancedUnderruns;
    sample.audioRetiredLateFrames = sampled.audioRetiredLateFrames;
    sample.audioCallbacks = sampled.audioCallbacks;
    sample.audioRenderedFrames = sampled.audioRenderedFrames;
    sample.mediaSeconds = sampled.mediaSeconds;
    sample.clockRate = controller_.rate();
    sample.hasVideo = sampled.videoValid;
    sample.hasAudio = sampled.audioValid;
    sample.hasClock = sampled.clockValid;
    sample.paused = controller_.paused();
  } else if (acceptsFallbackPlaybackEvents()) {
    sample = host_.mpvEngine().metrics();
  }
  // Unavailable audio/drop counters stay null; no time/fps estimate is used
  // as a substitute for frames actually rendered by the compatibility host.
  static_cast<void>(metrics.write(sample));
}

NativePlaybackOwner::~NativePlaybackOwner() {
  QObject::disconnect(activityConnection_);
  openPreflight_.stop();
  latestOpenPreflightRequest_ = 0;
  retireNativeSession();
  if (activityHeld_)
    setMacosPlaybackActivityHeld(false);
}

std::optional<native_protocol::SourceKey>
NativePlaybackOwner::allocateSourceKey() {
  if (nextSourceKey_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::nullopt;
  }
  ++nextSourceKey_;
  if (nextSourceKey_ == 0) {
    return std::nullopt;
  }
  return native_protocol::SourceKey{nextSourceKey_};
}

NativePlaybackOwner::SourceRecord *
NativePlaybackOwner::sourceRecord(native_protocol::SourceKey key) noexcept {
  const auto found = sources_.find(key.value);
  return found == sources_.end() ? nullptr : &found->second;
}

const NativePlaybackOwner::SourceRecord *NativePlaybackOwner::sourceRecord(
    native_protocol::SourceKey key) const noexcept {
  const auto found = sources_.find(key.value);
  return found == sources_.end() ? nullptr : &found->second;
}

void NativePlaybackOwner::pruneSourceRecords() {
  const playback_router::Snapshot snapshot = routeSnapshot();
  for (auto iterator = sources_.begin(); iterator != sources_.end();) {
    const bool current = snapshot.sourceKey.value != 0 &&
                         iterator->first == snapshot.sourceKey.value;
    const bool pending = snapshot.hasPendingOpen &&
                         snapshot.pendingSourceKey.value != 0 &&
                         iterator->first == snapshot.pendingSourceKey.value;
    if (current || pending) {
      ++iterator;
    } else {
      iterator = sources_.erase(iterator);
    }
  }
}

bool NativePlaybackOwner::open(const QUrl &source,
                               double initialPositionSeconds, bool paused,
                               std::optional<std::uint64_t> preferredAudio) {
  Q_ASSERT(QThread::currentThread() == controller_.thread());
  if (source.isEmpty()) {
    return false;
  }
  const auto sourceKey = allocateSourceKey();
  if (!sourceKey.has_value()) {
    host_.setLastError(
        QStringLiteral("Playback source identities are exhausted."));
    return false;
  }
  // Seed the router with the controller's cached speed before the open is
  // routed. Rate is a session preference that survives a file change (the
  // compatibility engine restores it the same way), and a speed the user set
  // while the compatibility engine owned transport must not silently become
  // 1x the moment a file routes native. Outside NativeActive this only
  // retains the intent, which is exactly what the later Start consumes.
  static_cast<void>(routeSetRate(controller_.rate()));
  // The pitch preference is seeded on the same terms, and for the same
  // reason: it is a persisted application setting, not per-file state, so a
  // file that routes native must not silently revert it to the default.
  static_cast<void>(
      routeSetPreservePitch(controller_.preservePitch()));
  const auto request = openPreflight_.enqueue(
      {*sourceKey, source.toEncoded().toStdString(), initialPositionSeconds, paused,
       surface_ != nullptr &&
           host_.nativeRouteAdmissionAllowed()});
  if (!request.has_value()) {
    return false;
  }
  sourceFailureDetail_.clear();
  latestOpenPreflightRequest_ = *request;
  openPreferredAudio_ = preferredAudio;
  preflightPausedIntent_.reset();  // a fresh open carries its own intent
  if (telemetry_ != nullptr) {
    telemetry_->openRequested(*sourceKey, host_.engineReady());
  }
  return true;
}

void NativePlaybackOwner::completeOpenPreflight(
    ::wam::macos::NativeOpenPreflightResult result) {
  WAM_STARTUP_STAMP(PreflightDelivered);
  Q_ASSERT(QThread::currentThread() == controller_.thread());
  if (result.requestId == 0 ||
      result.requestId != latestOpenPreflightRequest_) {
    return;
  }
  if (deferOwnerCommand([this, result] { completeOpenPreflight(result); })) return;
  drainCurrentObservations();
  if (result.requestId != latestOpenPreflightRequest_) {
    return;
  }

  SourceRecord record;
  record.url = QUrl::fromEncoded(QByteArray::fromStdString(result.canonicalSource));
  record.localPath = std::move(result.absoluteLocalPath);
  record.initialPosition = std::move(result.initialPosition);
  record.sourceClass = result.sourceClass;
  record.preferredAudio = openPreferredAudio_;
  sourceFailureDetail_.clear();
  fallbackReason_.clear();
  if (result.route == playback_router::Route::FallbackOnly) {
    if (result.preflightFailed)
      fallbackReason_ = QStringLiteral("The native route could not inspect the file.");
    else if (result.absoluteLocalPath.empty() ||
             result.sourceClass == PlaybackSourceClass::Network)
      fallbackReason_ = QStringLiteral("Not a local file: network sources play through mpv.");
    else if (!host_.nativeRouteAdmissionAllowed())
      fallbackReason_ = QStringLiteral("Native playback is turned off for this window.");
    else
      fallbackReason_ = QStringLiteral("The file is not on a volume the native route reads.");
  }
  const QUrl routedSource = record.url;
  WAM_STARTUP_STAMP(RouteIntentBegin);
  host_.prepareRoutedOpenIntent(routedSource);
  WAM_STARTUP_STAMP(RouteIntentEnd);
  if (result.requestId != latestOpenPreflightRequest_) {
    return;
  }

  try {
    sources_.emplace(result.sourceKey.value, std::move(record));
  } catch (...) {
    host_.setLastError(
        QStringLiteral("Unable to retain the playback request."));
    return;
  }
  const bool paused = preflightPausedIntent_.value_or(result.paused);
  preflightPausedIntent_.reset();
  // A speed or pitch change made during the preflight reached only the
  // controller's cache while no route owned transport; reseed the router from
  // it exactly as open() did. A live route already retained it itself.
  if (routeSnapshot().state == playback_router::State::Idle) {
    static_cast<void>(routeSetRate(controller_.rate()));
    static_cast<void>(routeSetPreservePitch(controller_.preservePitch()));
  }
  const playback_router::Transition transition =
      routeOpen({result.sourceKey, result.route,
                    result.initialPositionSeconds, paused});
  if (!applied(transition)) {
    sources_.erase(result.sourceKey.value);
    host_.setLastError(
        QStringLiteral("Unable to route the playback request."));
    return;
  }
  execute(transition);
}

bool NativePlaybackOwner::stop() {
  Q_ASSERT(QThread::currentThread() == controller_.thread());
  openPreflight_.cancel();
  latestOpenPreflightRequest_ = 0;
  preflightPausedIntent_.reset();
  if (deferOwnerCommand([this] { static_cast<void>(stop()); }))
    return true;
  drainCurrentObservations();
  const playback_router::Transition transition = routeStop();
  if (!applied(transition)) {
    host_.setLastError(
        QStringLiteral("Unable to stop the active playback route."));
    return false;
  }
  execute(transition);
  host_.finishStopUi(false);
  return true;
}

NativePlaybackOwner::PauseDisposition
NativePlaybackOwner::setPaused(bool paused) {
  Q_ASSERT(QThread::currentThread() == controller_.thread());
  drainCurrentObservations();

  // An open still in its preflight is not routed yet: the router would copy
  // the stale paused flag the preflight captured over whatever it is told
  // now. Retain the intent for the routed open (native start or fallback).
  if (latestOpenPreflightRequest_ != 0)
    preflightPausedIntent_ = paused;
  const playback_router::State before = routeSnapshot().state;
  if (before == playback_router::State::Idle) {
    return PauseDisposition::NotOwned;
  }
  const playback_router::Transition transition =
      routeSetPaused(paused);
  if (!applied(transition)) {
    host_.setLastError(
        QStringLiteral("Unable to change the playback state."));
    return nativeOwnsTransport() ? PauseDisposition::NativeHandled
                                 : PauseDisposition::FallbackHandled;
  }

  if (nativeOwnsTransport()) {
    execute(transition);
    return PauseDisposition::NativeHandled;
  }

  // Preserve the existing fallback transport transaction, including EOF
  // restart and render-recovery state. The router has already retained the
  // exact intended pause value; PlayerController now applies the mpv command.
  return PauseDisposition::FallbackHandled;
}

std::optional<macos::NativePlaybackOwner::Preparation>
NativePlaybackOwner::preparationFor(native_protocol::SourceKey sourceKey) {
  const auto* record = sourceRecord(sourceKey);
  if (!record || !record->initialPosition || record->localPath.empty() || !surface_)
    return {};
  return Preparation{record->localPath, *record->initialPosition,
      macos::NativeMediaSessionPresentationFactory{this, &NativePlaybackOwner::createPresentation},
      controller_.captionFeed(), static_cast<float>(controller_.volume()), controller_.muted(),
      record->sourceClass == PlaybackSourceClass::BufferedLocal, record->preferredAudio};
}

AudioTrackProbe NativePlaybackOwner::audioTrackProbe() const noexcept {
  return &probeNativeAudioTracks;
}

void NativePlaybackOwner::setAudioOutputDevice(std::uint32_t device) noexcept {
  macos::NativeEmbeddingSupport::setAudioOutputDevice(device);
}

std::optional<playback_router::Transition>
NativePlaybackOwner::beginFallbackCreate(
    const playback_router::Action &action) {
  if (hasNativeSession()) {
    host_.setLastError(QStringLiteral(
        "Please wait for playback to stop, then try again."));
    return std::nullopt;
  }

  // Reserve terminal recovery before creating any fallback resource. If this
  // allocation fails, FallbackCreating can honestly fail with no mpv handle
  // admitted; once a handle exists, retirement needs no further allocation.
  if (!host_.mpvEngine().reserveReplacement()) {
    host_.setLastError(QStringLiteral(
        "Could not start playback. Please try again."));
    return routeFallbackFailed({action.fallback.stamp});
  }
  if (!host_.initializePlaybackEngine()) {
    return routeFallbackFailed({action.fallback.stamp});
  }

  return routeFallbackCreated({action.fallback.stamp});
}

bool NativePlaybackOwner::beginFallbackOpen(
    const playback_router::Action &action) {
  const SourceRecord *record = sourceRecord(action.fallback.sourceKey);
  if (record == nullptr || !host_.engineReady()) {
    host_.setLastError(
        QStringLiteral("Could not open the file. Please try again."));
    return false;
  }
  return host_.beginRoutedFallbackOpen(
      record->url, action.fallback.stamp.attempt.value,
      action.fallback.stamp.serial.value, action.fallback.sourceKey.value,
      action.fallback.paused, record->sourceClass);
}

bool NativePlaybackOwner::beginFallbackStop(
    const playback_router::Action &action) {
  if (!host_.engineReady() || fallbackStop_.has_value()) {
    host_.setLastError(QStringLiteral(
        "Could not stop playback. Please try again."));
    return false;
  }

  fallbackStop_ = FallbackStop{action.fallback, host_.mpvEngine().core};
  host_.mpvEngine().revokeRendering();
  host_.requestVideoUpdate();
  return submitFallbackStop();
}

bool NativePlaybackOwner::submitFallbackStop() {
  if (!fallbackStop_.has_value() || !host_.engineReady() ||
      fallbackStop_->core != host_.mpvEngine().core ||
      fallbackStop_->submissions >= kMaximumFallbackStopSubmissions) {
    exhaustFallbackStop(QStringLiteral(
        "Playback did not stop."));
    return false;
  }

  const std::uint64_t replyId =
      nextMpvReplyId(MpvReply::FallbackStop, nextFallbackStopReplyId_);
  fallbackStop_->phase = FallbackStopSubmitted{replyId};
  ++fallbackStop_->submissions;

  if (!host_.mpvEngine().submitStop(
          mpvReplyUserdata(MpvReply::FallbackStop, replyId))) {
    if (fallbackStop_->submissions < kMaximumFallbackStopSubmissions)
      return submitFallbackStop();
    exhaustFallbackStop(QStringLiteral(
        "Could not stop playback."));
    return false;
  }
  QTimer::singleShot(
      kFallbackStopWatchdogMilliseconds, &timerContext_, [this, replyId] {
        if (!fallbackStop_.has_value())
          return;
        const auto *submitted =
            std::get_if<FallbackStopSubmitted>(&fallbackStop_->phase);
        const auto *replied =
            std::get_if<FallbackStopReplied>(&fallbackStop_->phase);
        if ((submitted == nullptr || submitted->replyId != replyId) &&
            (replied == nullptr || replied->replyId != replyId)) {
          return;
        }
        exhaustFallbackStop(QStringLiteral("Playback took too long to stop."));
      });
  return true;
}

void NativePlaybackOwner::exhaustFallbackStop(const QString &detail) {
  if (!fallbackStop_.has_value())
    return;
  fallbackStop_->phase = FallbackStopExhausted{};
  qWarning().noquote() << "WAM:" << detail;
  host_.setLastError(QStringLiteral("Playback stopped responding. Please open the file again."));
  maybeCompleteFallbackStop();
}

void NativePlaybackOwner::publishDiagnostic(
    const macos::NativeMediaSessionDiagnostic &diagnostic) {
  // Keep low-level diagnostics in the log; retain actionable file damage
  // separately so a generic fallback decoder error cannot erase it.
  // The refusal that is about to hand this open to mpv, as the native route
  // named it (Media Info). Bounded and NUL-terminated by construction; invalid
  // UTF-8 becomes U+FFFD.
  const QString detail = QString::fromUtf8(diagnostic.detail.data(),
      static_cast<qsizetype>(::strnlen(diagnostic.detail.data(), diagnostic.detail.size())));
  const QString name = QString::fromUtf8(diagnostic.name.data(),
      static_cast<qsizetype>(::strnlen(diagnostic.name.data(), diagnostic.name.size())));
  // A bare refusal name reads as code; say what it is.
  const QString said = detail.isEmpty() ? name : detail;
  fallbackReason_ = said.contains(QLatin1Char(' '))
                        ? said
                        : QStringLiteral("The native route refused the file (%1).").arg(said);
  if (diagnostic.refusal == media::MediaRefusalClass::MissingInitialization)
    sourceFailureDetail_ = QStringLiteral("This recording is incomplete: information needed to open it is missing.");
}

QString NativePlaybackOwner::playbackFailureText(const QString &fallback) const {
  return sourceFailureDetail_.isEmpty() ? fallback : sourceFailureDetail_;
}

void NativePlaybackOwner::publishLifecycle(
    const macos::NativeMediaSessionFact &fact, bool admissionRouteChoice) {
  std::visit(
      [this, admissionRouteChoice](const auto &event) {
        using Event = std::decay_t<decltype(event)>;
        if constexpr (std::is_same_v<Event, native_protocol::Prepared>) {
          if (telemetry_ != nullptr) {
            telemetry_->prepared(event, host_.engineReady());
          }
          // The base owner submits Start before calling here, i.e. before any
          // synchronous QML-facing signal below. durationChanged may
          // immediately issue a resume seek; the session
          // supports CommitSeek from Starting only after this subordinate
          // Start command has been physically admitted.
          const SourceRecord *record = sourceRecord(event.sourceKey);
          if (record != nullptr) {
            host_.updateSource(record->url);
            host_.updateMediaTitle(
                QFileInfo(record->url.toLocalFile()).fileName());
          }
          // Before the duration: durationChanged may issue the resume seek,
          // and that target must already be snapped under the ceiling.
          host_.updateNativeSeekCeiling(
              nativeSeekCeilingSeconds());
          host_.updateDuration(event.descriptor.durationSeconds);
          // Published before the QML-facing signals below so that a handler
          // reacting to the open already sees it. Zero means "not stated"
          // and updateVideoFacts drops it.
          host_.updateVideoFacts(event.descriptor.displayWidth,
                                       event.descriptor.displayHeight,
                                       event.descriptor.highDynamicRange);
          host_.updatePause(true);
          host_.updateIdle(false);
          host_.updateEof(false);
          host_.setLastError({});
        } else if constexpr (std::is_same_v<Event, native_protocol::Started>) {
          if (telemetry_ != nullptr) {
            telemetry_->started(event, host_.engineReady());
          }
          host_.updateLoading(false);
          host_.updateIdle(false);
          host_.updateEof(false);
        } else if constexpr (std::is_same_v<Event, native_protocol::Ended>) {
          const double position = std::max(0.0, event.finalPositionSeconds);
          host_.updatePosition(position);
          host_.updatePause(true);
          host_.updateIdle(true);
          host_.updateEof(true);
        } else if constexpr (std::is_same_v<Event, native_protocol::Failed>) {
          // The router owns recovery. A native refusal is not a user error:
          // only failure of the final playback route is surfaced.
          Q_UNUSED(admissionRouteChoice);
          if (fallbackReason_.isEmpty())
            fallbackReason_ = QStringLiteral("Native playback stopped (%1).")
                                  .arg(QLatin1StringView(
                                      native_protocol::failureReasonName(event.reason)));

        }
      },
      fact);
}

void NativePlaybackOwner::publishPreviewPresented(
    const native_protocol::PreviewPresented &presented) {
  if (telemetry_) telemetry_->previewFrameDrawn(presented, host_.engineReady());
  host_.nativePreviewPresented(presented);
}

void NativePlaybackOwner::publishPreviewFailed(
    const native_protocol::PreviewFailed &failed) {
  if (telemetry_) telemetry_->previewFailed(failed, host_.engineReady());
  host_.nativePreviewFailed(failed);
}

void NativePlaybackOwner::publishRunState(
    const macos::NativeMediaSessionRunStateApplied &appliedState) {
  const auto& command = appliedState.command;
  // A scrub captures logical post-seek intent before physically pausing the
  // native graph. Its pause acknowledgement must not make the QML transport
  // appear paused; play/pause during the gesture updates that retained intent
  // and CommitReady applies it to the promoted generation.
  if (!host_.nativeSeekInFlight()) {
    host_.updatePause(command.paused);
  }
  host_.updateIdle(false);
  host_.updateEof(false);
}

void NativePlaybackOwner::publishAudioClock(
    const native_protocol::AudioClockProof &proof) {
  const double position = std::max(0.0, proof.positionSeconds);
  host_.publishNativeMainPosition(position);
}

void NativePlaybackOwner::publishVideoDraw(
    const native_protocol::VideoDrawProof &proof, bool first) {
  if (first && telemetry_) telemetry_->firstFrameDrawn(proof, host_.engineReady());
  // NativeAudioSession owns the authoritative running clock internally, but
  // the public v1 proof stream emits a sampled AudioClockProof only for
  // paused transport and for video-less generations. While video is running,
  // the exact drawn frame PTS is therefore the bounded, event-driven UI
  // playhead observation.
  const double position = std::max(0.0, proof.frameStartSeconds);
  host_.publishNativeMainPosition(position);
  // The same proof also carries this frame's own duration, which is the only
  // per-sample timing the GUI layer ever sees. Frame stepping reads it to
  // find the neighbouring sample's exact PTS under VFR; publishing it here
  // means the first "." after a pause already has a proved covering frame and
  // costs no settling commit.
  host_.publishNativeFrameGeometry(position, proof.frameDurationSeconds);
}

void NativePlaybackOwner::commitProved(const native_protocol::CommitReady& ready, bool first) {
  if (telemetry_) {
    telemetry_->commitReady(ready, host_.engineReady());
    if (first) telemetry_->firstFrameDrawn(ready.videoDraw, host_.engineReady());
  }
}
void NativePlaybackOwner::publishCommitReady(
    const native_protocol::CommitReady &ready) {
  host_.nativeCommitReady(ready);
  host_.updateIdle(false);
  host_.updateEof(false);
  host_.updatePosition(std::max(0.0, ready.targetSeconds));
  if (telemetry_ != nullptr) {
    static_cast<void>(telemetry_->checkpoint());
  }
}

void NativePlaybackOwner::fallbackOpenSucceeded(std::uint64_t attempt,
                                                std::uint64_t serial,
                                                std::uint64_t sourceKey) {
  execute(routeFallbackOpened(
      {{native_protocol::AttemptId{attempt}, native_protocol::Serial{serial}},
       native_protocol::SourceKey{sourceKey}}));
}

void NativePlaybackOwner::fallbackOpenFailed(std::uint64_t attempt,
                                             std::uint64_t serial,
                                             std::uint64_t sourceKey) {
  (void)sourceKey;
  execute(routeFallbackFailed(
      {{native_protocol::AttemptId{attempt}, native_protocol::Serial{serial}}}));
}

void NativePlaybackOwner::fallbackStopCommandReply(std::uint64_t replyId,
                                                   int error) {
  if (!fallbackStop_.has_value())
    return;
  // Only the command in flight answers; an exhausted stop ignores late
  // replies instead of submitting into a core it is already resetting.
  const auto *submitted =
      std::get_if<FallbackStopSubmitted>(&fallbackStop_->phase);
  if (submitted == nullptr || submitted->replyId != replyId)
    return;
  if (error < 0) {
    if (fallbackStop_->submissions < kMaximumFallbackStopSubmissions) {
      static_cast<void>(submitFallbackStop());
    } else {
      exhaustFallbackStop(
          QStringLiteral("Could not stop playback."));
    }
    return;
  }
  fallbackStop_->phase =
      FallbackStopReplied{replyId, host_.mpvEngine().idle()};
  maybeCompleteFallbackStop();
}

void NativePlaybackOwner::fallbackIdleChanged(bool idle) {
  if (!fallbackStop_.has_value() || !idle ||
      fallbackStop_->core != host_.mpvEngine().core) {
    return;
  }
  auto *replied = std::get_if<FallbackStopReplied>(&fallbackStop_->phase);
  if (replied == nullptr)
    return;
  // Property observations are coalesced and can have been published before
  // the Stop reply. Re-read only after exact command completion so the value
  // is causally post-Stop.
  if (host_.mpvEngine().idle()) {
    replied->idleObserved = true;
  }
  maybeCompleteFallbackStop();
}

void NativePlaybackOwner::fallbackRenderStateChanged() {
  maybeCompleteFallbackStop();
}

void NativePlaybackOwner::fallbackPlaybackFailed() {
  const playback_router::Snapshot snapshot = routeSnapshot();
  if (!playback_router::fallbackPlaying(snapshot.state)) {
    return;
  }
  execute(routeFallbackFailed({{snapshot.attempt, snapshot.serial}}));
}

void NativePlaybackOwner::maybeCompleteFallbackStop() {
  if (deferFallbackCompletionWhileRouting()) {
    return;
  }
  if (!fallbackStop_.has_value() || !fallbackStop_->core ||
      fallbackStop_->core != host_.mpvEngine().core ||
      !host_.mpvEngine().renderingReleased()) {
    return;
  }

  const playback_router::FallbackCommand command = fallbackStop_->command;
  if (std::holds_alternative<FallbackStopSubmitted>(fallbackStop_->phase))
    return;
  if (const auto *replied =
          std::get_if<FallbackStopReplied>(&fallbackStop_->phase)) {
    if (!replied->idleObserved)
      return;
  } else {
    const std::shared_ptr<PlayerCore> retiredCore = fallbackStop_->core;
    if (!host_.resetRoutedFallbackCoreAfterRelease(retiredCore)) {
      return;
    }
  }
  fallbackStop_.reset();
  execute(routeFallbackStopped({command.stamp}));
}

void NativePlaybackOwner::attachSurface(MpvVideoItem *item) noexcept {
  surface_ = item;
}

void NativePlaybackOwner::detachSurface(MpvVideoItem *item) noexcept {
  if (surface_ != item) {
    return;
  }
  surface_.clear();
  if (hasNativeSession()) abandonNativeSession();
}

void NativePlaybackOwner::sessionCleared() noexcept {
  host_.updateNativeSeekCeiling(0.0);
}

void NativePlaybackOwner::surfaceNativeError(macos::NativeOwnerError,
                                             const char* detail) {
  // Native refusals may still recover. Terminal route failures report below.
  qWarning().noquote() << "WAM:" << QString::fromUtf8(detail);
}
void NativePlaybackOwner::ownerError(const char* detail) {
  qWarning() << "WAM:" << detail;
  host_.finishStopUi(false);
  host_.setLastError(QStringLiteral("Playback stopped. Please try opening the file again."));
}
void NativePlaybackOwner::ownerNotice(const char* detail) { qInfo() << "WAM:" << detail; }
void NativePlaybackOwner::seekProgress(std::uint64_t) {
  host_.setLastNotice(QStringLiteral("Seeking…"));
}
void NativePlaybackOwner::commitFailed(std::uint64_t gesture, std::uint64_t request) {
  host_.nativeCommitFailed(gesture, request);
}
void NativePlaybackOwner::nativeSelected(const native_protocol::Prepare& command) {
  if (telemetry_) telemetry_->nativeSelected(command, host_.engineReady());
}
void NativePlaybackOwner::fallbackSelected(const playback_router::FallbackCommand& command) {
  if (telemetry_) telemetry_->fallbackSelected(command.stamp, command.sourceKey, host_.engineReady());
}
void NativePlaybackOwner::previewDispatched(native_protocol::GestureId gesture, native_protocol::RequestId request, double target) {
  if (telemetry_) telemetry_->previewDispatched(gesture, request, target, host_.engineReady());
}
void NativePlaybackOwner::previewAdmitted(const native_protocol::PreviewFrame& command) {
  if (telemetry_) telemetry_->previewAdmitted(command, host_.engineReady());
}
void NativePlaybackOwner::commitSubmitted(const native_protocol::CommitSeek& command) {
  if (telemetry_) telemetry_->commitSeekSubmitted(command, host_.engineReady());
}
std::optional<playback_router::Transition> NativePlaybackOwner::applyFallbackRunState(const playback_router::Action& action) {

    if (!host_.engineReady()) {
      return routeFallbackFailed({action.fallback.stamp});
    }
    if (!host_.mpvEngine().setPausedNow(action.fallback.paused)) {
      host_.setLastError(
          QStringLiteral("Could not apply the playback "
                         "change."));
      return routeFallbackFailed({action.fallback.stamp});
    }
    host_.updatePause(action.fallback.paused);
    return std::nullopt;

}

} // namespace wam::qt

namespace wam::qt {

::wam::macos::NativeMediaSessionPresentation NativePlaybackOwner::createPresentation(
    void *context, ::wam::macos::NativeTrackedVideoOutputWakeSeam wake,
    std::string *error) noexcept {
  auto *self = static_cast<NativePlaybackOwner *>(context);
  if (self == nullptr || self->surface_ == nullptr)
    return {};
  const auto factory = macos::qtNativePresentationFactory(&self->surface_->nativeVideoItem());
  auto presentation = factory.create(factory.context, wake, error);
  self->presentedOutput_ = presentation.output;
  return presentation;
}

std::shared_ptr<const media::MediaSourceDescriptor>
NativePlaybackOwner::mediaDescriptor() const {
  return nativeOwnsTransport() && hasNativeSession() ? nativeDescriptor() : nullptr;
}

// What a screenshot shows, read on the GUI thread.
struct NativePlaybackOwner::FramePicture {
  std::shared_ptr<macos::FrameLease> frame;
  int quarterTurn = 0;
  bool flipHorizontal = false;
  bool flipVertical = false;
  bool hdr = false;
  int width = 0;
  int height = 0;
};

// On demand only. The newest admitted frame is cloned under the output's lock
// (a refcount, no pixels), converted by the returned task, and released.
// Every source is written as 8-bit sRGB-tagged RGB, so a PNG looks the same
// in every viewer. HDR (PQ/HLG) is tone-mapped to SDR by Core Image
// (kCIImageToneMapHDRtoSDR, macOS 14+), so its highlights are compressed,
// not preserved.
NativeEngine::VideoFrameTask NativePlaybackOwner::captureVideoFrame(QString *why) {
  const auto fail = [why](const QString &text) {
    if (why)
      *why = text;
    return VideoFrameTask();
  };
  const std::shared_ptr<macos::NativeTrackedVideoOutput> output = presentedOutput_.lock();
  if (!nativeOwnsTransport() || output == nullptr)
    return fail(QStringLiteral("native playback has no picture yet"));
  auto frame = !presentsOutsideScene() && surface_
                   ? surface_->nativeVideoItem().retainNewestFrame()
                   : output->retainNewestFrame();
  if (!frame || frame->pixelBuffer() == nullptr)
    return fail(QStringLiteral("no frame is on screen yet"));

  int quarterTurn = 0;
  if (const auto descriptor = hasNativeSession() ? nativeDescriptor() : nullptr;
      descriptor && descriptor->selectedVideo) {
    for (const auto &track : descriptor->tracks)
      if (track.id == *descriptor->selectedVideo && track.video)
        quarterTurn = media::normalizedQuarterTurn(track.video->rotationDegrees).value_or(0);
  }
  // The viewer's own turn (View > Rotate) adds to the track's, as on the layer.
  quarterTurn = (quarterTurn + controller_.videoRotation()) % 360;
  // The display rectangle the window shapes itself to, bounded.
  const QSizeF display = controller_.videoDisplaySize();
  return [picture = FramePicture{std::make_shared<macos::FrameLease>(std::move(*frame)), quarterTurn,
                                 controller_.videoFlipHorizontal(), controller_.videoFlipVertical(),
                                 controller_.videoHdr(), static_cast<int>(std::lround(display.width())),
                                 static_cast<int>(std::lround(display.height()))}](QString *reason) mutable {
    const QImage image = render(picture, reason);
    picture.frame.reset(); // Not held through the encoding that follows.
    return image;
  };
}

QImage NativePlaybackOwner::render(const FramePicture &picture, QString *why) {
  const auto fail = [why](const QString &text) {
    if (why)
      *why = text;
    return QImage();
  };
  constexpr int kMaximumEdge = 16384;
  int width = picture.width;
  int height = picture.height;

  QImage result;
  @autoreleasepool {
    NSDictionary *options = nil;
    if (@available(macOS 14.0, *))
      options = @{kCIImageToneMapHDRtoSDR : @YES};
    CIImage *image = [CIImage imageWithCVPixelBuffer:picture.frame->pixelBuffer() options:options];
    if (image == nil)
      return fail(QStringLiteral("the frame could not be read"));
    // Quarter turns clockwise, as the layer presents them.
    switch (picture.quarterTurn) {
    case 90: image = [image imageByApplyingCGOrientation:kCGImagePropertyOrientationRight]; break;
    case 180: image = [image imageByApplyingCGOrientation:kCGImagePropertyOrientationDown]; break;
    case 270: image = [image imageByApplyingCGOrientation:kCGImagePropertyOrientationLeft]; break;
    default: break;
    }
    // The viewer's mirrors, after the turn, in screen axes (as on the layer).
    if (picture.flipHorizontal)
      image = [image imageByApplyingCGOrientation:kCGImagePropertyOrientationUpMirrored];
    if (picture.flipVertical)
      image = [image imageByApplyingCGOrientation:kCGImagePropertyOrientationDownMirrored];
    CGRect extent = image.extent;
    if (width <= 0 || height <= 0) {
      width = static_cast<int>(extent.size.width);
      height = static_cast<int>(extent.size.height);
    }
    if (width <= 0 || height <= 0 || width > kMaximumEdge || height > kMaximumEdge ||
        CGRectIsInfinite(extent) || extent.size.width <= 0 || extent.size.height <= 0)
      return fail(QStringLiteral("the frame size is not usable"));
    // Pixel aspect and any coded padding: scale onto the display rectangle.
    image = [image imageByApplyingTransform:CGAffineTransformMakeTranslation(-extent.origin.x,
                                                                            -extent.origin.y)];
    image = [image imageByApplyingTransform:CGAffineTransformMakeScale(width / extent.size.width,
                                                                      height / extent.size.height)];
    result = QImage(width, height, QImage::Format_RGBA8888);
    if (result.isNull())
      return fail(QStringLiteral("not enough memory for the picture"));
    // Tagged, so the PNG carries an sRGB profile: SDR is written as sRGB and
    // HDR has just been tone-mapped into it.
    result.setColorSpace(QColorSpace(QColorSpace::SRgb));
    // SDR: the YCbCr matrix only, no transfer conversion -- the same pixels
    // mpv's screenshot and ffmpeg produce, so one file gives one PNG on
    // either route. HDR: colour-managed, so the PQ/HLG tone map above lands
    // in sRGB.
    CIContext *context = nil;
    CGColorSpaceRef srgb = nullptr;
    if (picture.hdr) {
      srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      context = [CIContext contextWithOptions:@{kCIContextCacheIntermediates : @NO}];
    } else {
      context = [CIContext contextWithOptions:@{kCIContextCacheIntermediates : @NO,
                                                kCIContextWorkingColorSpace : [NSNull null]}];
    }
    [context render:image
           toBitmap:result.bits()
           rowBytes:result.bytesPerLine()
             bounds:CGRectMake(0, 0, width, height)
             format:kCIFormatRGBA8
         colorSpace:srgb];
    if (srgb != nullptr)
      CGColorSpaceRelease(srgb);
  }
  result.setColorSpace(QColorSpace::SRgb);
  return result;
}

} // namespace wam::qt
