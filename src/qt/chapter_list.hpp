#pragma once

#include "media/chapters.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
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

  // Starts with any resolver chapters, or reads a local file on a worker.
  // Any read in flight is cancelled (not waited for).
  void reset(const std::optional<std::filesystem::path> &file,
             std::vector<media::chapters::Chapter> chapters = {});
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

  // Workers are detached and cancelled, never waited for (see cancelLoad).
  // They reach this object only through Owner, cleared by the destructor.
  struct Owner {
    std::mutex mutex;
    ChapterList *object = nullptr;
  };
  std::shared_ptr<Owner> owner_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  std::uint64_t generation_ = 0;
};

} // namespace wam::qt
