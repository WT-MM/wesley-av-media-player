#pragma once

// PlayerControllerTestAccess: the one test friend of PlayerController,
// PlayerCore and MpvEngine (each declares it). Lifted unchanged from
// tests/player_controller_lazy_test.cpp so property tests drive the same
// controller over the same injected fake mpv runtime
// (tests/fakes/mpv_runtime). Link like that test: wam_app_test_seams plus
// the mpv integration target.

#include "../fakes/mpv_runtime/injected_mpv_runtime.hpp"
#include "qt/player_controller.hpp"
#include "qt/player_core_p.hpp"

#include <QString>
#include <QTimer>
#include <QUrl>

#include <mpv/client.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace wam::qt {

// PlayerController grants this test-only accessor friendship. Keeping the
// seam here avoids exposing the private PlayerCore lifetime boundary to QML or
// to shipping code.
class PlayerControllerTestAccess final {
 public:
  static void setVideoFacts(PlayerController& controller, media::MediaDisplaySize size,
                            bool hdr = false) {
    controller.updateVideoFacts(size.width, size.height, hdr);
  }
  static void resetTimeline(PlayerController& controller) { controller.resetTimeline(); }
  static SubtitleSources &subtitles(PlayerController &controller) { return *controller.subtitles_; }
  // As when the route that plays the file has listed its tracks.
  static void listSubtitles(PlayerController &controller, bool native, std::vector<SubtitleSources::Source> tracks) {
    controller.listSubtitleSources(native, false, [&] { controller.subtitles_->setEmbeddedTracks(std::move(tracks)); });
  }
  static void setSource(PlayerController &controller, const QUrl &source) {
    controller.updateSource(source);
  }

  static void setTranslator(PlayerController &controller, std::shared_ptr<::wam::Translator> translator) {
    controller.translator_ = std::move(translator);
  }

  static void setActiveAudioTrack(PlayerController &controller, int track,
                                  const QString &language = {}) {
    controller.audio_tracks_.assign(static_cast<std::size_t>(track) + 1, {});
    for (std::size_t i = 0; i < controller.audio_tracks_.size(); ++i)
      controller.audio_tracks_[i].stream = "a:" + std::to_string(i);
    controller.audio_tracks_.back().language = language;
    controller.active_audio_track_ = track;
  }

  static std::shared_ptr<const ::wam::playback::mpv::MpvRuntime> runtime() {
    static const auto injected =
        ::wam::playback::mpv::makeInjectedLinkedMpvRuntime();
    return injected;
  }

  static bool provisionRuntime(PlayerController &controller,
                               std::shared_ptr<const ::wam::playback::mpv::MpvRuntime> with = runtime()) {
    return controller.engineReady() || controller.mpv_.provisioned() ||
           controller.mpv_.provision(std::move(with));
  }

  static std::shared_ptr<PlayerCore> core(const PlayerController &controller) {
    return controller.mpv_.core;
  }

  static bool hasReadyApi(const PlayerController &controller) {
    return controller.mpv_.core && controller.mpv_.core->readyApi() != nullptr;
  }

  static void drainMpvEvents(PlayerController &controller) {
    controller.mpv_.drainMpvEvents();
  }

  static RenderTicket makeRendererReady(PlayerController &controller) {
    const auto creating = controller.mpv_.core->render_lifecycle_.beginCreation();
    if (!creating)
      return {};
    const auto ready =
        controller.mpv_.core->render_lifecycle_.completeCreation(*creating, true);
    return ready.value_or(RenderTicket{});
  }

  static RenderTicket makeRendererFailed(PlayerController &controller) {
    const auto creating = controller.mpv_.core->render_lifecycle_.beginCreation();
    if (!creating)
      return {};
    const auto failed =
        controller.mpv_.core->render_lifecycle_.completeCreation(*creating, false);
    return failed.value_or(RenderTicket{});
  }

  static RenderTicket invalidateRenderer(PlayerController &controller) {
    return controller.mpv_.core->render_lifecycle_.invalidate().value_or(
        RenderTicket{});
  }

  static bool retryRenderer(PlayerController &controller) {
    return controller.mpv_.core->render_lifecycle_.retryFailure();
  }

  static void seedOpenAttempt(PlayerController &controller, const QUrl &source,
                              std::uint64_t serial,
                              std::uint64_t attempt_id,
                              RenderTicket ticket) {
    controller.request_serial_ = serial;
    controller.requested_source_ = source;
    controller.mpv_.lineage.pending_open = MpvEngine::PendingOpen{
        source, serial,
        PlayerController::OpenAttempt{attempt_id, serial, ticket.stamp, -1}};
  }

  // The router hands `source`, which was playing audio track `active` of these
  // (AudioTrackInfo::stream), to mpv: the options mpv opens it with.
  static QByteArray handOver(PlayerController &controller, const QUrl &source,
                             const std::vector<std::string> &streams, int active) {
    setSource(controller, source);
    controller.audio_tracks_.assign(streams.size(), {});
    for (std::size_t i = 0; i < streams.size(); ++i)
      controller.audio_tracks_[i].stream = streams[i];
    controller.active_audio_track_ = active;
    controller.initial_audio_choice_ = false;
    if (!controller.beginRoutedFallbackOpen(source, 1, 1, 1, false, PlaybackSourceClass::BufferedLocal))
      return "refused";
    return MpvEngine::fileOptions(*controller.mpv_.lineage.pending_open->routed);
  }

  static void observeOpenReply(PlayerController &controller, std::uint64_t id,
                               int error = 0) {
    controller.mpv_.observeOpenCommandReply(id, error);
  }

  static void completeOpenAttempt(PlayerController &controller,
                                  std::uint64_t attempt_id, int error = 0) {
    controller.mpv_.handleOpenCommandReply(attempt_id, error);
  }

  static void renderInvalidated(PlayerController &controller,
                                RenderTicket retired) {
    controller.mpv_.handleRenderInvalidated(retired.stamp);
  }

