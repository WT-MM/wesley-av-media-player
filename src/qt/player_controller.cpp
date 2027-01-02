#include "player_controller.hpp"
#ifdef Q_OS_MACOS
#include "caption_download_prompt.hpp"
#endif

#include "app_settings.hpp"
#include "caption_languages.hpp"
#include "caption_model_download.hpp"
#include "media_url.hpp"
#include "mpv_video_item.hpp"
#include "media/native_playback_contract.hpp"
#include "playback_policy.hpp"
#include "test_seams.hpp"
#include "player_core_p.hpp"
#include "subtitle_bitmap_provider.hpp"
#include "subtitle_sources.hpp"
#include "chapter_list.hpp"
#include "audio_tracks.hpp"
#include "transport_math.hpp"

#if defined(WAM_HAS_MACOS_NATIVE_PLAYBACK)
#include "qt/native_playback_owner.hpp"
#endif

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QQuickWindow>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QLocale>

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <utility>


namespace wam::qt {
namespace {

using ::wam::playback::mpv::MpvApi;

// The largest point of the 1/grid lattice STRICTLY below `value`. For an
// on-grid value that is one step back; otherwise it is floor(value * grid).
// Exact for a power-of-two grid: the scaling, the ceil and the step are all
// exact in binary64 at any seekable magnitude.
[[nodiscard]] double gridPointBelow(double value, double grid) noexcept {
  return (std::ceil(value * grid) - 1.0) / grid;
}

using media::native_playback::kMaximumNativeRate;
using media::native_playback::kMinimumNativeRate;
using media::native_playback::kNativeRateGrid;

// Volume runs past unity into VLC-style amplification. 4.0 is the ABSOLUTE
// ceiling on every route: the native gain stage clamps there (and saturates
// each sample to [-1, 1]), and mpv is started with volume-max=400. How much
// of that ceiling any window may actually reach is the per-installation
// "Maximum volume" preference (AppSettings::maximumVolume), which is
// always inside this range and is what setVolume clamps to.
constexpr double kMinimumVolume = 0.0;
constexpr double kMaximumVolume = ScrollGestureModel::kAbsoluteMaximumVolume;
// The lowest the maximum-volume setting may be put: 100%, i.e. no
// amplification at all. Unity always stays reachable.
constexpr double kMinimumMaximumVolume = ScrollGestureModel::kDetentValue;

// How long after the last wheel delta a pointer-scroll gesture counts as
// settled. It ends the axis lock and commits a timeline sweep. 200 ms is long
// enough to ride out a trackpad momentum tail's own gaps and short enough that
// a deliberate flick commits before the user reaches for anything else.
constexpr int kScrollSettleMs = 200;

QString fromUtf8(const std::string &text) {
  return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

bool pathsReferToSameFile(const std::filesystem::path &left,
                          const std::filesystem::path &right) {
  if (left.empty() || right.empty())
    return false;

  std::error_code error;
  if (std::filesystem::equivalent(left, right, error))
    return true;

  error.clear();
  const auto canonical_left = std::filesystem::weakly_canonical(left, error);
  if (error)
    return false;
  error.clear();
  const auto canonical_right = std::filesystem::weakly_canonical(right, error);
  if (error)
    return false;

#ifdef _WIN32
  auto folded_left = canonical_left.native();
  auto folded_right = canonical_right.native();
  std::transform(
      folded_left.begin(), folded_left.end(), folded_left.begin(),
      [](wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
  std::transform(
      folded_right.begin(), folded_right.end(), folded_right.begin(),
      [](wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
  return folded_left == folded_right;
#else
  return canonical_left == canonical_right;
#endif
}

// "Spanish captions", for what the captioner wrote.
QString captionTrackLabel(const std::string &language) {
  return QString::fromStdString(::wam::captionLanguageName(language) + " captions");
}

// The name one entry of the Subtitles menu carries. VLC-shaped: what the
// container says the track IS, not what index it happens to occupy.
QString subtitleLanguageName(const QString &code) {
  if (code.isEmpty() || code == QStringLiteral("und"))
    return {};
  // QLocale understands both ISO 639-1 and 639-2 codes, which is every form a
  // Matroska Language or an mpv `lang` field arrives in.
  const QLocale locale(code);
  if (locale.language() != QLocale::C &&
      locale.language() != QLocale::AnyLanguage) {
    return QLocale::languageToString(locale.language());
  }
  return code.toUpper();
}

QString subtitleSourceLabel(SubtitleSources::Origin origin,
                            const QString &title, const QString &language,
                            const std::filesystem::path &path,
                            std::int64_t ordinal) {
  switch (origin) {
    case SubtitleSources::Origin::Generated:
      return QStringLiteral("Generated Captions");
    case SubtitleSources::Origin::External: {
      const QString name =
          path.empty() ? QString()
                       : QString::fromStdString(path.filename().string());
      return name.isEmpty() ? QStringLiteral("Loaded Subtitles") : name;
    }
    case SubtitleSources::Origin::Embedded:
      break;
  }
  // A track Name is the only field an author writes for a human to read
  // ("English (SDH)", "Forced Narrative"), so it wins outright when present.
  const QString trimmed = title.trimmed();
  const QString languageName = subtitleLanguageName(language);
  if (!trimmed.isEmpty()) {
    if (!languageName.isEmpty() && !trimmed.contains(languageName, Qt::CaseInsensitive))
      return trimmed + QStringLiteral(" (") + languageName + QLatin1Char(')');
    return trimmed;
  }
  if (!languageName.isEmpty())
    return languageName;
  return QStringLiteral("Track %1").arg(ordinal);
}

} // namespace

PlayerController::PlayerController(QObject *parent)
    : QObject(parent), mpv_(this, static_cast<MpvEngineHost &>(*this)) {
#if defined(WAM_HAS_MACOS_NATIVE_PLAYBACK)
  native_ = std::make_unique<NativePlaybackOwner>(
      *this, static_cast<NativeEngineHost &>(*this));
#endif
  connect(this, &PlayerController::seekRequested, this, [this] { ++transport_revision_; });
  work_timer_ = new QTimer(this);
  work_timer_->setInterval(100);
  work_timer_->setTimerType(Qt::CoarseTimer);
  connect(work_timer_, &QTimer::timeout, this,
          &PlayerController::pollBackgroundWork);

  // One reused single-shot timer for the whole scroll-gesture lifetime, for
  // the same reason as MpvEngine's scrub timeout: a momentum tail can restart
  // it a hundred times a second.
  scroll_settle_timer_ = new QTimer(this);
  scroll_settle_timer_->setSingleShot(true);
  scroll_settle_timer_->setTimerType(Qt::PreciseTimer);
  connect(scroll_settle_timer_, &QTimer::timeout, this,
          &PlayerController::settleScrollGesture);

  // The subtitle lane. Parented to this controller, so it is per window like
  // everything else the user can change, and destroyed with it (its destructor
  // cancels and joins any load in flight before anything it captures dies).
  subtitles_ = std::make_unique<SubtitleSources>(this);
  caption_feed_ = std::make_shared<media::captions::LiveCaptionFeed>();
  subtitles_->setLiveCaptionFeed(caption_feed_);
  connect(subtitles_.get(), &SubtitleSources::cuesChanged, this,
          [this] { updateSubtitleForPosition(); });
  connect(subtitles_.get(), &SubtitleSources::loadFailed, this,
          [this](const QString &reason) {
            if (!replaced_subtitle_)
              return setLastNotice(reason);
            // The file just attached is no subtitle file after all: the
            // choice it replaced comes back.
            selectSubtitleTrack(*replaced_subtitle_);
            showError(reason);
          });
  connect(subtitles_.get(), &SubtitleSources::loadNotice, this,
          &PlayerController::setLastNotice);
  // One connection instead of a call at each of the eight sites that move the
  // playhead: every route, every seek and every rate publishes through
  // positionChanged, so this cannot be forgotten by a later change. It costs
  // two comparisons per position update and emits only when the line changes,
  // so it never dirties the scene graph between cue boundaries.
  connect(this, &PlayerController::positionChanged, this, [this] {
    playhead_->store(position_ - subtitle_delay_, std::memory_order_relaxed);
    updateSubtitleForPosition();
  });
  chapters_ = std::make_unique<ChapterList>(this);
  connect(chapters_.get(), &ChapterList::changed, this, [this] {
    emit chaptersChanged();
    updateCurrentChapter();
  });
  connect(this, &PlayerController::positionChanged, this, [this] {
    updateCurrentChapter();
    checkAbLoop();
  });
  audio_list_ = std::make_unique<AudioTrackList>(this);
  connect(audio_list_.get(), &AudioTrackList::changed, this,
          [this] { refreshAudioTracks(); });
  for (const auto signal : {&PlayerController::activeAudioTrackChanged,
                            &PlayerController::activeSubtitleTrackChanged,
                            &PlayerController::subtitleDelayChanged,
                            &PlayerController::abLoopChanged,
                            &PlayerController::volumeChanged,
                            &PlayerController::rateChanged,
                            &PlayerController::videoTransformChanged})
    connect(this, signal, this, [this] { noteFileMemoryChange(); });
  // Another track may speak another language, and a late list may know which.
  connect(this, &PlayerController::activeAudioTrackChanged, this,
          &PlayerController::captionLanguageChanged);
  connect(this, &PlayerController::audioTracksChanged, this,
          &PlayerController::captionLanguageChanged);
  for (const auto signal : {&PlayerController::activeSubtitleTrackChanged,
                            &PlayerController::subtitleTracksChanged,
                            &PlayerController::captioningChanged})
    connect(this, signal, this, &PlayerController::translationObstacleChanged);
  for (const auto signal : {&PlayerController::exportFormatChanged,
                            &PlayerController::exportStreamCopiesChanged,
                            &PlayerController::cropChanged,
                            &PlayerController::videoDisplaySizeChanged})
    connect(this, signal, this, &PlayerController::exportObstacleChanged);
}

PlayerController::~PlayerController() {
  clearTrackSwitchPicture();
  if (scroll_settle_timer_)
    scroll_settle_timer_->stop();
  if (work_timer_)
    work_timer_->stop();
  export_job_.cancel();
  export_job_.wait();
  if (export_)
    ::wam::removeExportStagingFile(export_->staging);
  caption_service_->cancel();
  // Closing a window must not wait for Swift teardown or a subprocess. Qt
  // drains its pool before process exit, so Windows cannot terminate the
  // cleanup thread inside winpthreads while DLLs still need its TLS lock.
  if (QCoreApplication::instance() && !QCoreApplication::closingDown()) {
    QThreadPool::globalInstance()->start(
        [service = std::move(caption_service_)] { service->wait(); });
  }
  native_.reset();
  mpv_.detachOwner();
}

bool PlayerController::available() const {
  // Native playback remains available even when the optional compatibility
  // engine is dormant or a bundle-local fallback failed to initialize.
  if (native_)
    return true;
  return mpv_.core && !mpv_.core->failed();
}

bool PlayerController::engineReady() const { return mpv_.ready(); }

bool PlayerController::initializePlaybackEngine() {
  if (engineReady()) {
    applyMpvPlaybackSettings();
    return true;
  }
  if (const QString failure = mpv_.provisionRuntime(); !failure.isEmpty()) {
    setLastError(failure);
    return false;
  }
  const bool was_available = available();
  if (!mpv_.initialize()) {
    requested_source_.clear();
    mpv_.startNewLineage();
    setLastError(mpv_.core->initializationError());
    if (was_available != available())
      emit availableChanged();
    return false;
  }

  // Restore cached UI settings synchronously before observing properties.
  // This prevents mpv's defaults from briefly overwriting the saved state on
  // the first file open.
  applyMpvPlaybackSettings();
  static_cast<void>(mpv_.setPlaybackProperty("audio-device", mpv_audio_device_.toUtf8().constData()));
  // Text comes through sub-text for WAM's overlay until a bitmap is selected.
  int engine_subtitles_hidden = 0;
  mpv_.setCoreProperty("sub-visibility", MPV_FORMAT_FLAG, &engine_subtitles_hidden);
  mpv_.observeProperties();
  return true;
}

void PlayerController::applyMpvPlaybackSettings() {
  double engine_volume = volume_ * 100.0;
  double engine_rate = rate_;
  int engine_muted = muted_ ? 1 : 0;
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->muted)
    engine_muted = 1;
  int engine_preserve_pitch = preserve_pitch_ ? 1 : 0;
  mpv_.setCoreProperty("volume", MPV_FORMAT_DOUBLE, &engine_volume);
  mpv_.setCoreProperty("speed", MPV_FORMAT_DOUBLE, &engine_rate);
  mpv_.setCoreProperty("mute", MPV_FORMAT_FLAG, &engine_muted);
  mpv_.setCoreProperty("audio-pitch-correction", MPV_FORMAT_FLAG, &engine_preserve_pitch);
}

void PlayerController::setSource(const QUrl &source) {
  if (source.isEmpty()) {
    stop();
    return;
  }
  open(source);
}

bool PlayerController::open(const QUrl &source) {
  if (source.isEmpty())
    return false;
  if (!isOpenableMediaUrl(source)) {
    showError(QStringLiteral(
        "WAM can only open files and addresses that start with http://, "
        "https:// or rtsp://."));
    return false;
  }
  pending_dropped_subtitles_.clear();
  // A live scroll sweep belongs to the media being replaced; its settle must
  // not seek the next file to the old target.
  cancelScrollGesture();
  ++transport_revision_;
  play_intent_ = true;
  if (native_) {
    // Burn pointer/preview completion ownership before the owner drains any
    // observations from the retiring source. A late exact presentation from
    // that source must not become visible during the replacement transaction.
    invalidateNativeSeekIntents();
    // Preparing/retiring a previous file can temporarily pause the engine.
    // A user open always carries fresh autoplay intent.
    const auto preferred_audio = beginMemoryRestore(source);
    const bool accepted = native_->open(source, 0.0, false, preferred_audio);
    if (accepted) {
      requested_paused_ = false;
      setLastError({});
      setLastNotice({});
      const bool switching = audioTrackSwitching();
      setMediaPhase(MediaOpening{source});
      if (switching) {
        clearTrackSwitchPicture();
        emit activeAudioTrackChanged();
      }
      updateSource(source);
      restoreRememberedTransform(); // updateSource passes over the open file.
      updateMediaTitle(source.fileName());
    }
    return accepted;
  }

  const QString argument = sourceArgument(source);
  if (argument.isEmpty() || !initializePlaybackEngine())
    return false;

  // A render context is generation-bound: Qt can tear it down while libmpv's
  // asynchronous loadfile command is queued. Keep the newest intent until a
  // command reply confirms that the same renderer generation is still live.
  static_cast<void>(beginMemoryRestore(source));
  if (source == source_)
    restoreRememberedTransform();
  beginMediaTransaction(source);
  reattachSubtitlesToMpv();
  mpv_.finishScrubGesture(true);
  updateEof(false);
  resetTimeline();
  return mpv_.beginOpen(source);
}

void PlayerController::prepareRoutedOpenIntent(const QUrl &source) {
  beginMediaTransaction(source);
  mpv_.finishScrubGesture(true);
  updateEof(false);
  if (!audioTrackSwitching() || source != source_)
    resetTimeline();
  mpv_.startNewLineage();
}

void PlayerController::beginMediaTransaction(const QUrl &source) {
  invalidateNativeSeekIntents();
  ++request_serial_;
  if (request_serial_ == 0)
    ++request_serial_;
  requested_source_ = source;
}

// mpv drops the subtitle files it was given with the last file, also when it
// loads that file again: they are attached anew, as when it takes over.
void PlayerController::reattachSubtitlesToMpv() {
  if (subtitle_list_built_)
    subtitle_list_built_->native = true;
}

bool PlayerController::nativeRouteAdmissionAllowed() const noexcept {
  // The native engine serves the advertised pitch-preserved window. A rate
  // outside it routes to the compatibility engine, which has no such bound.
  return ::wam::media::native_playback::routeForRate(rate_) ==
             ::wam::media::native_playback::RateRoute::NativeVersion1 &&
         video_item_;
}

bool PlayerController::beginRoutedFallbackOpen(
    const QUrl &source, std::uint64_t attempt, std::uint64_t serial,
    std::uint64_t source_key, bool paused, PlaybackSourceClass source_class) {
  if (!engineReady() || source.isEmpty() || attempt == 0 || serial == 0 ||
      source_key == 0) {
    setLastError(QStringLiteral(
        "Could not start playback. Please try again."));
    return false;
  }

  if (!mpv_.setPausedNow(paused)) {
    setLastError(QStringLiteral(
        "Could not start playback. Please try again."));
    return false;
  }

  MpvEngine::RoutedFallbackOpen routed{attempt, serial, source_key, source_class};
  // A loaded source can lose its native output between ordinary progress
  // ticks. A new open is still Loading and has no position to carry over.
  if (source == source_ && !loading())
    routed.initial_position = position_;
  int playing = -1;
  const auto *opening = std::get_if<MediaOpening>(&media_phase_);
  if (opening && opening->audio_switch && source == source_) {
    routed.initial_position = opening->audio_switch->position;
    playing = opening->audio_switch->index;
  } else if (source == source_ && !initial_audio_choice_) {
    playing = active_audio_track_;
  }
  handed_over_audio_.reset();
  if (const auto at = static_cast<std::size_t>(playing); at < audio_tracks_.size()) {
    handed_over_audio_ = {playing, audio_tracks_[at].stream};
    routed.audio_handed_over = true;
    routed.program = audio_tracks_[at].program;
  }
  reattachSubtitlesToMpv();
  mpv_.beginRoutedOpen(source, routed);

  // Keep router action execution non-reentrant. A pre-existing Ready render
  // ticket can submit the load on this queued GUI turn; otherwise the normal
  // render-ready notification owns submission.
  QPointer<PlayerController> self(this);
  QMetaObject::invokeMethod(
      this,
      [self] {
        if (self)
          self->mpv_.continuePendingOpen();
      },
      Qt::QueuedConnection);
  return true;
}

bool PlayerController::resetRoutedFallbackCoreAfterRelease(
    const std::shared_ptr<PlayerCore> &expected_core) {
  if (!mpv_.replaceAfterRenderRelease(expected_core))
    return false;
  requestVideoUpdate();
  return true;
}

void PlayerController::play() {
  ++transport_revision_;
  play_intent_ = true;
  if (native_) {
    if (nativeRouteActive()) {
      if (std::holds_alternative<NativeScrubbing>(native_gesture_)) {
        // A native seek converges while physically paused. Keep play/pause
        // as logical post-seek intent; the owner applies the latest value
        // only after exact CommitReady proof.
        setNativeScrubPauseIntent(false);
        updatePause(false);
        return;
      }
      if (std::holds_alternative<NativeCommitting>(native_gesture_)) {
        setNativeScrubPauseIntent(false);
        updatePause(false);
      } else if (const auto *opening = std::get_if<MediaOpening>(&media_phase_);
                 opening && opening->audio_switch && atEndForReplay(0.0)) {
        // Opened again (another track or device) where it had ended: the
        // session on its way would play the last picture and end.
        const AudioSwitch wanted = *opening->audio_switch;
        requested_paused_ = false;
        updatePosition(replayPosition());
        if (reopenNative(wanted.index, wanted.nativeId))
          return;
      }
    }
    const auto disposition = native_->setPaused(false);
    if (disposition == NativeEngine::PauseDisposition::NativeHandled ||
        disposition == NativeEngine::PauseDisposition::NotOwned) {
      requested_paused_ = false;
      if (disposition == NativeEngine::PauseDisposition::NativeHandled &&
          atEndForReplay(nativePictureLeft()) && nativeCommit() == nullptr) {
        // Native Ended retains its graph. Replay is one ordinary exact seek;
        // CommitReady then restores the retained playing intent.
        updatePause(false);
        seekTo(replayPosition());
      }
      return;
    }
  }
  requested_paused_ = false; // mpv reports it at once; until mpv runs, this stands.
  if (engineReady())
    mpv_.play();
}

void PlayerController::pause() {
  ++transport_revision_;
  play_intent_ = false;
  if (native_) {
    if (nativeRouteActive()) {
      if (std::holds_alternative<NativeScrubbing>(native_gesture_)) {
        setNativeScrubPauseIntent(true);
        updatePause(true);
        return;
      }
      if (std::holds_alternative<NativeCommitting>(native_gesture_)) {
        setNativeScrubPauseIntent(true);
        updatePause(true);
      }
    }
    const auto disposition = native_->setPaused(true);
    if (disposition == NativeEngine::PauseDisposition::NativeHandled ||
        disposition == NativeEngine::PauseDisposition::NotOwned) {
      requested_paused_ = true;
      return;
    }
  }
  requested_paused_ = true;
  if (engineReady())
    mpv_.pause();
}

bool PlayerController::atEndForReplay(double frame_duration) const noexcept {
  // A native seek to the end stops where the picture does. Paused there, a
  // short rest of the sound is not something left to play: ordinary files have
  // up to about 0.1 s of it.
  const double limit = nativeSeekLimit();
  constexpr double kShortRest = 0.25;
  const double end = paused_ && duration_ - limit <= kShortRest ? limit : duration_;
  // Nor is the last picture, unless it stays for longer than that: the last of
  // a slideshow, or the only one under a song.
  return eof_reached_ ||
         (duration_ > 0.0 && position_ >= end - std::clamp(frame_duration, 0.05, kShortRest));
}

double PlayerController::replayPosition() const noexcept {
  return loopWrapsAtEnd() ? ab_loop_.a : 0.0;
}

void PlayerController::togglePlayPause() {
  // Turns round what was last asked for: what the engine last confirmed lags
  // by a worker round trip. At rest at the end nothing is asked for, whatever
  // the last request was, and play starts over.
  const bool at_rest = (idle_ || eof_reached_) && !loading() && !nativeSeekInFlight();
  at_rest || nativeIntendedPaused() ? play() : pause();
}

void PlayerController::stop() {
  ++transport_revision_;
  cancelScrollGesture();
  mpv_.invalidateScrubGesture();
  invalidateNativeSeekIntents();
  requested_paused_.reset();
  if (native_) {
    static_cast<void>(native_->stop());
    return;
  }
  finishStopUi(true);
}

void PlayerController::finishStopUi(bool stop_compatibility_engine) {
  if (loading())
    setMediaPhase(MediaLoaded{});
  beginMediaTransaction({});
  mpv_.startNewLineage();
  if (stop_compatibility_engine && engineReady())
    mpv_.sendCommand({QByteArrayLiteral("stop")});
  updatePause(true);
  updateIdle(true);
  updateEof(false);
  updateSource({});
  updateMediaTitle({});
  resetTimeline();
  requestVideoUpdate();
}

std::optional<std::uint64_t> PlayerController::reserveNativeSeekIdentity(
    std::uint64_t &high_water) noexcept {
  if (high_water == std::numeric_limits<std::uint64_t>::max())
    return std::nullopt;
  ++high_water;
  // Zero is never a live protocol identity. Because the counter never wraps,
  // this is defensive rather than a second allocation attempt.
  if (high_water == 0)
    return std::nullopt;
  return high_water;
}

double PlayerController::boundedSeekTarget(double seconds) const noexcept {
  const double maximum = duration_ > 0.0 ? duration_ : seconds;
  return std::clamp(seconds, 0.0, std::max(0.0, maximum));
}

double PlayerController::exactNativeSeekTarget(double seconds) const noexcept {
  // Both native preflights -- NativeMediaSession::preflightCommitTarget and
  // preflightPreviewTarget -- require media::exactNonnegativeMediaTime, which
  // admits a double only when it is k / 2^n with n <= 30, and additionally
  // require the target to be strictly less than the duration. A pointer drag
  // produces neither: an interpolated timeline position is essentially never
  // dyadic, and the right end of the track is exactly the duration. Both
  // refusals surface as "Native seeking cannot represent this exact target"
  // with no seek at all.
  //
  // Floor every native target onto a 1/64 s binary grid (15.6 ms, below one
  // frame at 60 fps, so the handle and the picture stay visually identical),
  // and hold the target strictly below the duration so a drag to the end of
  // the timeline commits instead of being refused.
  //
  // This is the ONLY place a seek target is snapped to that grid. Every native
  // entry point -- pointer drag, timeline click, keyboard, auto-resume, the
  // scripted-seek seam -- reaches it through seekTo/previewSeekTo/endScrub or
  // through the intent factories, so a caller that pre-floors is restating
  // this rule rather than adding one, and would drift from it.
  //
  // The guard is exactly one grid step, which is the whole of what the
  // preflight's strict inequality needs. End of stream overtaking a commit
  // that lands in the last frame is NativeMediaSession's concern (its commit
  // handshake state), not seek arithmetic, so no wider guard is needed.
  constexpr double kSeekGrid = 64.0;
  const double bounded = boundedSeekTarget(seconds);
  if (!std::isfinite(bounded) || bounded <= 0.0)
    return 0.0;
  double target = std::floor(bounded * kSeekGrid) / kSeekGrid;
  // Strictly inside the limit, on the grid: the largest admissible target is
  // the last grid point below nativeSeekLimit(), never the limit itself.
  const double limit = nativeSeekLimit();
  if (limit > 0.0 && target >= limit)
    target = gridPointBelow(limit, kSeekGrid);
  if (!(target > 0.0))
    return 0.0;
  return target;
}

double PlayerController::nativeSeekLimit() const noexcept {
  // The duration is the right bound only while every selected lane reaches
  // it. A container may let audio outlive the last picture, and a target in
  // that tail has no frame to draw: the session admits targets strictly below
  // its presentable ceiling (NativeMediaSession::seekCeilingSeconds, the
  // selected video track's end), so the snap holds them there too -- a drag to
  // the end of the timeline lands on the last frame instead of being refused.
  // The two bounds are the same rule stated in two places by necessity: the
  // session's is the admission gate, this is the snap that satisfies it.
  if (native_seek_ceiling_ > 0.0 &&
      (duration_ <= 0.0 || native_seek_ceiling_ < duration_))
    return native_seek_ceiling_;
  return duration_;
}

void PlayerController::updateNativeSeekCeiling(double seconds) {
  native_seek_ceiling_ = std::isfinite(seconds) ? std::max(0.0, seconds) : 0.0;
}

double PlayerController::frameStepSeekTarget(double seconds,
                                             bool round_up) const noexcept {
  // 2^-12 s = 244 us. Dyadic, so media::exactNonnegativeMediaTime reduces it
  // to k/4096 and the commit preflight admits it exactly as it admits the
  // scrubber's k/64; the only thing that changes is the rung. The rounded
  // result sits strictly inside the neighbouring frame's half-open
  // presentation interval whenever that frame lasts longer than one grid
  // step, i.e. for anything below 4096 fps.
  constexpr double kFrameStepGrid = 4096.0;
  const double bounded = boundedSeekTarget(seconds);
  if (!std::isfinite(bounded) || bounded <= 0.0)
    return 0.0;
  // Forward: the smallest grid point at or after the target, which is the
  // next frame's own start when that start is representable and a hair into
  // its interval otherwise. Equality is correct here -- the interval is
  // half-open at the start, so landing exactly on it selects that frame.
  //
  // Backward: the largest grid point STRICTLY BELOW the target. Plain
  // flooring is wrong, and wrong in a way that is easy to miss: whenever a
  // frame's PTS is itself dyadic, floor returns that same instant, accurate
  // seek lands on the frame the user is already looking at, and the step
  // silently does nothing. At 30 fps that is every fifteenth frame (15/30 =
  // 0.5); at 120 fps every fifteenth too. `(ceil(x) - 1)` is the uniform
  // answer: for an integral x it steps one grid point back, and for a
  // non-integral x it is exactly floor(x).
  double target = round_up
                      ? std::ceil(bounded * kFrameStepGrid) / kFrameStepGrid
                      : gridPointBelow(bounded, kFrameStepGrid);
  // Same strictly-inside-the-limit rule exactNativeSeekTarget applies, on
  // this grid: the last admissible target is the last grid point below
  // nativeSeekLimit(), never the limit itself.
  const double limit = nativeSeekLimit();
  if (limit > 0.0 && target >= limit)
    target = gridPointBelow(limit, kFrameStepGrid);
  if (!(target > 0.0))
    return 0.0;
  return target;
}

bool PlayerController::beginNativeScrubIntent() {
  if (std::holds_alternative<NativeScrubbing>(native_gesture_))
    return true;
  const auto gesture = reserveNativeSeekIdentity(next_native_seek_gesture_id_);
  if (!gesture)
    return false;
  const NativeScrubIntent scrub{*gesture, position_, position_, 0, {}, true};
  if (auto *committing = std::get_if<NativeCommitting>(&native_gesture_)) {
    const NativeSeekIntent converging = committing->commit;
    native_gesture_ =
        NativeScrubbing{scrub, converging, converging.intended_paused};
  } else {
    native_gesture_ = NativeScrubbing{scrub, std::nullopt, requestedPaused()};
  }
  return true;
}

PlayerController::NativeScrubIntent *PlayerController::nativeScrub() noexcept {
  auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_);
  return scrubbing != nullptr ? &scrubbing->scrub : nullptr;
}

const PlayerController::NativeSeekIntent *
PlayerController::nativeCommit() const noexcept {
  if (const auto *committing = std::get_if<NativeCommitting>(&native_gesture_))
    return &committing->commit;
  if (const auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_))
    return scrubbing->converging ? &*scrubbing->converging : nullptr;
  return nullptr;
}

bool PlayerController::nativeIntendedPaused() const noexcept {
  if (const auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_))
    return scrubbing->intended_paused;
  if (const auto *committing = std::get_if<NativeCommitting>(&native_gesture_))
    return committing->commit.intended_paused;
  return requestedPaused();
}

bool PlayerController::requestedPaused() const noexcept {
  return requested_paused_.value_or(paused_);
}

void PlayerController::adoptNativeCommit(const NativeSeekIntent &intent) {
  if (auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_)) {
    scrubbing->converging = intent;
    return;
  }
  native_gesture_ = NativeCommitting{intent};
}

bool PlayerController::retireNativeCommit(std::uint64_t gesture,
                                          std::uint64_t request,
                                          const double *target) noexcept {
  const NativeSeekIntent *commit = nativeCommit();
  if (commit == nullptr || commit->gesture != gesture ||
      commit->request != request ||
      (target != nullptr && commit->target != *target)) {
    return false;
  }
  if (auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_))
    scrubbing->converging.reset();
  else
    native_gesture_ = NativeGestureIdle{};
  return true;
}

