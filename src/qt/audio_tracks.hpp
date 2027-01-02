#pragma once

#include "media/byte_source.hpp"

#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include "qt/file_work.hpp"
#include <optional>
#include <string>
#include <vector>

namespace wam::qt {

// One audio track of a file, as a reader beside playback saw it.
//
// `nativeId` is the identity the native backend the router picks for this
// file takes as MediaTrackSelection::preferredAudio: the MP4 track_ID
// (AVFoundation), the TrackNumber (Matroska), the elementary PID (MPEG-TS)
// or the stream index + 1 (libavformat). The same mapping WAMKit lists.
struct AudioTrackInfo {
  std::uint64_t nativeId = 0;
  // The same stream for FFmpeg, behind "0:": its index, or "i:" and the number
  // the file gives it. Never its place in this list: FFmpeg and mpv also count
  // tracks that the list leaves out.
  std::string stream;
  // Which of a transport stream's programs holds it, as mpv counts them: it
  // plays one of them as well.
  int program = 0;
  std::string language;
  std::string title;
  // Free text from whichever reader saw it ("A_AAC", "mp4a", "aac", ...);
  // audioCodecName() turns it into what a person calls it.
  std::string codec;
  unsigned channels = 0;
  bool defaultFlag = false;
};

// Reads a local file's audio tracks off the GUI thread. Bounded and
// cancellable; empty when the file is not one the readers know.
using AudioTrackProbe = std::vector<AudioTrackInfo> (*)(
    const std::filesystem::path &, media::CancellationToken);

// The native route's AudioTrackProbe (src/qt/macos/audio_track_probe.mm,
// native builds only).
[[nodiscard]] std::vector<AudioTrackInfo>
probeNativeAudioTracks(const std::filesystem::path &, media::CancellationToken);

// At most this many audio tracks are listed (Matroska's own budget is 64).
inline constexpr std::size_t kMaximumAudioTracks = 64;

// "AAC", "AC-3", "Opus"... from any reader's codec text; empty when unknown.
[[nodiscard]] QString audioCodecName(const QString &codec);
// Lower ranks are better. ISO 639-1 and both ISO 639-2 spellings match
// regional UI locales (for example, fre and fr-CA).
int trackLanguageRank(const QString &language, const QStringList &uiLanguages);
// The caption language a tag names, as a kCaptionLanguages code: "es" for
// "spa", "es" or "es-MX". Empty when the captioner does not know it.
[[nodiscard]] QString captionLanguageFromTag(const QString &tag);
// The menu label: "Track 2: Commentary (English) — AC-3 5.1". Language is
// an ISO 639 code ("eng", "fr", "und"); every part but the number is
// optional. Text is sanitized (control characters dropped, capped).
[[nodiscard]] QString audioTrackLabel(int ordinal, const QString &language,
                                      const QString &title, const QString &codec,
                                      unsigned channels);

// One window's file-side audio track list (the native route's inventory),
// read on a worker thread like ChapterList. Every reset cancels the read in
// flight and drops its late result.
class AudioTrackList final : public QObject {
  Q_OBJECT

public:
  explicit AudioTrackList(QObject *parent = nullptr);
  ~AudioTrackList() override;

  void reset(const std::optional<std::filesystem::path> &file,
             AudioTrackProbe probe);
  [[nodiscard]] const std::vector<AudioTrackInfo> &tracks() const noexcept {
    return tracks_;
  }
  // True once the read for the current file finished (with or without
  // tracks).
  [[nodiscard]] bool ready() const noexcept { return ready_; }

signals:
  void changed();

private:
  void cancelLoad();

  std::vector<AudioTrackInfo> tracks_;
  bool ready_ = false;
  LatestFileRead read_;
  std::shared_ptr<std::atomic<bool>> cancel_;
};

} // namespace wam::qt
