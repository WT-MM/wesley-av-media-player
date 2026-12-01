#pragma once

#include "editor/export_plan.hpp"
#include "editor_clip_model.hpp"
#include "editor_media_art.hpp"
#include "editor/timeline.hpp"
#include "jobs.hpp"
#include "player_controller.hpp"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>
#include <QVariantList>

#include <deque>
#include <functional>
#include <filesystem>
#include <optional>
#include <unordered_map>

class QQuickWindow;
class QTimer;

namespace wam::qt {

class WindowManager;
class EditorAgent;

// The timeline editor's QML-facing model (qml/EditorWindow.qml binds it as
// `editor`). It owns the Qt-free project (src/editor/timeline.hpp), probes
// imported media with ffprobe, exports through the shared BackgroundJob and
// staging-file commit, and previews the timeline by driving its own
// PlayerController -- the program viewer, an MpvVideo with followsItemRect
// inside the editor window -- at clip boundaries.
//
// Times cross into QML as seconds (double) and come back snapped to the
// project's frame grid, so every edit lands on an exact tick.
class EditorController final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QVariantList tracks READ tracks NOTIFY timelineChanged)
  // The tracks without their clips (name, kind, index, id, switches,
  // dissolves with their cut times), notified only when one of those
  // changes -- the lanes' model; each lane's clips come from clipModel().
  Q_PROPERTY(QVariantList trackSummaries READ trackSummaries NOTIFY trackStructureChanged)
  Q_PROPERTY(QVariantList media READ media NOTIFY timelineChanged)
  Q_PROPERTY(double duration READ duration NOTIFY timelineChanged)
  Q_PROPERTY(double frameDuration READ frameDuration NOTIFY timelineChanged)
  Q_PROPERTY(bool canUndo READ canUndo NOTIFY timelineChanged)
  Q_PROPERTY(bool canRedo READ canRedo NOTIFY timelineChanged)
  Q_PROPERTY(double playhead READ playhead NOTIFY playheadChanged)
  Q_PROPERTY(int selectedClip READ selectedClip NOTIFY selectionChanged)
  Q_PROPERTY(bool dirty READ dirty NOTIFY projectChanged)
  Q_PROPERTY(QString projectName READ projectName NOTIFY projectChanged)
  Q_PROPERTY(bool hasProjectFile READ hasProjectFile NOTIFY projectChanged)
  Q_PROPERTY(QString status READ status NOTIFY statusChanged)
  // What the last Import Edit List could not carry, one line per kind
  // ("2 video effect(s) (Gaussian Blur)"); empty when it carried everything.
  Q_PROPERTY(QStringList interchangeDropped READ interchangeDropped NOTIFY interchangeDroppedChanged)
  Q_PROPERTY(int pendingImports READ pendingImports NOTIFY pendingImportsChanged)
  Q_PROPERTY(bool exporting READ exporting NOTIFY exportingChanged)
  Q_PROPERTY(int exportFormat READ exportFormat WRITE setExportFormat NOTIFY exportFormatChanged)
  Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)
  // The program viewer is two sessions, A and B, each bound to its own
  // MpvVideo for good: one plays (activePreview) while the other waits,
  // paused on the frame at the next cut, and they swap there -- so a cut
  // between different sources never waits for an open. previewPlayer is the
  // one playing now.
  Q_PROPERTY(wam::qt::PlayerController *previewA READ previewA NOTIFY previewPlayerChanged)
  Q_PROPERTY(wam::qt::PlayerController *previewB READ previewB NOTIFY previewPlayerChanged)
  Q_PROPERTY(int activePreview READ activePreview NOTIFY previewPlayerChanged)
  Q_PROPERTY(wam::qt::PlayerController *previewPlayer READ previewPlayer NOTIFY previewPlayerChanged)
  // The A1 preview's player (sound only); QML gives it a 1x1 video item,
  // which the native engine needs to start a session.
  Q_PROPERTY(wam::qt::PlayerController *audioPlayer READ audioPlayer NOTIFY audioPlayerChanged)
  // Every audio track's preview player (one per track, up to kAudioLanes).
  Q_PROPERTY(QVariantList audioPlayers READ audioPlayers NOTIFY audioPlayerChanged)
  // The program's level in dBFS (-90 = silence), from the cached peaks of
  // every clip heard at the playhead with its gain and fades (see
  // docs/EDITOR.md, "Meters").
  Q_PROPERTY(double meterDb READ meterDb NOTIFY meterChanged)
  // Title cards over the program picture at the playhead, bottom first:
  // [{"source": url, "opacity": 0..1}], the export's own PNGs.
  Q_PROPERTY(QVariantList titleOverlays READ titleOverlays NOTIFY overlayChanged)
  // Per program session (0, 1): the effects of the clip it shows, for its
  // video item's `effects` (MpvVideoItem) -- the export's own maths, live.
  Q_PROPERTY(QVariantList layerEffects READ layerEffects NOTIFY placementChanged)
  // Where the clip in the viewer sits in the frame (fractions x, y, w, h):
  // the whole frame, or an upper-track clip's placement (Rust core's place).
  Q_PROPERTY(QRectF previewRect READ previewRect NOTIFY placementChanged)
  Q_PROPERTY(QRectF compositeRect READ compositeRect NOTIFY compositeChanged)
  Q_PROPERTY(int compositeTop READ compositeTop NOTIFY compositeChanged)
  Q_PROPERTY(double compositeOpacity READ compositeOpacity NOTIFY compositeChanged)
  Q_PROPERTY(QVariantMap previewPlacement READ previewPlacement NOTIFY placementChanged)
  // Two layers live in the program viewer: {"active", "top" (session index
  // 0/1 of the upper layer), "opacity", "placed", "x", "y", "w", "h"
  // (fractions of the frame)} -- a cross-dissolve, or an upper-track clip
  // over the one beneath it. See docs/EDITOR.md, "Compositing".
  Q_PROPERTY(QVariantMap composite READ composite NOTIFY compositeChanged)
  // Media whose file is gone (ids), for the relink dialog.
  Q_PROPERTY(QVariantList missingMedia READ missingMedia NOTIFY timelineChanged)
  // An autosave left by a session that did not close cleanly.
  Q_PROPERTY(bool recoveryAvailable READ recoveryAvailable NOTIFY recoveryChanged)
  // Every selected clip id; selectedClip is the last one picked.
  Q_PROPERTY(QVariantList selection READ selection NOTIFY selectionChanged)
  // Filmstrips and waveforms by media id (EditorMediaArt::art).
  Q_PROPERTY(QVariantMap art READ art NOTIFY artChanged)
  // In/Out marks in seconds, -1 when unset.
  Q_PROPERTY(double markIn READ markIn NOTIFY marksChanged)
  Q_PROPERTY(double markOut READ markOut NOTIFY marksChanged)
  Q_PROPERTY(bool loop READ loop WRITE setLoop NOTIFY loopChanged)
  // Drops from the bin overwrite instead of ripple-inserting.
  Q_PROPERTY(bool overwriteMode READ overwriteMode WRITE setOverwriteMode NOTIFY editModeChanged)
  Q_PROPERTY(double exportProgress READ exportProgress NOTIFY exportProgressChanged)
  Q_PROPERTY(QString formatText READ formatText NOTIFY timelineChanged)
  Q_PROPERTY(QVariantList exportQueue READ exportQueue NOTIFY exportQueueChanged)
  // [{"at", "colour", "name", "clip" (0 = timeline)}] by time: the marker list.
  Q_PROPERTY(QVariantList markers READ markers NOTIFY timelineChanged)
  // Small answers for bindings that would otherwise convert all of
  // `tracks` to JavaScript: the selected clip (its map plus "track",
  // "trackKind", "upper"; empty when none), the selection's total length,
  // whether it holds a linked clip or a dissolve after the selected clip,
  // and the counts.
  Q_PROPERTY(QVariantMap selectedClipInfo READ selectedClipInfo NOTIFY selectionInfoChanged)
  Q_PROPERTY(double selectionSeconds READ selectionSeconds NOTIFY selectionInfoChanged)
  Q_PROPERTY(bool selectionLinked READ selectionLinked NOTIFY selectionInfoChanged)
  Q_PROPERTY(bool selectedHasDissolve READ selectedHasDissolve NOTIFY selectionInfoChanged)
  Q_PROPERTY(int trackCount READ trackCount NOTIFY timelineChanged)
  Q_PROPERTY(int clipCount READ clipCount NOTIFY timelineChanged)
  // Target tracks (by index; -1 = the first of its kind): where Insert,
  // Append and a picture's linked sound go.
  Q_PROPERTY(int targetVideo READ targetVideo NOTIFY targetsChanged)
  Q_PROPERTY(int targetAudio READ targetAudio NOTIFY targetsChanged)
  // The Source monitor (a tab beside Program in the monitor panel): one bin
  // item loaded in its own player, its own In/Out marks (source time,
  // seconds, -1 when unset), and which of its picture and sound an edit
  // takes. Insert / Overwrite resolve those marks with the timeline's
  // In/Out (or the playhead) by the Rust core's three-point rules.
  // The two-up trim view while a roll or ripple trim is dragged: the
  // outgoing clip's last frame (left) beside the incoming clip's first
  // (right), live, in the program monitor's two sessions -- {"active",
  // "left", "right" (whether each side has a clip), "leftName",
  // "rightName", "leftAt", "rightAt" (source seconds), "top" (the session
  // index showing the right side)}.
  Q_PROPERTY(QVariantMap trimView READ trimView NOTIFY trimViewChanged)
  Q_PROPERTY(int sourceMedia READ sourceMedia NOTIFY sourceChanged)
  Q_PROPERTY(QString sourceName READ sourceName NOTIFY sourceChanged)
  Q_PROPERTY(bool sourceHasVideo READ sourceHasVideo NOTIFY sourceChanged)
  Q_PROPERTY(bool sourceHasAudio READ sourceHasAudio NOTIFY sourceChanged)
  Q_PROPERTY(double sourceDuration READ sourceDuration NOTIFY sourceChanged)
  Q_PROPERTY(bool sourceActive READ sourceActive WRITE setSourceActive NOTIFY sourceChanged)
  Q_PROPERTY(wam::qt::PlayerController *sourcePlayer READ sourcePlayer NOTIFY sourceChanged)
  Q_PROPERTY(double sourcePosition READ sourcePosition NOTIFY sourcePositionChanged)
  Q_PROPERTY(bool sourcePlaying READ sourcePlaying NOTIFY sourcePositionChanged)
  Q_PROPERTY(double sourceIn READ sourceIn NOTIFY sourceMarksChanged)
  Q_PROPERTY(double sourceOut READ sourceOut NOTIFY sourceMarksChanged)
  Q_PROPERTY(bool sourceTakesVideo READ sourceTakesVideo WRITE setSourceTakesVideo NOTIFY sourceMarksChanged)
  Q_PROPERTY(bool sourceTakesAudio READ sourceTakesAudio WRITE setSourceTakesAudio NOTIFY sourceMarksChanged)