bool PlayerController::ownsNativePreview(std::uint64_t gesture,
                                         std::uint64_t request) noexcept {
  const NativeScrubIntent *scrub = nativeScrub();
  return scrub != nullptr && request != 0 && scrub->gesture == gesture &&
         scrub->in_flight_preview == request;
}

std::optional<PlayerController::NativePreviewIntent>
PlayerController::makeNativePreviewIntent(double seconds) {
  const NativeScrubIntent *scrub = nativeScrub();
  if (scrub == nullptr || !std::isfinite(seconds))
    return std::nullopt;
  const std::uint64_t gesture = scrub->gesture;
  const auto request = reserveNativeSeekIdentity(next_native_seek_request_id_);
  if (!request)
    return std::nullopt;
  return NativePreviewIntent{gesture, *request,
                             exactNativeSeekTarget(seconds)};
}

std::optional<PlayerController::NativePreviewIntent>
PlayerController::makeObservedNativePreviewIntent(
    double seconds, void *context, NativePreviewDemandObserver observer) {
  std::optional<NativePreviewIntent> intent = makeNativePreviewIntent(seconds);
  if (intent && observer != nullptr)
    observer(context, *intent);
  return intent;
}

void PlayerController::dispatchNativePreviewIntent(
    const NativePreviewIntent &intent, void *context,
    NativePreviewSubmitter submitter) {
  NativeScrubIntent *scrub = nativeScrub();
  if (scrub == nullptr || scrub->gesture != intent.gesture ||
      intent.request == 0 || !std::isfinite(intent.target)) {
    return;
  }

  // Stage both the visible desire and, when idle, its in-flight ownership
  // before publishing the optimistic target. positionChanged handlers may
  // synchronously request another preview; that movement must coalesce behind
  // this exact request instead of recursively issuing another media command.
  scrub->latest_preview_request = intent.request;
  scrub->target = intent.target;
  const bool ownsDispatch = !scrub->in_flight_preview;
  if (ownsDispatch)
    scrub->in_flight_preview = intent.request;
  updatePosition(intent.target);

  // Publishing the optimistic handle is a synchronous Qt boundary. A signal
  // handler may Stop, Commit, or replace the entire gesture before returning;
  // never submit media work for an identity that no longer owns the slot.
  if (!ownsNativePreview(intent.gesture, intent.request) || !ownsDispatch)
    return;

  if (submitter == nullptr) {
    nativeScrub()->in_flight_preview.reset();
    return;
  }

  const NativePreviewSubmission submission = submitter(context, intent);
  // The owner may synchronously drain a terminal observation while accepting
  // this command. Such a completion has already released or replaced the
  // slot; never recreate its ownership after returning from client code.
  if (!ownsNativePreview(intent.gesture, intent.request))
    return;

  switch (submission) {
  case NativePreviewSubmission::Accepted:
  case NativePreviewSubmission::Replaced:
    return;
  case NativePreviewSubmission::Stale:
  case NativePreviewSubmission::Rejected:
    break;
  }

  // Refusal is intentionally non-modal. Release the work slot but retain the
  // newest request as a freshness barrier. If client reentrancy staged a newer
  // desire while this request was being submitted, give that exact latest
  // target one immediate opportunity instead of leaving it stranded.
  releaseNativePreviewSlot(intent.request, context, submitter);
}

void PlayerController::releaseNativePreviewSlot(
    std::uint64_t request, void *context, NativePreviewSubmitter submitter) {
  NativeScrubIntent &scrub = *nativeScrub();
  scrub.in_flight_preview.reset();
  if (scrub.latest_preview_request == request)
    return;
  const NativePreviewIntent latest{scrub.gesture, scrub.latest_preview_request,
                                   scrub.target};
  dispatchNativePreviewIntent(latest, context, submitter);
}

