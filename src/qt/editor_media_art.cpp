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
#include <deque>
#include <memory>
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

// The event loop, FFmpeg pipes, peak reduction, PNG encoding, directory
// walks and disk reads live on one worker. Only the active meter's small
// peak vectors and the image URLs cross to the UI thread.
class EditorMediaArt::Worker final : public QObject {
 public:
  explicit Worker(EditorMediaArt *owner) : owner_(owner) {}
  void initialize();
  void request(std::uint32_t media, const QString& path, bool video, bool audio, double seconds);
  void cancel(quint64 generation);
  void loadPeaks(quint32 media, const QString& file, const QString& path, quint64 generation);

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

  EditorMediaArt *owner_;
  quint64 generation_ = 0;
  QString directory_;
  std::deque<Job> queue_;
  int running_ = 0;
  QHash<QProcess *, Job> processes_;
  // A waveform has three sibling files with the same cache key. Aliased
  // bin rows can share them. Drop their request guards after eviction.
  QHash<QString, QHash<quint32, QString>> published_;
};

QString EditorMediaArt::cacheDirectory() {
#if defined(Q_OS_MACOS)
  // From $HOME rather than QStandardPaths (which asks AppKit for the real
  // user's directory): the same place for a user, and a test launch with
  // its own HOME keeps its own cache.
  return QDir::homePath() + QStringLiteral("/Library/Caches/WAM/editor");
#else
  return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/editor");
#endif
}

void EditorMediaArt::Worker::initialize() {
  directory_ = EditorMediaArt::cacheDirectory();
  QDir().mkpath(directory_);
}

EditorArtImages::EditorArtImages()
    : QQuickImageProvider(Image, QQmlImageProviderBase::ForceAsynchronousImageLoading) {}

qsizetype EditorArtImages::residentBytes() const {
  QMutexLocker lock(&mutex_);
  return sheets_.totalCost();
}

QImage EditorArtImages::requestImage(const QString& id, QSize* size, const QSize&) {
  const auto parts = id.split('/');
  if (parts.size() != 1 && parts.size() != 3) return {};
  const auto& name = parts.front();
  if ((!name.endsWith("-strip.jpg") && !name.endsWith("-wave.png") && !name.endsWith("-wave-dark.png")) ||
      name.contains('\\') || name.contains("..")) return {};
  QImage sheet;
  {
    QMutexLocker lock(&mutex_);
    if (const auto* cached = sheets_.object(name)) sheet = *cached;
  }
  if (sheet.isNull()) {
    QImageReader reader(QDir(EditorMediaArt::cacheDirectory()).filePath(name));
    const QSize dimensions = reader.size();
    if (!dimensions.isValid() || qint64(dimensions.width()) * dimensions.height() > kBudget / 4) return {};
    sheet = reader.read();
    if (sheet.isNull()) return {};
    QMutexLocker lock(&mutex_);
    sheets_.insert(name, new QImage(sheet), sheet.sizeInBytes());
  }
  if (parts.size() == 3) {
    bool validX, validWidth;
    const int x = parts[1].toInt(&validX), width = parts[2].toInt(&validWidth);
    if (!validX || !validWidth || x < 0 || x >= sheet.width() || width <= 0) return {};
    sheet = sheet.copy(x, 0, std::min(width, sheet.width() - x), sheet.height());
  }
  if (size) *size = sheet.size();
  return sheet;
}

static QString imageUrl(const QString& file) {
  return QStringLiteral("image://editor-art/") + QFileInfo(file).fileName();
}

EditorMediaArt::EditorMediaArt(QObject *parent) : QObject(parent), worker_(new Worker(this)) {
  worker_->moveToThread(&thread_);
  connect(&thread_, &QThread::finished, worker_, &QObject::deleteLater);
  thread_.start();
  QMetaObject::invokeMethod(worker_, &Worker::initialize, Qt::QueuedConnection);
}

EditorMediaArt::~EditorMediaArt() {
  QMetaObject::invokeMethod(worker_, [this] { worker_->cancel(generation_); }, Qt::BlockingQueuedConnection);
  thread_.quit();
  thread_.wait();
}

void EditorMediaArt::request(std::uint32_t media, const QString& path, bool video, bool audio, double seconds) {
  if (paths_.value(media) == path || !std::isfinite(seconds) || seconds <= 0) return;
  paths_.insert(media, path);
  art_.remove(QString::number(media));
  peak_files_.remove(media);
  loading_peaks_.remove(media);
  peaks_.remove(media);
  QMetaObject::invokeMethod(worker_, [worker = worker_, media, path, video, audio, seconds] {
    worker->request(media, path, video, audio, seconds);
  });
}

void EditorMediaArt::cancel() {
  ++generation_;
  paths_.clear();
  art_.clear();
  peak_files_.clear();
  loading_peaks_.clear();
  peaks_.clear();
  QMetaObject::invokeMethod(worker_, [worker = worker_, generation = generation_] { worker->cancel(generation); });
  emit artChanged();
}

const QByteArray* EditorMediaArt::peaks(std::uint32_t media) {
  if (auto* bytes = peaks_.object(media)) return bytes;
  const auto file = peak_files_.constFind(media);
  if (file == peak_files_.cend() || loading_peaks_.contains(media)) return nullptr;
  loading_peaks_.insert(media);
  QMetaObject::invokeMethod(worker_, [worker = worker_, media, file = *file, path = paths_.value(media), gen = generation_] {
    worker->loadPeaks(media, file, path, gen);
  });
  return nullptr;
}