  static void renderFailed(PlayerController &controller, const QString &error,
                           RenderTicket failed) {
    controller.mpv_.handleRenderInitializationFailure(error, failed.stamp);
  }

  static bool hasPendingOpen(const PlayerController &controller) {
    return controller.mpv_.lineage.pending_open.has_value();
  }

  static QUrl pendingSource(const PlayerController &controller) {
    return controller.mpv_.lineage.pending_open
               ? controller.mpv_.lineage.pending_open->source
               : QUrl{};
  }

  static std::uint64_t activeAttempt(const PlayerController &controller) {
    return controller.mpv_.lineage.openAttempt()
               ? controller.mpv_.lineage.openAttempt()->id
               : 0;
  }

  static bool hasCommittedOpen(const PlayerController &controller) {
    return controller.mpv_.lineage.committed_open.has_value();
  }

  static bool hasRenderRecovery(const PlayerController &controller) {
    return (controller.mpv_.lineage.recovery() != nullptr);
  }

  static bool hasStartupPlaybackSync(const PlayerController &controller) {
    return (controller.mpv_.lineage.startup() != nullptr);
  }

  static bool startupPlaybackSyncQueued(
      const PlayerController &controller) {
    return controller.mpv_.lineage.startup() &&
           std::holds_alternative<MpvEngine::StartupCompletionQueued>(
               controller.mpv_.lineage.startup()->phase);
  }

  static bool startupPlaybackIntendsPause(
      const PlayerController &controller) {
    return controller.mpv_.lineage.startup() &&
           controller.mpv_.lineage.startup()->intended_paused;
  }

  static bool startupPositionOverridden(
      const PlayerController &controller) {
    return controller.mpv_.lineage.startup() &&
           controller.mpv_.lineage.startup()->intended_position;
  }

  static double startupIntendedPosition(
      const PlayerController &controller) {
    return controller.mpv_.lineage.startup() &&
                   controller.mpv_.lineage.startup()->intended_position
               ? *controller.mpv_.lineage.startup()->intended_position
               : -1.0;
  }

  static bool startupAcceptsLiveState(
      const PlayerController &controller, bool paused, bool idle,
      std::optional<bool> eof_reached) {
    if (!controller.mpv_.lineage.startup())
      return false;
    return MpvEngine::livePlaybackStateMatches(
        controller.mpv_.lineage.startup()->intended_paused,
        MpvEngine::LivePlaybackState{paused, idle, eof_reached,
                                            std::nullopt, std::nullopt});
  }

  static void reconcileStartupPlaybackState(
      PlayerController &controller, bool paused, bool idle,
      std::optional<bool> eof_reached, std::optional<double> position,
      std::optional<double> duration) {
    controller.mpv_.reconcileStartupPlaybackSync(
        MpvEngine::LivePlaybackState{paused, idle, eof_reached,
                                            position, duration});
  }

  static double recoveryPosition(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() ? controller.mpv_.lineage.recovery()->position
                                       : -1.0;
  }

  static bool recoveryPaused(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() && controller.mpv_.lineage.recovery()->paused;
  }

  static bool recoveryPlaybackRestarted(
      const PlayerController &controller) {
    if (!controller.mpv_.lineage.recovery())
      return false;
    return std::visit(
        [](const auto &phase) {
          if constexpr (std::is_same_v<std::decay_t<decltype(phase)>,
                                       MpvEngine::RecoveryAwaitingGeneration>)
            return false;
          else
            return phase.playback_restarted;
        },
        controller.mpv_.lineage.recovery()->phase);
  }

  static bool recoveryCompletionQueued(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->restoring() &&
           controller.mpv_.lineage.recovery()->restoring()->completion_token;
  }

  static bool recoveryTransportRestored(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->restoring() &&
           controller.mpv_.lineage.recovery()->restoring()->step ==
               MpvEngine::RestoreStep::Done;
  }

  static bool recoveryIsVideoReselect(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->mode ==
               PlayerController::RenderRecoveryMode::VideoReselect;
  }

  static bool recoveryIsFullReload(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->mode ==
               PlayerController::RenderRecoveryMode::FullReload;
  }

  static bool recoveryIsNoReselection(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->mode ==
               PlayerController::RenderRecoveryMode::NoReselection;
  }

  static std::size_t recoverySubtitleCount(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->external_subtitles.size()
               : 0;
  }

  static std::int64_t recoveryAudioTrack(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->audio_track_id
               : -1;
  }

  static std::int64_t recoveryVideoTrack(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->video_track_id
               : -1;
  }

  static bool recoveryTrackSnapshotProven(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->track_snapshot_proven;
  }

  static std::int64_t recoverySubtitleTrack(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->subtitle_track_id
               : -1;
  }

  static bool hasRecoveryAttempt(const PlayerController &controller) {
    return controller.mpv_.lineage.recoveryAttempt() != nullptr;
  }

  static bool recoveryAttemptIsVideoReselect(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recoveryAttempt() &&
           controller.mpv_.lineage.recoveryAttempt()->mode ==
               PlayerController::RenderRecoveryMode::VideoReselect;
  }

  static bool recoveryAttemptIsFullReload(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recoveryAttempt() &&
           controller.mpv_.lineage.recoveryAttempt()->mode ==
               PlayerController::RenderRecoveryMode::FullReload;
  }

  static std::uint64_t recoveryAttemptId(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recoveryAttempt()
               ? controller.mpv_.lineage.recoveryAttempt()->id
               : 0;
  }

  static void completeRecoveryAttempt(PlayerController &controller,
                                      std::uint64_t attempt_id,
                                      int error = 0) {
    controller.mpv_.handleRenderRecoveryCommandReply(attempt_id, error);
  }

  static bool flush(PlayerController &controller, RenderTicket ticket) {
    return controller.mpv_.flushPendingOpen(ticket.stamp);
  }

  static bool initializeEngine(PlayerController &controller) {
    return provisionRuntime(controller) &&
           controller.initializePlaybackEngine();
  }

