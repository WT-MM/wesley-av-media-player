#pragma once

#include "media/native_display_geometry.hpp"
#include "playback_policy.hpp"
#include "native_playback_metrics.hpp"

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QUrl>

#include <mpv/client.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace wam::playback::mpv {
class MpvRuntime;
}

class QTimer;

namespace wam::qt {

class NativeEngine;
class PlayerController;
class PlayerControllerTestAccess;
class PlayerCore;

struct MpvTransport {
  bool paused = true;
  bool idle = true;
  bool eof_reached = false;
  double position = 0.0;
};

struct MpvTransportChange {
  bool paused_changed = false;
  bool position_changed = false;
  bool was_playing = false;
};

// What MpvEngine may do to its PlayerController: read the controller's
// request lineage and publish what the compatibility engine observed. This is
// the engine's whole surface toward the controller.
class MpvEngineHost {
public:
  // The authoritative open intent: the serial of the latest request and its
  // source (empty after a stop).
  [[nodiscard]] virtual std::uint64_t requestSerial() const = 0;
  [[nodiscard]] virtual QUrl requestedSource() const = 0;

  [[nodiscard]] virtual bool paused() const = 0;
  [[nodiscard]] virtual double position() const = 0;
  [[nodiscard]] virtual bool eofReached() const = 0;

  virtual void updatePause(bool paused) = 0;
  virtual void updateIdle(bool idle) = 0;
  virtual void updateEof(bool eof_reached) = 0;
  virtual void updateDuration(double duration) = 0;
  virtual void updatePosition(double position) = 0;
  virtual void setLastError(const QString &error) = 0;
  // The file could not be opened: empties the player, then says why.
  virtual void failOpen(const QString &reason) = 0;
  // Replay at the end, where it starts from, and the controller's seek
  // (either route).
  [[nodiscard]] virtual bool atEndForReplay(double frame_duration) const = 0;
  [[nodiscard]] virtual double replayPosition() const = 0;
  virtual void seekTo(double seconds) = 0;
  // A transport snapshot assigned in one step while the engine still gates
  // observations, then announced: no signal handler sees half of it.
  [[nodiscard]] virtual MpvTransportChange
  assignTransport(const MpvTransport &transport) = 0;
  virtual void publishTransport(const MpvTransportChange &change) = 0;

  [[nodiscard]] virtual QUrl source() const = 0;
  virtual void setRequestedSource(const QUrl &source) = 0;
  virtual void updateLoading(bool loading) = 0;
  virtual void updateSource(const QUrl &source) = 0;
  virtual void updateMediaTitle(const QString &title) = 0;
  // Forgets the previous file's timeline (position, duration, size, trims).
  virtual void resetTimeline() = 0;
  virtual void refreshSubtitleSources() = 0;
  // mpv has listed the tracks of a file it takes over, and plays none yet.
  virtual void selectHandedOverAudio() = 0;
  // mpv's chapter-list may have changed (a file loaded, or the count moved).
  virtual void refreshEngineChapters() = 0;
  virtual void requestVideoUpdate() = 0;

  // The native router, which this engine tells about fallback opens, stops,
  // render state and failures; null in a build without native playback.
  [[nodiscard]] virtual NativeEngine *nativeEngine() const = 0;

