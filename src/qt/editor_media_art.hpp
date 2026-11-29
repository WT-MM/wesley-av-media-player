#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantMap>

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>
#include <memory>

class QProcess;

namespace wam::qt {

// Filmstrips and waveforms for the editor's timeline and bin, made once per
// source and cached on disk:
//
//  * a filmstrip: one image of K frames side by side, decoded by FFmpeg --
//    from keyframes only (`-skip_frame nokey`) for a source over two
//    minutes, so a long one costs seconds;
//  * a waveform: FFmpeg decodes mono 4 kHz PCM to a pipe, the Rust core
//    (src/editor/rust) reduces it to min/max peaks as it streams and draws
//    them into a strip, once in a light-theme and once in a dark-theme ink.
//
// The decoding runs in FFmpeg processes (never this thread), at most two at
// a time; cancel() kills them. Cache files are keyed by the Rust core from
// the source's path, size and modification time, and the directory is kept
// under a byte budget by its LRU eviction.
class EditorMediaArt final : public QObject {
  Q_OBJECT

public:
  explicit EditorMediaArt(QObject *parent = nullptr);
  ~EditorMediaArt() override;

  void request(std::uint32_t media, const QString &path, bool video, bool audio, double seconds);
  void cancel();
  // {"<media id>": {"filmstrip": url, "frames": K, "waveLight": url, "waveDark": url}}
  [[nodiscard]] QVariantMap art() const { return art_; }
  // A source's peak pairs (min, max bytes), kPeaksPerSecond of them per
  // second of source; null until its waveform is made.
  [[nodiscard]] const std::vector<std::uint8_t> *peaks(std::uint32_t media) const {
    const auto found = peaks_.find(media);
    return found == peaks_.end() ? nullptr : &found->second;
  }
  static constexpr int kPeaksPerSecond = 100;

  static constexpr qint64 kCacheBudgetBytes = 512ll << 20;
  static constexpr int kStripHeight = 90;   // pixels, for 2x displays at 45 pt
  static constexpr int kWaveHeight = 64;

signals:
  void artChanged();

private:
  struct Job {
    std::uint32_t media = 0;
    QString path;
    bool filmstrip = true;
    double seconds = 0;
    QString output;   // filmstrip file, or the light waveform (dark beside it)
    int frames = 0;
  };
  void pump();
  void run(const Job &job);
  void finished(const Job &job, bool ok);
  void publish(const Job &job);
  void evict();
  [[nodiscard]] QString cachePath(const QString &source, std::uint32_t kind, const char *suffix) const;

  QString directory_;
  std::deque<Job> queue_;
  int running_ = 0;
  QHash<QProcess *, Job> processes_;
  QVariantMap art_;
  std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> peaks_;
};

} // namespace wam::qt