void EditorMediaArt::Worker::loadPeaks(quint32 media, const QString& file, const QString& path, quint64 generation) {
  QFile in(file);
  QByteArray bytes;
  if (in.open(QIODevice::ReadOnly) && in.size() > 0 && in.size() <= 2 * kMaximumBuckets && in.size() % 2 == 0)
    bytes = in.read(2 * kMaximumBuckets);
  QMetaObject::invokeMethod(owner_, [owner = owner_, media, path, generation, bytes] {
    if (owner->generation_ != generation || owner->paths_.value(media) != path) return;
    owner->loading_peaks_.remove(media);
    if (!bytes.isEmpty()) owner->peaks_.insert(media, new QByteArray(bytes), bytes.size());
    else owner->peak_files_.remove(media);  // A missing/evicted file must not queue a read on every tick.
  });
}

QString EditorMediaArt::Worker::cachePath(const QString &source, std::uint32_t kind, const char *suffix) const {
  const QFileInfo info(source);
  const QByteArray path = info.absoluteFilePath().toUtf8();
  const std::uint64_t key =
      wam_cache_key(reinterpret_cast<const std::uint8_t *>(path.constData()), std::size_t(path.size()),
                    std::uint64_t(info.size()), info.lastModified().toMSecsSinceEpoch() * 1'000'000, kind);
  return directory_ + QLatin1Char('/') + QString::number(key, 16).rightJustified(16, QLatin1Char('0')) +
         QLatin1String(suffix);
}

void EditorMediaArt::Worker::request(std::uint32_t media, const QString &path, bool video, bool audio, double seconds) {
  std::erase_if(queue_, [media](const Job& job) { return job.media == media; });
  if (video) {
    Job job{media, path, true, seconds, cachePath(path, WAM_CACHE_FILMSTRIP, "-strip.jpg"), 0};
    job.frames = std::clamp(int(std::lround(seconds / 2.0)), 4, 48);
    queue_.push_back(job);
  }
  if (audio)
    queue_.push_back(Job{media, path, false, seconds, cachePath(path, WAM_CACHE_PEAKS, "-wave.png"), 0});
  pump();
}

void EditorMediaArt::Worker::cancel(quint64 generation) {
  generation_ = generation;
  published_.clear();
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

}

void EditorMediaArt::Worker::pump() {
  while (running_ < kConcurrentJobs && !queue_.empty()) {
    const Job job = queue_.front();
    queue_.pop_front();
    QString dark = job.output;
    dark.replace(QStringLiteral("-wave.png"), QStringLiteral("-wave-dark.png"));
    QString raw = job.output;
    raw.replace(QStringLiteral("-wave.png"), QStringLiteral("-peaks.bin"));
    if (QFileInfo::exists(job.output) && (job.filmstrip || (QFileInfo::exists(dark) && QFileInfo::exists(raw)))) {
      // A cache hit: mark it used, so eviction keeps it.
      const auto touch = [](const QString &path) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
      };
      touch(job.output);
      if (!job.filmstrip) { touch(dark); touch(raw); }
      publish(job);
      continue;
    }
    run(job);
  }
}

void EditorMediaArt::Worker::run(const Job &job) {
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

void EditorMediaArt::Worker::finished(const Job &job, bool ok) {
  if (ok) {
    publish(job);
    evict();
  } else {
    QFile::remove(job.output);
  }
  pump();
}

void EditorMediaArt::Worker::publish(const Job &job) {
  QVariantMap entry;
  QString raw;
  if (job.filmstrip) {
    // The tile width is read back, not predicted: FFmpeg rounds `-2` to an
    // even width its own way, and an error of one pixel per tile would walk
    // the last frames off their marks.
    const QSize strip = QImageReader(job.output).size();
    if (!strip.isValid() || job.frames <= 0)
      return;
    entry.insert(QStringLiteral("filmstrip"), imageUrl(job.output));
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
    entry.insert(QStringLiteral("waveLight"), imageUrl(job.output));
    entry.insert(QStringLiteral("waveDark"), imageUrl(dark));
    raw = job.output;
    raw.replace(QStringLiteral("-wave.png"), QStringLiteral("-peaks.bin"));
  }
  published_[QFileInfo(job.output).fileName().section('-', 0, 0)].insert(job.media, job.path);
  QMetaObject::invokeMethod(owner_, [owner = owner_, job, generation = generation_, entry, raw] {
    if (generation != owner->generation_ || owner->paths_.value(job.media) != job.path) return;
    const QString key = QString::number(job.media);
    QVariantMap combined = owner->art_.value(key).toMap();
    combined.insert(entry);
    owner->art_.insert(key, combined);
    if (!raw.isEmpty()) owner->peak_files_.insert(job.media, raw);
    emit owner->artChanged();
  });
}

void EditorMediaArt::Worker::evict() {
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
  QHash<quint32, QString> invalid;
  for (qsizetype i = 0; i < files.size(); ++i) {
    if (marks[std::size_t(i)] && QFile::remove(files[i].absoluteFilePath()))
      invalid.insert(published_.take(files[i].fileName().section('-', 0, 0)));
  }
  if (!invalid.isEmpty())
    QMetaObject::invokeMethod(owner_, [owner = owner_, generation = generation_, invalid] {
      if (owner->generation_ != generation) return;
      for (auto it = invalid.cbegin(); it != invalid.cend(); ++it)
        if (owner->paths_.value(it.key()) == it.value()) owner->paths_.remove(it.key());
    });
}

} // namespace wam::qt