  virtual void updateVideoFacts(media::MediaRational width,
                                media::MediaRational height, bool hdr) = 0;
  // Engine-side settings mpv reported; the controller owns their bounds.
  virtual void applyObservedVolume(double volume) = 0;
  virtual void applyObservedMute(bool muted) = 0;
  virtual void applyObservedRate(double rate) = 0;
  virtual void applyObservedPreservePitch(bool preserve) = 0;
  virtual void applyObservedSubtitleText(const QString &text) = 0;
  // The reply to MpvEngine::requestScreenshot `id`; error is mpv's (0 = done).
  virtual void mpvScreenshotFinished(std::uint64_t id, int error) = 0;

protected:
  ~MpvEngineHost() = default;
};

[[nodiscard]] inline bool nearlyEqual(double left, double right,
                                      double epsilon = 0.0005) {
  return std::abs(left - right) <= epsilon;
}

// How a source is handed to mpv's loadfile, and the URL it is shown as.
[[nodiscard]] QString sourceArgument(const QUrl &source);
[[nodiscard]] QUrl displayUrlForSource(const QUrl &source);
[[nodiscard]] QString sourceIdentity(const QUrl &source);
[[nodiscard]] QString displayPath(const std::filesystem::path &path);
// The title shown for a source mpv has not named.
[[nodiscard]] QString fallbackTitle(const QUrl &source);
// Probes a local mount synchronously: only for builds with no native engine,
// whose open preflight classifies off the GUI thread instead.
[[nodiscard]] PlaybackSourceClass playbackSourceClass(const QUrl &source);

// mpv's `path` (and playlist filename) as a URL: local paths become file URLs.
[[nodiscard]] QUrl urlFromMpvPath(const QString &path);
// mpv's vid/aid/sid text as a selection: 0 for "no", the track id, or -1 when
// it states neither.
[[nodiscard]] std::int64_t parseTrackSelection(const QString &text);

// mpv echoes a command's 64-bit reply_userdata back with its reply. The top
// bits name the protocol that issued the command and the rest is that
// protocol's command id, so a reply can never be taken for another
// protocol's. Every asynchronous command this window issues is tagged here.
enum class MpvReply : std::uint8_t {
  Untagged,
  Open,
  Scrub,
  RenderRecovery,
  FallbackStop,
  // Save/Copy Screenshot. Inside the untagged 00 prefix, which only ever
  // carries 0, so no existing reply changes meaning.
  Screenshot,
};

struct MpvReplyTag {
  MpvReply kind = MpvReply::Untagged;
  std::uint64_t id = 0;
};

[[nodiscard]] constexpr std::uint64_t mpvReplyIdMask(MpvReply kind) noexcept {
  if (kind == MpvReply::Screenshot)
    return (1ULL << 60) - 1ULL;
  return kind == MpvReply::Open || kind == MpvReply::Scrub
             ? (1ULL << 61) - 1ULL
             : (1ULL << 62) - 1ULL;
}

[[nodiscard]] constexpr std::uint64_t mpvReplyTagBits(MpvReply kind) noexcept {
  switch (kind) {
  case MpvReply::Open:
    return 1ULL << 63;
  case MpvReply::Scrub:
    return (1ULL << 63) | (1ULL << 61);
  case MpvReply::RenderRecovery:
    return 1ULL << 62;
  case MpvReply::FallbackStop:
    return 3ULL << 62;
  case MpvReply::Screenshot:
    return 1ULL << 60;
  case MpvReply::Untagged:
    break;
  }
  return 0;
}

[[nodiscard]] constexpr std::uint64_t mpvReplyUserdata(MpvReply kind,
                                                       std::uint64_t id) noexcept {
  return mpvReplyTagBits(kind) | (id & mpvReplyIdMask(kind));
}

[[nodiscard]] constexpr MpvReplyTag parseMpvReply(std::uint64_t userdata) noexcept {
  for (const MpvReply kind : {MpvReply::Open, MpvReply::Scrub,
                              MpvReply::RenderRecovery, MpvReply::FallbackStop,
                              MpvReply::Screenshot}) {
    const std::uint64_t mask = mpvReplyIdMask(kind);
    if ((userdata & ~mask) == mpvReplyTagBits(kind))
      return {kind, userdata & mask};
  }
  return {MpvReply::Untagged, userdata};
}

// Advances `counter` to the next nonzero id `kind` can carry and returns it.
[[nodiscard]] constexpr std::uint64_t nextMpvReplyId(MpvReply kind,
                                                     std::uint64_t &counter) noexcept {
  counter = (counter + 1) & mpvReplyIdMask(kind);
  if (counter == 0)
    counter = 1;
  return counter;
}

static_assert([] {
  for (const MpvReply kind : {MpvReply::Open, MpvReply::Scrub,
                              MpvReply::RenderRecovery, MpvReply::FallbackStop,
                              MpvReply::Screenshot}) {
    for (const std::uint64_t id : {std::uint64_t{1}, mpvReplyIdMask(kind)}) {
      const MpvReplyTag tag = parseMpvReply(mpvReplyUserdata(kind, id));
      if (tag.kind != kind || tag.id != id)
        return false;
    }
  }
  return parseMpvReply(0).kind == MpvReply::Untagged;
}());

// The compatibility (libmpv) engine of one window: its PlayerCore, the
// runtime it is provisioned with, and the state of the file lineage it is
// playing. PlayerController drives it; on macOS the playback router also
// commands it through the typed operations below, so nothing outside this
// class touches the mpv handle of a router-owned stop or pause.
class MpvEngine final {
public:
  // An open's reply and its PLAYBACK_RESTART may arrive in either order;
  // whichever comes second commits it. ReplyHeld keeps a successful reply
  // until the restart (metadata reads before the first frame can block on
  // the VO); RestartSeen means the reply commits on arrival.
  enum class OpenProgress : std::uint8_t { Queued, ReplyHeld, RestartSeen };