  static void seedCommittedMedia(PlayerController &controller,
                                 const QUrl &source,
                                 std::uint64_t serial,
                                 RenderTicket ticket,
                                 std::int64_t playlist_entry_id,
                                 std::int64_t video_track_id,
                                 std::int64_t audio_track_id,
                                 std::int64_t subtitle_track_id,
                                 bool has_audio_track) {
    controller.request_serial_ = serial;
    controller.requested_source_ = source;
    controller.source_ = source;
    controller.mpv_.lineage.pending_open.reset();
    controller.mpv_.lineage.committed_open = PlayerController::OpenAttempt{
        1, serial, ticket.stamp, playlist_entry_id};
    controller.mpv_.lineage.committed_entry_source = source;
    controller.mpv_.lineage.committed_playlist_position = 0;
    controller.mpv_.lineage.entry_events = MpvEngine::EntryActive{playlist_entry_id};
    controller.mpv_.lineage.selected_video_track_id = video_track_id;
    controller.mpv_.lineage.selected_audio_track_id = audio_track_id;
    controller.mpv_.lineage.selected_subtitle_track_id = subtitle_track_id;
    controller.mpv_.lineage.selected_tracks_playlist_entry_id = playlist_entry_id;
    controller.mpv_.lineage.current_file_has_audio_track = has_audio_track;
  }

  static void seedAttachedSubtitle(PlayerController &controller,
                                   const std::filesystem::path &path) {
    controller.mpv_.lineage.attached_subtitle_files.push_back(path);
  }

  static std::size_t attachedSubtitleCount(
      const PlayerController &controller) {
    return controller.mpv_.lineage.attached_subtitle_files.size();
  }

  static void clearTrackSnapshot(PlayerController &controller) {
    controller.mpv_.lineage.selected_tracks_playlist_entry_id = -1;
    controller.mpv_.lineage.current_file_has_audio_track.reset();
  }

  static void setCommittedEntrySource(PlayerController &controller,
                                      const QUrl &source) {
    controller.mpv_.lineage.committed_entry_source = source;
  }

  static QUrl recoveryReloadSource(const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->reload_source
               : QUrl{};
  }

  static std::int64_t recoveryPlaylistPosition(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery()
               ? controller.mpv_.lineage.recovery()->playlist_position
               : -1;
  }

  static bool recoveryPreservesPlaylistContext(
      const PlayerController &controller) {
    return controller.mpv_.lineage.recovery() &&
           controller.mpv_.lineage.recovery()->preserve_playlist_context;
  }

  static void setCommittedPlaylistPosition(PlayerController &controller,
                                           std::int64_t position) {
    controller.mpv_.lineage.committed_playlist_position = position;
  }

  static std::uint64_t seedFullReloadAttempt(
      PlayerController &controller, RenderTicket ticket,
      std::int64_t playlist_entry_id, bool restarted_playlist_entry) {
    if (!controller.mpv_.lineage.recovery())
      return 0;
    constexpr std::uint64_t attempt_id = 991;
    controller.mpv_.lineage.recovery()->phase =
        MpvEngine::RecoveryCommandInFlight{
            MpvEngine::RenderRecoveryAttempt{
                attempt_id,
                controller.request_serial_,
                ticket.stamp,
                playlist_entry_id,
                PlayerController::RenderRecoveryMode::FullReload,
                playlist_entry_id,
                restarted_playlist_entry}};
    return attempt_id;
  }

  static void finishRecoveryForTest(PlayerController &controller,
                                    RenderTicket ticket) {
    if (controller.mpv_.lineage.committed_open)
      controller.mpv_.lineage.committed_open->render_stamp = ticket.stamp;
    controller.mpv_.lineage.endRecovery();
  }

  static std::int64_t authoritativePlaylistEntry(
      std::int64_t live_entry, std::int64_t captured_start_entry) {
    return MpvEngine::authoritativePlaylistEntry(
        live_entry, captured_start_entry);
  }

  static void seedCommittedRecovery(PlayerController &controller,
                                    const QUrl &source,
                                    std::uint64_t serial,
                                    RenderTicket ticket,
                                    std::int64_t playlist_entry_id,
                                    double position, bool paused) {
    seedCommittedMedia(controller, source, serial, ticket, playlist_entry_id,
                       -1, 1, 0, true);
    PlayerController::RenderRecovery recovery;
    recovery.request_serial = serial;
    recovery.position = position;
    recovery.paused = paused;
    recovery.track_snapshot_proven = true;
    recovery.acceptGeneration(ticket.stamp);
    controller.mpv_.lineage.settle = std::move(recovery);
    controller.position_ = position;
    controller.updatePause(paused);
  }

  static void startFile(PlayerController &controller,
                        std::int64_t playlist_entry_id) {
    controller.mpv_.handleStartFile(playlist_entry_id);
  }

  static void playbackReady(PlayerController &controller,
                            bool file_loaded = false) {
    controller.mpv_.handlePlaybackReady(file_loaded);
  }

  static bool hasScrub(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_.has_value();
  }

  static const MpvEngine::ScrubSlotInFlight *
  scrubInFlight(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_
               ? std::get_if<MpvEngine::ScrubSlotInFlight>(
                     &controller.mpv_.scrub_seek_->slot)
               : nullptr;
  }

  static std::uint64_t scrubCommand(const PlayerController &controller) {
    return controller.mpv_.scrubCommandInFlight().value_or(0);
  }

  static double scrubTarget(const PlayerController &controller) {
    const auto *in_flight = scrubInFlight(controller);
    return in_flight ? in_flight->target : -1.0;
  }

  static std::optional<double>
  scrubPendingTarget(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_
               ? controller.mpv_.scrub_seek_->pending_target
               : std::nullopt;
  }

  static bool scrubIntendsPause(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_ && controller.mpv_.scrub_seek_->intended_paused;
  }

  static bool scrubFinal(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_ &&
           controller.mpv_.scrub_seek_->phase == MpvEngine::ScrubPhase::Released;
  }