std::optional<PlayerController::NativeSeekIntent>
PlayerController::finishNativeScrubIntent(double seconds) {
  auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_);
  if (scrubbing == nullptr)
    return std::nullopt;
  const NativeScrubIntent scrub = scrubbing->scrub;
  const bool intended_paused = scrubbing->intended_paused;
  invalidateNativeScrubIntent();
  if (!std::isfinite(seconds))
    return std::nullopt;
  const auto request = reserveNativeSeekIdentity(next_native_seek_request_id_);
  if (!request)
    return std::nullopt;
  return NativeSeekIntent{scrub.gesture, *request,
                          exactNativeSeekTarget(seconds), scrub.origin,
                          intended_paused};
}

std::optional<PlayerController::NativeSeekIntent>
PlayerController::makeNativeSeekIntent(double seconds) {
  if (!std::isfinite(seconds))
    return std::nullopt;
  const auto gesture = reserveNativeSeekIdentity(next_native_seek_gesture_id_);
  if (!gesture)
    return std::nullopt;
  const auto request = reserveNativeSeekIdentity(next_native_seek_request_id_);
  if (!request)
    return std::nullopt;
  return NativeSeekIntent{*gesture, *request, exactNativeSeekTarget(seconds),
                          position_, nativeIntendedPaused()};
}

std::optional<PlayerController::NativeSeekIntent>
PlayerController::makeNativeExactSeekIntent(double exact_target) {
  if (!std::isfinite(exact_target) || exact_target < 0.0)
    return std::nullopt;
  const auto gesture = reserveNativeSeekIdentity(next_native_seek_gesture_id_);
  if (!gesture)
    return std::nullopt;
  const auto request = reserveNativeSeekIdentity(next_native_seek_request_id_);
  if (!request)
    return std::nullopt;
  // A frame step always lands paused: that is the whole point of the gesture,
  // and it keeps the intent from restoring a running transport underneath the
  // frame the user just asked to look at. It is a pause request like any
  // other, so a later command must not restore a play the step overrode.
  requested_paused_ = true;
  return NativeSeekIntent{*gesture, *request, exact_target, position_, true};
}

PlayerController::NativeSeekDispatch
PlayerController::dispatchNativeSeekIntent(const NativeSeekIntent &intent,
                                           void *context,
                                           NativeSeekSubmitter submitter) {
  if (submitter == nullptr) {
    updatePosition(intent.rollback_position);
    return NativeSeekDispatch::Consumed;
  }
  NativeSeekSubmissionState submission_state{
      intent.gesture, intent.request, intent.target, NativeSeekTerminal::None,
      native_seek_submission_};
  native_seek_submission_ = &submission_state;
  latest_native_seek_submission_request_ = intent.request;
  const NativeSeekSubmission submission = submitter(context, intent);
  native_seek_submission_ = submission_state.previous;
  const bool superseded =
      latest_native_seek_submission_request_ != intent.request;
  // A synchronous observation drain can reenter seek submission. Once a
  // newer request exists, the older call may neither publish/roll back its
  // target nor fall through to compatibility playback.
  if (superseded)
    return NativeSeekDispatch::Consumed;
  switch (submission) {
  case NativeSeekSubmission::Accepted:
    if (submission_state.terminal == NativeSeekTerminal::None) {
      adoptNativeCommit(intent);
      updatePosition(intent.target);
    } else if (submission_state.terminal == NativeSeekTerminal::Ready) {
      updatePosition(intent.target);
      updateEof(false);
      updateIdle(false);
    } else {
      updatePosition(intent.rollback_position);
    }
    return NativeSeekDispatch::Consumed;
  case NativeSeekSubmission::Rejected:
    updatePosition(intent.rollback_position);
    return NativeSeekDispatch::Consumed;
  case NativeSeekSubmission::Compatibility:
    return NativeSeekDispatch::Compatibility;
  }
  updatePosition(intent.rollback_position);
  return NativeSeekDispatch::Consumed;
}

PlayerController::NativePreviewSubmission
PlayerController::submitNativePreviewFrame(
    void *context, const NativePreviewIntent &intent) noexcept {
  auto &owner = *static_cast<NativeEngine *>(context);
  switch (owner.previewFrame(intent.target, intent.gesture, intent.request)) {
  case NativeEngine::PreviewDisposition::Accepted:
    return NativePreviewSubmission::Accepted;
  case NativeEngine::PreviewDisposition::Replaced:
    return NativePreviewSubmission::Replaced;
  case NativeEngine::PreviewDisposition::Stale:
    return NativePreviewSubmission::Stale;
  case NativeEngine::PreviewDisposition::NotOwned:
  case NativeEngine::PreviewDisposition::Rejected:
    return NativePreviewSubmission::Rejected;
  }
  return NativePreviewSubmission::Rejected;
}

void PlayerController::dispatchNativePreviewIntent(
    const NativePreviewIntent &intent) {
  dispatchNativePreviewIntent(intent, native_.get(),
                              &submitNativePreviewFrame);
}

void PlayerController::nativePreviewPresented(
    const ::wam::media::native_playback::PreviewPresented &presented) {
  static_cast<void>(completeNativePreviewPresented(
      presented.gesture.value, presented.request.value,
      presented.actualPresentationTimeSeconds, native_.get(),
      &submitNativePreviewFrame));
}

void PlayerController::nativePreviewFailed(
    const ::wam::media::native_playback::PreviewFailed &failed) {
  static_cast<void>(completeNativePreviewFailed(
      failed.gesture.value, failed.request.value, native_.get(),
      &submitNativePreviewFrame));
}

PlayerController::NativeSeekSubmission
PlayerController::submitNativeCommit(void *context,
                                     const NativeSeekIntent &request) noexcept {
  auto &owner = *static_cast<NativeEngine *>(context);
  switch (owner.commitSeek(request.target, request.gesture, request.request,
                           request.intended_paused)) {
  case NativeEngine::SeekDisposition::NativeHandled:
    return NativeSeekSubmission::Accepted;
  case NativeEngine::SeekDisposition::NativeRejected:
    return NativeSeekSubmission::Rejected;
  case NativeEngine::SeekDisposition::NotOwned:
  case NativeEngine::SeekDisposition::FallbackHandled:
    return NativeSeekSubmission::Compatibility;
  }
  return NativeSeekSubmission::Rejected;
}

PlayerController::NativeSeekDispatch
PlayerController::dispatchNativeSeekIntent(const NativeSeekIntent &intent) {
  return dispatchNativeSeekIntent(intent, native_.get(), &submitNativeCommit);
}

void PlayerController::nativeCommitReady(
    const ::wam::media::native_playback::CommitReady &ready) {
  if (!acceptNativeCommitReady(ready.gesture.value, ready.request.value,
                               ready.targetSeconds)) {
    return;
  }
  std::optional<PendingFrameStep> step;
  if (pending_frame_step_ &&
      pending_frame_step_->gesture == ready.gesture.value &&
      pending_frame_step_->request == ready.request.value) {
    step.swap(pending_frame_step_);
  }
  // Every commit lands paused on a proved covering frame, so its embedded
  // draw proof is the authoritative frame geometry for the picture now on
  // screen -- and the one that chains one frame step to the next.
  if (!ready.videoDraw.videoLaneAbsent) {
    publishNativeFrameGeometry(ready.videoDraw.frameStartSeconds,
                               ready.videoDraw.frameDurationSeconds);
  } else {
    publishNativeFrameGeometry(0.0, 0.0);
  }
  updateEof(false);
  updateIdle(false);
  // A settling commit for a frame step has landed and proved the covering
  // frame; spend the remembered direction now. Deferred, not immediate: this
  // runs inside the owner's observation drain, and dispatching the next
  // commit from underneath it would re-enter the session command path
  // mid-drain. Zero-delay queued is the same idiom the rest of this class
  // uses for exactly that reason.
  if (step && std::holds_alternative<NativeFrame>(native_frame_)) {
    const int direction = step->direction;
    QTimer::singleShot(0, this, [this, direction] { stepFrame(direction); });
  }
}

bool PlayerController::completeNativePreviewPresented(
    std::uint64_t gesture, std::uint64_t request,
    double actual_presentation_time, void *context,
    NativePreviewSubmitter submitter) {
  if (!ownsNativePreview(gesture, request) ||
      !std::isfinite(actual_presentation_time)) {
    return false;
  }
  // The frame really reached the screen and therefore completes the admitted
  // work. When a newer pointer target owns the handle, do not visually regress
  // it to this older PTS; the release spends the newly free slot on the
  // single latest desired request instead.
  if (nativeScrub()->latest_preview_request == request)
    updatePosition(boundedSeekTarget(actual_presentation_time));
  releaseNativePreviewSlot(request, context, submitter);
  return true;
}

bool PlayerController::completeNativePreviewFailed(
    std::uint64_t gesture, std::uint64_t request, void *context,
    NativePreviewSubmitter submitter) {
  if (!ownsNativePreview(gesture, request))
    return false;
  // Failure retires only the exact admitted work. The newest pointer target
  // still owns the visible handle and gets the newly free slot once; no stale
  // PTS or rollback is published at this boundary.
  releaseNativePreviewSlot(request, context, submitter);
  return true;
}

bool PlayerController::acceptNativeCommitReady(std::uint64_t gesture,
                                               std::uint64_t request,
                                               double target) {
  for (NativeSeekSubmissionState *submission = native_seek_submission_;
       submission != nullptr; submission = submission->previous) {
    if (submission->gesture == gesture && submission->request == request &&
        submission->target == target) {
      submission->terminal = NativeSeekTerminal::Ready;
      return true;
    }
  }
  return retireNativeCommit(gesture, request, &target);
}

void PlayerController::nativeCommitFailed(std::uint64_t gesture,
                                          std::uint64_t request) noexcept {
  if (pending_frame_step_ && pending_frame_step_->gesture == gesture &&
      pending_frame_step_->request == request) {
    pending_frame_step_.reset();
  }
  for (NativeSeekSubmissionState *submission = native_seek_submission_;
       submission != nullptr; submission = submission->previous) {
    if (submission->gesture == gesture && submission->request == request) {
      submission->terminal = NativeSeekTerminal::Failed;
      return;
    }
  }
  static_cast<void>(retireNativeCommit(gesture, request, nullptr));
}

void PlayerController::setNativeScrubPauseIntent(bool paused) {
  if (auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_))
    scrubbing->intended_paused = paused;
  else if (auto *committing = std::get_if<NativeCommitting>(&native_gesture_))
    committing->commit.intended_paused = paused;
}

void PlayerController::invalidateNativeScrubIntent() noexcept {
  auto *scrubbing = std::get_if<NativeScrubbing>(&native_gesture_);
  if (scrubbing == nullptr)
    return;
  if (!scrubbing->converging) {
    native_gesture_ = NativeGestureIdle{};
    return;
  }
  NativeSeekIntent converging = *scrubbing->converging;
  converging.intended_paused = scrubbing->intended_paused;
  native_gesture_ = NativeCommitting{converging};
}

void PlayerController::invalidateNativeSeekIntents() noexcept {
  native_gesture_ = NativeGestureIdle{};
  // Frame geometry belongs to one generation's picture. Carrying it across a
  // stop or a new open would let the first "." step relative to the previous
  // file's last frame.
  native_frame_ = NativeFrameUnknown{};
  pending_frame_step_.reset();
  for (NativeSeekSubmissionState *submission = native_seek_submission_;
       submission != nullptr; submission = submission->previous) {
    submission->terminal = NativeSeekTerminal::Failed;
  }
}

void PlayerController::publishNativeMainPosition(double position) {
  // The native route has no FILE_LOADED. Its first published media time is the
  // earliest honest proof that native -- not the compatibility engine -- ended
  // up owning this file, which is exactly when the Subtitles menu can be built
  // from the container instead of from mpv. Guarded so this is one boolean
  // test per drawn frame after the first.
  if (subtitles_ && !reading_subtitles_ &&
      !(subtitle_list_built_ && subtitle_list_built_->source == source_ &&
        subtitle_list_built_->native)) {
    refreshSubtitleSources();
  }
  // During a pointer gesture the optimistic target and its exact preview
  // presentation own the visible playhead. Main audio/draw proofs still
  // advance their owner-side high-water marks, but cannot repaint an older
  // transport position over the user's latest target.
  if (std::holds_alternative<NativeScrubbing>(native_gesture_))
    return;
  updatePosition(position);
}

void PlayerController::updatePosition(double position) {
  if (!std::isfinite(position) || nearlyEqual(position_, position))
    return;
  position_ = position;
  emit positionChanged();
}

void PlayerController::beginScrub() {
  emit seekRequested();
  if (nativeRouteActive()) {
    if (!beginNativeScrubIntent())
      return;
    const auto disposition = native_->setPaused(true);
    if (disposition == NativeEngine::PauseDisposition::NativeHandled) {
      // Pointer-down starts the surface-budget handoff before the MouseArea's
      // first immediate motion preview. Refusal stays silent; release still
      // commits one exact seek and restores the captured logical pause intent.
      // A refusal that means "this source has no frame to preview" (audio
      // only) is remembered for the whole gesture, so motion samples publish
      // the time readout without demanding a thumbnail that cannot exist.
      const auto handoff = native_->preparePreviewHandoff();
      if (NativeScrubIntent *scrub = nativeScrub()) {
        scrub->preview_available =
            handoff !=
            NativeEngine::PreviewHandoffDisposition::Unsupported;
      }
      return;
    }
    invalidateNativeScrubIntent();
    if (disposition != NativeEngine::PauseDisposition::FallbackHandled) {
      return;
    }
  }
  mpv_.beginScrub(position_);
}

void PlayerController::seekTo(double seconds) {
  emit seekRequested();
  if (nativeRouteActive()) {
    // Native accurate seek requires an exactly representable rational target;
    // exactNativeSeekTarget owns that rule for every native entry point, and
    // the intent factories below apply it. Applying it here too keeps the
    // value handed to endScrub identical to the one a direct seek would use.
    if (!std::isfinite(seconds))
      return;
    seconds = exactNativeSeekTarget(seconds);
    if (std::holds_alternative<NativeScrubbing>(native_gesture_)) {
      endScrub(seconds);
      return;
    }
    if (auto intent = makeNativeSeekIntent(seconds)) {
      if (dispatchNativeSeekIntent(*intent) == NativeSeekDispatch::Consumed)
        return;
    } else {
      return;
    }
  }
  if (!engineReady() || !std::isfinite(seconds))
    return;
  if (mpv_.scrubbing()) {
    endScrub(seconds);
    return;
  }
  mpv_.seek(boundedSeekTarget(seconds));
}

void PlayerController::previewSeekTo(double seconds) {
#if defined(WAM_QT_TEST_SEAMS)
  if (native_preview_test_submitter_ != nullptr) {
    if (auto intent = makeObservedNativePreviewIntent(
            seconds, native_preview_test_demand_context_,
            native_preview_test_demand_observer_)) {
      dispatchNativePreviewIntent(*intent, native_preview_test_submit_context_,
                                  native_preview_test_submitter_);
    }
    return;
  }
#endif
  if (nativeRouteActive()) {
    // Audio-only binding: the session refused the preview handoff for this
    // whole gesture at pointer-down. Track the drag in the time readout --
    // that is the entire visible scrub experience for a source with no
    // picture -- and demand nothing. No preview identity is reserved, no
    // demand is published, and no PreviewFailed can follow, so an audio scrub
    // leaves the telemetry stream and the log exactly as clean as no scrub.
    if (NativeScrubIntent *scrub = nativeScrub();
        scrub != nullptr && !scrub->preview_available) {
      if (!std::isfinite(seconds))
        return;
      const double target = exactNativeSeekTarget(seconds);
      scrub->target = target;
      updatePosition(target);
      return;
    }
    const auto observeDemand = [](void *context,
                                  const NativePreviewIntent &intent) noexcept {
      auto &controller = *static_cast<PlayerController *>(context);
      controller.native_->notePreviewDemanded(intent.gesture, intent.request,
                                              intent.target,
                                              controller.engineReady());
    };
    if (auto intent =
            makeObservedNativePreviewIntent(seconds, this, observeDemand)) {
      dispatchNativePreviewIntent(*intent);
    }
    return;
  }
  if (!engineReady() || !std::isfinite(seconds))
    return;
  mpv_.previewScrub(boundedSeekTarget(seconds));
}

void PlayerController::endScrub(double seconds) {
  emit seekRequested();
  if (nativeRouteActive()) {
    std::optional<NativeSeekIntent> intent;
    if (std::holds_alternative<NativeScrubbing>(native_gesture_)) {
      intent = finishNativeScrubIntent(seconds);
    } else {
      // Timeline keyboard/click seeks intentionally use the same exact commit
      // path even though they do not own a pointer gesture.
      intent = makeNativeSeekIntent(seconds);
    }
    if (intent) {
      if (dispatchNativeSeekIntent(*intent) == NativeSeekDispatch::Consumed)
        return;
    } else {
      return;
    }
  }
  const bool valid = std::isfinite(seconds);
  if (!mpv_.endScrub(valid ? boundedSeekTarget(seconds) : 0.0, valid))
    seekTo(seconds);
}

void PlayerController::seekRelative(double seconds) {
  emit seekRequested();
  if (nativeRouteActive()) {
    if (std::isfinite(seconds))
      seekTo(position_ + seconds);
    return;
  }
  if (!engineReady() || !std::isfinite(seconds))
    return;
  if (mpv_.scrubbing() || mpv_.recovering() || position_ + seconds < 0.0 ||
      (duration_ > 0.0 && position_ + seconds >= duration_)) {
    seekTo(duration_ > 0.0 ? std::clamp(position_ + seconds, 0.0,
        std::max(0.0, duration_ - 0.001)) : position_ + seconds);
    return;
  }
  if (native_)
    native_->noteFallbackSeek(true);
  mpv_.sendCommand({QByteArrayLiteral("seek"), QByteArray::number(seconds, 'g', 12),
               QByteArrayLiteral("relative+exact")});
}