  struct OpenAttempt {
    std::uint64_t id = 0;
    std::uint64_t request_serial = 0;
    std::uint64_t render_stamp = 0;
    std::int64_t playlist_entry_id = -1;
    OpenProgress progress = OpenProgress::Queued;
    // FILE_LOADED arrived before the commit and is replayed after it.
    bool file_loaded = false;
  };

  // The router's identity for an open it handed to this engine.
  struct RoutedFallbackOpen {
    std::uint64_t attempt = 0;
    std::uint64_t serial = 0;
    std::uint64_t source_key = 0;
    PlaybackSourceClass source_class{PlaybackSourceClass::Network};
    double initial_position = 0.0;
    // The host chooses the sound (selectHandedOverAudio): none until then.
    bool audio_handed_over = false;
    int program = 0;  // of a transport stream with several
    bool transport_stream = false;
  };

  enum class RenderRecoveryMode {
    NoReselection,
    VideoReselect,
    FullReload,
  };

  // The open this engine has been asked for and has not yet committed: its
  // source and request, the loadfile in flight for it (absent until a Ready
  // render generation takes it, or after that generation was lost), and the
  // router's identity when the router handed it over.
  struct PendingOpen {
    QUrl source;
    std::uint64_t request_serial = 0;
    std::optional<OpenAttempt> attempt;
    std::optional<RoutedFallbackOpen> routed;
  };

  struct RenderRecoveryAttempt {
    std::uint64_t id = 0;
    std::uint64_t request_serial = 0;
    std::uint64_t render_stamp = 0;
    std::int64_t playlist_entry_id = -1;
    RenderRecoveryMode mode = RenderRecoveryMode::NoReselection;
    std::int64_t started_playlist_entry_id = -1;
    bool restarted_playlist_entry = false;
  };

  // The restore ladder, in order. Only a full reload re-attaches subtitles
  // and per-file state; the other modes start at the track snapshot.
  enum class RestoreStep : std::uint8_t {
    Subtitles,
    PerFileState,
    TrackSnapshot,
    Transport,
    Done,
  };

  // Waiting for a Ready render generation to recover onto.
  struct RecoveryAwaitingGeneration {
    // No initializer, so the enclosing class can default-construct the
    // phase variant; the variant value-initializes it to false.
    bool file_loaded;
  };
  // A vid reselect or reload command is queued against `attempt`'s
  // generation and its reply is outstanding.
  struct RecoveryCommandInFlight {
    RenderRecoveryAttempt attempt;
    bool file_loaded = false;
    bool playback_restarted = false;
  };
  // The generation `stamp` is accepted; the ladder restores per-file state
  // and transport, then one queued completion publishes the live snapshot.
  struct RecoveryRestoring {
    std::uint64_t stamp = 0;
    RestoreStep step = RestoreStep::Subtitles;
    std::size_t subtitles_restored = 0;
    bool file_loaded = false;
    bool playback_restarted = false;
    // A queued retry or completion runs only while its token is current, so
    // leaving this phase retires both.
    std::optional<std::uint64_t> retry_token;
    std::optional<std::uint64_t> completion_token;
  };
  using RecoveryPhase =
      std::variant<RecoveryAwaitingGeneration, RecoveryCommandInFlight,
                   RecoveryRestoring>;

  struct RenderRecovery {
    // What the recovery restores: the transport intent and the per-file
    // state captured when the render context was lost.
    std::uint64_t request_serial = 0;
    double position = 0.0;
    bool paused = true;
    bool position_overridden = false;
    RenderRecoveryMode mode = RenderRecoveryMode::NoReselection;
    std::int64_t video_track_id = -1;
    std::int64_t audio_track_id = -1;
    std::int64_t subtitle_track_id = -1;
    bool file_has_audio_track = false;
    bool track_snapshot_proven = false;
    std::vector<std::filesystem::path> external_subtitles;
    QUrl reload_source;
    std::int64_t playlist_position = -1;
    bool preserve_playlist_context = false;
    // Restore retries spent; an escalation keeps the budget.
    int restore_retries = 0;
    RecoveryPhase phase;