  static bool scrubCommandExact(const PlayerController &controller) {
    const auto *in_flight = scrubInFlight(controller);
    return in_flight && in_flight->exact;
  }

  static const char *scrubCommandMode(const PlayerController &controller) {
    return MpvEngine::scrubSeekMode(scrubCommandExact(controller));
  }

  static QTimer *scrubTimeoutTimer(const PlayerController &controller) {
    return controller.mpv_.scrub_timeout_timer_;
  }

  static bool scrubTimeoutActive(const PlayerController &controller) {
    return controller.mpv_.scrub_timeout_timer_ &&
           controller.mpv_.scrub_timeout_timer_->isActive();
  }

  static std::uint64_t scrubTimeoutCommand(
      const PlayerController &controller) {
    return controller.mpv_.scrub_timeout_key_
               ? controller.mpv_.scrub_timeout_key_->command
               : 0;
  }

  static bool scrubTimeoutOwnsActiveCommand(
      const PlayerController &controller) {
    const auto &key = controller.mpv_.scrub_timeout_key_;
    return controller.mpv_.scrub_seek_ && scrubTimeoutActive(controller) && key &&
           key->gesture == controller.mpv_.scrub_seek_->gesture &&
           key->request_serial == controller.mpv_.scrub_seek_->request_serial &&
           key->command == scrubCommand(controller);
  }

  static bool scrubSeekStarted(const PlayerController &controller) {
    const auto *in_flight = scrubInFlight(controller);
    return in_flight &&
           in_flight->progress != MpvEngine::ScrubSlotInFlight::Progress::Issued;
  }

  static bool scrubAbortPending(const PlayerController &controller) {
    return controller.mpv_.scrub_seek_ &&
           std::holds_alternative<MpvEngine::ScrubSlotAborting>(
               controller.mpv_.scrub_seek_->slot);
  }

  static void scrubCommandReply(PlayerController &controller,
                                std::uint64_t command, int error = 0) {
    controller.mpv_.handleScrubCommandReply(command, error);
  }

  static void scrubSeekStarted(PlayerController &controller) {
    controller.mpv_.noteSeekStarted();
  }

  static void scrubRestart(PlayerController &controller,
                           double authoritative_position) {
    auto *in_flight = const_cast<MpvEngine::ScrubSlotInFlight *>(
        scrubInFlight(controller));
    if (!in_flight)
      return;
    in_flight->landed = authoritative_position;
    in_flight->progress = MpvEngine::ScrubSlotInFlight::Progress::Restarted;
    controller.mpv_.maybeCompleteScrubSeek();
  }

  static void scrubPlaybackRestart(PlayerController &controller) {
    controller.mpv_.handleScrubPlaybackRestart();
  }

  static void scrubObservedPosition(PlayerController &controller,
                                    double position) {
    controller.mpv_.applyObservedPosition(position);
  }

  static void scrubTimeout(PlayerController &controller,
                           std::uint64_t command) {
    if (!controller.mpv_.scrub_seek_)
      return;
    const MpvEngine::ScrubTimeoutKey key{controller.mpv_.scrub_seek_->gesture,
                                         controller.mpv_.scrub_seek_->request_serial,
                                         command};
    if (controller.mpv_.scrub_timeout_key_ &&
        controller.mpv_.scrub_timeout_key_->command == command)
      controller.mpv_.cancelScrubTimeout();
    controller.mpv_.handleScrubTimeout(key);
  }

  static void scrubFinish(PlayerController &controller,
                          bool restore_transport) {
    controller.mpv_.finishScrubGesture(restore_transport);
  }

  static bool beginNativeScrub(PlayerController &controller) {
    return controller.beginNativeScrubIntent();
  }

  static bool previewNativeScrub(PlayerController &controller,
                                 double target) {
    auto intent = controller.makeNativePreviewIntent(target);
    if (!intent)
      return false;
    controller.dispatchNativePreviewIntent(
        *intent, nullptr,
        [](void *, const PlayerController::NativePreviewIntent &) noexcept {
          return PlayerController::NativePreviewSubmission::Accepted;
        });
    return true;
  }

  struct NativePreviewProbe {
    PlayerController::NativePreviewSubmission result{
        PlayerController::NativePreviewSubmission::Accepted};
    unsigned submissions{0};
    std::vector<std::uint64_t> requests;
    std::vector<double> targets;
    PlayerController *reenterController{nullptr};
    double reenterTarget{0.0};
    bool reentered{false};
    PlayerController *presentController{nullptr};
    bool presentDuringSubmit{false};
    double presentedActual{0.0};
    bool presentedDuringSubmitAccepted{false};
    PlayerController *failController{nullptr};
    bool failDuringSubmit{false};
    bool failedDuringSubmitAccepted{false};
    std::uint64_t *eventSequence{nullptr};
    std::vector<std::uint64_t> submittedAt;
  };

  struct NativePreviewDemandProbe {
    std::uint64_t eventSequence{0};
    std::vector<std::uint64_t> requests;
    std::vector<double> targets;
    std::vector<std::uint64_t> observedAt;
  };

  static void observeNativePreviewDemand(
      void *context,
      const PlayerController::NativePreviewIntent &request) noexcept {
    auto &capture = *static_cast<NativePreviewDemandProbe *>(context);
    capture.requests.push_back(request.request);
    capture.targets.push_back(request.target);
    capture.observedAt.push_back(++capture.eventSequence);
  }