void PlayerController::skipBackward() {
  if (settings_)
    seekRelative(-settings_->seekStepSeconds());
}

void PlayerController::skipForward() {
  if (settings_)
    seekRelative(settings_->seekStepSeconds());
}

void PlayerController::stepFrame(int direction) {
  if (direction == 0 || !hasMedia())
    return;
  emit seekRequested();
  const bool forward = direction > 0;

  // Stepping is a paused-transport gesture. Pressing "." while playing pauses
  // first and spends the press on the pause, exactly like every NLE: the
  // alternative -- pause and step in one press -- makes the first frame you
  // land on depend on scheduling latency, which is the one thing frame
  // stepping exists to remove.
  if (playing()) {
    pause();
    return;
  }

  if (nativeRouteActive()) {
    stepNativeFrame(forward, native_.get(), &submitNativeCommit);
    return;
  }

  if (!engineReady())
    return;
  // The compatibility route has the operation natively and exactly: mpv's own
  // frame-step / frame-back-step decode by one presented picture, so no PTS
  // arithmetic happens here at all. frame-back-step is the expensive one (mpv
  // re-seeks and re-decodes from the preceding keyframe).
  mpv_.sendCommand({forward ? QByteArrayLiteral("frame-step")
                                    : QByteArrayLiteral("frame-back-step")});
}

void PlayerController::stepNativeFrame(bool forward, void *context,
                                       NativeSeekSubmitter submitter) {
  // An audio-only generation proves no frame geometry and has nothing to
  // step; say so rather than seeking by a made-up interval.
  if (std::holds_alternative<NativeAudioOnly>(native_frame_))
    return;

  const NativeFrame *frame = std::get_if<NativeFrame>(&native_frame_);
  if (frame == nullptr || position_ < frame->start ||
      position_ - frame->start >= frame->duration) {
    // No proof yet for the frame actually on screen (nothing has been drawn
    // since the last open, or the position moved by a route the draw proof
    // did not narrate). Spend this press on one settling commit at the
    // current position -- which by definition lands on, and proves, the
    // covering frame -- and remember the direction for that commit's Ready.
    auto intent = makeNativeExactSeekIntent(frameStepSeekTarget(position_, false));
    if (!intent)
      return;
    pending_frame_step_ =
        PendingFrameStep{intent->gesture, intent->request, forward ? 1 : -1};
    static_cast<void>(dispatchNativeSeekIntent(*intent, context, submitter));
    // Only a commit that is still converging keeps the step: a refusal, a
    // failure or a compatibility hand-off has nothing left to land.
    const NativeSeekIntent *live = nativeCommit();
    if (live == nullptr || live->gesture != intent->gesture ||
        live->request != intent->request) {
      pending_frame_step_.reset();
    }
    return;
  }

  // The exact neighbour, from this frame's own duration -- never a nominal
  // frame interval, so a variable-frame-rate source steps onto its real
  // sample times.
  double raw = 0.0;
  if (forward) {
    raw = frame->start + frame->duration;
    if (duration_ > 0.0 && raw >= duration_)
      return; // Already on the last frame.
  } else {
    if (frame->start <= 0.0)
      return; // Already on the first frame.
    raw = frame->start;
  }
  // Forward rounds UP so the target reaches the next frame's interval;
  // backward rounds DOWN so it falls strictly short of this frame's start
  // and therefore inside the previous frame's interval.
  const double target = frameStepSeekTarget(raw, forward);
  if (!forward && !(target < frame->start))
    return;
  pending_frame_step_.reset();
  if (auto intent = makeNativeExactSeekIntent(target))
    static_cast<void>(dispatchNativeSeekIntent(*intent, context, submitter));
}

double PlayerController::nativePictureLeft() const noexcept {
  const auto *frame = std::get_if<NativeFrame>(&native_frame_);
  return frame != nullptr ? frame->start + frame->duration - position_ : 0.0;
}

void PlayerController::publishNativeFrameGeometry(double start_seconds,
                                                  double duration_seconds) {
  if (!std::isfinite(start_seconds) || !std::isfinite(duration_seconds))
    return;
  if (duration_seconds > 0.0 && !audioTrackSwitching()) clearTrackSwitchPicture();
  if (duration_seconds > 0.0)
    native_frame_ = NativeFrame{std::max(0.0, start_seconds), duration_seconds};
  else
    native_frame_ = NativeAudioOnly{};
}

void PlayerController::toggleMute() { setMuted(!muted_); }

void PlayerController::setMuted(bool muted) {
  const bool native_owned = native_ && native_->setMuted(muted);
  if (!native_owned && engineReady()) {
    int value = muted ? 1 : 0;
    mpv_.setPropertyAsync("mute",
                                        MPV_FORMAT_FLAG, &value);
  }
  if (muted_ == muted)
    return;
  muted_ = muted;
  emit mutedChanged();
}

void PlayerController::setVolume(double volume) {
  if (!std::isfinite(volume))
    return;
  setMuted(false);
  applyVolume(volume);
}

void PlayerController::applyVolume(double volume) {
  // The configured maximum, never the absolute one: the engine would happily
  // take 4.0, and the whole point of the setting is that this installation
  // has decided it should not.
  const double normalized =
      std::clamp(volume, kMinimumVolume, maximum_volume_);
  const bool native_owned =
      native_ && native_->setGain(static_cast<float>(normalized));
  if (!native_owned && engineReady()) {
    double mpv_volume = normalized * 100.0;
    mpv_.setPropertyAsync("volume",
                                        MPV_FORMAT_DOUBLE, &mpv_volume);
  }
  if (nearlyEqual(volume_, normalized))
    return;
  volume_ = normalized;
  emit volumeChanged();
}

void PlayerController::setMaximumVolume(double maximum) {
  if (!std::isfinite(maximum))
    return;
  const double normalized =
      std::clamp(maximum, kMinimumMaximumVolume, kMaximumVolume);
  if (nearlyEqual(maximum_volume_, normalized))
    return;
  maximum_volume_ = normalized;
  // A window sitting above the new ceiling comes down at once rather than
  // staying loud until the next time something touches the level. applyVolume
  // re-clamps against the maximum just installed, so the value it lands on is
  // exactly the new ceiling. Not setVolume, which unmutes.
  if (volume_ > maximum_volume_) {
    applyVolume(maximum_volume_);
    emit volumeClamped();
  }
}

void PlayerController::bindSettings(const AppSettings &settings) {
  settings_ = &settings;
  setPreservePitch(settings.preservePitch());
  setMaximumVolume(settings.maximumVolume());
  connect(&settings, &AppSettings::preservePitchChanged, this,
          [this] { setPreservePitch(settings_->preservePitch()); });
  connect(&settings, &AppSettings::captionTranslationChanged, this,
          &PlayerController::captionLanguageChanged);
  connect(&settings, &AppSettings::maximumVolumeChanged, this,
          [this] { setMaximumVolume(settings_->maximumVolume()); });
  connect(&settings, &AppSettings::scrollGesturesEnabledChanged, this, [this] {
    // Switching the preference off mid-sweep must not leave a scrub gesture
    // open on the native route -- that would hold the window paused with the
    // surface-budget handoff still armed.
    if (!settings_->scrollGesturesEnabled())
      settleScrollGesture();
  });
}

double PlayerController::snapVolumeToDetent(double volume) const {
  return ScrollGestureModel::snapVolumeToDetent(volume);
}

int PlayerController::scrollGesture(double pixelDeltaX, double pixelDeltaY,
                                    double angleDeltaX, double angleDeltaY,
                                    bool inverted, int phase) {
  if (!settings_ || !settings_->scrollGesturesEnabled() || !hasMedia())
    return ScrollGestureIgnored;

  ScrollSample sample;
  sample.pixelX = pixelDeltaX;
  sample.pixelY = pixelDeltaY;
  sample.angleX = angleDeltaX;
  sample.angleY = angleDeltaY;
  sample.inverted = inverted;
  sample.phase = phase >= static_cast<int>(ScrollPhase::NoPhase) &&
                         phase <= static_cast<int>(ScrollPhase::Momentum)
                     ? static_cast<ScrollPhase>(phase)
                     : ScrollPhase::NoPhase;

  const ScrollStep step = scroll_model_.accumulate(sample);
  if (step.axis == ScrollAxis::None)
    return ScrollGestureIgnored;

  // Any admitted travel re-arms the settle timer: the gesture is over only
  // once the deltas actually stop arriving.
  if (scroll_settle_timer_)
    scroll_settle_timer_->start(kScrollSettleMs);
  if (std::holds_alternative<ScrollIdle>(scroll_))
    setScrollState(ScrollActive{});

  if (step.axis == ScrollAxis::Vertical) {
    // A vertical gesture commits any sweep the previous gesture left open,
    // rather than interleaving a volume change into a live scrub.
    commitScrollSweep();
    if (step.volumeDelta == 0.0)
      return ScrollGestureVolume;
    setVolume(scroll_model_.volumeWithDetent(volume_, step.volumeDelta,
                                             maximum_volume_));
    return ScrollGestureVolume;
  }

  if (step.seekSeconds == 0.0)
    return ScrollGestureSeek;

  auto *sweep = std::get_if<ScrollSweep>(&scroll_);
  if (sweep == nullptr) {
    // Open exactly one scrub gesture for the whole sweep. beginScrub is the
    // same entry point the timeline's pointer drag uses, so the sweep gets
    // the native preview handoff, the captured logical pause intent and the
    // depth-1 latest-wins preview coalescing for free -- and previews are
    // never queued behind one another.
    beginScrub();
    scroll_ = ScrollSweep{position_};
    sweep = &std::get<ScrollSweep>(scroll_);
  }
  const double maximum = duration_ > 0.0 ? duration_ : sweep->target;
  sweep->target = std::clamp(sweep->target + step.seekSeconds, 0.0,
                             std::max(0.0, maximum));
  previewSeekTo(sweep->target);
  return ScrollGestureSeek;
}

void PlayerController::commitScrollSweep() {
  const auto *sweep = std::get_if<ScrollSweep>(&scroll_);
  if (sweep == nullptr)
    return;
  const double target = sweep->target;
  scroll_ = ScrollActive{};
  endScrub(target);
}

void PlayerController::settleScrollGesture() {
  if (scroll_settle_timer_)
    scroll_settle_timer_->stop();
  scroll_model_.reset();
  commitScrollSweep();
  setScrollState(ScrollIdle{});
}

void PlayerController::cancelScrollGesture() {
  if (scroll_settle_timer_)
    scroll_settle_timer_->stop();
  scroll_model_.reset();
  setScrollState(ScrollIdle{});
}

void PlayerController::setScrollState(
    std::variant<ScrollIdle, ScrollActive, ScrollSweep> state) {
  const bool was_active = scrollGestureActive();
  scroll_ = state;
  if (was_active != scrollGestureActive())
    emit scrollGestureActiveChanged();
}

void PlayerController::setRate(double rate) {
  if (!std::isfinite(rate))
    return;
  const double bounded = std::round(std::clamp(rate, kMinimumNativeRate, kMaximumNativeRate) * kNativeRateGrid) / kNativeRateGrid;
  if (nativeRouteActive()) {
    if (!native_->setRate(bounded)) {
      setLastNotice(
          QStringLiteral("Could not change playback speed."));
      return;
    }
    if (nearlyEqual(rate_, bounded))
      return;
    rate_ = bounded;
    emit rateChanged();
    return;
  }
  if (engineReady()) {
    double value = bounded;
    mpv_.setPropertyAsync("speed",
                                        MPV_FORMAT_DOUBLE, &value);
  }
  if (nearlyEqual(rate_, bounded))
    return;
  rate_ = bounded;
  emit rateChanged();
}

void PlayerController::toggleCaptions() {
  setCaptionsVisible(!captions_visible_);
}

void PlayerController::setCaptionsVisible(bool visible) {
  // The transport's captions button. It is a switch, not a picker: turning
  // subtitles on restores the last source this window showed, and failing
  // that takes the container's own preference, and failing that the first
  // source there is. Turning them off remembers what was showing, so the next
  // press brings back the same track rather than an arbitrary one.
  //
  // captionsVisible is therefore derived state -- "something is selected" --
  // on both routes. Only bitmap tracks use mpv's sub-visibility flag.
  if (!subtitles_)
    return;
  if (!visible) {
    selectSubtitleTrack(SubtitleSources::kOffId);
    return;
  }
  int target = subtitles_->lastSelectedId();
  if (subtitles_->find(target) == nullptr)
    target = subtitles_->containerPreferredId();
  if (target == SubtitleSources::kOffId && !subtitles_->sources().empty())
    target = subtitles_->sources().front().id;
  if (target == SubtitleSources::kOffId) {
    setLastNotice(
        QStringLiteral("This file has no subtitles. Use Subtitles > Load "
                       "Subtitle File to add one."));
    return;
  }
  selectSubtitleTrack(target);
}

// ---------------------------------------------------------------------------
// Subtitles.
//
// One overlay, two feeders. Everything below decides WHICH source is showing
// and WHERE its text comes from; the drawing is qml/Main.qml's single Text
// item bound to subtitleText, so a line looks identical on either route.
// ---------------------------------------------------------------------------

QVariantList PlayerController::subtitleTracks() const {
  return subtitles_ ? subtitles_->toVariantList() : QVariantList{};
}

int PlayerController::activeSubtitleTrack() const {
  return subtitles_ ? subtitles_->activeId() : SubtitleSources::kOffId;
}

bool PlayerController::nativeRouteActive() const {
  return native_ && native_->nativeOwnsTransport();
}

void PlayerController::publishSubtitleText(const QString &text) {
  // Emitting only on a real change is what keeps the overlay off the
  // per-frame path: between cue boundaries this is a string compare and
  // nothing else, so the scene graph is never dirtied by a subtitle that has
  // not changed.
  if (subtitle_text_ == text)
    return;
  subtitle_text_ = text;
  emit subtitleTextChanged();
}

void PlayerController::updateSubtitleBitmapForPosition() {
  if (!subtitles_)
    return;
  const bool off = subtitles_->activeId() == SubtitleSources::kOffId ||
                   subtitles_->activeIsGenerated();
  const SubtitleSources::BitmapFrame &frame =
      off ? subtitles_->bitmapFrameAt(std::numeric_limits<double>::quiet_NaN())
          : subtitles_->bitmapFrameAt(position_ - subtitle_delay_);
  const QString url =
      frame.visible
          ? SubtitleBitmapProvider::urlFor(
                static_cast<quint64>(reinterpret_cast<quintptr>(subtitles_.get())),
                frame.serial)
          : QString();
  // Same discipline as publishSubtitleText: nothing is emitted between cue
  // turnovers, so an unchanged caption never dirties the scene graph.
  if (subtitle_bitmap_visible_ == frame.visible &&
      subtitle_bitmap_source_ == url && subtitle_bitmap_x_ == frame.x &&
      subtitle_bitmap_y_ == frame.y && subtitle_bitmap_width_ == frame.width &&
      subtitle_bitmap_height_ == frame.height)
    return;
  subtitle_bitmap_visible_ = frame.visible;
  subtitle_bitmap_source_ = url;
  subtitle_bitmap_x_ = frame.x;
  subtitle_bitmap_y_ = frame.y;
  subtitle_bitmap_width_ = frame.width;
  subtitle_bitmap_height_ = frame.height;
  emit subtitleBitmapChanged();
}

void PlayerController::updateSubtitleForPosition() {
  if (!subtitles_)
    return;
  // The bitmap overlay is a separate lane and is evaluated first: it is a no-op
  // when the selected track is text, so the text path below is unchanged.
  updateSubtitleBitmapForPosition();
  // Closed captions are read live out of the stream, so the source that
  // lists them can only appear once a caption byte has gone by. It is added
  // here, on the position tick, the first time the feed reports one: after the
  // file's own tracks, whose listing would drop it again.
  if (caption_feed_ && nativeRouteActive() && !reading_subtitles_ &&
      caption_feed_->sawCaptions() && !subtitles_->hasClosedCaptionsSource()) {
    subtitles_->addClosedCaptionsSource();
    emit subtitleTracksChanged();
  }
  if (pending_memory_ && pending_memory_->closed_captions)
    if (const int id = subtitles_->closedCaptionsId(); id != SubtitleSources::kOffId)
      selectSubtitleTrack(id);
  // On the compatibility route mpv pushes the line through `sub-text`; asking
  // an empty local cue list for it here would immediately blank it again.
  if (!subtitles_->hasCues())
    return;
  if (subtitles_->activeId() == SubtitleSources::kOffId) {
    publishSubtitleText({});
    return;
  }
  publishSubtitleText(subtitles_->textAt(position_ - subtitle_delay_));
}