    [[nodiscard]] RenderRecoveryAttempt *attempt() noexcept {
      auto *in_flight = std::get_if<RecoveryCommandInFlight>(&phase);
      return in_flight ? &in_flight->attempt : nullptr;
    }
    [[nodiscard]] RecoveryRestoring *restoring() noexcept {
      return std::get_if<RecoveryRestoring>(&phase);
    }
    [[nodiscard]] const RecoveryRestoring *restoring() const noexcept {
      return std::get_if<RecoveryRestoring>(&phase);
    }
    [[nodiscard]] const RenderRecoveryAttempt *attempt() const noexcept {
      const auto *in_flight = std::get_if<RecoveryCommandInFlight>(&phase);
      return in_flight ? &in_flight->attempt : nullptr;
    }
    [[nodiscard]] bool fileLoaded() const noexcept;
    void noteFileLoaded() noexcept;

    // Named transitions.
    // A Ready generation was accepted (directly, or by the command reply).
    void acceptGeneration(std::uint64_t stamp);
    // A second render-context loss: re-run the restore from the top, with
    // the captured position and its override kept.
    void restartForNewRenderContext();
    // A video reselect whose entry then failed: reload the file instead,
    // keeping the captured per-file state and the retry budget.
    void escalateToFullReload();
    // The reload started a different playlist entry (a redirect child):
    // its position and track snapshot are no longer this recovery's.
    void restartForNewPlaylistEntry();
    // A newer user transport intent: restore transport again.
    void reopenTransport() noexcept;
    // A NoReselection recovery that only binds a render generation: after
    // EOF, or for a redirect child started while no generation was bound.
    [[nodiscard]] static RenderRecovery
    adoption(std::uint64_t request_serial, bool paused,
             std::uint64_t render_stamp);
  };

  // Startup's deferred snapshot: waiting for PLAYBACK_RESTART, a completion
  // queued for the end of the event drain, or a retry timer pending after a
  // live state that disagreed. A queued completion or retry runs only while
  // its token is current.
  struct StartupAwaitingRestart {};
  struct StartupCompletionQueued {
    std::uint64_t token;
  };
  struct StartupRetryQueued {
    std::uint64_t token;
  };
  using StartupSyncPhase =
      std::variant<StartupAwaitingRestart, StartupCompletionQueued,
                   StartupRetryQueued>;

  struct StartupPlaybackSync {
    std::uint64_t request_serial = 0;
    std::uint64_t render_stamp = 0;
    std::int64_t playlist_entry_id = -1;
    bool intended_paused = false;
    // Set only by a user seek during startup, which then outranks the live
    // position.
    std::optional<double> intended_position;
    int retry_count = 0;
    StartupSyncPhase phase;
  };

  // mpv's file events for playlist entries: between entries, inside one
  // (START_FILE seen, no END_FILE yet), or after one ended at EOF, which
  // play() can resume without a new START_FILE.
  struct EntryBetween {};
  struct EntryActive {
    std::int64_t entry;
  };
  struct EntryEnded {
    std::int64_t entry;
  };
  using EntryEvents = std::variant<EntryBetween, EntryActive, EntryEnded>;

  // Neither startup synchronization nor a recovery is in flight.
  struct Settled {};

  struct PlaylistEntryRange {
    std::int64_t first = -1;
    std::uint64_t count = 0;
  };

  // Everything that belongs to the file this engine is playing or about to
  // play. A new routed open, a stop, a failed initialization and a core
  // replacement all start a new lineage with `lineage = {}`.
  struct Lineage {
    std::optional<PendingOpen> pending_open;
    std::optional<OpenAttempt> committed_open;
    QUrl committed_entry_source;
    std::int64_t committed_playlist_position = -1;
    // After a commit the file settles: startup synchronization or a render
    // recovery gates observations until it completes; never both at once.
    std::variant<Settled, StartupPlaybackSync, RenderRecovery> settle;
    std::vector<PlaylistEntryRange> redirect_ranges;
    EntryEvents entry_events;
    // The entry whose END_FILE error is on screen; a later entry's
    // FILE_LOADED clears it.
    std::optional<std::int64_t> error_entry;
    std::uint64_t last_reported_render_failure_stamp = 0;
    std::int64_t selected_video_track_id = -1;
    std::int64_t selected_audio_track_id = -1;
    bool render_bitmap_subtitle = false;
    std::int64_t selected_subtitle_track_id = -1;
    std::int64_t selected_tracks_playlist_entry_id = -1;
    std::optional<bool> current_file_has_audio_track;
    std::vector<std::filesystem::path> attached_subtitle_files;

