#pragma once

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QQuickImageProvider>
#include <QSet>
#include <QThread>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantMap>

#include <cstdint>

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
  [[nodiscard]] const QByteArray *peaks(std::uint32_t media);
  static constexpr qsizetype kResidentPeakBudget = 8 << 20;
  [[nodiscard]] qsizetype residentPeakBytes() const { return peaks_.totalCost(); }
  static constexpr int kPeaksPerSecond = 100;

  static QString cacheDirectory();
  static constexpr qint64 kCacheBudgetBytes = 512ll << 20;
  static constexpr int kStripHeight = 90;   // pixels, for 2x displays at 45 pt
  static constexpr int kWaveHeight = 64;

signals:
  void artChanged();

private:
  class Worker;
  Worker *worker_;
  QThread thread_;
  quint64 generation_ = 0;
  QHash<quint32, QString> paths_;
  QHash<quint32, QString> peak_files_;
  QSet<quint32> loading_peaks_;
  QCache<quint32, QByteArray> peaks_{kResidentPeakBudget};
  QVariantMap art_;
};

// Qt issues these requests on its image loader. Shares the decoded sheet
// across all visible filmstrip tiles and waveform crops.
class EditorArtImages final : public QQuickImageProvider {
 public:
  static constexpr qsizetype kBudget = 16 << 20;
  EditorArtImages();
  QImage requestImage(const QString& id, QSize* size, const QSize& requested) override;
  qsizetype residentBytes() const;
 private:
  mutable QMutex mutex_;
  QCache<QString, QImage> sheets_{kBudget};
};

} // namespace wam::qt