  static PlayerController::NativePreviewSubmission submitNativePreviewProbe(
      void *context,
      const PlayerController::NativePreviewIntent &request) noexcept {
    auto &capture = *static_cast<NativePreviewProbe *>(context);
    ++capture.submissions;
    capture.requests.push_back(request.request);
    capture.targets.push_back(request.target);
    if (capture.eventSequence != nullptr)
      capture.submittedAt.push_back(++*capture.eventSequence);
    if (capture.reenterController != nullptr && !capture.reentered) {
      capture.reentered = true;
      static_cast<void>(submitNativePreview(*capture.reenterController,
                                            capture.reenterTarget, capture));
    }
    if (capture.presentDuringSubmit && capture.presentController != nullptr) {
      capture.presentDuringSubmit = false;
      capture.presentedDuringSubmitAccepted =
          capture.presentController->completeNativePreviewPresented(
              request.gesture, request.request, capture.presentedActual,
              &capture, &submitNativePreviewProbe);
    }
    if (capture.failDuringSubmit && capture.failController != nullptr) {
      capture.failDuringSubmit = false;
      capture.failedDuringSubmitAccepted =
          capture.failController->completeNativePreviewFailed(
              request.gesture, request.request, &capture,
              &submitNativePreviewProbe);
    }
    return capture.result;
  }

  static void installPublicNativePreviewSeam(
      PlayerController &controller, NativePreviewProbe &submissions,
      NativePreviewDemandProbe &demands) {
    controller.native_preview_test_submit_context_ = &submissions;
    controller.native_preview_test_submitter_ = &submitNativePreviewProbe;
    controller.native_preview_test_demand_context_ = &demands;
    controller.native_preview_test_demand_observer_ =
        &observeNativePreviewDemand;
    submissions.eventSequence = &demands.eventSequence;
  }

  static void clearPublicNativePreviewSeam(PlayerController &controller) {
    controller.native_preview_test_submit_context_ = nullptr;
    controller.native_preview_test_submitter_ = nullptr;
    controller.native_preview_test_demand_context_ = nullptr;
    controller.native_preview_test_demand_observer_ = nullptr;
  }

  static bool submitNativePreview(PlayerController &controller, double target,
                                  NativePreviewProbe &probe) {
    auto intent = controller.makeNativePreviewIntent(target);
    if (!intent)
      return false;
    controller.dispatchNativePreviewIntent(*intent, &probe,
                                           &submitNativePreviewProbe);
    return true;
  }

  static void rejectNativePreview(NativePreviewProbe &probe) {
    probe.result = PlayerController::NativePreviewSubmission::Rejected;
  }

  static void acceptNativePreview(NativePreviewProbe &probe) {
    probe.result = PlayerController::NativePreviewSubmission::Accepted;
  }

  static void replaceNativePreview(NativePreviewProbe &probe) {
    probe.result = PlayerController::NativePreviewSubmission::Replaced;
  }

  static void staleNativePreview(NativePreviewProbe &probe) {
    probe.result = PlayerController::NativePreviewSubmission::Stale;
  }

  static bool presentNativePreview(PlayerController &controller,
                                   std::uint64_t gesture,
                                   std::uint64_t request,
                                   double actual,
                                   NativePreviewProbe *probe = nullptr) {
    return controller.completeNativePreviewPresented(
        gesture, request, actual, probe,
        probe != nullptr ? &submitNativePreviewProbe : nullptr);
  }

  static bool failNativePreview(PlayerController &controller,
                                std::uint64_t gesture,
                                std::uint64_t request,
                                NativePreviewProbe *probe = nullptr) {
    return controller.completeNativePreviewFailed(
        gesture, request, probe,
        probe != nullptr ? &submitNativePreviewProbe : nullptr);
  }

  static void publishNativeMainPosition(PlayerController &controller,
                                        double position) {
    controller.publishNativeMainPosition(position);
  }

  static std::uint64_t nativePreviewRequest(
      PlayerController &controller) {
    const auto *scrub = controller.nativeScrub();
    return scrub ? scrub->latest_preview_request : 0;
  }

  static std::uint64_t nativeDispatchedPreviewRequest(
      PlayerController &controller) {
    const auto *scrub = controller.nativeScrub();
    return scrub ? scrub->in_flight_preview.value_or(0) : 0;
  }

  static bool endNativeScrub(PlayerController &controller, double target) {
    auto intent = controller.finishNativeScrubIntent(target);
    if (!intent)
      return false;
    return controller.dispatchNativeSeekIntent(
               *intent, &controller,
               [](void *, const PlayerController::NativeSeekIntent &) noexcept {
                 return PlayerController::NativeSeekSubmission::Accepted;
               }) == PlayerController::NativeSeekDispatch::Consumed;
  }

  static bool stageNativeSeek(PlayerController &controller, double target) {
    auto intent = controller.makeNativeSeekIntent(target);
    if (!intent)
      return false;
    return controller.dispatchNativeSeekIntent(
               *intent, &controller,
               [](void *, const PlayerController::NativeSeekIntent &) noexcept {
                 return PlayerController::NativeSeekSubmission::Accepted;
               }) == PlayerController::NativeSeekDispatch::Consumed;
  }

  struct NativeSeekProbe {
    PlayerController::NativeSeekSubmission result{
        PlayerController::NativeSeekSubmission::Accepted};
    unsigned submissions{0};
    std::uint64_t gesture{0};
    std::uint64_t request{0};
    double target{0.0};
    bool intended_paused{true};
    bool complete_during_submit{false};
    bool fail_during_submit{false};
    PlayerController *controller{nullptr};
    bool nest_during_submit{false};
    double nested_target{0.0};
    NativeSeekProbe *nested_probe{nullptr};
  };

  static void acceptNativeSubmission(NativeSeekProbe &probe) {
    probe.result = PlayerController::NativeSeekSubmission::Accepted;
  }

  static void rejectNativeSubmission(NativeSeekProbe &probe) {
    probe.result = PlayerController::NativeSeekSubmission::Rejected;
  }

  static void useCompatibilitySubmission(NativeSeekProbe &probe) {
    probe.result = PlayerController::NativeSeekSubmission::Compatibility;
  }

  static void completeNativeSubmissionSynchronously(
      NativeSeekProbe &probe, PlayerController &controller) {
    probe.controller = &controller;
    probe.complete_during_submit = true;
  }

  static void failNativeSubmissionSynchronously(
      NativeSeekProbe &probe, PlayerController &controller) {
    probe.controller = &controller;
    probe.fail_during_submit = true;
  }