    // The entry START_FILE opened and END_FILE has not closed, or -1.
    [[nodiscard]] std::int64_t activeEntry() const noexcept {
      const auto *active = std::get_if<EntryActive>(&entry_events);
      return active ? active->entry : -1;
    }

    [[nodiscard]] RenderRecovery *recovery() noexcept {
      return std::get_if<RenderRecovery>(&settle);
    }
    [[nodiscard]] const RenderRecovery *recovery() const noexcept {
      return std::get_if<RenderRecovery>(&settle);
    }
    [[nodiscard]] StartupPlaybackSync *startup() noexcept {
      return std::get_if<StartupPlaybackSync>(&settle);
    }
    [[nodiscard]] const StartupPlaybackSync *startup() const noexcept {
      return std::get_if<StartupPlaybackSync>(&settle);
    }
    void endRecovery() noexcept {
      if (recovery())
        settle = Settled{};
    }
    void endStartupSync() noexcept {
      if (startup())
        settle = Settled{};
    }

    [[nodiscard]] OpenAttempt *openAttempt() noexcept {
      return pending_open && pending_open->attempt ? &*pending_open->attempt
                                                   : nullptr;
    }
    [[nodiscard]] const OpenAttempt *openAttempt() const noexcept {
      return pending_open && pending_open->attempt ? &*pending_open->attempt
                                                   : nullptr;
    }

    [[nodiscard]] RenderRecoveryAttempt *recoveryAttempt() noexcept {
      return recovery() ? recovery()->attempt() : nullptr;
    }
    [[nodiscard]] const RenderRecoveryAttempt *recoveryAttempt() const noexcept {
      return recovery() ? recovery()->attempt() : nullptr;
    }
  };

  MpvEngine(PlayerController *owner, MpvEngineHost &host);
  ~MpvEngine();

  MpvEngine(const MpvEngine &) = delete;
  MpvEngine &operator=(const MpvEngine &) = delete;

  [[nodiscard]] bool ready() const;

  // Provisioning retains an already validated runtime but creates no mpv
  // handle; initialize() consumes it. provisionRuntime() loads this
  // platform's runtime (the validated bundled fallback on Apple, the linked
  // libmpv elsewhere) unless one is already provisioned, and returns the
  // user-facing failure, or an empty string.
  [[nodiscard]] bool provision(
      std::shared_ptr<const ::wam::playback::mpv::MpvRuntime> runtime);
  [[nodiscard]] bool provisioned() const noexcept { return runtime_ != nullptr; }
  [[nodiscard]] QString provisionRuntime();
  [[nodiscard]] bool initialize();

  // Reserves the replacement core a terminal retirement swaps in, so
  // retirement needs no allocation once a handle exists. False when the
  // allocation failed.
  [[nodiscard]] bool reserveReplacement();
  // GUI-thread terminal recovery, admitted only once rendering has released
  // `expected` (the current core): retires it, installs the reserved
  // replacement and starts a new lineage.
  [[nodiscard]] bool replaceAfterRenderRelease(
      const std::shared_ptr<PlayerCore> &expected);

  // Synchronous commands for the playback router.
  [[nodiscard]] bool setPausedNow(bool paused);
  [[nodiscard]] bool submitStop(std::uint64_t reply_userdata);
  // Save/Copy Screenshot: mpv writes the current video frame (no OSD, no
  // subtitles) to `path` as a PNG. Asynchronous on purpose: with the render
  // API a screenshot waits for the render thread, whose next pass may wait on
  // this GUI thread. Returns the id the reply arrives under
  // (MpvEngineHost::mpvScreenshotFinished), 0 when it could not be sent.
  [[nodiscard]] std::uint64_t requestScreenshot(const QString &path);
  [[nodiscard]] bool idle() const;
  // Revokes rendering permission (re-arming a failed generation so the
  // revocation can complete) ahead of a stop.
  void revokeRendering();
  // True once no render context is busy and the lifecycle is Empty.
  [[nodiscard]] bool renderingReleased() const;
  [[nodiscard]] NativePlaybackMetricsSample metrics() const;