public:
  explicit EditorController(WindowManager &windows, QObject *parent = nullptr);
  ~EditorController() override;

  [[nodiscard]] QVariantList tracks() const;
  [[nodiscard]] QVariantList trackSummaries() const { return summaries_; }
  // The incremental clip model of the track at `index` (stable per track id).
  Q_INVOKABLE QVariantMap terminalEnvironment();
  Q_INVOKABLE QObject *clipModel(int index);
  Q_INVOKABLE bool isEdge(double seconds, int excludeClip) const;
  // The clip on track `track` under `seconds`, or the nearest within
  // `tolerance` seconds (a block narrower than a pixel), or 0: hit-testing
  // against the model, for the zoomed-out overview where clips have no
  // delegates.
  Q_INVOKABLE int clipAt(int track, double seconds, double tolerance) const;
  // [start, end] in seconds of a clip, for zooming to it; empty if none.
  Q_INVOKABLE QVariantList selectedBlocks(int track, double from, double to) const;
  Q_INVOKABLE QVariantList clipSpan(int clipId) const;
  [[nodiscard]] QVariantList media() const;
  [[nodiscard]] double duration() const;
  [[nodiscard]] double frameDuration() const;
  [[nodiscard]] bool canUndo() const { return project_.canUndo(); }
  [[nodiscard]] bool canRedo() const { return project_.canRedo(); }
  [[nodiscard]] double playhead() const;
  [[nodiscard]] int selectedClip() const { return static_cast<int>(selected_); }
  [[nodiscard]] bool dirty() const { return !(project_.timeline() == saved_); }
  [[nodiscard]] QString projectName() const;
  [[nodiscard]] bool hasProjectFile() const { return !project_path_.isEmpty(); }
  [[nodiscard]] QString status() const { return status_; }
  [[nodiscard]] QStringList interchangeDropped() const { return interchange_dropped_; }
  [[nodiscard]] int pendingImports() const { return pending_imports_; }
  [[nodiscard]] bool exporting() const { return export_.has_value(); }
  [[nodiscard]] int exportFormat() const { return static_cast<int>(export_format_); }
  [[nodiscard]] bool playing() const { return playing_; }
  [[nodiscard]] const ::wam::editor::Timeline &timeline() const { return project_.timeline(); }
  [[nodiscard]] PlayerController *previewPlayer() const { return preview_; }
  [[nodiscard]] PlayerController *previewA() const { return sessions_[0]; }
  [[nodiscard]] PlayerController *previewB() const { return sessions_[1]; }
  [[nodiscard]] int activePreview() const { return preview_ != nullptr && preview_ == sessions_[1] ? 1 : 0; }
  [[nodiscard]] PlayerController *audioPlayer() const { return lanes_.empty() ? nullptr : lanes_[0].player; }
  [[nodiscard]] QVariantList audioPlayers() const;
  [[nodiscard]] double meterDb() const { return meter_db_; }
  [[nodiscard]] QVariantList titleOverlays() const { return title_overlays_; }
  [[nodiscard]] QRectF previewRect() const;
  [[nodiscard]] QRectF compositeRect() const;
  [[nodiscard]] int compositeTop() const;
  [[nodiscard]] double compositeOpacity() const { return composite_ ? composite_->opacity : 1.; }
  Q_INVOKABLE double titleOpacity(int clipId, double seconds) const;
  [[nodiscard]] QVariantMap previewPlacement() const;
  [[nodiscard]] QVariantMap composite() const;
  [[nodiscard]] QVariantList layerEffects() const;
  [[nodiscard]] QVariantList missingMedia() const;
  [[nodiscard]] bool recoveryAvailable() const { return recovery_available_; }
  // Native sessions the editor holds (counted against the window cap).
  [[nodiscard]] int sessionCount() const {
    int lanes = 0;
    for (const AudioLane &lane : lanes_)
      lanes += lane.player != nullptr ? 1 : 0;
    return (sessions_[0] ? 1 : 0) + (sessions_[1] ? 1 : 0) + (source_ ? 1 : 0) + lanes;
  }
  static constexpr std::size_t kAudioLanes = 4;
  // Measurement (the test seam): an autosave write now, regardless of
  // timers; and the bytes the undo history holds, roughly.
  void autosaveNow() {
    const bool recovering = recovery_available_;
    recovery_available_ = false;
    autosaved_revision_ = ~project_.revision();
    const ::wam::editor::Timeline saved = saved_;
    saved_ = ::wam::editor::emptyTimeline();  // "dirty", so it writes
    autosave();
    saved_ = saved;
    recovery_available_ = recovering;
  }
  [[nodiscard]] std::size_t historyBytes() const { return project_.historyBytes(); }
  [[nodiscard]] QVariantList buildTracksForTest() const { return tracks(); }
  // Where autosaves live (per HOME, like the art cache).
  [[nodiscard]] static QString autosaveDirectory();
  [[nodiscard]] QVariantList selection() const;
  Q_INVOKABLE void requestMediaArt(int mediaId);
  [[nodiscard]] QVariantMap art() const { return art_->art(); }
  [[nodiscard]] double markIn() const;
  [[nodiscard]] double markOut() const;
  [[nodiscard]] bool loop() const { return loop_; }
  void setLoop(bool loop);
  [[nodiscard]] bool overwriteMode() const { return overwrite_; }
  void setOverwriteMode(bool overwrite);
  [[nodiscard]] double exportProgress() const { return export_progress_; }
  [[nodiscard]] QString formatText() const;
  [[nodiscard]] QString codecOf(std::uint32_t media) const;
  [[nodiscard]] QQuickWindow *window() const { return window_; }

  // The editor window, created on first use.
  void show();

  // Media bin. `append` puts the media on the timeline's end once probed.
  Q_INVOKABLE void importMedia(const QUrl &file, bool append = false);
  Q_INVOKABLE void importMediaList(const QList<QUrl> &files);
  Q_INVOKABLE bool appendToTimeline(int mediaId);
  Q_INVOKABLE bool insertAtPlayhead(int mediaId);

  // Transport. The playhead snaps to frames and the viewer follows it.
  Q_INVOKABLE void setPlayhead(double seconds);
  Q_INVOKABLE void stepFrames(int frames);
  Q_INVOKABLE void jumpToEdit(int direction);
  Q_INVOKABLE void togglePlay();
  // J/K/L: back one second (reverse play is not supported), stop, play and
  // then double the rate up to 4x on each further press.
  Q_INVOKABLE void shuttle(int direction);
  Q_INVOKABLE void play();
  Q_INVOKABLE void pause();

  // Editing; each is one undo step and false when refused.
  Q_INVOKABLE void select(int clipId);
  // mode 0 replaces the selection, 1 toggles the clip, 2 adds it.
  Q_INVOKABLE void selectClip(int clipId, int mode);
  Q_INVOKABLE void selectAll();
  Q_INVOKABLE void clearSelection();
  // Every clip on the listed tracks (model indices) overlapping [from, to).
  Q_INVOKABLE void selectRange(const QVariantList &tracks, double from, double to, bool add);
  // A cross-dissolve at the cut after the clip (default 1 s, clamped to its
  // handles), or none.
  Q_INVOKABLE bool addDissolve(int clipId, double seconds);
  Q_INVOKABLE bool removeDissolve(int clipId);
  Q_INVOKABLE bool addTrack(bool video);
  Q_INVOKABLE bool moveSelection(double deltaSeconds);
  Q_INVOKABLE bool removeSelection(bool ripple);
  // The blade: cut one clip at a time.
  Q_INVOKABLE bool splitClipAt(int clipId, double seconds);
  // A bin item dropped on a track: ripple-insert, or overwrite in overwrite mode.
  Q_INVOKABLE bool dropMedia(int mediaId, int track, double seconds);
  Q_INVOKABLE void setMarkIn();
  Q_INVOKABLE void setMarkOut();
  Q_INVOKABLE void clearMarks();
  Q_INVOKABLE void goToMark(int which);
  // flag: "locked", "muted", "solo" or "hidden".
  Q_INVOKABLE void setTrackFlag(int track, const QString &flag, bool value);
  Q_INVOKABLE bool splitAtPlayhead();
  Q_INVOKABLE bool rippleDeleteSelected();
  Q_INVOKABLE bool moveClip(int clipId, int track, double startSeconds);
  Q_INVOKABLE bool trimClipStart(int clipId, double startSeconds);
  Q_INVOKABLE bool trimClipEnd(int clipId, double endSeconds);
  Q_INVOKABLE bool nudgeSelected(int direction);
  Q_INVOKABLE void undo();
  Q_INVOKABLE void redo();
  // The frame-snapped time nearest `seconds`, pulled onto a clip edge or the
  // playhead when one is within `tolerance` seconds (ignoring `excludeClip`).
  Q_INVOKABLE double snapTime(double seconds, double tolerance, int excludeClip) const;

  // Project files.
  Q_INVOKABLE void newProject();
  Q_INVOKABLE bool openProject(const QUrl &file);
  Q_INVOKABLE bool saveProject();
  Q_INVOKABLE bool saveProjectAs(const QUrl &file);

  // Export, through the shared job runner and staging commit.
  void setExportFormat(int format);
  // Clip properties (inspector). Seconds and dB; speed in percent;
  // placement x/y as fractions of the frame, scale and opacity 0..1(+).
  Q_INVOKABLE bool setClipSound(int clipId, double gainDb, double fadeIn, double fadeOut);
  Q_INVOKABLE bool setClipSpeed(int clipId, double percent);
  Q_INVOKABLE bool setClipPlacement(int clipId, double x, double y, double scale, double opacity);
  // {"exposure" EV, "contrast" %, "saturation" %, "temperature" -100..100,
  //  "cropL/T/R/B" %, "rotation" degrees, "flipH", "flipV"}; keys absent
  //  keep their value.
  Q_INVOKABLE bool setClipEffects(int clipId, const QVariantMap &effects);
  // Keyframes. `param`: "opacity", "x", "y", "scale" (fractions, as the
  // placement setter) or "gain" (dB). toggleKeyframe adds one at the
  // playhead with the current value, or removes the one there.
  Q_INVOKABLE bool toggleKeyframe(int clipId, const QString &param);
  Q_INVOKABLE bool setKeyframeEase(int clipId, const QString &param, double atSeconds, bool ease);
  Q_INVOKABLE bool moveKeyframe(int clipId, const QString &param, double fromSeconds, double toSeconds);
  // Sets the keyed property's value at the playhead (a new or replaced key).
  Q_INVOKABLE bool setKeyedValue(int clipId, const QString &param, double value);
  Q_INVOKABLE double keyedValue(int clipId, const QString &param) const;
  Q_INVOKABLE bool hasKeyAtPlayhead(int clipId, const QString &param) const;
  // Trim tools (seconds of timeline; slip in seconds of source).
  Q_INVOKABLE bool slipClip(int clipId, double deltaSeconds);
  Q_INVOKABLE bool slideClip(int clipId, double deltaSeconds);
  Q_INVOKABLE bool rollEdit(int leftClipId, double deltaSeconds);
  Q_INVOKABLE bool rippleTrim(int clipId, bool head, double deltaSeconds);
  // Markers: at the playhead on the timeline (or, `onClip`, on the selected
  // clip); toggling removes one already there.
  Q_INVOKABLE bool toggleMarker(bool onClip);
  Q_INVOKABLE bool setMarker(double atSeconds, int colour, const QString &name);
  Q_INVOKABLE bool removeMarker(double atSeconds);
  Q_INVOKABLE void goToMarker(int direction);
  Q_INVOKABLE bool setClipLabel(int clipId, int label);
  Q_INVOKABLE bool removeTrack(int track);
  Q_INVOKABLE bool moveTrack(int from, int to);
  // Files dropped from Finder onto a track at a time: imported, then placed
  // there (in order, end to end) once probed.
  Q_INVOKABLE void importAndPlace(const QList<QUrl> &files, int track, double seconds);
  // Links the selected picture and sound clip, or unlinks the selection.
  Q_INVOKABLE bool linkSelection();
  Q_INVOKABLE bool unlinkSelection();
  // A new title card at the playhead on the top video track.
  Q_INVOKABLE bool addTitle();
  // {"text", "font", "size", "color" (#rrggbbaa), "align" 0..2, "place" 0..2}
  Q_INVOKABLE bool setTitle(int mediaId, const QVariantMap &look);
  Q_INVOKABLE QStringList fontFamilies() const;
  // Points a missing source at `file` once ffprobe confirms it fits.
  Q_INVOKABLE void relinkMedia(int mediaId, const QUrl &file);
  // Copies every source into `folder` and points the project at the copies.
  Q_INVOKABLE void collectFiles(const QUrl &folder);
  // Interchange (src/editor/interchange): the timeline as a CMX3600 EDL or
  // as FCPXML; an imported one replaces the timeline (its sources resolved
  // against the bin, or added from FCPXML's file URLs). Both say in the
  // status line what the format could not carry; an import also lists it
  // in interchangeDropped, which the window shows.
  Q_INVOKABLE bool exportInterchange(const QUrl &file);
  Q_INVOKABLE bool importInterchange(const QUrl &file);
  // Collect Files into `folder`, then save the project there beside them.
  Q_INVOKABLE bool archiveProject(const QUrl &folder);
  Q_INVOKABLE void recoverAutosave();
  Q_INVOKABLE void discardAutosave();
  Q_INVOKABLE QString exportSuffix() const;
  // `range`: only the part between the In and Out marks.
  Q_INVOKABLE void exportTo(const QUrl &destination, bool range = false);
  Q_INVOKABLE void cancelExport();
  // The render queue: [{"name", "preset", "state", "progress", "message"}].
  Q_INVOKABLE void cancelQueued(int index);
  Q_INVOKABLE void clearFinishedExports();
  [[nodiscard]] QVariantList exportQueue() const;
  [[nodiscard]] QVariantList markers() const;
  [[nodiscard]] QVariantMap selectedClipInfo() const;
  [[nodiscard]] double selectionSeconds() const;
  [[nodiscard]] bool selectionLinked() const;
  [[nodiscard]] bool selectedHasDissolve() const;
  [[nodiscard]] int trackCount() const { return int(project_.timeline().tracks.size()); }
  [[nodiscard]] int clipCount() const;
  [[nodiscard]] int targetVideo() const { return target_video_; }
  [[nodiscard]] int targetAudio() const { return target_audio_; }
  Q_INVOKABLE void setTarget(int track);

  // The two-up trim view for a drag of `clipId`'s leading or trailing edge
  // by `deltaSeconds` (a roll moves the neighbour's edge too; a ripple trim
  // leaves it); endTrimView restores the program picture.
  Q_INVOKABLE void showTrimView(int clipId, bool leading, double deltaSeconds, bool roll);
  Q_INVOKABLE void endTrimView();
  [[nodiscard]] QVariantMap trimView() const;

  // Source monitor. loadSource opens a bin item there (titles excepted) and
  // shows the Source tab, back at its remembered marks and position.
  Q_INVOKABLE bool loadSource(int mediaId);
  void setSourceActive(bool active);
  Q_INVOKABLE void sourceTogglePlay();
  Q_INVOKABLE void sourceShuttle(int direction);
  Q_INVOKABLE void sourceStep(int frames);
  Q_INVOKABLE void sourceSeek(double seconds);
  Q_INVOKABLE void sourceMarkIn();
  Q_INVOKABLE void sourceMarkOut();
  Q_INVOKABLE void sourceClearMarks();
  Q_INVOKABLE void sourceGoToMark(int which);
  // The three-point edit (`,` Insert / `.` Overwrite; fit: retime the
  // source onto a marked timeline range when all four points are set) onto
  // the targeted tracks. False, with the reason in the status, if refused.
  Q_INVOKABLE bool sourceEdit(bool overwrite, bool fit = false);
  // The Source monitor dragged to a track at `seconds`: its marked range
  // there, by the drop mode (insert or overwrite).
  Q_INVOKABLE bool dropSource(int track, double seconds);
  [[nodiscard]] int sourceMedia() const { return int(source_media_); }
  [[nodiscard]] QString sourceName() const;
  [[nodiscard]] bool sourceHasVideo() const;
  [[nodiscard]] bool sourceHasAudio() const;
  [[nodiscard]] double sourceDuration() const;
  [[nodiscard]] bool sourceActive() const { return source_active_; }
  [[nodiscard]] PlayerController *sourcePlayer() const { return source_; }
  [[nodiscard]] double sourcePosition() const;
  [[nodiscard]] bool sourcePlaying() const;
  [[nodiscard]] double sourceIn() const;
  [[nodiscard]] double sourceOut() const;
  [[nodiscard]] bool sourceTakesVideo() const { return source_takes_video_; }
  [[nodiscard]] bool sourceTakesAudio() const { return source_takes_audio_; }
  void setSourceTakesVideo(bool take);
  void setSourceTakesAudio(bool take);