  static void nestNativeSubmissionSynchronously(
      NativeSeekProbe &probe, PlayerController &controller,
      double target, NativeSeekProbe &nested_probe) {
    probe.controller = &controller;
    probe.nest_during_submit = true;
    probe.nested_target = target;
    probe.nested_probe = &nested_probe;
  }

  static bool submitNativeSeek(PlayerController &controller, double target,
                               NativeSeekProbe &probe) {
    auto intent = controller.makeNativeSeekIntent(target);
    if (!intent)
      return false;
    return controller.dispatchNativeSeekIntent(
               *intent, &probe,
               [](void *context,
                  const PlayerController::NativeSeekIntent &request) noexcept {
                 auto &capture =
                     *static_cast<NativeSeekProbe *>(context);
                 ++capture.submissions;
                 capture.gesture = request.gesture;
                 capture.request = request.request;
                 capture.target = request.target;
                 capture.intended_paused = request.intended_paused;
                 if (capture.complete_during_submit && capture.controller) {
                   static_cast<void>(
                       capture.controller->acceptNativeCommitReady(
                           request.gesture, request.request, request.target));
                 }
                 if (capture.fail_during_submit && capture.controller) {
                   capture.controller->nativeCommitFailed(
                       request.gesture, request.request);
                 }
                 if (capture.nest_during_submit && capture.controller &&
                     capture.nested_probe) {
                   PlayerControllerTestAccess::submitNativeSeek(
                       *capture.controller, capture.nested_target,
                       *capture.nested_probe);
                 }
                 return capture.result;
               }) == PlayerController::NativeSeekDispatch::Consumed;
  }

  static bool routesNativeSeekToCompatibility(PlayerController &controller,
                                               double target,
                                               NativeSeekProbe &probe) {
    auto intent = controller.makeNativeSeekIntent(target);
    if (!intent)
      return false;
    return controller.dispatchNativeSeekIntent(
               *intent, &probe,
               [](void *context,
                  const PlayerController::NativeSeekIntent &request) noexcept {
                 auto &capture = *static_cast<NativeSeekProbe *>(context);
                 ++capture.submissions;
                 capture.gesture = request.gesture;
                 capture.request = request.request;
                 capture.target = request.target;
                 capture.intended_paused = request.intended_paused;
                 return capture.result;
               }) == PlayerController::NativeSeekDispatch::Compatibility;
  }

  static bool finishNativeScrub(PlayerController &controller, double target,
                                NativeSeekProbe &probe) {
    auto intent = controller.finishNativeScrubIntent(target);
    if (!intent)
      return false;
    return controller.dispatchNativeSeekIntent(
               *intent, &probe,
               [](void *context,
                  const PlayerController::NativeSeekIntent &request) noexcept {
                 auto &capture =
                     *static_cast<NativeSeekProbe *>(context);
                 ++capture.submissions;
                 capture.gesture = request.gesture;
                 capture.request = request.request;
                 capture.target = request.target;
                 capture.intended_paused = request.intended_paused;
                 if (capture.complete_during_submit && capture.controller) {
                   static_cast<void>(
                       capture.controller->acceptNativeCommitReady(
                           request.gesture, request.request, request.target));
                 }
                 if (capture.fail_during_submit && capture.controller) {
                   capture.controller->nativeCommitFailed(
                       request.gesture, request.request);
                 }
                 return capture.result;
               }) == PlayerController::NativeSeekDispatch::Consumed;
  }

  static bool completeNativeSeek(PlayerController &controller,
                                 std::uint64_t gesture,
                                 std::uint64_t request, double target) {
    return controller.acceptNativeCommitReady(gesture, request, target);
  }

  static void failNativeSeek(PlayerController &controller,
                             std::uint64_t gesture,
                             std::uint64_t request) {
    controller.nativeCommitFailed(gesture, request);
  }

  static const PlayerController::NativeScrubIntent *
  scrubOf(const PlayerController &controller) {
    const auto *scrubbing =
        std::get_if<PlayerController::NativeScrubbing>(&controller.native_gesture_);
    return scrubbing ? &scrubbing->scrub : nullptr;
  }

  static bool hasNativeScrub(const PlayerController &controller) {
    return scrubOf(controller) != nullptr;
  }

  static bool hasNativeSeek(const PlayerController &controller) {
    return controller.nativeCommit() != nullptr;
  }

  static std::uint64_t nativeScrubGesture(
      const PlayerController &controller) {
    return scrubOf(controller) ? scrubOf(controller)->gesture : 0;
  }

  static std::uint64_t nativeSeekGesture(const PlayerController &controller) {
    return controller.nativeCommit() ? controller.nativeCommit()->gesture : 0;
  }

  static std::uint64_t nativeSeekRequest(const PlayerController &controller) {
    return controller.nativeCommit() ? controller.nativeCommit()->request : 0;
  }

  static double nativeScrubTarget(const PlayerController &controller) {
    return scrubOf(controller) ? scrubOf(controller)->target : -1.0;
  }

  static double nativeSeekTarget(const PlayerController &controller) {
    return controller.nativeCommit() ? controller.nativeCommit()->target : -1.0;
  }

  // A frame step through the native branch, against an injected commit
  // submitter, and the step it leaves armed for its settling commit.
  static void stepNativeFrame(PlayerController &controller, bool forward,
                              NativeSeekProbe &probe) {
    controller.stepNativeFrame(
        forward, &probe,
        [](void *context,
           const PlayerController::NativeSeekIntent &request) noexcept {
          auto &capture = *static_cast<NativeSeekProbe *>(context);
          ++capture.submissions;
          capture.gesture = request.gesture;
          capture.request = request.request;
          capture.target = request.target;
          capture.intended_paused = request.intended_paused;
          // As submitNativeSeek: a settle may land or fail inside its own
          // submission.
          if (capture.complete_during_submit && capture.controller) {
            static_cast<void>(capture.controller->acceptNativeCommitReady(
                request.gesture, request.request, request.target));
          }
          if (capture.fail_during_submit && capture.controller) {
            capture.controller->nativeCommitFailed(request.gesture,
                                                   request.request);
          }
          return capture.result;
        });
  }

