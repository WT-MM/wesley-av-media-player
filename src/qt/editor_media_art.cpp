#include "editor_media_art.hpp"

#include "jobs.hpp"
#include "wam_editor_core.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QProcess>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <vector>

namespace wam::qt {
namespace {

constexpr int kConcurrentJobs = 2;
constexpr int kJobTimeoutMs = 120'000;
constexpr int kPcmRate = 4000;
constexpr int kSamplesPerBucket = 40;   // 100 peaks per second of source
static_assert(4000 / kSamplesPerBucket == EditorMediaArt::kPeaksPerSecond);
constexpr std::uint32_t kMaximumBuckets = 1u << 20;
constexpr int kMaximumWaveWidth = 8000;
// Inks: darker than the light theme's audio clip fill, lighter than the dark
// theme's, so the shape always reads against its own clip.
constexpr std::uint32_t kWaveInkLight = 0x245a3ae6;
constexpr std::uint32_t kWaveInkDark = 0xb9e6c8e6;

struct PeaksDeleter {
  void operator()(WamPeaks *peaks) const { wam_peaks_free(peaks); }
};

QString ffmpegPath() {
  const auto search = ::wam::executableSearch("FFmpeg", "ffmpeg", nullptr);
  const auto found = ::wam::resolveTool(search, ::wam::toolIsExecutable);
  return found.empty() ? QString() : QString::fromStdString(found.string());
}

bool renderWave(const std::vector<std::uint8_t> &pairs, std::size_t buckets, std::uint32_t ink,
                const QString &output) {
  const int width = int(std::clamp<std::size_t>(buckets, 1, kMaximumWaveWidth));
  QImage image(width, EditorMediaArt::kWaveHeight, QImage::Format_RGBA8888_Premultiplied);
  if (image.isNull() || image.bytesPerLine() != width * 4)
    return false;
  if (!wam_waveform_render(pairs.data(), buckets, std::uint32_t(width), EditorMediaArt::kWaveHeight, ink,
                           image.bits(), std::size_t(image.sizeInBytes())))
    return false;
  return image.save(output, "PNG");
}

} // namespace

EditorMediaArt::EditorMediaArt(QObject *parent) : QObject(parent) {
#if defined(Q_OS_MACOS)
  // From $HOME rather than QStandardPaths (which asks AppKit for the real
  // user's directory): the same place for a user, and a test launch with
  // its own HOME keeps its own cache.
  directory_ = QDir::homePath() + QStringLiteral("/Library/Caches/WAM/editor");
#else
  directory_ = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/editor");
#endif
  QDir().mkpath(directory_);
}

EditorMediaArt::~EditorMediaArt() { cancel(); }

QString EditorMediaArt::cachePath(const QString &source, std::uint32_t kind, const char *suffix) const {
  const QFileInfo info(source);
  const QByteArray path = info.absoluteFilePath().toUtf8();
  const std::uint64_t key =
      wam_cache_key(reinterpret_cast<const std::uint8_t *>(path.constData()), std::size_t(path.size()),
                    std::uint64_t(info.size()), info.lastModified().toMSecsSinceEpoch() * 1'000'000, kind);
  return directory_ + QLatin1Char('/') + QString::number(key, 16).rightJustified(16, QLatin1Char('0')) +
         QLatin1String(suffix);
}

void EditorMediaArt::request(std::uint32_t media, const QString &path, bool video, bool audio, double seconds) {
  if (art_.contains(QString::number(media)) || !std::isfinite(seconds) || seconds <= 0)
    return;
  art_.insert(QString::number(media), QVariantMap{});
  if (video) {
    Job job{media, path, true, seconds, cachePath(path, WAM_CACHE_FILMSTRIP, "-strip.jpg"), 0};
    job.frames = std::clamp(int(std::lround(seconds / 2.0)), 4, 48);
    queue_.push_back(job);
  }
  if (audio)
    queue_.push_back(Job{media, path, false, seconds, cachePath(path, WAM_CACHE_PEAKS, "-wave.png"), 0});
  pump();
}

void EditorMediaArt::cancel() {
  queue_.clear();
  const auto running = processes_.keys();
  processes_.clear();
  for (QProcess *process : running) {
    process->disconnect(this);
    process->kill();
    process->waitForFinished(1000);
    process->deleteLater();
  }
  running_ = 0;
  art_.clear();
  emit artChanged();
}

void EditorMediaArt::pump() {
  while (running_ < kConcurrentJobs && !queue_.empty()) {
    const Job job = queue_.front();
    queue_.pop_front();
    QString dark = job.output;
    dark.replace(QStringLiteral("-wave.png"), QStringLiteral("-wave-dark.png"));
    QString raw = job.output;
    raw.replace(QStringLiteral("-wave.png"), QStringLiteral("-peaks.bin"));
    if (QFileInfo::exists(job.output) && (job.filmstrip || (QFileInfo::exists(dark) && QFileInfo::exists(raw)))) {
      // A cache hit: mark it used, so eviction keeps it.
      QFile(job.output).setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
      publish(job);
      continue;
    }
    run(job);
  }
}

void EditorMediaArt::run(const Job &job) {
  const QString ffmpeg = ffmpegPath();
  if (ffmpeg.isEmpty())
    return;
  auto *process = new QProcess(this);
  process->setProgram(ffmpeg);
  process->setStandardInputFile(QProcess::nullDevice());
  QStringList args{QStringLiteral("-hide_banner"), QStringLiteral("-v"), QStringLiteral("error"),
                   QStringLiteral("-nostdin")};
  std::shared_ptr<WamPeaks> peaks;
  if (job.filmstrip) {
    process->setStandardOutputFile(QProcess::nullDevice());
    const double rate = job.frames / job.seconds;
    // Keyframes only for long sources (seconds of work, not minutes); a
    // short one is decoded whole, so every tile gets its own frame -- the
    // keyframe-only decode delivers too few frames near the end for that.
    args << QStringLiteral("-y");
    if (job.seconds > 120.0)
      args << QStringLiteral("-skip_frame") << QStringLiteral("nokey");
    args << QStringLiteral("-i")
         << job.path << QStringLiteral("-an") << QStringLiteral("-vf")
         << QStringLiteral("fps=%1:eof_action=pass,scale=-2:%2:flags=bilinear,tile=%3x1")
                .arg(rate, 0, 'f', 6).arg(kStripHeight).arg(job.frames)
         << QStringLiteral("-frames:v") << QStringLiteral("1") << QStringLiteral("-q:v") << QStringLiteral("5")
         << job.output;
  } else {
    peaks.reset(wam_peaks_new(kSamplesPerBucket, kMaximumBuckets), PeaksDeleter{});
    args << QStringLiteral("-i") << job.path << QStringLiteral("-vn") << QStringLiteral("-ac") << QStringLiteral("1")
         << QStringLiteral("-ar") << QString::number(kPcmRate) << QStringLiteral("-f") << QStringLiteral("s16le")
         << QStringLiteral("-");
    connect(process, &QProcess::readyReadStandardOutput, this, [process, peaks] {
      const QByteArray chunk = process->readAllStandardOutput();
      wam_peaks_push(peaks.get(), reinterpret_cast<const std::uint8_t *>(chunk.constData()), std::size_t(chunk.size()));
    });
  }
  process->setArguments(args);
  processes_.insert(process, job);
  ++running_;
  connect(process, &QProcess::finished, this, [this, process, peaks](int code, QProcess::ExitStatus status) {
    const auto found = processes_.find(process);
    if (found == processes_.end())
      return;
    const Job job = found.value();
    processes_.erase(found);
    --running_;
    process->deleteLater();
    bool ok = status == QProcess::NormalExit && code == 0;
    if (ok && peaks) {
      const QByteArray rest = process->readAllStandardOutput();
      wam_peaks_push(peaks.get(), reinterpret_cast<const std::uint8_t *>(rest.constData()), std::size_t(rest.size()));
      const std::size_t buckets = wam_peaks_finish(peaks.get());
      std::vector<std::uint8_t> pairs(buckets * 2);
      wam_peaks_copy(peaks.get(), pairs.data(), buckets);
      QString dark = job.output;
      dark.replace(QStringLiteral("-wave.png"), QStringLiteral("-wave-dark.png"));
      ok = buckets > 0 && renderWave(pairs, buckets, kWaveInkLight, job.output) &&
           renderWave(pairs, buckets, kWaveInkDark, dark);
      // The pairs themselves, for the program meter.
      QString raw = job.output;
      raw.replace(QStringLiteral("-wave.png"), QStringLiteral("-peaks.bin"));
      QSaveFile out(raw);
      if (ok && out.open(QIODevice::WriteOnly)) {
        out.write(reinterpret_cast<const char *>(pairs.data()), qint64(pairs.size()));
        out.commit();
      }
    }
    finished(job, ok);
  });
  connect(process, &QProcess::errorOccurred, this, [process](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart)
      emit process->finished(-1, QProcess::CrashExit);
  });
  QTimer::singleShot(kJobTimeoutMs, process, [process] { process->kill(); });
  process->start();
}

