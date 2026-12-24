#pragma once

#include "play_queue.hpp"

#include <QList>
#include <QObject>
#include <QString>
#include <QUrl>

#include <filesystem>
#include <functional>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace wam::qt {

class AppSettings;
class PlayerController;

// One window's play queue, on top of the Qt-free wam::PlayQueue. It drives
// the window's controller only through open/play/seekTo, so it works the
// same on the native route and the compatibility route.
//
// Where the queue comes from:
// - Any open of a file that is not already in the queue (Finder, File > Open,
//   a drop, argv) makes that file the queue, then fills in the media files of
//   its folder in natural order once a background listing returns. It hooks
//   the controller's sourceChanged, so no open path can bypass it.
// - Dropping several media files queues them in drop order (openUrls).
//
// At the end of a played-through file (PlayerController::endReached): Repeat
// One replays it; otherwise the next entry opens in the same window, Repeat
// All wrapping at the end. A folder queue advances on its own only while the
// "Play next file in folder automatically" preference is on; an explicit
// queue (several files dropped) and an explicit Repeat All always advance.
// An advanced-to file resumes at its remembered position like any open.
class PlayQueueController final : public QObject {
  Q_OBJECT

  Q_PROPERTY(int count READ count NOTIFY changed)
  Q_PROPERTY(int currentIndex READ currentIndex NOTIFY changed)
  Q_PROPERTY(bool canNext READ canNext NOTIFY changed)
  Q_PROPERTY(bool canPrevious READ canPrevious NOTIFY changed)
  // 0 Off, 1 One, 2 All.
  Q_PROPERTY(int repeatMode READ repeatMode WRITE setRepeatMode NOTIFY changed)
  // Bumped on every change, so a QML binding over titleAt()/pathAt() re-reads
  // after a reorder that leaves `count` alone (the queue panel).
  Q_PROPERTY(int revision READ revision NOTIFY changed)

public:
  // Previous File within this many seconds of the start goes to the previous
  // entry; later it restarts the current one (the Music/iTunes convention).
  static constexpr double kRestartThresholdSeconds = 3.0;

  PlayQueueController(PlayerController &player, const AppSettings &settings,
                      QObject *parent = nullptr);
  ~PlayQueueController() override;

  [[nodiscard]] int count() const { return queue_.size(); }
  [[nodiscard]] int currentIndex() const { return queue_.current(); }
  [[nodiscard]] bool canNext() const { return queue_.nextIndex() >= 0; }
  [[nodiscard]] bool canPrevious() const { return queue_.previousIndex() >= 0; }
  [[nodiscard]] int repeatMode() const { return static_cast<int>(queue_.repeat()); }
  [[nodiscard]] bool isExplicit() const { return explicit_; }
  [[nodiscard]] bool scanning() const { return scans_in_flight_ > 0; }
  [[nodiscard]] const ::wam::PlayQueue &queue() const { return queue_; }
  [[nodiscard]] int revision() const { return revision_; }

  void setRepeatMode(int mode);
  // The file name of entry `index`, for the Up Next menu ("" out of range).
  Q_INVOKABLE QString titleAt(int index) const;
  Q_INVOKABLE bool next();
  Q_INVOKABLE bool previous();
  Q_INVOKABLE bool jumpTo(int index);
  // Several dropped files: queue the media among them in drop order and play
  // the first. False (nothing done) for fewer than two media files, so the
  // caller's single-file drop handling applies. Subtitle files dropped with
  // them attach to the video whose name they match (the sidecar rule,
  // SubtitleSources::sidecarMatch) whenever that video plays; ones that
  // match none are named in a notice.
  Q_INVOKABLE bool openUrls(const QList<QUrl> &urls);

  // The queue panel (qml/QueuePanel.qml). Each edit makes the queue
  // explicit, so a folder listing still running cannot replace it.
  // The entry's absolute path ("" for a URL entry or out of range).
  Q_INVOKABLE QString pathAt(int index) const;
  // Moves one entry; the playing entry keeps playing.
  Q_INVOKABLE bool move(int from, int to);
  // Removes one entry. Removing the playing entry plays the one that takes
  // its place; the last entry cannot be removed (Clear keeps it too).
  Q_INVOKABLE bool remove(int index);
  // Removes everything but the playing entry.
  Q_INVOKABLE bool clear();
  // The playing entry first, the rest in a random order drawn from `seed`.
  Q_INVOKABLE bool shuffle(quint32 seed);
  // Add Files…: the media files among `urls`, appended in order, skipping
  // ones already queued. Returns how many were added.
  Q_INVOKABLE int addUrls(const QList<QUrl> &urls);
  // Add Folder…: the folder's media files, natural-sorted, appended once a
  // background listing returns.
  Q_INVOKABLE void addFolder(const QUrl &folder);
  // A queue remembered from an earlier launch: entries and the index that
  // was playing. Nothing opens; the window shows the queue.
  void restore(std::vector<std::string> entries, int current);

signals:
  void changed();
  // restore() filled the queue; the window shows it.
  void restored();

private:
  void followSource();
  void finishEntry(const QUrl &source);
  bool playIndex(int index);
  bool openCurrent();
  void startScan(const std::string &path);
  void adoptScan(quint64 generation, const std::string &path,
                 std::vector<std::string> entries);
  void appendEntries(std::vector<std::string> entries);
  void edited();
  // Runs `list` on its own detached thread and hands the result to `adopt`
  // on this object's thread, or drops it if this object is gone by then.
  void listOffThread(std::function<std::vector<std::string>()> list,
                     std::function<void(PlayQueueController &, std::vector<std::string>)> adopt);

  PlayerController &player_;
  const AppSettings &settings_;
  ::wam::PlayQueue queue_;
  bool explicit_ = false;
  int revision_ = 0;
  // Subtitle files dropped with the queue's videos, by entry.
  std::unordered_map<std::string, std::vector<std::filesystem::path>> dropped_subtitles_;
  // YouTube links queued with a start time, by entry, until that entry plays:
  // the entry itself is the plain watch URL its resume position is kept under.
  std::unordered_map<std::string, QUrl> start_links_;
  // Listings run in parallel, one thread each, so a hung volume blocks only
  // its own listing; scan_generation_ discards every reply but the newest.
  int scans_in_flight_ = 0;
  quint64 scan_generation_ = 0;
  // Listing threads reach this object only through Owner, cleared (under its
  // lock) by the destructor, so a late listing can never post to a freed
  // object whatever path the window or the app takes out (chapter_list.hpp
  // does the same). Nothing depends on aboutToQuit having run.
  struct Owner {
    std::mutex mutex;
    PlayQueueController *object = nullptr;
  };
  std::shared_ptr<Owner> owner_;
};

// wam::siblingMediaFiles with macOS paths in Unicode NFC, sorted and
// de-duplicated. Qt hands the opened file over in NFC while the directory
// listing returns the bytes on disk (often NFD on macOS), so without this an
// accented file name would appear twice. macOS file systems look names up
// normalization-insensitively, so an NFC path still opens the file.
[[nodiscard]] std::vector<std::string> queueSiblingMediaFiles(const std::string &path);

} // namespace wam::qt