  static bool frameStepArmed(const PlayerController &controller) {
    return controller.pending_frame_step_.has_value();
  }

  static void publishFrameGeometry(PlayerController &controller, double start,
                                   double duration) {
    controller.publishNativeFrameGeometry(start, duration);
  }

  // Frame stepping's whole exactness argument lives in this one function, so
  // it is exercised directly against real sample timing rather than inferred
  // from a live transport.
  static double frameStepTarget(const PlayerController &controller,
                                double seconds, bool round_up) {
    return controller.frameStepSeekTarget(seconds, round_up);
  }

  static bool nativeIntendsPause(const PlayerController &controller) {
    return controller.nativeSeekInFlight() && controller.nativeIntendedPaused();
  }

  static void setNativePauseIntent(PlayerController &controller, bool paused) {
    controller.setNativeScrubPauseIntent(paused);
  }

  static void invalidateNativeSeek(PlayerController &controller) {
    controller.invalidateNativeSeekIntents();
  }

  static void exhaustNativeGestureIds(PlayerController &controller) {
    controller.next_native_seek_gesture_id_ =
        std::numeric_limits<std::uint64_t>::max();
  }

  static void exhaustNativeRequestIds(PlayerController &controller) {
    controller.next_native_seek_request_id_ =
        std::numeric_limits<std::uint64_t>::max();
  }

  static void setCachedPlaybackState(PlayerController &controller,
                                     double position, bool paused) {
    controller.position_ = position;
    controller.updatePause(paused);
  }

  static void setDuration(PlayerController &controller, double duration) {
    controller.updateDuration(duration);
  }

  static void setCachedTransportState(PlayerController &controller,
                                      double position, bool paused,
                                      bool idle, bool eof_reached) {
    controller.position_ = position;
    controller.paused_ = paused;
    controller.idle_ = idle;
    controller.eof_reached_ = eof_reached;
  }

  // What mpv itself holds.
  static QString mpvString(const PlayerController &controller, const char *name) {
    return controller.mpv_.stringProperty(name).value_or(QString());
  }
  // Playback ran from `position` to the end of a file of `duration` seconds.
  static void playToEnd(PlayerController &controller, double position, double duration) {
    controller.play();
    controller.updateDuration(duration);
    controller.updatePosition(position);
    controller.updateEof(true);
  }
  // The file opens; the one it replaces can still publish positions.
  static void startLoading(PlayerController &controller, const QUrl &source) {
    controller.setMediaPhase(PlayerController::MediaOpening{source});
  }
  static void finishLoading(PlayerController &controller) { controller.updateLoading(false); }

  static void queueRecoveryCompletion(PlayerController &controller) {
    if (!controller.mpv_.lineage.recovery())
      return;
    if (auto *restoring = controller.mpv_.lineage.recovery()->restoring())
      restoring->step = MpvEngine::RestoreStep::Done;
    controller.mpv_.queueRenderRecoveryCompletion();
  }

  static void finishQueuedRecoveryCompletion(PlayerController &controller) {
    if (!controller.mpv_.lineage.recovery() || !controller.mpv_.lineage.committed_open)
      return;
    const auto *restoring = controller.mpv_.lineage.recovery()->restoring();
    controller.mpv_.finishRenderRecoveryCompletion(
        restoring && restoring->completion_token ? *restoring->completion_token : 0,
        restoring ? restoring->stamp : 0,
        controller.mpv_.lineage.committed_open->playlist_entry_id);
  }

  static void commitRecoveryState(PlayerController &controller,
                                  bool paused, bool idle,
                                  bool eof_reached,
                                  std::optional<double> position,
                                  std::optional<double> duration =
                                      std::nullopt) {
    if (!controller.mpv_.lineage.recovery())
      return;
    const PlayerController::RenderRecovery recovery =
        *controller.mpv_.lineage.recovery();
    controller.mpv_.commitRenderRecovery(
        recovery, MpvEngine::LivePlaybackState{
                      paused, idle, eof_reached, position, duration});
  }

  static void commitStartupPlaybackState(
      PlayerController &controller, bool paused, bool idle,
      std::optional<bool> eof_reached, std::optional<double> position,
      std::optional<double> duration) {
    controller.mpv_.commitStartupPlaybackSync(
        MpvEngine::LivePlaybackState{paused, idle, eof_reached,
                                            position, duration});
  }

  static bool livePlaybackPositionAvailable(
      const PlayerController &controller) {
    const auto state = controller.mpv_.readLivePlaybackState();
    return state && state->position.has_value();
  }

  static bool livePlaybackEofAvailable(
      const PlayerController &controller) {
    const auto state = controller.mpv_.readLivePlaybackState();
    return state && state->eof_reached.has_value();
  }

  static bool recoveryAcceptsLiveState(
      const PlayerController &controller, bool paused, bool idle,
      bool eof_reached) {
    if (!controller.mpv_.lineage.recovery())
      return false;
    return MpvEngine::livePlaybackStateMatches(
        controller.mpv_.lineage.recovery()->paused,
        MpvEngine::LivePlaybackState{paused, idle, eof_reached,
                                            std::nullopt, std::nullopt});
  }

  static void applyObservedPlaybackState(PlayerController &controller,
                                         double position, bool paused) {
    controller.mpv_.applyObservedPosition(position);
    controller.mpv_.applyObservedPause(paused);
  }

  static void noteFormat(PlayerController &controller) { controller.mpv_.noteFormat(); }
  static bool watchesForEnd(const PlayerController &controller) { return controller.mpv_.end_timer_->isActive(); }
  // A drag that was let go at `position`.
  static void finishScrubAt(PlayerController &controller, double position, bool intended_paused) {
    MpvEngine::ScrubSeek scrub;
    scrub.request_serial = controller.request_serial_;
    scrub.playlist_entry_id = controller.mpv_.lineage.committed_open->playlist_entry_id;
    scrub.intended_paused = intended_paused;
    controller.mpv_.scrub_seek_ = scrub;
    controller.updatePosition(position);
    controller.mpv_.finishScrubGesture(true);
  }
  static void observePause(PlayerController &controller, bool paused) { controller.mpv_.applyObservedPause(paused); }
  static void observeEof(PlayerController &controller, bool eof) { controller.mpv_.applyObservedEof(eof); }