void PlayerController::resetSubtitlesForMediaChange() {
  // A running caption job goes on for the file it was started on; if the
  // player returns to that file, its cues show again.
  if (translatingSubtitles())
    caption_service_->cancel(); // Its result would belong to nothing.
  for (auto *bridge : {&caption_live_bridge_, &translation_bridge_}) {
    if (caption_job_ && !translatingSubtitles() && *bridge)
      (*bridge)->selected = false;
    else
      bridge->reset();
  }
  translations_.clear();
  if (!subtitles_)
    return;
  if (caption_feed_)
    caption_feed_->clear();
  subtitles_->clear();
  subtitle_list_built_.reset();
  subtitle_read_.cancel();
  reading_subtitles_ = false;
  sidecars_attached_for_.clear();
  discovering_sidecars_ = false; // clear() cancelled it.
  publishSubtitleText({});
  emit subtitleTracksChanged();
  emit activeSubtitleTrackChanged();
  if (captions_visible_) {
    captions_visible_ = false;
    emit captionsVisibleChanged();
  }
}

void PlayerController::buildMpvSubtitleSources() {
  std::vector<SubtitleSources::Source> tracks;
  const std::int64_t count = mpv_.intProperty("track-list/count").value_or(0);
  if (count <= 0) {
    subtitles_->setEmbeddedTracks(std::move(tracks));
    return;
  }
  // The flat sub-property idiom, not MPV_FORMAT_NODE: a node read would need
  // mpv_free_node_contents, which is not in the resolved symbol table, and
  // leaking the whole track list on every file open to avoid one loop is not
  // a trade worth making.
  const auto readString = [this](std::int64_t index,
                                 const char *field) -> QString {
    const QByteArray name = QByteArrayLiteral("track-list/") +
                            QByteArray::number(index) + '/' + field;
    return mpv_.stringProperty(name.constData()).value_or(QString());
  };

  for (std::int64_t index = 0; index < count; ++index) {
    if (readString(index, "type") != QStringLiteral("sub"))
      continue;
    bool ok = false;
    const std::int64_t sid = readString(index, "id").toLongLong(&ok);
    if (!ok || sid <= 0)
      continue;
    SubtitleSources::Source source;
    source.mpvSid = sid;
    const QString codec = readString(index, "codec");
    if (codec == QLatin1String("hdmv_pgs_subtitle"))
      source.bitmapCodec = media::subtitles::BitmapCodec::HdmvPgs;
    else if (codec == QLatin1String("dvd_subtitle"))
      source.bitmapCodec = media::subtitles::BitmapCodec::VobSub;
    source.language = readString(index, "lang");
    source.defaultFlag = readString(index, "default") == QStringLiteral("yes");
    source.forcedFlag = readString(index, "forced") == QStringLiteral("yes");
    const bool external =
        readString(index, "external") == QStringLiteral("yes");
    const QString title = readString(index, "title");
    const QString filename = readString(index, "external-filename");
    source.origin = external ? SubtitleSources::Origin::External
                             : SubtitleSources::Origin::Embedded;
    if (!external) {
      if (source.bitmapCodec == media::subtitles::BitmapCodec::HdmvPgs) source.format = QStringLiteral("PGS");
      else if (source.bitmapCodec == media::subtitles::BitmapCodec::VobSub) source.format = QStringLiteral("VobSub");
      else if (codec == QLatin1String("subrip")) source.format = QStringLiteral("SRT");
      else if (codec == QLatin1String("mov_text")) source.format = QStringLiteral("Timed Text");
      else source.format = codec.toUpper();
    }
    if (external && !filename.isEmpty()) {
      const std::filesystem::path path = std::filesystem::path(
          filename.toStdString());
      source.filePath = path;
      // Recognize this player's own caption output, so the menu says what the
      // user actually did rather than showing them a temp file name. Keyed on
      // the caption outputs specifically, NOT on the engine's attached files:
      // that list holds every `sub-add`ed path including files the user chose,
      // and calling one of those "Generated Captions" is simply false.
      if (std::find(generated_caption_files_.begin(),
                    generated_caption_files_.end(),
                    path) != generated_caption_files_.end()) {
        source.origin = SubtitleSources::Origin::Generated;
      }
    }
    source.label = subtitleSourceLabel(source.origin, title, source.language,
                                       source.filePath, sid);
    tracks.push_back(std::move(source));
  }
  subtitles_->setEmbeddedTracks(std::move(tracks));
}

// Reads the file, so never on the GUI thread: a slow share can take seconds.
static std::vector<SubtitleSources::Source>
nativeSubtitleTracks(const std::optional<std::filesystem::path> &local) {
  std::vector<SubtitleSources::Source> tracks;
  if (local) {
    // Header-only: EBML header, Info and Tracks, stopping at the first
    // Cluster. This runs on every native open and must never become the
    // whole-file walk the demuxer's pre-admission pass was written to avoid;
    // that boundary is pinned by matroska_subtitles_test.
    const auto inventory =
        media::matroska::inspectMatroskaSubtitleTracks(*local);
    std::size_t ordinal = 0;
    for (const auto &track : inventory.tracks) {
      ++ordinal;
      SubtitleSources::Source source;
      source.matroskaTrack = track.number;
      source.codec = track.codec;
      // PGS and VobSub tracks are listed like any other; the loader picks the
      // bitmap lane from this field.
      source.bitmapCodec = track.bitmapCodec;
      using namespace media::subtitles;
      switch (track.codec) {
      case TextCodec::Ass: source.format = QStringLiteral("ASS"); break;
      case TextCodec::Ssa: source.format = QStringLiteral("SSA"); break;
      case TextCodec::SubRip: source.format = QStringLiteral("SRT"); break;
      case TextCodec::WebVtt: source.format = QStringLiteral("WebVTT"); break;
      case TextCodec::Unknown: break;
      }
      if (track.bitmapCodec == BitmapCodec::HdmvPgs) source.format = QStringLiteral("PGS");
      if (track.bitmapCodec == BitmapCodec::VobSub) source.format = QStringLiteral("VobSub");
      source.filePath = *local;
      source.language = QString::fromStdString(track.language);
      source.defaultFlag = track.defaultFlag;
      source.forcedFlag = track.forcedFlag;
      source.label = subtitleSourceLabel(
          SubtitleSources::Origin::Embedded,
          QString::fromStdString(track.name), source.language, {},
          static_cast<std::int64_t>(ordinal));
      tracks.push_back(std::move(source));
    }

    // MP4/MOV timed text (tx3g, "mov_text"). Bounded exactly like the
    // Matroska pass above: it reads the 'moov' box and walks the sample
    // TABLE, never a sample payload, so its cost does not scale with the
    // file. A file is one container or the other, so at most one of these two
    // passes ever finds anything; the other reads a header and declines.
    const auto mp4Inventory = media::mp4::inspectMp4SubtitleTracks(*local);
    for (const auto &track : mp4Inventory.tracks) {
      // A 'clcp' closed-caption TRACK is enumerated by the inspector but is
      // not decodable yet; listing it would put a dead entry in the menu.
      if (track.kind != media::mp4::SubtitleTrackKind::Tx3gText) {
        continue;
      }
      ++ordinal;
      SubtitleSources::Source source;
      source.mp4Track = track.trackId;
      source.filePath = *local;
      source.language = QString::fromStdString(track.language);
      source.format = QStringLiteral("Timed Text");
      source.defaultFlag = track.enabled;
      source.forcedFlag = false;
      source.label = subtitleSourceLabel(
          SubtitleSources::Origin::Embedded,
          QString::fromStdString(track.name), source.language, {},
          static_cast<std::int64_t>(ordinal));
      tracks.push_back(std::move(source));
    }
  }
  return tracks;
}

void PlayerController::applySubtitleDefaultPolicy() {
  // VLC's rule, and the container's own: show a subtitle track only when the
  // file asserts one should be shown. Anything else would put burned-in-
  // looking text over every foreign film the moment it opens.
  int preferred = subtitles_->containerPreferredId();
  if (preferred == SubtitleSources::kOffId && prefer_accessible_captions_)
    preferred = subtitles_->accessiblePreferredId(QLocale::system().uiLanguages());
  selectSubtitleTrack(preferred);
}

void PlayerController::refreshSubtitleSources() {
  if (mpv_.opening()) return; // refreshed after first-frame startup completion
  if (!subtitles_ || source_.isEmpty())
    return;
  refreshAudioTracks();
  // A file mpv just loaded (a first open or a route flip) gets this window's
  // delay; sub-delay is an mpv option and is otherwise whatever it last was.
  applyMpvSubtitleDelay();
  applyMpvVideoTransform();
  applyMpvRepeat();
  publishRouteState();
  const bool native = nativeRouteActive();
  // A renderer transition can publish an empty track-list before FILE_LOADED.
  // Leave the previous selection intact until its replacement has an inventory.
  if (!native && mpv_.intProperty("track-list/count").value_or(0) == 0) return;
  if (!native)
    return listSubtitleSources(false, false, [this] { buildMpvSubtitleSources(); });
  if (reading_subtitles_)
    return;
  reading_subtitles_ = true;
  subtitle_read_.start(this, [media = localPath(source_)] { return nativeSubtitleTracks(media); },
                       [this, selection = subtitle_selection_revision_](auto tracks) {
    reading_subtitles_ = false;
    if (!nativeRouteActive())
      return; // mpv has the file now, and lists its tracks itself
    listSubtitleSources(true, selection != subtitle_selection_revision_,
                        [&] { subtitles_->setEmbeddedTracks(std::move(tracks)); });
    noteFileMemoryChange(); // what changed meanwhile was not recorded
  });
}

void PlayerController::listSubtitleSources(bool native, bool chosen,
                                           const std::function<void()> &build) {
  const bool same_media =
      subtitle_list_built_ && subtitle_list_built_->source == source_;
  const bool rebuild_only = same_media ? subtitle_list_built_->native == native : chosen;

  // Capture the SELECTION by identity, not by id: a rebuild renumbers the
  // list, so an id held across it names a different track or none at all.
  const SubtitleSources::Source *previous =
      subtitles_->find(subtitles_->activeId());
  const bool had_selection = previous != nullptr;
  const SubtitleSources::Source previous_source =
      had_selection ? *previous : SubtitleSources::Source{};

  // Another route knows the file's own tracks by other numbers. What points at
  // one is found again by its place among them; a file, by its path.
  const auto placeOf = [this](const SubtitleSources::Source &wanted) {
    int place = 0;
    for (const auto &track : subtitles_->sources()) {
      if (track.origin != SubtitleSources::Origin::Embedded) continue;
      if (track.matches(wanted)) return place;
      ++place;
    }
    return -1;
  };
  const auto trackAt = [this](const SubtitleSources::Source &wanted, int place) -> const SubtitleSources::Source * {
    for (const auto &track : subtitles_->sources())
      if (track.origin == wanted.origin &&
          (track.origin == SubtitleSources::Origin::Embedded
               ? place-- == 0
               : track.filePath == wanted.filePath && track.generatedKey == wanted.generatedKey))
        return &track;
    return nullptr;
  };
  // The selection, and what translations were made from.
  int previous_place = -1;
  std::vector<std::pair<SubtitleSources::Source *, int>> originals;
  if (same_media && !rebuild_only) {
    previous_place = placeOf(previous_source);
    for (Translation &made : translations_)
      originals.emplace_back(&made.from, placeOf(made.from));
    if (caption_job_ && caption_job_->source == source_ && caption_job_->translates)
      originals.emplace_back(&*caption_job_->translates, placeOf(*caption_job_->translates));
    for (const auto &track : subtitles_->sources())
      if (track.origin != SubtitleSources::Origin::Embedded && !native && !track.generatedCues &&
          QFileInfo(displayPath(track.filePath)).isFile())
        mpv_.attachSubtitleFile(track.filePath, false);
    subtitles_->discardLoadedCues();
    publishSubtitleText({});
  }
  build();
  for (const auto &[original, place] : originals)
    if (const auto *track = trackAt(*original, place))
      *original = *track;

  subtitle_list_built_ = SubtitleListStamp{source_, native};
  emit subtitleTracksChanged();

  if (rebuild_only) {
    // A `sub-add` added an entry; the selection the user already made stands
    // unless the source it named is gone.
    const int remapped =
        had_selection ? subtitles_->remap(previous_source)
                      : SubtitleSources::kOffId;
    if (remapped != subtitles_->activeId()) {
      subtitles_->setActiveId(remapped);
      subtitles_->noteSelected(remapped);
      emit activeSubtitleTrackChanged();
    }
    attachSidecarSubtitles(chosen);
    return;
  }
  if (same_media && !had_selection) {
    applySubtitleTrack(SubtitleSources::kOffId);
  } else if (same_media) {
    const auto *track = trackAt(previous_source, previous_place);
    applySubtitleTrack(track ? track->id : SubtitleSources::kOffId);
  } else {
    applySubtitleDefaultPolicy();
  }
  emit activeSubtitleTrackChanged();
  attachSidecarSubtitles(chosen);
}

void PlayerController::refreshEngineChapters() {
  // Only mpv's list for the file it has actually loaded: while it opens, or
  // while the native route owns the window, chapter-list describes nothing
  // this window plays. FILE_LOADED calls back here once it is settled.
  if (mpv_.opening() || nativeRouteActive() || source_.isEmpty() ||
      !engineReady())
    return;
  const std::int64_t count = std::min<std::int64_t>(
      mpv_.intProperty("chapter-list/count").value_or(0),
      static_cast<std::int64_t>(media::chapters::kMaximumChapters));
  std::vector<media::chapters::Chapter> list;
  for (std::int64_t index = 0; index < count; ++index) {
    const QByteArray prefix =
        QByteArrayLiteral("chapter-list/") + QByteArray::number(index) + '/';
    const std::optional<double> time =
        mpv_.doubleProperty((prefix + "time").constData());
    if (!time || !std::isfinite(*time) || *time < 0.0 || *time > 1.0e9)
      continue;
    media::chapters::Chapter chapter;
    chapter.startNanoseconds = static_cast<std::int64_t>(*time * 1.0e9);
    chapter.title = media::chapters::sanitizeTitle(
        mpv_.stringProperty((prefix + "title").constData())
            .value_or(QString())
            .toStdString());
    list.push_back(std::move(chapter));
  }
  chapters_->setEngineChapters(std::move(list));
}

QVariantList PlayerController::chapters() const {
  return chapters_->toVariantList();
}

void PlayerController::updateCurrentChapter() {
  const int index = media::chapters::chapterIndexAt(chapters_->starts(), position_);
  if (index == current_chapter_)
    return;
  current_chapter_ = index;
  emit currentChapterChanged();
}

int PlayerController::seekToChapter(int index) {
  if (!hasMedia() || index < 0 || index >= chapters_->count())
    return -1;
  seekTo(chapters_->starts()[static_cast<std::size_t>(index)]);
  return index;
}

bool PlayerController::goToTime(const QString &text) {
  const std::optional<double> seconds =
      transport::parseTimecode(text.toStdString());
  if (!hasMedia() || !seconds)
    return false;
  seekTo(duration_ > 0.0 ? std::min(*seconds, duration_) : *seconds);
  return true;
}

int PlayerController::cycleAbLoop() {
  if (!hasMedia())
    return 0;
  const transport::AbLoop next = transport::cycleAbLoop(ab_loop_, position_);
  if (next.hasStart() && !next.active() && ab_loop_.hasStart())
    return 3;
  return adoptLoop(next);
}

int PlayerController::adoptLoop(transport::AbLoop next) {
  ab_loop_ = next;
  loop_restored_ = false;
  ab_previous_position_ = position_;
  applyMpvRepeat();
  emit abLoopChanged();
  // Asked for a loop: it plays now, wherever the playhead was.
  if (next.active() && (position_ < next.a || position_ >= next.b))
    seekTo(next.a);
  return next.active() ? 2 : next.hasStart() ? 1 : 0;
}

int PlayerController::setLoopPoint(bool end, double seconds) {
  if (!hasMedia())
    return 0;
  if (duration_ > 0.0)
    seconds = std::min(seconds, duration_);
  const auto next = transport::setLoopPoint(ab_loop_, end, seconds);
  return next ? adoptLoop(*next) : 3;
}

int PlayerController::setLoop(double start, double end) {
  if (!hasMedia())
    return 0;
  const auto next = transport::fitLoop(start, end, duration_);
  return next ? adoptLoop(*next) : 3;
}

int PlayerController::loopSubtitleLine() {
  if (!hasMedia() || !subtitles_)
    return 4;
  if (const auto line = subtitles_->rangeAt(position_ - subtitle_delay_))
    return setLoop(line->first + subtitle_delay_, line->second + subtitle_delay_);
  if (!nativeRouteActive() && engineReady() && !subtitles_->activeIsGenerated()) {
    // mpv times its own lines, without its sub-delay.
    const auto start = mpv_.doubleProperty("sub-start");
    const auto end = mpv_.doubleProperty("sub-end");
    if (start && end)
      return setLoop(*start + subtitle_delay_, *end + subtitle_delay_);
  }
  return 4;
}

void PlayerController::setSubtitleDelay(double seconds) {
  const double value = transport::clampSubtitleDelay(seconds);
  if (value == subtitle_delay_)
    return;
  subtitle_delay_ = value;
  applyMpvSubtitleDelay();
  emit subtitleDelayChanged();
  // The native lookup re-reads at the shifted time even while paused.
  updateSubtitleForPosition();
}

void PlayerController::applyMpvSubtitleDelay() {
  if (nativeRouteActive() || !engineReady())
    return;
  double value = subtitle_delay_;
  mpv_.setPropertyAsync("sub-delay", MPV_FORMAT_DOUBLE, &value);
}

