#pragma once

#include "play_queue.hpp"

#include <QList>
#include <QObject>
#include <QString>
#include <QUrl>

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

public:
  // Previous File within this many seconds of the start goes to the previous
  // entry; later it restarts the current one (the Music/iTunes convention).
  static constexpr double kRestartThresholdSeconds = 3.0;

  PlayQueueController(PlayerController &player, const AppSettings &settings,
                      QObject *parent = nullptr);

  [[nodiscard]] int count() const { return queue_.size(); }
  [[nodiscard]] int currentIndex() const { return queue_.current(); }
  [[nodiscard]] bool canNext() const { return queue_.nextIndex() >= 0; }
  [[nodiscard]] bool canPrevious() const { return queue_.previousIndex() >= 0; }
  [[nodiscard]] int repeatMode() const { return static_cast<int>(queue_.repeat()); }
  [[nodiscard]] bool isExplicit() const { return explicit_; }
  [[nodiscard]] bool scanning() const { return scans_in_flight_ > 0; }
  [[nodiscard]] const ::wam::PlayQueue &queue() const { return queue_; }

  void setRepeatMode(int mode);
  // The file name of entry `index`, for the Up Next menu ("" out of range).
  Q_INVOKABLE QString titleAt(int index) const;
  Q_INVOKABLE bool next();
  Q_INVOKABLE bool previous();
  Q_INVOKABLE bool jumpTo(int index);
  // Several dropped files: queue the media among them in drop order and play
  // the first. False (nothing done) for fewer than two media files, so the
  // caller's single-file drop handling applies.
  Q_INVOKABLE bool openUrls(const QList<QUrl> &urls);

signals:
  void changed();

private:
  void followSource();
  void finishEntry(const QUrl &source);
  bool playIndex(int index);
  void startScan(const std::string &path);
  void adoptScan(quint64 generation, const std::string &path,
                 std::vector<std::string> entries);

  PlayerController &player_;
  const AppSettings &settings_;
  ::wam::PlayQueue queue_;
  bool explicit_ = false;
  // Listings run in parallel, one thread each, so a hung volume blocks only
  // its own listing; scan_generation_ discards every reply but the newest.
  int scans_in_flight_ = 0;
  quint64 scan_generation_ = 0;
};

// wam::siblingMediaFiles with every path in Unicode NFC, sorted and
// de-duplicated. Qt hands the opened file over in NFC while the directory
// listing returns the bytes on disk (often NFD on macOS), so without this an
// accented file name would appear twice. macOS file systems look names up
// normalization-insensitively, so an NFC path still opens the file.
[[nodiscard]] std::vector<std::string> nfcSiblingMediaFiles(const std::string &path);

} // namespace wam::qt