  static void applyObservedTimeline(PlayerController &controller,
                                    double position, double duration,
                                    bool paused, bool idle, bool eof) {
    controller.mpv_.applyObservedPosition(position);
    controller.mpv_.applyObservedDuration(duration);
    controller.mpv_.applyObservedPause(paused);
    controller.mpv_.applyObservedIdle(idle);
    controller.mpv_.applyObservedEof(eof);
  }

  static bool idle(const PlayerController &controller) {
    return controller.idle_;
  }

  static bool eof(const PlayerController &controller) {
    return controller.eof_reached_;
  }

  static std::int64_t committedEntry(const PlayerController &controller) {
    return controller.mpv_.lineage.committed_open
               ? controller.mpv_.lineage.committed_open->playlist_entry_id
               : -1;
  }

  static std::uint64_t committedRenderStamp(
      const PlayerController &controller) {
    return controller.mpv_.lineage.committed_open
               ? controller.mpv_.lineage.committed_open->render_stamp
               : 0;
  }

  static void finishRecoveryWithLiveSnapshot(PlayerController &controller,
                                             std::int64_t video,
                                             std::int64_t audio,
                                             std::int64_t subtitle,
                                             bool has_audio_track) {
    if (!controller.mpv_.lineage.recovery() || !controller.mpv_.lineage.committed_open)
      return;
    controller.mpv_.lineage.recovery()->video_track_id = video;
    controller.mpv_.lineage.recovery()->audio_track_id = audio;
    controller.mpv_.lineage.recovery()->subtitle_track_id = subtitle;
    controller.mpv_.lineage.recovery()->file_has_audio_track = has_audio_track;
    controller.mpv_.lineage.recovery()->track_snapshot_proven = true;
    controller.mpv_.lineage.selected_video_track_id = video;
    controller.mpv_.lineage.selected_audio_track_id = audio;
    controller.mpv_.lineage.selected_subtitle_track_id = subtitle;
    controller.mpv_.lineage.selected_tracks_playlist_entry_id =
        controller.mpv_.lineage.committed_open->playlist_entry_id;
    controller.mpv_.lineage.current_file_has_audio_track = has_audio_track;
    const auto *restoring = controller.mpv_.lineage.recovery()->restoring();
    std::uint64_t stamp = restoring ? restoring->stamp : 0;
    if (const auto ready = controller.mpv_.core->readyRenderTicket())
      stamp = ready->stamp;
    controller.mpv_.lineage.committed_open->render_stamp = stamp;
    controller.mpv_.lineage.endRecovery();
  }

  static void exhaustRecoveryRetry(PlayerController &controller,
                                   const QString &error) {
    if (!controller.mpv_.lineage.recovery())
      return;
    controller.mpv_.lineage.recovery()->restore_retries = 3;
    controller.mpv_.scheduleRenderRecoveryRetry(error);
  }

  static void scheduleRecoveryRetry(PlayerController &controller,
                                    const QString &error) {
    controller.mpv_.scheduleRenderRecoveryRetry(error);
  }

  static void setRecoveryVideoReselect(PlayerController &controller) {
    if (controller.mpv_.lineage.recovery())
      controller.mpv_.lineage.recovery()->mode =
          PlayerController::RenderRecoveryMode::VideoReselect;
  }

  static void acceptRecoveryGeneration(PlayerController &controller,
                                       RenderTicket ticket) {
    if (controller.mpv_.lineage.recovery())
      controller.mpv_.lineage.recovery()->acceptGeneration(ticket.stamp);
  }

  static void startNewLineage(PlayerController &controller) {
    controller.mpv_.startNewLineage();
  }

  static std::int64_t activeEntry(const PlayerController &controller) {
    return controller.mpv_.lineage.activeEntry();
  }

  static void seedPendingReplacement(PlayerController &controller,
                                     const QUrl &source,
                                     std::uint64_t serial) {
    controller.request_serial_ = serial;
    controller.requested_source_ = source;
    controller.mpv_.lineage.pending_open = MpvEngine::PendingOpen{source, serial};
  }

  static void endFile(PlayerController &controller, int reason,
                      std::int64_t playlist_entry_id, int error = 0,
                      std::int64_t insert_id = -1,
                      int insert_count = 0) {
    mpv_event_end_file end{};
    end.reason = static_cast<mpv_end_file_reason>(reason);
    end.error = error;
    end.playlist_entry_id = playlist_entry_id;
    end.playlist_insert_id = insert_id;
    end.playlist_insert_num_entries = insert_count;
    controller.mpv_.handleEndFile(end);
  }

  static bool playStartsOver(const PlayerController &controller) {
    return controller.atEndForReplay(1.0 / 30);
  }
  static void setNativeSeekCeiling(PlayerController &controller,
                                   double seconds) {
    controller.updateNativeSeekCeiling(seconds);
  }

  static double exactNativeSeekTarget(const PlayerController &controller,
                                      double seconds) {
    return controller.exactNativeSeekTarget(seconds);
  }

  // The media phase a window's claim is decided on (claimableFor). The
  // native route enters Opening{url}; the compatibility route goes straight
  // to Loaded.
  static void setPhaseEmpty(PlayerController &controller) {
    controller.setMediaPhase(PlayerController::MediaEmpty{});
  }
  static void setPhaseOpening(PlayerController &controller, const QUrl &url) {
    controller.setMediaPhase(PlayerController::MediaOpening{url});
  }
  static void setPhaseLoaded(PlayerController &controller) {
    controller.setMediaPhase(PlayerController::MediaLoaded{});
  }
};

}  // namespace wam::qt