  // The one way to talk to the mpv handle. Every call is a no-op (or empty
  // answer) until the core is ready; setters warn on failure.
  [[nodiscard]] QString mpvErrorDetail(int error) const;
  [[nodiscard]] std::optional<std::int64_t> intProperty(const char *name) const;
  [[nodiscard]] std::optional<double> doubleProperty(const char *name) const;
  [[nodiscard]] std::optional<bool> flagProperty(const char *name) const;
  [[nodiscard]] std::optional<QString> stringProperty(const char *name) const;
  bool setCoreProperty(const char *name, mpv_format format, void *value);
  void setPropertyAsync(const char *name, mpv_format format, void *value);
  // Synchronous command; returns mpv's status.
  int commandNow(const char **arguments);
  void abortCommand(std::uint64_t reply_userdata);
  bool setPlaybackProperty(const char *name, const char *value);
  void applyPlaybackBufferPolicy(PlaybackSourceClass source_class);
  // A track selection: 0 deselects, a negative value leaves it alone.
  bool setTrackSelection(const char *name, std::int64_t selection);
  int sendCommand(const std::initializer_list<QByteArray> &arguments,
                  std::uint64_t reply_userdata = 0);

  [[nodiscard]] std::int64_t playlistEntryIdAtPosition(
      const char *position_property) const;
  [[nodiscard]] std::int64_t currentPlaylistEntryId() const;
  [[nodiscard]] std::int64_t playingPlaylistEntryId() const;
  [[nodiscard]] std::int64_t playlistEntryCount() const;
  [[nodiscard]] std::int64_t playlistPositionForEntry(std::int64_t entry_id) const;
  [[nodiscard]] QUrl playlistEntrySource(std::int64_t entry_id) const;
  // vid/aid/sid as a positive track id, or -1.
  [[nodiscard]] std::int64_t currentTrackId(const char *name) const;
  // parseTrackSelection of the live vid/aid/sid.
  [[nodiscard]] std::int64_t currentTrackSelection(const char *name) const;
  [[nodiscard]] QSize currentVideoDisplaySize() const;
  [[nodiscard]] std::optional<bool> currentFileHasTrackType(const char *type) const;

  void detachOwner();

  // --- Transport ---------------------------------------------------------
  // Starts a new file lineage: a routed open, a stop, a failed init.
  void startNewLineage();
  // An unrouted user open of `source` for the host's current request serial.
  bool beginOpen(const QUrl &source);
  // An open the native router handed to this engine.
  void beginRoutedOpen(const QUrl &source, const RoutedFallbackOpen &routed);
  [[nodiscard]] bool opening() const noexcept { return lineage.openAttempt() != nullptr; }
  [[nodiscard]] bool recovering() const noexcept { return lineage.recovery() != nullptr; }
  // Each records the intent in an in-flight recovery or startup sync of the
  // current request, which restores it once mpv is back.
  void play();
  void pause();
  void seek(double target);
  // `sid` 0 deselects.
  // True when a paused mpv is still reading the track's line: it waits 50 ms
  // for it here, then goes on by itself. Else it has the line, or missed it.
  bool selectSubtitleTrack(std::int64_t sid, bool renderBitmap = false);
  // `select` false adds the track without selecting it (sub-add's "auto").
  bool attachSubtitleFile(const std::filesystem::path &subtitle,
                          bool select = true);

  // --- Observation gate -------------------------------------------------
  // True when an mpv property event describes the committed file of the
  // current request, with no open, scrub, recovery or startup sync in flight.
  [[nodiscard]] bool acceptsPlaybackObservation() const;

  // --- Scrub (pointer gesture on this engine) ----------------------------
  // A capacity-one seek pipeline: keyframe previews while dragging, one exact
  // seek on release, then the captured pause intent is restored.
  [[nodiscard]] bool scrubbing() const noexcept { return scrub_seek_.has_value(); }
  void beginScrub(double position);
  void previewScrub(double target);
  // False when no gesture is open (the caller seeks instead). `valid` false
  // ends the gesture without a seek.
  [[nodiscard]] bool endScrub(double target, bool valid);
  void noteSeekStarted();
  // Feeds an observed time-pos to an open gesture; false when none is open.
  [[nodiscard]] bool observeScrubPosition(double position);
  void handleScrubCommandReply(std::uint64_t command, int error);
  void handleScrubPlaybackRestart();
  void finishScrubGesture(bool restore_transport);
  void invalidateScrubGesture();

  // --- Events ----------------------------------------------------------
  // Drains every pending mpv event and routes it: command replies by their
  // MpvReply tag, file events to the open lineage, property changes to the
  // observation handlers below.
  void observeProperties();
  void drainMpvEvents();
  void applyObservedPause(bool paused);
  void applyObservedPosition(double position);
  void applyObservedDuration(double duration);
  // Reads mpv's dwidth/dheight pair and gamma back and publishes them. Takes
  // no argument on purpose: the observation that triggered it carries only
  // one of them, and half a size is not a fact to publish.
  void applyObservedVideoFacts();
  void applyObservedIdle(bool idle);
  void applyObservedEof(bool eof_reached);
  void watchForEnd();
  void lookForEnd();
  void noteFormat();
  void applyObservedVideoTrack(std::int64_t video_track_id);
  void applyObservedAudioTrack(std::int64_t audio_track_id);
  void applyObservedSubtitleTrack(std::int64_t subtitle_track_id);

