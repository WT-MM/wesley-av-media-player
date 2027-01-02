#pragma once

#include "media/chapters.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>

#include <cstdint>
#include <vector>

namespace wam::qt {

// One window's chapter list, whichever engine plays the file.
//
// Two sources, held apart so a route flip can neither lose nor duplicate a
// chapter:
//   * the FILE's list, which FileInventory reads with the neutral readers
//     (media/chapters.hpp: Matroska/WebM, MP4/MOV), whichever engine plays;
//   * the ENGINE's list, mpv's `chapter-list`, for containers those readers do
//     not cover (AVI, Ogg, ...) and for a Matroska ordered edition, which mpv
//     re-times and the neutral reader declines (ChapterLoad::deferToEngine).
// The file's list wins when it has any chapter; otherwise the engine's is
// shown. Both pass through chapters::finalizeChapters. Until one of them comes
// there are no chapters, and the second says changed() only where it differs.
class ChapterList final : public QObject {
  Q_OBJECT

public:
  using QObject::QObject;

  // Forgets both lists: another file.
  void reset();
  void setFileChapters(const media::chapters::ChapterLoad &load);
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

  std::vector<media::chapters::Chapter> file_;
  bool file_defers_ = false;
  std::vector<media::chapters::Chapter> engine_;
  std::int64_t duration_ns_ = 0;
  std::vector<media::chapters::Chapter> effective_;
  std::vector<double> starts_;
};

} // namespace wam::qt