void PlayerController::clearAbLoop() {
  if (!ab_loop_.hasStart())
    return;
  ab_loop_ = {};
  loop_restored_ = false;
  applyMpvRepeat();
  emit abLoopChanged();
}

void PlayerController::announceRestoredLoop() {
  if (!loop_restored_ || position_ >= ab_loop_.b)
    return;
  loop_restored_ = false;
  emit loopRestored();
}

void PlayerController::setRepeatsFile(bool repeats) {
  repeats_file_ = repeats;
  applyMpvRepeat();
}

// mpv starts the file again in half the time a stop at the end, a seek and a
// start take. Not while an A-B loop is set: the end may be the loop's. (For
// the loop itself mpv's ab-loop is no faster than checkAbLoop's seek.)
void PlayerController::applyMpvRepeat() {
  if (nativeRouteActive() || !engineReady())
    return;
  const char *value = repeats_file_ && !ab_loop_.active() ? "inf" : "no";
  mpv_.setPropertyAsync("loop-file", MPV_FORMAT_STRING, &value);
}

void PlayerController::checkAbLoop() {
  const double previous = ab_previous_position_;
  ab_previous_position_ = position_;
  // A drag owns the playhead; the loop resumes once it lets go.
  // While a file opens, the one it replaces can still publish positions.
  if (!ab_loop_.active() || loading() || nativeIntendedPaused() || audioTrackSwitching() || mpv_.scrubbing() ||
      std::holds_alternative<NativeScrubbing>(native_gesture_) || loopEndsWithFile())
    return;
  // About one second of playback per update is the most a position step can
  // be and still be playback rather than a seek (updates come per frame).
  const double maximum_step = std::max(1.0, rate_);
  if (!transport::abLoopShouldWrap(ab_loop_, previous, position_, maximum_step))
    return;
  seekTo(ab_loop_.a);
}

bool PlayerController::loopEndsWithFile() const noexcept {
  return ab_loop_.active() && duration_ > 0.0 && ab_loop_.b >= duration_ - 0.05;
}

bool PlayerController::loopWrapsAtEnd() const noexcept {
  return ab_loop_.active() && position_ >= ab_loop_.a &&
         (position_ < ab_loop_.b || loopEndsWithFile());
}

int PlayerController::nextChapter() {
  return seekToChapter(
      media::chapters::nextChapterIndex(chapters_->starts(), position_));
}

int PlayerController::previousChapter() {
  return seekToChapter(
      media::chapters::previousChapterIndex(chapters_->starts(), position_));
}

// Paused, mpv reads a new track's line by itself but may not report it: ask.
// It can also miss it for good (1 in 5 with a single subtitle track), when it
// judges the track by its old read-ahead. Only then is it selected again, as
// that restarts a read. A busy Mac makes a miss look like a read, so one that
// has no line after 3.1 seconds is selected again too. Between two lines there
// is none: stop 7 seconds after the last read began.
void PlayerController::awaitPausedSubtitle(quint64 selection, bool reading, int look, int last) {
  QTimer::singleShot(100, this, [this, selection, reading, look, last]() mutable {
    if (selection != subtitle_selection_revision_ || !paused_ || loading() || nativeRouteActive() ||
        !subtitles_)
      return;
    const auto *source = subtitles_->find(subtitles_->activeId());
    if (!source || source->mpvSid <= 0)
      return;
    applyObservedSubtitleText(mpv_.stringProperty("sub-text").value_or(QString()));
    if (!mpv_subtitle_text_.isEmpty() || look == last)
      return;
    if (look == 31 || (!reading && (look & (look + 1)) == 0)) { // after 0.1, 0.3, 0.7, 1.5, 3.1 and 6.3 s
      mpv_.selectSubtitleTrack(0);
      reading = mpv_.selectSubtitleTrack(source->mpvSid);
      if (reading)
        last = look + 70;
    }
    awaitPausedSubtitle(selection, reading, look + 1, last);
  });
}

void PlayerController::selectSubtitleTrack(int id) {
  ++subtitle_selection_revision_;
  if (pending_memory_)
    pending_memory_->closed_captions = false; // This choice supersedes it.
  applySubtitleTrack(id);
}

// Without the marks of a choice: a list rebuilt for another route, or for the
// same file opened again, puts back the selection it had.
void PlayerController::applySubtitleTrack(int id) {
  replaced_subtitle_.reset();
  if (!subtitles_)
    return;
  const SubtitleSources::Source *source = subtitles_->find(id);
  if (source == nullptr)
    id = SubtitleSources::kOffId;

  subtitles_->setActiveId(id);
  subtitles_->noteSelected(id);
  subtitles_->resetLookupHint();

  if (id == SubtitleSources::kOffId) {
    subtitles_->cancelNativeLoad();
    publishSubtitleText({});
  } else if (source->generatedCues) {
    // The generated text overlay now owns presentation, including after PGS.
    if (engineReady() && !nativeRouteActive())
      mpv_.selectSubtitleTrack(0);
  } else if (source->mpvSid > 0) {
    // Compatibility route: mpv owns selection and timing; the overlay is fed
    // by the sub-text observation. That reports changes only, so the line it
    // last gave stands until it says otherwise: after a quick Off and back it
    // has nothing new to say.
    const bool reading = mpv_.selectSubtitleTrack(source->mpvSid, source->isBitmap());
    publishSubtitleText(source->isBitmap() ? QString() : mpv_subtitle_text_);
    if (paused_ && source->origin == SubtitleSources::Origin::Embedded && !source->isBitmap())
      awaitPausedSubtitle(subtitle_selection_revision_, reading);
  } else {
    // Native route: this process reads the cues, off the playback graph.
    publishSubtitleText({});
    subtitles_->beginNativeLoad(id, position_ - subtitle_delay_);
  }

  if (id == SubtitleSources::kOffId && engineReady()) {
    mpv_.selectSubtitleTrack(0);
  }

  const bool visible = id != SubtitleSources::kOffId;
  if (captions_visible_ != visible) {
    captions_visible_ = visible;
    emit captionsVisibleChanged();
  }
  emit activeSubtitleTrackChanged();
  updateSubtitleForPosition();
}

bool PlayerController::loadSubtitleFile(const QUrl &file) {
  const auto path = localPath(file);
  if (!path) {
    showError(QStringLiteral("Only local subtitle files can be loaded."));
    return false;
  }
  return loadSubtitlePath(*path, true);
}

bool PlayerController::loadSubtitlePath(const std::filesystem::path &path, bool select) {
  if (attachSubtitleSource(path, static_cast<int>(SubtitleSources::Origin::External), {}, select))
    return true;
  // The native route has said why, and so has a file that is not an ordinary
  // one; mpv only declines.
  if (!nativeRouteActive() && QFileInfo(displayPath(path)).isFile())
    announce(QStringLiteral("Could not load “%1” as subtitles.").arg(displayPath(path.filename())),
             QStringLiteral("chooseSubtitle"));
  return false;
}

bool PlayerController::openDropped(const QList<QUrl> &files) {
  std::optional<QUrl> media;
  std::vector<std::filesystem::path> subtitles;
  for (const QUrl &file : files) {
    const auto path = localPath(file);
    if (path && SubtitleSources::isSubtitleFileName(*path)) {
      if (subtitles.size() < SubtitleSources::kMaximumSidecars)
        subtitles.push_back(*path);
    } else if (!media) {
      media = file;
    }
  }
  if (media) {
    if (!open(*media))
      return false;
    pending_dropped_subtitles_ = std::move(subtitles);
    return true;
  }
  if (subtitles.empty())
    return false;
  if (!hasMedia()) {
    showError(QStringLiteral(
        "Open a video first, then drop the subtitle file onto it."));
    return false;
  }
  bool attached = false;
  for (const auto &path : subtitles)
    attached |= loadSubtitleFile(QUrl::fromLocalFile(QString::fromStdString(path.string())));
  return attached;
}

void PlayerController::attachSidecarSubtitles(bool chosen) {
  // A discovery under way attaches what was dropped meanwhile, too.
  if (discovering_sidecars_)
    return;
  const bool scanned = sidecars_attached_for_ == source_;
  if (scanned && pending_dropped_subtitles_.empty())
    return;
  // mpv refuses sub-add until its file has loaded; an early list build (a
  // track-list observation) waits for the next one.
  if (loading() || (!nativeRouteActive() &&
                    mpv_.intProperty("track-list/count").value_or(0) <= 0))
    return;
  sidecars_attached_for_ = source_;
  const auto media = localPath(source_);
  if (!media)
    return;
  if (scanned)
    return attachDroppedSubtitles(true);
  discovering_sidecars_ = true;
  subtitles_->discoverSidecars(*media, rememberedSubtitleFile(),
                               [this, chosen, media = *media, native = nativeRouteActive(),
                                selection = subtitle_selection_revision_](auto sidecars) {
    if (loading() || native != nativeRouteActive()) {
      // Re-opened, or the route changed underneath: look again once the list
      // is settled, since mpv refuses a file before its own has loaded.
      discovering_sidecars_ = false;
      sidecars_attached_for_.clear();
      if (!loading())
        refreshSubtitleSources();
      return;
    }
    const bool selectDefault = !chosen && selection == subtitle_selection_revision_;
    // findSidecars lists the exact-stem files first; only the first of those
    // is selected, the rest are listed.
    bool selected = false;
    for (const auto &sidecar : sidecars) {
      const bool select = selectDefault && !selected && SubtitleSources::sameStem(sidecar, media);
      selected |= select;
      static_cast<void>(attachSubtitleSource(
          sidecar, static_cast<int>(SubtitleSources::Origin::External), {},
          select));
    }
    // Every source this file will list is listed now, but for the files
    // dropped with it: they come last, so the user's own file wins.
    discovering_sidecars_ = false;
    if (selectDefault && pending_dropped_subtitles_.empty())
      restoreRememberedSubtitle();
    else
      attachDroppedSubtitles(selectDefault);
  });
}

void PlayerController::attachDroppedSubtitles(bool select) {
  for (const auto &file : std::exchange(pending_dropped_subtitles_, {}))
    static_cast<void>(loadSubtitlePath(file, select));
  // A choice made while the memory waited to be restored was not recorded.
  if (pending_memory_ && std::exchange(pending_memory_->subtitle, false))
    noteFileMemoryChange();
}

bool PlayerController::attachSubtitleSource(const std::filesystem::path &path,
                                            int origin, const QString &label,
                                            bool select) {
  if (!subtitles_ || path.empty())
    return false;
  const auto kind = static_cast<SubtitleSources::Origin>(origin);
  if (kind == SubtitleSources::Origin::Generated &&
      std::find(generated_caption_files_.begin(),
                generated_caption_files_.end(),
                path) == generated_caption_files_.end()) {
    generated_caption_files_.push_back(path);
  }
  if (!nativeRouteActive()) {
    // Compatibility route: hand it to mpv, which then reports it in
    // track-list and times it for us. The TrackListCount observation turns
    // that into a menu entry. mpv opens the file on this thread: a pipe would
    // block it and a device has no end. (The native reader asks for itself.)
    if (!QFileInfo(displayPath(path)).isFile()) {
      showError(QStringLiteral(
          "That subtitle file is missing or is not an ordinary file."));
      return false;
    }
    if (!mpv_.attachSubtitleFile(path, select))
      return false;
    refreshSubtitleSources();
    const int id = subtitles_->idForMpvSid(
        mpv_.currentTrackSelection("sid"));
    if (select && id != SubtitleSources::kOffId)
      selectSubtitleTrack(id);
    return true;
  }

  // Native route: there is no mpv, so the file is parsed here and becomes a
  // source alongside the embedded tracks.
  const int id = subtitles_->addFileSource(path, kind, label, 0);
  if (id == SubtitleSources::kOffId) {
    showError(QStringLiteral("That subtitle file could not be added."));
    return false;
  }
  emit subtitleTracksChanged();
  if (!select)
    return true;
  const int replaced = subtitles_->activeId();
  selectSubtitleTrack(id);
  replaced_subtitle_ = replaced;
  return true;
}

void PlayerController::setPreservePitch(bool preserve) {
  if (nativeRouteActive()) {
    // The native stretch stage serves both modes: pitch preserved is a zero
    // pitch offset on the time-stretch unit, varispeed is an offset of
    // 1200 * log2(rate) cents on the same unit. Nothing to refuse, and it
    // applies live -- the render callback latches it at its next boundary.
    static_cast<void>(native_->setPreservePitch(preserve));
    preserve_pitch_ = preserve;
    return;
  }
  if (engineReady()) {
    int value = preserve ? 1 : 0;
    mpv_.setPropertyAsync("audio-pitch-correction", MPV_FORMAT_FLAG, &value);
  }
  preserve_pitch_ = preserve;
}

// Each marker goes exactly where it was put. When it lands on the wrong side
// of the other one, the other one belongs to the previous selection and
// returns to its end of the file.
void PlayerController::setTrimIn(double seconds) {
  if (!std::isfinite(seconds))
    return;
  const double bounded =
      std::clamp(seconds, 0.0, duration_ > 0.0 ? duration_ : std::max(0.0, seconds));
  const bool passes_out = trim_out_ > 0.0 && bounded >= trim_out_;
  if (!nearlyEqual(trim_in_, bounded)) {
    trim_in_ = bounded;
    emit trimInChanged();
  }
  if (passes_out && !nearlyEqual(trim_out_, duration_)) {
    trim_out_ = duration_;
    emit trimOutChanged();
  }
}

void PlayerController::setTrimOut(double seconds) {
  if (!std::isfinite(seconds))
    return;
  const double bounded =
      std::clamp(seconds, 0.0, duration_ > 0.0 ? duration_ : std::max(0.0, seconds));
  if (!nearlyEqual(trim_out_, bounded)) {
    trim_out_ = bounded;
    emit trimOutChanged();
  }
  if (bounded <= trim_in_ && !nearlyEqual(trim_in_, 0.0)) {
    trim_in_ = 0.0;
    emit trimInChanged();
  }
}

// Out at 0 means "to the end" only while the length is unknown.
bool PlayerController::refuseUnexportable() {
  const bool selected =
      trim_out_ > trim_in_ + 0.001 || (trim_out_ <= 0.0 && duration_ <= 0.0);
  const QString reason =
      selected ? exportObstacle()
               : QStringLiteral("The selection is empty: In and Out are at the same "
                                "place. Move one of them, then export again.");
  if (reason.isEmpty())
    return false;
  showError(reason);
  return true;
}

::wam::EditOptions PlayerController::exportEdits() const {
  ::wam::EditOptions edits;
  // Export retiming is its own decision: Quick Edit owns an explicit export
  // speed that starts at 1x, and the live viewing rate (rate_) never reaches
  // this path, so reviewing a clip at 2x does not ship a 2x cut.
  edits.speed = export_speed_;
  edits.preserve_pitch = export_preserve_pitch_;
  edits.format = export_format_;
  edits.keep_hdr = export_keep_hdr_;
  edits.crop = crop_;
  edits.rotation = video_rotation_;
  edits.flip_horizontal = video_flip_h_;
  edits.flip_vertical = video_flip_v_;
  edits.in_seconds = trim_in_;
  edits.out_seconds = trim_out_;
  edits.audio_stream = activeAudioStream();
  edits.program = playingProgram();
  return edits;
}

QString PlayerController::exportObstacle() const {
  const int limit = ::wam::exportMaximumSide(exportEdits());
  if (limit == 0)
    return {};
  // The encoder counts stored pixels, which an anamorphic picture has fewer
  // or more of than it shows. The shown size stands in until a player has
  // stated the stored one.
  std::int64_t width = 0, height = 0;
  int turn = video_rotation_;
  if (nativeRouteActive()) {
    if (const auto descriptor = native_->mediaDescriptor(); descriptor && descriptor->selectedVideo)
      for (const auto &track : descriptor->tracks)
        if (track.id == *descriptor->selectedVideo && track.video) {
          width = track.video->codedWidth;
          height = track.video->codedHeight;
          turn += track.video->rotationDegrees;
        }
  } else if (engineReady()) {
    width = mpv_.intProperty("video-params/w").value_or(0);
    height = mpv_.intProperty("video-params/h").value_or(0);
    turn += static_cast<int>(mpv_.intProperty("video-dec-params/rotate").value_or(0));
  }
  if (width <= 0 || height <= 0) {
    width = std::llround(video_display_size_.width());
    height = std::llround(video_display_size_.height());
  } else if (turn % 180 != 0) {
    std::swap(width, height);
  }
  // Rounded as wam::cropFilter rounds.
  width = static_cast<std::int64_t>(static_cast<double>(width) * crop_.width / 2) * 2;
  height = static_cast<std::int64_t>(static_cast<double>(height) * crop_.height / 2) * 2;
  if (std::max(width, height) <= limit)
    return {};
  return QStringLiteral("This picture is %1 × %2, and the H.264 encoder takes at most %3 "
                        "pixels a side. Choose MP4 · HEVC, or crop the picture smaller.")
      .arg(width).arg(height).arg(limit);
}