  // --- Open lineage ------------------------------------------------------
  // A pending open is flushed as one loadfile once rendering is ready; its
  // reply, START_FILE/END_FILE and FILE_LOADED/PLAYBACK_RESTART commit it.
  void continuePendingOpen();
  // loadfile's options for a file taken over.
  static QByteArray fileOptions(const RoutedFallbackOpen &routed);
  bool flushPendingOpen(std::uint64_t render_stamp);
  // Each takes the command id parseMpvReply extracted for its protocol.
  void observeOpenCommandReply(std::uint64_t attempt_id, int error);
  void handleOpenCommandReply(std::uint64_t attempt_id, int error);
  [[nodiscard]] bool
  playlistEntryBelongsToCurrentLineage(std::int64_t playlist_entry_id) const;
  void handleStartFile(std::int64_t playlist_entry_id);
  void handleEndFile(const mpv_event_end_file &end);
  void handlePlaybackReady(bool file_loaded);
  // Drops the pending open, keeping the committed media visible; returns the
  // router's identity for it, if the router handed it over.
  std::optional<RoutedFallbackOpen> abandonPendingOpen();
  // The active entry is the current request's (its open's or its committed
  // file's).
  [[nodiscard]] bool activeEntryIsCurrent() const;
  void cacheCurrentTrackSelection();
  void cacheCurrentEntrySource();
  void notifyRoutedFallbackOpenFailed(
      const std::optional<RoutedFallbackOpen> &routed);

  // --- Render recovery and startup sync --------------------------------
  // A lost render context reloads (or reselects) the committed file and
  // restores its per-file state and transport before observations resume.
  struct LivePlaybackState {
    bool paused = true;
    bool idle = true;
    std::optional<bool> eof_reached;
    std::optional<double> position;
    std::optional<double> duration;
  };
  bool flushRenderRecovery(std::uint64_t render_stamp);
  void handleRenderRecoveryCommandReply(std::uint64_t attempt_id, int error);
  void restoreRenderRecovery();
  void queueRenderRecoveryCompletion();
  void finishRenderRecoveryCompletion(std::uint64_t completion_token,
                                      std::uint64_t render_stamp,
                                      std::int64_t playlist_entry_id);
  // True when the committed open is `request_serial`'s, bound to the live
  // render generation `render_stamp`, and its entry `playlist_entry_id` is
  // the active one.
  [[nodiscard]] bool committedOutputIs(std::uint64_t request_serial,
                                       std::uint64_t render_stamp,
                                       std::int64_t playlist_entry_id) const;
  void notePlaybackRestartForRecovery();
  [[nodiscard]] std::optional<LivePlaybackState> readLivePlaybackState() const;
  // Whether the live engine state agrees with an intended pause, or is
  // terminal (idle, EOF), which outranks the intent.
  [[nodiscard]] static bool
  livePlaybackStateMatches(bool intended_paused,
                           const LivePlaybackState &live_state);
  void commitRenderRecovery(const RenderRecovery &recovery,
                            const LivePlaybackState &live_state);
  void queueStartupPlaybackSync();
  void finishStartupPlaybackSync(std::uint64_t completion_token);
  void reconcileStartupPlaybackSync(const LivePlaybackState &live_state);
  void commitStartupPlaybackSync(const LivePlaybackState &live_state);
  void scheduleRenderRecoveryRetry(const QString &error);
  void degradeRenderRecovery(const QString &error);
  void handleRenderInvalidated(std::uint64_t retired_render_stamp);
  void handleRenderInitializationFailure(const QString &error,
                                         std::uint64_t render_stamp);
  [[nodiscard]] static std::int64_t
  authoritativePlaylistEntry(std::int64_t live_entry,
                             std::int64_t captured_start_entry);

  std::shared_ptr<PlayerCore> core;
  Lineage lineage;

private:
  friend class PlayerControllerTestAccess;

