#pragma once

#include "media/chapters.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace wam::qt {

// One window's chapter list, whichever engine plays the file.
//
// Two sources, held apart so a route flip can neither lose nor duplicate a
// chapter:
//   * the FILE's list, read by this object on a worker thread with the neutral
//     readers (media/chapters.hpp: Matroska/WebM, MP4/MOV), route-agnostic,
//     exactly like the native subtitle lane;
//   * the ENGINE's list, mpv's `chapter-list`, for containers those readers do
//     not cover (AVI, Ogg, ...) and for a Matroska ordered edition, which mpv
//     re-times and the neutral reader declines (ChapterLoad::deferToEngine).
// The file's list wins when it has any chapter; otherwise the engine's is
// shown. Both pass through chapters::finalizeChapters.
class ChapterList final : public QObject {
  Q_OBJECT

public:
  explicit ChapterList(QObject *parent = nullptr);
  ~ChapterList() override;

  // Forgets both lists and, for a local file, starts reading its chapters.
  // Any read in flight is cancelled and joined first.
  void reset(const std::optional<std::filesystem::path> &file);
  // mpv's list for the current file (seconds, title); empty clears it.
  void setEngineChapters(std::vector<media::chapters::Chapter> chapters);
  // Drops chapters at or past the end once the duration is known.
  void setDuration(double seconds);

  // Starts in seconds, ascending: what the navigation functions take.
  [[nodiscard]] const std::vector<double> &starts() const noexcept {
    return starts_;
  }
  [[nodiscard]] int count() const noexcept {
    return static_cast<int>(effective_.size());
  }
  [[nodiscard]] QString title(int index) const;
  // [{start, title}, ...] for QML.
  [[nodiscard]] QVariantList toVariantList() const;

signals:
  void changed();

private:
  void rebuild();
  void cancelLoad();

  std::vector<media::chapters::Chapter> file_;
  bool file_defers_ = false;
  std::vector<media::chapters::Chapter> engine_;
  std::int64_t duration_ns_ = 0;
  std::vector<media::chapters::Chapter> effective_;
  std::vector<double> starts_;

  // At most one worker; always joined before it is replaced or destroyed.
  std::thread worker_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  std::uint64_t generation_ = 0;
};

} // namespace wam::qt