void PlayerController::setExportSpeed(double speed) {
  if (!std::isfinite(speed))
    return;
  // The same window buildExportProcess accepts, so a value that arrives here
  // is a value the export can actually run. Quick Edit offers a narrower
  // 0.25x-4x range; this clamp is the backstop, not the UI's rule.
  const double bounded = std::clamp(speed, 0.0625, 16.0);
  if (nearlyEqual(export_speed_, bounded))
    return;
  // Leaving 1x is what makes an MKV "fast copy" illegal, so the copy promise
  // is re-evaluated on every speed change, not only on format changes.
  const bool copied = exportStreamCopies();
  export_speed_ = bounded;
  emit exportSpeedChanged();
  if (copied != exportStreamCopies())
    emit exportStreamCopiesChanged();
}

void PlayerController::setExportPreservePitch(bool preserve) {
  if (export_preserve_pitch_ == preserve)
    return;
  export_preserve_pitch_ = preserve;
  emit exportPreservePitchChanged();
}

int PlayerController::exportFormat() const {
  return static_cast<int>(export_format_);
}

bool PlayerController::exportStreamCopies() const {
  // Asked of the same predicate the export itself will use, with the same
  // inputs, so the sheet can never promise a copy the encoder then declines.
  return ::wam::exportUsesStreamCopy(exportEdits());
}

void PlayerController::setExportFormat(int format) {
  if (format < static_cast<int>(::wam::ExportFormat::Mp4H264) ||
      format > static_cast<int>(::wam::ExportFormat::Gif)) {
    return;
  }
  const auto chosen = static_cast<::wam::ExportFormat>(format);
  if (export_format_ == chosen)
    return;
  const bool copied = exportStreamCopies();
  export_format_ = chosen;
  emit exportFormatChanged();
  if (copied != exportStreamCopies())
    emit exportStreamCopiesChanged();
}

void PlayerController::setExportKeepHdr(bool keep) {
  if (export_keep_hdr_ == keep)
    return;
  export_keep_hdr_ = keep;
  emit exportKeepHdrChanged();
}

QString PlayerController::exportFileSuffix() const {
  return QString::fromLatin1(::wam::exportFormatExtension(export_format_));
}

void PlayerController::setCrop(double x, double y, double width,
                               double height) {
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) ||
      !std::isfinite(height)) {
    return;
  }
  // The same clamp cropFilter applies, applied here too so the value the UI
  // reads back is the value the export will use -- a rectangle that silently
  // differs between the overlay and the encoder is the one bug this feature
  // must not have.
  ::wam::CropRect bounded;
  bounded.width = std::clamp(width, 0.02, 1.0);
  bounded.height = std::clamp(height, 0.02, 1.0);
  bounded.x = std::clamp(x, 0.0, 1.0 - bounded.width);
  bounded.y = std::clamp(y, 0.0, 1.0 - bounded.height);
  if (nearlyEqual(bounded.x, crop_.x) && nearlyEqual(bounded.y, crop_.y) &&
      nearlyEqual(bounded.width, crop_.width) &&
      nearlyEqual(bounded.height, crop_.height)) {
    return;
  }
  const bool copied = exportStreamCopies();
  crop_ = bounded;
  emit cropChanged();
  if (copied != exportStreamCopies())
    emit exportStreamCopiesChanged();
}

void PlayerController::resetCrop() { setCrop(0.0, 0.0, 1.0, 1.0); }

void PlayerController::exportSelection() {
  if (!hasMedia()) {
    showError(QStringLiteral("Open media before exporting a selection."));
    return;
  }
  if (captioning()) {
    showError(QStringLiteral(
        "Wait for caption generation to finish before exporting."));
    return;
  }
  if (exporting() || refuseUnexportable())
    return;
  requested_export_ = ExportSubject{source_, exportEdits()};
  emit exportSelectionRequested(trim_in_, trim_out_);
}

void PlayerController::exportSelectionTo(const QUrl &destination) {
  if (destination.isEmpty())
    return;
  const auto requested = std::exchange(requested_export_, std::nullopt);
  if (!requested && !hasMedia()) {
    showError(QStringLiteral("Open media before exporting a selection."));
    return;
  }
  if (captioning()) {
    showError(QStringLiteral(
        "Wait for caption generation to finish before exporting."));
    return;
  }
  if (exporting() || (!requested && refuseUnexportable()))
    return;

  auto [source, options] = requested.value_or(ExportSubject{source_, exportEdits()});
  const auto input = localPath(source);
  auto output = localPath(destination);
  if (!input) {
    showError(QStringLiteral(
        "Save network media locally before exporting an edited copy."));
    return;
  }
  if (!output) {
    showError(QStringLiteral("Choose a local file for the video export."));
    return;
  }
  // The preset decides the container, so it decides the extension -- both for
  // an extensionless choice and for one the dialog's own default suffix
  // already supplied.
  const QString suffix =
      QString::fromLatin1(::wam::exportFormatExtension(options.format));
  const QString chosen = QString::fromStdString(output->extension().string()).toLower();
  // An added ending makes a name nobody was asked about replacing.
  if (chosen.isEmpty()) {
    *output += suffix.toStdString();
  } else if (chosen != suffix) {
    // FFmpeg picks the kind of file by its name, so another preset's name
    // would silently make another kind of file.
    for (const auto other : {::wam::ExportFormat::Mp4H264, ::wam::ExportFormat::WebmVp9,
                             ::wam::ExportFormat::MkvCopy, ::wam::ExportFormat::Gif}) {
      if (chosen == QLatin1String(::wam::exportFormatExtension(other))) {
        showError(QStringLiteral("The chosen format is saved as a %1 file, and this name "
                                 "ends in %2. Choose a name ending in %1.")
                      .arg(suffix, chosen));
        return;
      }
    }
  }
  const auto replaces = chosen.isEmpty() ? std::nullopt : ::wam::lastWritten(*output);

  std::error_code path_error;
  if (!std::filesystem::is_regular_file(*input, path_error)) {
    showError(QStringLiteral(
        "The source media is no longer available as a readable local file."));
    return;
  }
  if (pathsReferToSameFile(*input, *output)) {
    showError(QStringLiteral("Choose a different filename so the original "
                                "media is not overwritten."));
    return;
  }
  const QFileInfo output_info(displayPath(*output));
  if (!QDir(output_info.absolutePath()).exists()) {
    showError(QStringLiteral("The selected export folder does not exist."));
    return;
  }

  options.input = *input;

#ifdef _WIN32
  const auto ffmpeg_search =
      ::wam::executableSearch("FFmpeg", "ffmpeg.exe", nullptr);
#else
  const auto ffmpeg_search =
      ::wam::executableSearch("FFmpeg", "ffmpeg", nullptr);
#endif
  // Resolve before reserving anything: a GUI launch inherits only
  // LaunchServices' minimal PATH, so this is the failure users actually hit,
  // and it must not leave a staging file behind.
  const auto ffmpeg =
      ::wam::resolveTool(ffmpeg_search, ::wam::toolIsExecutable);
  if (ffmpeg.empty()) {
    showError(fromUtf8(::wam::toolSearchFailure(ffmpeg_search)));
    return;
  }

  std::string staging_error;
  auto staging = ::wam::reserveExportStagingFile(*output, &staging_error);
  if (staging.empty()) {
    showError(
        staging_error.empty()
            ? QStringLiteral("Could not reserve a safe temporary export file.")
            : QStringLiteral("Could not prepare the export: %1")
                  .arg(fromUtf8(staging_error)));
    return;
  }
  options.output = staging;

  try {
    export_job_.reset();
    const bool started =
        export_job_.startExport("Video export", ffmpeg, options);
    if (!started) {
      ::wam::removeExportStagingFile(staging);
      showError(QStringLiteral("Another video export is already running."));
      return;
    }
  } catch (const std::exception &exception) {
    ::wam::removeExportStagingFile(staging);
    showError(QStringLiteral("Could not start the video export: %1")
                     .arg(QString::fromUtf8(exception.what())));
    return;
  }

  showError({});
  setExportStatus(QStringLiteral("Exporting in the background…"));
  beginExportJob(*output, std::move(staging), replaces);
  startWorkPolling();
}

void PlayerController::cancelExport() {
  if (!export_)
    return;
  export_->cancel_requested = true;
  export_job_.cancel();
  setExportStatus(QStringLiteral("Cancelling export…"));
}

void PlayerController::generateCaptions() {
  if (!hasMedia()) {
    showError(
        QStringLiteral("Open local media before generating captions."));
    return;
  }
  if (exporting()) {
    showError(QStringLiteral(
        "Wait for the video export to finish before captioning."));
    return;
  }
  if (captioning()) {
    showError(QStringLiteral("Another caption task is already running."));
    return;
  }
  requested_captions_ = captionSubject();
  emit generateCaptionsRequested();
}

PlayerController::CaptionSubject PlayerController::captionSubject() const {
  return {source_, duration_, std::max(active_audio_track_, 0), activeAudioStream(), captionLanguage(), captionTranslation()};
}

QString PlayerController::captionLanguage() const {
  if (chosen_caption_language_ && chosen_caption_language_->first == active_audio_track_)
    return chosen_caption_language_->second;
  const auto track = static_cast<std::size_t>(std::max(active_audio_track_, 0));
  return active_audio_track_ >= 0 && track < audio_tracks_.size() ? audio_tracks_[track].language
                                                                  : QString();
}

void PlayerController::setCaptionLanguage(const QString &code) {
  if (captionLanguage() == code)
    return;
  chosen_caption_language_ = {active_audio_track_, code};
  emit captionLanguageChanged();
}

QVariantList PlayerController::captionLanguages() {
  QVariantList list{QVariantMap{{QStringLiteral("code"), QString()},
                                {QStringLiteral("name"), QStringLiteral("Detect Automatically")}}};
  for (const auto &language : ::wam::kCaptionLanguages)
    list.append(QVariantMap{{QStringLiteral("code"), QLatin1StringView(language.code)},
                            {QStringLiteral("name"), QLatin1StringView(language.name)}});
  return list;
}

std::shared_ptr<CaptionLiveBridge> PlayerController::addLiveTrack(const QUrl &media) {
  auto bridge = std::shared_ptr<CaptionLiveBridge>(new CaptionLiveBridge,
      [](CaptionLiveBridge* p) { p->deleteLater(); });
  bridge->key = ++generated_tracks_;
  connect(bridge.get(), &CaptionLiveBridge::available, this,
      [this, weak=std::weak_ptr<CaptionLiveBridge>(bridge), media] {
    const auto bridge = weak.lock();
    if (!bridge) return;
    if (caption_live_bridge_ != bridge && translation_bridge_ != bridge) return;
    if (source_ != media) {
      bridge->queued.store(false);
      return;
    }
    // Never wait on a backend mutex from the UI. Retry on a queued turn if
    // publication owns it; queued remains set so producers stay coalesced.
    std::unique_lock lock(bridge->mutex, std::try_to_lock);
    if (!lock.owns_lock()) { QMetaObject::invokeMethod(bridge.get(), "available", Qt::QueuedConnection); return; }
    auto snapshot = bridge->latest;
    bridge->queued.store(false);
    lock.unlock();
    if (!snapshot || !subtitles_) return;
    const int id = subtitles_->updateGenerated(bridge->key, snapshot->path, snapshot->label,
                                               snapshot->language, snapshot->cues);
    // A translation follows subtitles that are on; it does not turn them on.
    if (!bridge->selected && (bridge == caption_live_bridge_ || captions_visible_)) {
      bridge->selected = true;
      selectSubtitleTrack(id);
    }
    if (!std::exchange(bridge->committed, snapshot->committed) && snapshot->committed)
      noteFileMemoryChange(); // It has a file to remember now.
    emit subtitleTracksChanged();
    updateSubtitleForPosition();
    if (snapshot->committed && testSeams() != nullptr && testSeams()->captionMetrics)
      qInfo() << "caption-track: committed";
  }, Qt::QueuedConnection);
  return bridge;
}

void PlayerController::generateCaptionsTo(const QUrl &destination) {
  if (destination.isEmpty())
    return;
  const auto requested = std::exchange(requested_captions_, std::nullopt);
  if (!requested && !hasMedia()) {
    showError(
        QStringLiteral("Open local media before generating captions."));
    return;
  }
  if (exporting()) {
    showError(QStringLiteral(
        "Wait for the video export to finish before captioning."));
    return;
  }
  if (captioning()) {
    showError(QStringLiteral("Another caption task is already running."));
    return;
  }

  const auto [media, duration, audio_track, audio_stream, language, translation] = requested.value_or(captionSubject());
  const auto input = localPath(media);
  const auto output = localPath(destination);
  if (!input) {
    showError(QStringLiteral(
        "Save network media locally before generating captions."));
    return;
  }
  if (!output) {
    showError(QStringLiteral("Choose a local file for the captions."));
    return;
  }

  ::wam::CaptionRequest request;
  request.input = *input;
  request.output_srt = *output;
  request.audio_stream = audio_stream;
  request.duration = duration;
  request.tools = ::wam::findCaptionTools(nullptr);
  request.tools.better_model = CaptionModelDownload::installedModel();
  request.options.overwrite = true;
  const TestSeams *const seams = testSeams();
  if (seams != nullptr && seams->captionMetrics && seams->captionEngineWhisper)
    request.options.prefer_apple = false;
  request.options.language = (language.isEmpty() ? QStringLiteral("auto") : language).toStdString();
  const auto bridge = caption_live_bridge_ = addLiveTrack(media);
  request.live_segments = [bridge, path = *output](std::vector<::wam::CaptionSegment> segments,
                                                   const std::string &spoken) {
    auto cues = std::make_shared<std::vector<media::subtitles::Cue>>();
    for (const auto& segment : segments)
      cues->push_back({static_cast<std::int64_t>(segment.start*1e9),
                      static_cast<std::int64_t>(segment.end*1e9), segment.text});
    bridge->publish({cues, false, captionTrackLabel(spoken), QString::fromStdString(spoken), path});
  };
  if (!translation.isEmpty()) {
    request.translate_to = translation.toStdString();
    bindTranslation(request, media);
  }
  request.committed = [bridge](const std::filesystem::path& path, const std::string &spoken) {
    QFile file(QString::fromStdString(path.string()));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 16*1024*1024)
      throw std::runtime_error("Could not read committed captions");
    const auto bytes = file.readAll();
    auto parsed = media::subtitles::parseSubRip(std::string_view(bytes.constData(),bytes.size()));
    if (parsed.cues.empty()) throw std::runtime_error("Committed captions contain no cues");
    media::subtitles::finalizeCues(&parsed.cues, false);
    bridge->publish({std::make_shared<const std::vector<media::subtitles::Cue>>(parsed.cues), true,
                     captionTrackLabel(spoken), QString::fromStdString(spoken), path});
    return std::move(parsed.cues);
  };

  if (!caption_service_->start(std::move(request))) {
    const ::wam::CaptionStatus status = caption_service_->tryStatus().value_or(::wam::CaptionStatus{});
    const QString error = fromUtf8(status.error);
    showError(
        error.isEmpty()
            ? QStringLiteral("Another caption task is already running.")
            : error);
    return;
  }

  showError({});
  setCaptionStatus(QStringLiteral("Preparing on-device captions…"));
  beginCaptionJob(*input, media, audio_track);
  startWorkPolling();
}

void PlayerController::cancelCaptioning() {
  if (!caption_job_)
    return;
  caption_service_->cancel();
  setCaptionStatus(QStringLiteral("Cancelling caption generation…"));
}

void PlayerController::beginExportJob(
    std::filesystem::path output, std::filesystem::path staging,
    std::optional<std::filesystem::file_time_type> replaces) {
  auto record = std::make_shared<const ::wam::JobRecord>(staging);
  export_ = ExportJob{std::move(output), std::move(staging), replaces,
                      std::move(record)};
  emit exportingChanged();
}

void PlayerController::endExportJob() noexcept {
  if (!export_)
    return;
  ::wam::removeExportStagingFile(export_->staging);
  export_.reset();
  emit exportingChanged();
}

void PlayerController::beginCaptionJob(std::filesystem::path input, const QUrl &source, int audio_track) {
  caption_job_ = CaptionJob{std::move(input), source, audio_track};
  emit captioningChanged();
}

void PlayerController::endCaptionJob() {
  caption_job_.reset();
  emit captioningChanged();
}

void PlayerController::setCaptionStatus(const QString &status) {
  if (caption_status_ == status)
    return;
  caption_status_ = status;
  emit captionStatusChanged();
}

void PlayerController::setExportStatus(const QString &status) {
  if (export_status_ == status)
    return;
  export_status_ = status;
  emit exportStatusChanged();
}

void PlayerController::startWorkPolling() {
  if (work_timer_ && !work_timer_->isActive())
    work_timer_->start();
}