signals:
  void timelineChanged();
  void playheadChanged();
  void selectionChanged();
  void projectChanged();
  void statusChanged();
  void interchangeDroppedChanged();
  void pendingImportsChanged();
  void exportingChanged();
  void exportFormatChanged();
  void playingChanged();
  void previewPlayerChanged();
  void audioPlayerChanged();
  void artChanged();
  void marksChanged();
  void loopChanged();
  void editModeChanged();
  void exportProgressChanged();
  void exportQueueChanged();
  void meterChanged();
  void compositeChanged();
  void targetsChanged();
  void selectionInfoChanged();
  void trackStructureChanged();
  void placementChanged();
  void overlayChanged();
  void recoveryChanged();
  void sourceChanged();
  void trimViewChanged();
  void sourcePositionChanged();
  void sourceMarksChanged();
  // One line per finished import and export, for the test seam's receipts.
  void importFinished(const QString &path, bool ok);
  // One per cut while playing: whether the pre-cued session took it, and the
  // milliseconds until the new picture's position first advanced.
  void cutMeasured(bool swapped, double milliseconds);
  void exportFinished(bool ok, const QString &message);

private:
  friend class EditorAgent;
  EditorAgent *agent_ = nullptr;
  void replaceSelection(std::vector<std::uint32_t> ids, std::uint32_t primary);
  bool removeClips(const std::vector<std::uint32_t> &ids, bool ripple);
  bool placeMedia(int mediaId, int track, double seconds, bool overwrite);
  bool stepHistory(bool redo);
  using Ticks = ::wam::editor::Ticks;

  void setStatus(const QString &status);
  void setPlayheadTicks(Ticks ticks, bool seekViewer);
  void setPlaying(bool playing);
  void edited();
  void probeKeyframes(std::uint32_t media, const QString &path);
  void finishImport();
  void pollExport();
  void endExport();
  [[nodiscard]] bool editable(std::uint32_t clip);
  [[nodiscard]] bool trackEditable(std::size_t track);
  [[nodiscard]] ::wam::editor::Timeline exportedTimeline() const;
  using ProbeResult = std::function<void(std::optional<QByteArray>)>;
  struct Probe {
    ::wam::ProcessCommand command;
    qint64 limit;
    ProbeResult done;
  };
  void enqueueProbe(::wam::ProcessCommand command, qint64 limit, ProbeResult done);
  void startProbes();
  std::deque<Probe> probes_;
  int running_probes_ = 0;
  std::uint64_t probe_generation_ = 0;
  void requestArt(const ::wam::editor::Media &media);
  // A title's PNG at the output size, drawn if not cached; empty on failure.
  QString titleImage(const ::wam::editor::Media &media);
  void updateOverlays();
  void updateMeter();
  void autosave();
  int reprobeSources();
  void clearAutosave();
  // Picture with its linked sound in one undo step.
  std::optional<std::uint32_t> placeLinked(std::size_t track, const ::wam::editor::Media &media, Ticks at,
                                           bool append, bool overwrite);
  // The sound volume for clip `clip` heard from `track` at the playhead
  // (0 when muted/unsoloed): gain and fades by the Rust core.
  [[nodiscard]] double soundGain(const ::wam::editor::Clip &clip, std::size_t track) const;
  [[nodiscard]] bool audible(std::size_t track) const;
  void restartLoop();

  // Viewer driving.
  PlayerController *ensureViewer();
  struct Cue {
    std::uint32_t clip = 0;
    Ticks source = 0;
  };
  // The first video track's clip under timeline time `at`.
  [[nodiscard]] const ::wam::editor::Clip* videoClipAt(Ticks at) const;
  [[nodiscard]] const ::wam::editor::Clip* videoClipAfter(Ticks at) const;
  // Two layers at `at`: `top` over `base`, with the top's opacity -- an
  // upper-track clip that does not cover the frame (placed, or translucent)
  // over the clip beneath it, or a cross-dissolve on V1 or on an upper
  // track whose pair covers the frame (base the outgoing clip, playing on
  // into its handle until `end`).
  struct Composite {
    std::uint32_t base, top;  // ids survive model edits between frames
    double opacity = 1.0;
    bool dissolve = false;
    Ticks end = 0;
    // The top's placement at that instant (keyframes evaluated).
    std::int32_t pos_x = 0, pos_y = 0, scale = 10000;
  };
  [[nodiscard]] std::optional<Composite> compositeAt(Ticks at) const;
  // The clip the program session shows at `at`: a composite's base, else
  // the topmost picture.
  [[nodiscard]] const ::wam::editor::Clip* pictureAt(Ticks at) const;
  // Where a picture stops: its end, or the end of the dissolve after it.
  [[nodiscard]] Ticks pictureEnd(const ::wam::editor::Clip &clip) const;
  // The spare session on `clip` at `source`, paused or playing.
  void cueSpare(const ::wam::editor::Clip &clip, Ticks source, bool paused);
  void showComposite(const Composite &spec, bool play);
  void endComposite();
  void cueViewer(const ::wam::editor::Clip &clip, Ticks source_time, bool play);
  // A cut while playing: the spare session if it waits on this frame,
  // otherwise an ordinary cue; then the spare is cued for the cut after.
  void cutTo(const ::wam::editor::Clip &clip, Ticks source_time);
  void preCueNext();
  void releaseSpare();
  void applySpareCue();
  void applyPendingCue();
  void followViewer();
  void advanceFrom(std::uint32_t clip);
  // Audio preview: one video-less player per audio track follows the
  // playhead through that track's clips while the timeline plays.
  void followAudio();
  void stopAudio();
  void tickGap();

  WindowManager &windows_;
  QQuickWindow *window_ = nullptr;
  PlayerController *preview_ = nullptr;  // the session playing now
  PlayerController *spare_ = nullptr;    // the other one
  PlayerController *sessions_[2] = {nullptr, nullptr};
  struct SpareCue {
    std::uint32_t clip = 0;
    Ticks source = 0;
    QUrl url;
    bool needsSeek = false;  // the compatibility route ignores openAt's start
  };
  std::optional<SpareCue> spare_cue_;
  Ticks next_precue_check_ = 0;
  // The composite on screen (its top playing in spare_), if any.
  std::optional<Composite> composite_;
  QElapsedTimer cut_clock_;
  bool cut_pending_ = false;
  bool cut_swapped_ = false;
  double cut_target_ = 0.0;
  struct AudioLane {
    PlayerController *player = nullptr;
    std::uint32_t clip = 0;
    std::uint64_t revision = 0;
  };
  std::vector<AudioLane> lanes_;
  double meter_db_ = -90.0;
  QElapsedTimer meter_clock_;
  QVariantList title_overlays_;
  std::array<std::uint32_t, ::wam::editor::kMaximumTracks> title_ids_{};
  std::uint64_t title_revision_ = 0;
  QTimer *autosave_timer_ = nullptr;
  std::uint64_t autosaved_revision_ = 0;
  bool recovery_available_ = false;

  ::wam::editor::Project project_;
  ::wam::editor::Timeline saved_;
  ::wam::editor::FactsByMedia facts_;
  QString project_path_;
  std::uint32_t selected_ = 0;
  std::vector<std::uint32_t> selection_;
  std::optional<Ticks> mark_in_;
  std::optional<Ticks> mark_out_;
  bool loop_ = false;
  double shuttle_rate_ = 1.0;
  bool overwrite_ = false;
  double export_progress_ = 0;
  Ticks export_duration_ = 0;
  EditorMediaArt *art_ = nullptr;
  Ticks playhead_ = 0;
  QString status_;
  QStringList interchange_dropped_;
  int pending_imports_ = 0;

  bool playing_ = false;
  // The clip the viewer is presenting, and a cue waiting for its open.
  std::uint32_t current_clip_ = 0;
  std::uint32_t advance_pending_ = 0;
  struct PendingCue {
    QUrl source;
    Ticks seconds_ticks = 0;
    bool play = false;
    // Opened by openAt (already at the frame, paused or playing as asked).
    bool openedAt = false;
  };
  std::optional<PendingCue> pending_cue_;
  // Wall-clock playback across a gap in the video track.
  QTimer *gap_timer_ = nullptr;
  QElapsedTimer gap_clock_;
  Ticks gap_origin_ = 0;

  ::wam::editor::TimelinePreset export_format_ = ::wam::editor::TimelinePreset::H264;
  // The render queue: each export as asked (a snapshot of the project, its
  // preset and range), run one at a time in order.
  struct QueuedExport {
    QString requestId;  // Stable across queue removals and workspace undo.
    QUrl destination;
    ::wam::editor::TimelinePreset preset = ::wam::editor::TimelinePreset::H264;
    ::wam::editor::Timeline timeline;
    std::optional<Ticks> from, to;  // the range, when one was asked
    QString state = QStringLiteral("waiting");  // running, done, failed, cancelled
    double progress = 0;
    QString message;
  };
  std::vector<QueuedExport> queue_;
  QVariantList summaries_;
  std::unordered_map<std::uint32_t, ClipLaneModel *> lane_models_;  // by track id
  std::uint64_t lane_revision_ = 0;
  void refreshLanes();
  QVariantMap trackSummary(std::size_t index) const;
  // Finder drops waiting for their probes: path -> (track, start).
  QHash<QString, std::pair<int, Ticks>> pending_places_;
  int target_video_ = -1;
  int target_audio_ = -1;
  int queue_running_ = -1;
  void startQueued();
  bool startExport(QueuedExport &job);
  struct TrimView {
    bool left = false, right = false;
    double left_at = 0, right_at = 0;
    QString left_name, right_name;
  };
  std::optional<TrimView> trim_view_;
  // The Source monitor's state (see the properties).
  PlayerController *source_ = nullptr;
  std::uint32_t source_media_ = 0;
  bool source_active_ = false;
  bool source_takes_video_ = true;
  bool source_takes_audio_ = true;
  std::optional<Ticks> source_in_, source_out_;
  std::optional<Ticks> source_seek_;  // a seek waiting for the open to land
  struct SourceMemory {
    std::optional<Ticks> in, out;
    Ticks position = 0;
  };
  std::unordered_map<std::uint32_t, SourceMemory> source_memory_;  // by media id
  [[nodiscard]] Ticks sourceTicks() const;
  // Places [in, out) of the source at `at` (speed in 64ths) on its targeted
  // tracks -- `video_track` overriding the picture's target when >= 0 -- as
  // one undo step, linked; the picture's clip id (or the sound's).
  std::optional<std::uint32_t> placeSource(Ticks in, Ticks out, Ticks at, std::int32_t speed, bool overwrite,
                                           int video_track, int audio_track);
  ::wam::BackgroundJob export_job_;
  struct ExportJob {
    std::filesystem::path output;
    std::filesystem::path staging;
    std::filesystem::path list;
    std::filesystem::path progress;
    bool cancel_requested = false;
  };
  std::optional<ExportJob> export_;
  QTimer *export_timer_ = nullptr;
};

} // namespace wam::qt