  enum class ObservedProperty : uint64_t {
    Pause = 1,
    Idle,
    Position,
    Duration,
    Volume,
    Mute,
    Rate,
    Path,
    MediaTitle,
    PreservePitch,
    EofReached,
    VideoTrack,
    AudioTrack,
    SubtitleTrack,
    // The current subtitle line, as mpv times it. Observed rather than polled
    // because mpv is the only thing that knows when a cue turns over, and it
    // keeps publishing this with its own rendering switched off.
    SubtitleText,
    // A cheap scalar that changes whenever the track set does -- which is how
    // a `sub-add` becomes a new entry in the Subtitles menu. Observing
    // `track-list` itself would mean MPV_FORMAT_NODE and a matching
    // mpv_free_node_contents, which is not in the resolved symbol table.
    TrackListCount,
    // The video facts (see videoDisplaySize). mpv's dwidth/dheight already
    // apply the container's aspect ratio and rotation.
    //
    // Three observations, one fact: they arrive as independent events and
    // either size half alone would publish half a new aspect over half an old
    // one. Every handler therefore reads all three back synchronously
    // (mpv_get_property, an in-process struct read) and publishes them
    // together; the observation only decides WHEN to look.
    DisplayWidth,
    DisplayHeight,
    VideoGamma,
    // Same idiom as TrackListCount, for the Chapters menu on this route.
    ChapterListCount,
  };

  // The capacity-one command slot: free, one seek in flight, or an
  // in-flight seek whose watchdog asked mpv to abort it.
  struct ScrubSlotIdle {};
  struct ScrubSlotInFlight {
    // Issued, then mpv's SEEK for it, then its PLAYBACK_RESTART.
    enum class Progress : std::uint8_t { Issued, Seeking, Restarted };
    std::uint64_t command;
    double target;
    bool exact;
    bool replied = false;
    Progress progress = Progress::Issued;
    // The position the restart landed on.
    std::optional<double> landed;
  };
  struct ScrubSlotAborting {
    std::uint64_t command;
  };
  // Dragging until the pointer is released; a release target can still wait
  // behind an approximate preview draining from the slot.
  enum class ScrubPhase : std::uint8_t { Dragging, Released };

  struct ScrubSeek {
    std::uint64_t gesture = 0;
    std::uint64_t request_serial = 0;
    std::int64_t playlist_entry_id = -1;
    bool intended_paused = true;
    ScrubPhase phase = ScrubPhase::Dragging;
    // The latest target waiting for the slot.
    std::optional<double> pending_target;
    // A released gesture re-issues its target once after a failed command.
    bool retry_spent = false;
    std::variant<ScrubSlotIdle, ScrubSlotInFlight, ScrubSlotAborting> slot;
  };

  struct ScrubTimeoutKey {
    std::uint64_t gesture = 0;
    std::uint64_t request_serial = 0;
    std::uint64_t command = 0;
  };

  void overrideIntendedPause(bool paused);
  void overrideIntendedPosition(double target);
  void dispatchScrubSeek(double target, bool exact);
  void maybeCompleteScrubSeek();
  [[nodiscard]] static const char *scrubSeekMode(bool exact);
  void armScrubTimeout(const ScrubTimeoutKey &key);
  void cancelScrubTimeout();
  void handleScrubTimeout(const ScrubTimeoutKey &key);
  // The gesture still belongs to the current request's committed, active
  // playlist entry.
  [[nodiscard]] bool scrubLineageCurrent() const;
  // The command occupying the slot (in flight or aborting), if any.
  [[nodiscard]] std::optional<std::uint64_t> scrubCommandInFlight() const;

  PlayerController *owner_;
  MpvEngineHost &host_;
  std::optional<ScrubSeek> scrub_seek_;
  std::uint64_t next_scrub_gesture_id_ = 0;
  std::uint64_t next_scrub_command_id_ = 0;
  std::uint64_t next_open_attempt_id_ = 0;
  std::uint64_t next_render_recovery_attempt_id_ = 0;
  std::uint64_t next_screenshot_reply_id_ = 0;
  // Tokens for queued recovery/startup retries and completions.
  std::uint64_t next_deferred_token_ = 0;
  bool decoded_to_end_ = false;  // mpv's eof-reached, not yet the end
  QTimer *scrub_timeout_timer_ = nullptr;
  QTimer *end_timer_ = nullptr;
  int end_looks_ = 0;
  std::optional<ScrubTimeoutKey> scrub_timeout_key_;
  std::shared_ptr<const ::wam::playback::mpv::MpvRuntime> runtime_;
  std::shared_ptr<PlayerCore> replacement_;
};

} // namespace wam::qt