void EditorMediaArt::finished(const Job &job, bool ok) {
  if (ok) {
    publish(job);
    evict();
  } else {
    QFile::remove(job.output);
  }
  pump();
}

void EditorMediaArt::publish(const Job &job) {
  const QString key = QString::number(job.media);
  QVariantMap entry = art_.value(key).toMap();
  if (job.filmstrip) {
    // The tile width is read back, not predicted: FFmpeg rounds `-2` to an
    // even width its own way, and an error of one pixel per tile would walk
    // the last frames off their marks.
    const QSize strip = QImageReader(job.output).size();
    if (!strip.isValid() || job.frames <= 0)
      return;
    entry.insert(QStringLiteral("filmstrip"), QUrl::fromLocalFile(job.output));
    entry.insert(QStringLiteral("frames"), job.frames);
    entry.insert(QStringLiteral("tileWidth"), strip.width() / job.frames);
    entry.insert(QStringLiteral("tileHeight"), strip.height());
  } else {
    QString dark = job.output;
    dark.replace(QStringLiteral("-wave.png"), QStringLiteral("-wave-dark.png"));
    const QSize wave = QImageReader(job.output).size();
    if (!wave.isValid())
      return;
    entry.insert(QStringLiteral("waveWidth"), wave.width());
    entry.insert(QStringLiteral("waveHeight"), wave.height());
    entry.insert(QStringLiteral("waveLight"), QUrl::fromLocalFile(job.output));
    entry.insert(QStringLiteral("waveDark"), QUrl::fromLocalFile(dark));
    QString raw = job.output;
    raw.replace(QStringLiteral("-wave.png"), QStringLiteral("-peaks.bin"));
    QFile in(raw);
    if (in.open(QIODevice::ReadOnly) && in.size() < (64ll << 20)) {
      const QByteArray bytes = in.readAll();
      peaks_[job.media].assign(bytes.begin(), bytes.end() - (bytes.size() % 2));
    }
  }
  art_.insert(key, entry);
  emit artChanged();
}

void EditorMediaArt::evict() {
  const QFileInfoList files = QDir(directory_).entryInfoList(QDir::Files);
  std::vector<std::uint64_t> sizes;
  std::vector<std::int64_t> used;
  for (const QFileInfo &file : files) {
    sizes.push_back(std::uint64_t(file.size()));
    used.push_back(file.lastModified().toMSecsSinceEpoch());
  }
  std::vector<std::uint8_t> marks(files.size());
  if (wam_cache_evict(sizes.data(), used.data(), sizes.size(), std::uint64_t(kCacheBudgetBytes), marks.data()) == 0)
    return;
  for (qsizetype i = 0; i < files.size(); ++i)
    if (marks[std::size_t(i)] != 0)
      QFile::remove(files[i].absoluteFilePath());
}

} // namespace wam::qt