void PlayerController::pollBackgroundWork() {
  if (const double done = export_job_.progress();
      export_ && !export_->cancel_requested && !export_job_.finished() && done >= 0.0)
    setExportStatus(QStringLiteral("Exporting in the background… (%1%)")
                        .arg(static_cast<int>(done * 100)));
  if (export_ && export_job_.finished()) {
    const bool succeeded = export_job_.succeeded();
    const int exit_code = export_job_.exitCode();
    const bool incomplete = export_job_.incomplete();
    const QString reason = fromUtf8(export_job_.message());
    export_job_.wait();
    export_job_.reset();
    ExportJob job = *export_;
    if (job.cancel_requested) {
      endExportJob();
      setExportStatus(QStringLiteral("Export cancelled."));
    } else if (succeeded) {
      std::string commit_error;
      const auto saved = ::wam::saveStagedFile(
          job.staging, job.output, incomplete ? std::nullopt : job.replaces,
          &commit_error);
      if (!saved.empty()) {
        // Committed: the staging name no longer exists to remove.
        export_->staging.clear();
        endExportJob();
        const QString filename =
            QFileInfo(displayPath(saved)).fileName();
        // Anything the job says about a file it did save goes after the name.
        setExportStatus((filename.isEmpty()
                             ? QStringLiteral("Export complete.")
                             : QStringLiteral("Saved %1").arg(filename)) +
                        (reason.isEmpty() ? QString() : QStringLiteral(". ") + reason));
        showError({});
        if (incomplete)
          setLastNotice(export_status_);
      } else {
        endExportJob();
        setExportStatus(QStringLiteral("Export failed."));
        showError(
            commit_error.empty()
                ? QStringLiteral("The encoded video could not be safely saved. "
                                 "The existing "
                                 "destination was left unchanged.")
                : QStringLiteral(
                      "The encoded video could not be safely saved: %1. The "
                      "existing destination was left unchanged.")
                      .arg(fromUtf8(commit_error)));
      }
    } else {
      endExportJob();
      setExportStatus(QStringLiteral("Export failed."));
      showError(
          !reason.isEmpty()
              ? reason
              : QStringLiteral("Video export failed (media tool exit code %1). "
                               "Check that the destination is writable and the "
                               "source contains playable media.")
                    .arg(exit_code));
    }
  }

  if (caption_job_) {
    const auto snapshot = caption_service_->tryStatus();
    if (!snapshot) return;
    const ::wam::CaptionStatus& status = *snapshot;
    if (status.needsDownloadConsent() && !caption_job_->download_prompted) {
#ifdef Q_OS_MACOS
      // Ask in this window: the active one may be another file's, or another
      // app's.
      QQuickWindow *const window = video_item_ ? video_item_->window() : nullptr;
      if (testSeams() != nullptr) {  // Nobody answers a scripted launch.
        caption_job_->download_prompted = true;
        caption_service_->respondToDownload(false);
      } else if (window != nullptr) {
        caption_job_->download_prompted = true;
        QPointer<PlayerController> controller(this);
        ::wam::showCaptionDownloadPrompt(window->winId(), status.download_locale, [controller](bool consent) {
          if (controller) controller->caption_service_->respondToDownload(consent);
        });
      }
#else
      caption_job_->download_prompted = true;
      caption_service_->respondToDownload(false);
#endif
    }
    if (status.needsLanguagePack() && !caption_job_->pack_prompted)
      askForLanguagePack(status.pack_from, status.pack_to);
    // The player may have moved on to another file since.
    if (caption_job_->source != source_) {
      const auto path = localPath(source_);
      caption_job_->source = source_;
      caption_job_->current = path && pathsReferToSameFile(caption_job_->input, *path);
    }
    const bool current = caption_job_->current;
    if (const std::pair heard{caption_job_->audio_track, QString::fromStdString(status.language)};
        current && status.language_detected && detected_caption_language_ != heard) {
      detected_caption_language_ = heard;
      emit captionLanguageChanged();
    }
    const QString name =
        QFileInfo(displayPath(caption_job_->input)).fileName();
    const QString message = fromUtf8(status.message);
    if (!message.isEmpty())
      setCaptionStatus(current ? message
                               : QStringLiteral("%1: %2").arg(name, message));

    if (status.finished()) {
      const auto translated = std::move(caption_job_->translates);
      endCaptionJob();
      if (current)
        settleTranslation(translated);
      else
        translation_bridge_.reset();
      if (translated) {
        setCaptionStatus(!status.warning.empty() ? fromUtf8(status.warning)
                         : status.succeeded() ? QStringLiteral("Subtitles translated.")
                         : status.cancelled() ? QStringLiteral("Translation cancelled.")
                                              : QStringLiteral("Translation failed."));
        if (current && !status.warning.empty())
          setLastNotice(fromUtf8(status.warning));
        if (current && !status.succeeded() && !status.cancelled())
          showError(fromUtf8(status.error));
      } else if (status.succeeded()) {
        if (!current) {
          setCaptionStatus(QStringLiteral(
              "Captions saved, but not attached because the media changed."));
          setLastNotice(QStringLiteral("Saved captions for %1.").arg(name));
        } else {
          setCaptionStatus(QStringLiteral("Captions generated and enabled."));
          showError({});
        }
        if (!status.warning.empty()) {
          setCaptionStatus(fromUtf8(status.warning));
          setLastNotice(fromUtf8(status.warning));
        }
      } else if (status.cancelled()) {
        setCaptionStatus(QStringLiteral("Caption generation cancelled."));
      } else {
        const QString error = fromUtf8(status.error);
        setCaptionStatus(QStringLiteral("Caption generation failed."));
        const QString reason =
            error.isEmpty() ? QStringLiteral("Caption generation failed.") : error;
        showError(current ? reason
                          : QStringLiteral("Captions for %1: %2").arg(name, reason));
      }
      if (!translated && (!current || !status.succeeded()))
        caption_live_bridge_.reset();
      if (!translated && current && !status.succeeded() && subtitles_ && subtitles_->activeIsGenerated())
        selectSubtitleTrack(SubtitleSources::kOffId);
    }
  }

  if (!export_ && !caption_job_ && work_timer_) {
    work_timer_->stop();
  }
}

void PlayerController::requestVideoUpdate() {
  // While this window plays natively mpv has nothing to draw in it.
  if (native_ && native_->nativeOwnsTransport())
    return;
  if (video_item_)
    video_item_->requestDraw();
}

bool PlayerController::needsRenderContext() const {
  return engineReady() &&
         (!native_ || native_->needsFallbackRenderContext()) &&
         !requested_source_.isEmpty();
}

void PlayerController::updateDuration(double duration) {
  if (!std::isfinite(duration))
    return;
  const double old_duration = duration_;
  const double value = std::max(0.0, duration);
  if (!nearlyEqual(duration_, value)) {
    duration_ = value;
    emit durationChanged();
  }
  if (trim_out_ <= 0.0 || nearlyEqual(trim_out_, old_duration))
    setTrimOut(value);
  chapters_->setDuration(value);
}

void PlayerController::updateVideoFacts(media::MediaRational width,
                                        media::MediaRational height, bool hdr) {
  // A backend that cannot state a size must not erase one another backend
  // already stated. The single place a size is deliberately forgotten is
  // resetTimeline(), which assigns the member directly for exactly that
  // reason; every other caller is announcing a fact, and "I don't know" is
  // not one. This is what keeps the native route's Prepared answer alive
  // when the compatibility engine is initialized alongside it and reports
  // nothing, and vice versa.
  if (width.numerator <= 0 || height.numerator <= 0 || !width.denominator || !height.denominator)
    return;
  engine_video_display_size_ = {width, height};
  publishRouteState();
  if (video_hdr_ != hdr) {
    video_hdr_ = hdr;
    video_display_size_ = QSizeF(); // forces the emit below
  }
  publishVideoDisplaySize();
}

void PlayerController::attachVideoItem(MpvVideoItem *item) {
  video_item_ = item;
  if (native_)
    native_->attachSurface(item);
  if (needsRenderContext())
    requestVideoUpdate();
}

void PlayerController::detachVideoItem(MpvVideoItem *item) {
  invalidateNativeSeekIntents();
  if (native_)
    native_->detachSurface(item);
  if (video_item_ == item)
    video_item_.clear();
}

std::shared_ptr<PlayerCore> PlayerController::coreForRendering() const {
  return mpv_.core;
}

MpvTransportChange
PlayerController::assignTransport(const MpvTransport &transport) {
  const MpvTransportChange change{paused_ != transport.paused,
                                  !nearlyEqual(position_, transport.position),
                                  playing()};
  // The compatibility engine reports its own transport authoritatively.
  requested_paused_.reset();
  paused_ = transport.paused;
  idle_ = transport.idle;
  const bool was_reached = eof_reached_;
  eof_reached_ = transport.eof_reached;
  position_ = transport.position;
  noteEofEdge(was_reached);
  return change;
}

void PlayerController::publishTransport(const MpvTransportChange &change) {
  if (change.paused_changed)
    emit pausedChanged();
  if (change.position_changed)
    emit positionChanged();
  if (change.was_playing != playing())
    emit playingChanged();
}

void PlayerController::applyObservedVolume(double volume) {
  const double value = std::clamp(volume, kMinimumVolume, maximum_volume_);
  if (!nearlyEqual(volume_, value)) {
    volume_ = value;
    emit volumeChanged();
  }
}

void PlayerController::applyObservedMute(bool muted) {
  if (muted_ != muted) {
    muted_ = muted;
    emit mutedChanged();
  }
}

void PlayerController::applyObservedRate(double rate) {
  if (!nearlyEqual(rate_, rate)) {
    rate_ = rate;
    emit rateChanged();
  }
}

void PlayerController::applyObservedSubtitleText(const QString &text) {
  // The compatibility route's feed into the shared overlay. mpv reports the
  // line with its own markup already resolved, so nothing here has to
  // re-parse ASS or SRT: that work only exists on the native route.
  mpv_subtitle_text_ = text;
  if (subtitles_ && subtitles_->activeIsGenerated())
    return;
  const auto *source = subtitles_ ? subtitles_->find(subtitles_->activeId()) : nullptr;
  if (source && !source->isBitmap())
    publishSubtitleText(text);
  else
    publishSubtitleText({});
}

void PlayerController::updatePause(bool paused) {
  // The engine has caught up with the request once it reports that state; a
  // report of the older state is the round trip still in flight.
  if (requested_paused_ == paused)
    requested_paused_.reset();
  const bool was_playing = playing();
  if (paused_ != paused) {
    paused_ = paused;
    emit pausedChanged();
  }
  if (was_playing != playing())
    emit playingChanged();
}

void PlayerController::updateIdle(bool idle) {
  const bool was_playing = playing();
  if (idle_ == idle)
    return;
  idle_ = idle;
  if (was_playing != playing())
    emit playingChanged();
}

void PlayerController::updateEof(bool eof_reached) {
  const bool was_playing = playing();
  if (eof_reached_ == eof_reached)
    return;
  eof_reached_ = eof_reached;
  if (was_playing != playing())
    emit playingChanged();
  noteEofEdge(!eof_reached);
}

void PlayerController::noteEofEdge(bool was_reached) {
  if (was_reached || !eof_reached_ || !play_intent_ || source_.isEmpty())
    return;
  // The engine paused itself at the end: from here a drag to the end while
  // paused is not a play-through, until play() or an open says otherwise.
  play_intent_ = false;
  QMetaObject::invokeMethod(
      this, [this, source = source_, revision = transport_revision_] {
        if (revision != transport_revision_)
          return;
        if (loopWrapsAtEnd())
          play(); // From the loop's start (replayPosition).
        else
          emit endReached(source);
      },
      Qt::QueuedConnection);
}

void PlayerController::updateLoading(bool loading) {
  // Only the end of an open is reported; the start is open() itself.
  const auto *opening = std::get_if<MediaOpening>(&media_phase_);
  if (!loading && opening) {
    setMediaPhase(MediaLoaded{opening->audio_switch});
    finishNativeAudioSwitch();
    refreshAudioTracks();
    // A list built while loading (mpv's FILE_LOADED) still waits for its files.
    if (subtitle_list_built_ && subtitle_list_built_->source == source_ &&
        subtitle_list_built_->native == nativeRouteActive())
      attachSidecarSubtitles();
    // An output-device change made while this open (or a track switch's
    // re-open) was in flight was deferred by setAudioOutput: apply it now.
    if (nativeRouteActive() && native_->sessionOutput() != native_output_)
      setAudioOutput(mpv_audio_device_, native_output_.device);
  }
}

void PlayerController::setMediaPhase(MediaPhase phase) {
  const bool was_loading = loading();
  media_phase_ = std::move(phase);
  if (was_loading != loading())
    emit loadingChanged();
}

bool PlayerController::claimableFor(const QUrl &source) const {
  if (std::holds_alternative<MediaEmpty>(media_phase_))
    return true;
  if (const auto *opening = std::get_if<MediaOpening>(&media_phase_))
    return opening->requested == source;
  return false;
}

void PlayerController::updateSource(const QUrl &source) {
  const bool had_media = hasMedia();
  if (source_ == source)
    return;
  source_ = source;
  if (source_.isEmpty())
    setMediaPhase(MediaEmpty{});
  else if (std::holds_alternative<MediaEmpty>(media_phase_))
    setMediaPhase(MediaLoaded{});
  resetSubtitlesForMediaChange();
  // The file's chapters are read whichever route ends up playing it; mpv's
  // own list arrives separately (refreshEngineChapters).
  chapters_->reset(source_.isEmpty() ? std::nullopt : localPath(source_));
  resetAudioTracksForMediaChange();
  chosen_caption_language_.reset();
  detected_caption_language_ = {};
  emit captionLanguageChanged();
  clearAbLoop();
  restoreRememberedLoop();
  setSubtitleDelay(0.0);
  restoreRememberedDelay();
  setAudioDelay(0.0);
  restoreRememberedTransform();
  setDeinterlace(false);
  publishRouteState();
  emit sourceChanged();
  if (had_media != hasMedia()) {
    emit hasMediaChanged();
    requestVideoUpdate();
  }
}

void PlayerController::updateMediaTitle(const QString &title) {
  if (media_title_ == title)
    return;
  media_title_ = title;
  emit mediaTitleChanged();
}

void PlayerController::resetTimeline() {
  updatePosition(0.0);
  if (!nearlyEqual(duration_, 0.0)) {
    duration_ = 0.0;
    emit durationChanged();
  }
  native_seek_ceiling_ = 0.0;
  // The one place a display size is deliberately forgotten (see
  // updateVideoFacts, which refuses to publish an empty one). Every
  // media transition routes through here, so the previous file's aspect
  // cannot outlive it into the next open's window geometry.
  if (!video_display_size_.isEmpty() || video_hdr_) {
    video_display_size_ = QSizeF();
    exact_video_display_size_ = {};
    engine_video_display_size_ = {};
    video_hdr_ = false;
    emit videoDisplaySizeChanged();
  }
  if (!nearlyEqual(trim_in_, 0.0)) {
    trim_in_ = 0.0;
    emit trimInChanged();
  }
  if (!nearlyEqual(trim_out_, 0.0)) {
    trim_out_ = 0.0;
    emit trimOutChanged();
  }
  // Export retiming is a per-file editorial choice, not a preference: a new
  // media is a new edit, so it returns to "no retiming" alongside the trim
  // points it belongs with rather than carrying over silently.
  if (!nearlyEqual(export_speed_, 1.0)) {
    export_speed_ = 1.0;
    emit exportSpeedChanged();
    emit exportStreamCopiesChanged();
  }
  // Same rule for the crop rectangle, and for the same reason with more
  // force: a rectangle is drawn against one shot's framing and is meaningless
  // -- not merely stale -- over the next file's. The FORMAT deliberately does
  // NOT reset here: "I export WebM" is a standing preference about where the
  // file is going, not a statement about this particular clip.
  if (crop_.active()) {
    crop_ = ::wam::CropRect{};
    emit cropChanged();
    emit exportStreamCopiesChanged();
  }
  if (!export_preserve_pitch_) {
    export_preserve_pitch_ = true;
    emit exportPreservePitchChanged();
  }
}

void PlayerController::setLastError(const QString &error) {
  // A window on its way out has no user left to tell. See beginTeardown().
  if (tearing_down_)
    return;
  if (!error.isEmpty() && loading()) {
    failOpen(error);
    return;
  }
  showError(error);
}

void PlayerController::failOpen(const QString &error) {
  if (tearing_down_)
    return;
  // Named before the player lets go of it.
  const auto *opening = std::get_if<MediaOpening>(&media_phase_);
  const QUrl file = opening ? opening->requested : source_.isEmpty() ? requested_source_ : source_;
  const QString name = fallbackTitle(file);
  pending_dropped_subtitles_.clear();
  updateSource({});
  updateMediaTitle({});
  resetTimeline();
  updatePause(true);
  updateIdle(true);
  showError(error, name);
}

void PlayerController::showError(const QString &error, const QString &unopened_file) {
  if (tearing_down_)
    return;
  if (!error.isEmpty())
    qWarning().noquote() << "WAM:" << error;
  last_error_file_ = unopened_file;
  if (last_error_ == error) {
    // Error dialogs are action feedback, not merely state reflection. Emit
    // again so retrying an invalid operation never fails silently.
    if (!error.isEmpty())
      emit lastErrorChanged();
    return;
  }
  last_error_ = error;
  emit lastErrorChanged();
}

void PlayerController::announce(const QString &notice, const QString &action) {
  if (!notice.isEmpty())
    qInfo().noquote() << "WAM:" << notice;
  last_notice_action_ = action;
  if (last_notice_ == notice) {
    // Same treatment as setLastError: a repeated notice (e.g. the same
    // fallback text on a second file) still has to re-trigger the toast, not
    // be swallowed as an unchanged property.
    if (!notice.isEmpty())
      emit lastNoticeChanged();
    return;
  }
  last_notice_ = notice;
  emit lastNoticeChanged();
}

} // namespace wam::qt
