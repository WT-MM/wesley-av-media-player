#pragma once

#include "editor/export_plan.hpp"
#include "editor/timeline.hpp"
#include "jobs.hpp"

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>
#include <QVariantList>

#include <filesystem>
#include <optional>

class QQuickWindow;
class QTimer;

namespace wam::qt {

class PlayerWindow;
class WindowManager;

// The timeline editor's QML-facing model (qml/EditorWindow.qml binds it as
// `editor`). It owns the Qt-free project (src/editor/timeline.hpp), probes
// imported media with ffprobe, exports through the shared BackgroundJob and
// staging-file commit, and previews the timeline by driving a dedicated
// player window -- the "viewer" -- at clip boundaries.
//
// The viewer is an ordinary PlayerWindow rather than a video item inside the
// editor window: the native presentation route composites video in a layer
// that covers its whole window (src/platform/macos/native_layer_host_view),
// so one window can show exactly one picture, edge to edge. See docs/EDITOR.md.
//
// Times cross into QML as seconds (double) and come back snapped to the
// project's frame grid, so every edit lands on an exact tick.
class EditorController final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QVariantList tracks READ tracks NOTIFY timelineChanged)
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
  Q_PROPERTY(int pendingImports READ pendingImports NOTIFY pendingImportsChanged)
  Q_PROPERTY(bool exporting READ exporting NOTIFY exportingChanged)
  Q_PROPERTY(int exportFormat READ exportFormat WRITE setExportFormat NOTIFY exportFormatChanged)
  Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)

public:
  explicit EditorController(WindowManager &windows, QObject *parent = nullptr);
  ~EditorController() override;

  [[nodiscard]] QVariantList tracks() const;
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
  [[nodiscard]] int pendingImports() const { return pending_imports_; }
  [[nodiscard]] bool exporting() const { return export_.has_value(); }
  [[nodiscard]] int exportFormat() const { return static_cast<int>(export_format_); }
  [[nodiscard]] bool playing() const { return playing_; }
  [[nodiscard]] const ::wam::editor::Timeline &timeline() const { return project_.timeline(); }
  [[nodiscard]] PlayerWindow *viewer() const { return viewer_.data(); }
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
  Q_INVOKABLE void play();
  Q_INVOKABLE void pause();

  // Editing; each is one undo step and false when refused.
  Q_INVOKABLE void select(int clipId);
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
  Q_INVOKABLE QString exportSuffix() const;
  Q_INVOKABLE void exportTo(const QUrl &destination);
  Q_INVOKABLE void cancelExport();

signals:
  void timelineChanged();
  void playheadChanged();
  void selectionChanged();
  void projectChanged();
  void statusChanged();
  void pendingImportsChanged();
  void exportingChanged();
  void exportFormatChanged();
  void playingChanged();
  // One line per finished import and export, for the test seam's receipts.
  void importFinished(const QString &path, bool ok);
  void exportFinished(bool ok, const QString &message);

private:
  using Ticks = ::wam::editor::Ticks;

  void setStatus(const QString &status);
  void setPlayheadTicks(Ticks ticks, bool seekViewer);
  void setPlaying(bool playing);
  void edited();
  void probeKeyframes(std::uint32_t media, const QString &path);
  void finishImport();
  void pollExport();
  void endExport();

  // Viewer driving.
  PlayerWindow *ensureViewer();
  struct Cue {
    std::uint32_t clip = 0;
    Ticks source = 0;
  };
  // The first video track's clip under timeline time `at`.
  [[nodiscard]] std::optional<::wam::editor::Clip> videoClipAt(Ticks at) const;
  [[nodiscard]] std::optional<::wam::editor::Clip> videoClipAfter(Ticks at) const;
  void cueViewer(const ::wam::editor::Clip &clip, Ticks source_time, bool play);
  void applyPendingCue();
  void followViewer();
  void advanceFrom(std::uint32_t clip);
  void tickGap();

  WindowManager &windows_;
  QQuickWindow *window_ = nullptr;
  QPointer<PlayerWindow> viewer_;

  ::wam::editor::Project project_;
  ::wam::editor::Timeline saved_;
  ::wam::editor::FactsByMedia facts_;
  QString project_path_;
  std::uint32_t selected_ = 0;
  Ticks playhead_ = 0;
  QString status_;
  int pending_imports_ = 0;

  bool playing_ = false;
  // The clip the viewer is presenting, and a cue waiting for its open.
  std::uint32_t current_clip_ = 0;
  std::uint32_t advance_pending_ = 0;
  struct PendingCue {
    QUrl source;
    Ticks seconds_ticks = 0;
    bool play = false;
  };
  std::optional<PendingCue> pending_cue_;
  // Wall-clock playback across a gap in the video track.
  QTimer *gap_timer_ = nullptr;
  QElapsedTimer gap_clock_;
  Ticks gap_origin_ = 0;

  ::wam::ExportFormat export_format_ = ::wam::ExportFormat::Mp4H264;
  ::wam::BackgroundJob export_job_;
  struct ExportJob {
    std::filesystem::path output;
    std::filesystem::path staging;
    std::filesystem::path list;
    bool cancel_requested = false;
  };
  std::optional<ExportJob> export_;
  QTimer *export_timer_ = nullptr;
};

} // namespace wam::qt
