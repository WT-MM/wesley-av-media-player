#pragma once

#include "media/chapters.hpp"
#include "qt/audio_tracks.hpp"
#include "qt/file_work.hpp"
#include "qt/subtitle_sources.hpp"

#include <QObject>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace wam::qt {

// The tracks that WAM's own readers find in a file and can play or show.
struct FileTracks {
  std::vector<AudioTrackInfo> audio;
  std::vector<SubtitleSources::Source> text;
};

// What is in one window's file, read once, beside playback and off the GUI
// thread, whichever engine plays it. The native engine has no list of its own:
// this is its list. mpv has one, which can hold more than WAM knows how to play,
// and that list is shown while mpv plays. The two are never mixed; a track has
// the same number in both.
//
// The tracks come first. Chapters can take a look at every Cluster of a film.
class FileInventory final : public QObject {
  Q_OBJECT

public:
  using QObject::QObject;
  ~FileInventory() override { cancel(); }

  // Forgets the last file and reads this one, if it is one. `audio` lists the
  // sound of what is not Matroska; null where there is no native engine.
  void read(const std::optional<std::filesystem::path> &file, AudioTrackProbe audio);
  // Null until they have been read.
  [[nodiscard]] const FileTracks *tracks() const noexcept { return tracks_ ? &*tracks_ : nullptr; }

signals:
  void tracksRead();
  void chaptersRead(const wam::media::chapters::ChapterLoad &chapters);

private:
  void cancel();

  std::optional<FileTracks> tracks_;
  LatestFileRead read_;
  std::shared_ptr<std::atomic<bool>> cancel_;
};

} // namespace wam::qt
