#include "youtube_service.hpp"

#include "jobs.hpp"
#include "player_controller.hpp"
#include "test_seams.hpp"
#include "youtube_tools.hpp"
#include "window_manager.hpp"
#include "youtube_policy.hpp"

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLocale>
#include <QMimeData>
#include <QQuickWindow>
#include <QScreen>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>

#if defined(Q_OS_UNIX)
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace wam::qt {
namespace {

using namespace std::chrono_literals;

// Generous: with browser cookies the first resolve waits on macOS's keychain
// prompt for the browser's cookie key, which the user has to answer.
constexpr int kResolveTimeoutMs = 120'000;
constexpr int kEvictionIntervalMs = 60 * 60 * 1000;
constexpr int kMaximumStreamHeight = 2160;
const QString kTitleSuffix = QStringLiteral(".title");
const QString kWorkPrefix = QStringLiteral(".part-");
const QString kStreamsDirectory = QStringLiteral(".streams");

// Every yt-dlp (and the FFmpeg/JS runtime it spawns) runs in its own process
// group so cancellation reaches the whole tree. A cache download additionally
// runs niced with utility-class disk I/O: it must never compete with the
// stream the user is watching. (No --limit-rate: when nothing is playing the
// download should finish as fast as the network allows.)
void startInGroup(QProcess &process, bool background) {
#if defined(Q_OS_UNIX)
  process.setChildProcessModifier([background] {
    ::setpgid(0, 0);
    if (background) {
      ::setpriority(PRIO_PROCESS, 0, 10);
#if defined(Q_OS_MACOS)
      ::setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_UTILITY);
#endif
    }
  });
#else
  Q_UNUSED(background);
#endif
  process.start();
}

void killGroup(QProcess &process) {
#if defined(Q_OS_UNIX)
  if (const qint64 pid = process.processId(); pid > 0)
    ::kill(-static_cast<pid_t>(pid), SIGKILL);
#endif
  process.kill();
}

// Detaches and kills a process without letting its finished() reach anyone.
void abandon(QProcess *process) {
  if (process == nullptr)
    return;
  process->disconnect();
  if (process->state() != QProcess::NotRunning) {
    killGroup(*process);
    process->waitForFinished(2000);
  }
  process->deleteLater();
}

QString lastErrorLine(const QByteArray &stderr_bytes) {
  const QStringList lines = QString::fromUtf8(stderr_bytes)
                                .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
    if (it->startsWith(QLatin1String("ERROR:")))
      return it->sliced(6).trimmed();
  }
  return lines.isEmpty() ? QString() : lines.constLast().trimmed();
}

int screenPixelHeight(const PlayerWindow &window) {
  const QScreen *screen = window.window() != nullptr
                              ? window.window()->screen()
                              : QGuiApplication::primaryScreen();
  if (screen == nullptr)
    return 1080;
  const int pixels = static_cast<int>(
      std::lround(screen->size().height() * screen->devicePixelRatio()));
  return std::clamp(pixels, 144, kMaximumStreamHeight);
}

} // namespace

YouTubeService::YouTubeService(WindowManager &manager)
    : QObject(&manager), manager_(manager), tools_(new YouTubeTools(manager, this)) {
  // Launch: partial downloads and stream descriptors from an earlier process
  // are garbage by definition, then the eviction policy runs before any
  // window can open a cached file.
  cleanStaleWork();
  evict();

  eviction_timer_ = new QTimer(this);
  eviction_timer_->setInterval(kEvictionIntervalMs);
  // An hourly sweep needs no precision; let the OS coalesce its wakeup.
  eviction_timer_->setTimerType(Qt::VeryCoarseTimer);
  connect(eviction_timer_, &QTimer::timeout, this, &YouTubeService::evict);
  eviction_timer_->start();

  // Any change to the cache settings is applied at once.
  const AppSettings &settings = manager_.settings();
  for (auto changed : {&AppSettings::youtubeCacheEnabledChanged,
                       &AppSettings::youtubeKeepDaysChanged,
                       &AppSettings::youtubeCacheLimitGbChanged,
                       &AppSettings::youtubeYtDlpPathChanged})
    connect(&settings, changed, this, &YouTubeService::evict);

  // Downloads outlive the window that started them, but not the app.
  connect(qApp, &QCoreApplication::aboutToQuit, this,
          &YouTubeService::cancelAllDownloads);
}

YouTubeService::~YouTubeService() {
  for (auto it = resolves_.begin(); it != resolves_.end(); ++it)
    abandon(it.value());
  resolves_.clear();
  cancelAllDownloads();
}

QString YouTubeService::cacheDirectory() const {
  QString location = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
  // macOS answers from the account's real home, not $HOME. A seam launch runs
  // with a throwaway HOME, so its cache (and the eviction and stale-work
  // sweeps every launch runs) must live there too, never in the owner's.
  if (testSeams() != nullptr) {
    const QString generic = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    location = QDir::homePath() + QStringLiteral("/Library/Caches") + location.sliced(generic.size());
  }
  return location + QStringLiteral("/YouTube");
}

QString YouTubeService::cacheUsage() const {
  qint64 total = 0;
  QDirIterator files(cacheDirectory(), QDir::Files);
  while (files.hasNext())
    total += files.nextFileInfo().size();
  return QLocale().formattedDataSize(total, 1, QLocale::DataSizeSIFormat);
}

// ---------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------

bool YouTubeService::interceptOpen(PlayerWindow &window, const QUrl &source) {
  // Any open -- YouTube or not -- supersedes whatever this window was still
  // resolving.
  cancelResolve(&window);
  const auto link = youtube::parseLink(source);
  if (!link)
    return false;

  const QString canonical = youtube::canonicalUrl(link->videoId);
  if (const QString cached = cachedFile(link->videoId); !cached.isEmpty()) {
    // A complete download plays directly -- no network, and on the native
    // engine when the container allows. Touching it is its "last access".
    QFile file(cached);
    if (file.open(QIODevice::ReadWrite))
      file.setFileTime(QDateTime::currentDateTimeUtc(),
                       QFileDevice::FileModificationTime);
    file.close();
    QFile title_file(cacheDirectory() + QLatin1Char('/') + link->videoId +
                     kTitleSuffix);
    const QString title = title_file.open(QIODevice::ReadOnly)
                              ? QString::fromUtf8(title_file.readAll()).trimmed()
                              : QString();
    qInfo().noquote() << "WAM: YouTube" << link->videoId
                      << "playing cached file" << cached;
    window.playResolved(QUrl::fromLocalFile(cached), canonical,
                        title.isEmpty() ? canonical : title,
                        link->startSeconds);
    return true;
  }

  withTools(window, [this, &window, link = *link](const YouTubeTools::Tools &tools) {
    startResolve(window, link, tools, false);
  });
  return true;
}

void YouTubeService::withTools(PlayerWindow &window,
                               std::function<void(const YouTubeTools::Tools &)> next) {
  const quint64 serial = ++next_wait_;
  waiting_.insert(&window, serial);
  QPointer<PlayerWindow> target(&window);
  tools_->ensure([this, target, serial, next](std::optional<YouTubeTools::Tools> tools,
                                               const QString &error) {
    if (!target || waiting_.value(target.data()) != serial)
      return; // closed, or another open superseded this one
    waiting_.remove(target.data());
    if (!tools) {
      target->controller()->postError(error);
      return;
    }
    next(*tools);
  });
  // Still waiting: consent is up, or WAM's copy is downloading.
  if (waiting_.value(&window) == serial)
    window.controller()->postNotice(QStringLiteral("Getting yt-dlp ready for YouTube…"));
}

void YouTubeService::cancelResolve(PlayerWindow *window) {
  waiting_.remove(window);
  if (QPointer<QProcess> process = resolves_.take(window))
    abandon(process);
}

void YouTubeService::startResolve(PlayerWindow &window,
                                  const youtube::Link &link,
                                  const YouTubeTools::Tools &tools, bool retried) {
  auto *process = new QProcess(this);
  process->setProgram(tools.ytdlp.path);
  process->setArguments(youtube::resolveArguments(
      manager_.settings().youtubeCookiesBrowser(), link.videoId, tools.deno));
  resolves_.insert(&window, process);

  // The window's own teardown cancels its resolve. Connected once per window.
  if (!window.property("wamYouTubeWatched").toBool()) {
    window.setProperty("wamYouTubeWatched", true);
    PlayerWindow *key = &window;
    connect(&window, &QObject::destroyed, this,
            [this, key] { cancelResolve(key); });
  }

  QPointer<PlayerWindow> target(&window);
  auto *timeout = new QTimer(process);
  timeout->setSingleShot(true);
  connect(timeout, &QTimer::timeout, this, [this, target, process] {
    if (!target || resolves_.value(target.data()) != process)
      return;
    cancelResolve(target.data());
    target->controller()->postError(
        QStringLiteral("YouTube did not answer in time. Please try again."));
  });
  connect(process, &QProcess::errorOccurred, this,
          [this, target, process](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart || !target ||
                resolves_.value(target.data()) != process)
              return;
            cancelResolve(target.data());
            target->controller()->postError(
                QStringLiteral("Could not run yt-dlp: %1").arg(process->errorString()));
          });
  connect(process, &QProcess::finished, this,
          [this, target, process, link, tools, retried](int exit_code, QProcess::ExitStatus status) {
            if (!target || resolves_.value(target.data()) != process)
              return;
            resolves_.remove(target.data());
            process->deleteLater();
            if (status != QProcess::NormalExit || exit_code != 0) {
              const QByteArray stderr_bytes = process->readAllStandardError();
              const QString detail = lastErrorLine(stderr_bytes);
              QString message = QStringLiteral("Could not open this YouTube video%1")
                                    .arg(detail.isEmpty() ? QStringLiteral(".")
                                                          : QStringLiteral(": ") + detail);
              if (youtube::isBotCheck(stderr_bytes) &&
                  manager_.settings().youtubeCookiesBrowser().isEmpty())
                message = QStringLiteral(
                    "YouTube wants to confirm you\u2019re not a bot. Turn on "
                    "Browser cookies in Preferences \u203A YouTube.");
              if (!retried && youtube::isExtractorError(stderr_bytes) &&
                  tools.ytdlp.source == youtube::ToolSource::Managed) {
                // YouTube changing its pages is what yt-dlp releases fix:
                // update WAM's copy now and try this open once more.
                const quint64 serial = ++next_wait_;
                waiting_.insert(target.data(), serial);
                tools_->updateIfDue(true, [this, target, serial, link, tools, message](bool updated) {
                  if (!target || waiting_.value(target.data()) != serial)
                    return;
                  waiting_.remove(target.data());
                  if (updated)
                    startResolve(*target, link, tools, true);
                  else
                    target->controller()->postError(message);
                });
                return;
              }
              target->controller()->postError(message);
              return;
            }
            finishResolve(*target, link, process->readAllStandardOutput(), tools);
            // A resolve that just worked is the quiet moment to check for a
            // newer yt-dlp (at most every few days, WAM's copy only).
            tools_->updateIfDue(false);
          });

  window.controller()->postNotice(QStringLiteral("Opening YouTube video…"));
  timeout->start(kResolveTimeoutMs);
  startInGroup(*process, false);
}

void YouTubeService::finishResolve(PlayerWindow &window,
                                   const youtube::Link &link,
                                   const QByteArray &json,
                                   const YouTubeTools::Tools &tools) {
  QString error;
  const auto selection =
      youtube::selectFormats(json, screenPixelHeight(window), &error);
  if (!selection) {
    window.controller()->postError(error);
    return;
  }

  QUrl playable;
  if (selection->live) {
    // A live HLS stream is one URL and has no fixed length for an EDL
    // timeline; hand it to mpv as is. Nothing about it is resumable.
    playable = selection->primaryUrl;
  } else {
    // Separate video and audio reach mpv as one EDL timeline. A local EDL
    // file rather than an edl:// URL, because QUrl re-encodes the `%N%`
    // length prefixes such a URL needs, and rather than mpv's per-file
    // `audio-files` option because loadfile's option argument moved position
    // between the bundled mpv 0.36 and current releases. The native engine
    // refuses the text file by probe and the compatibility engine plays it.
    const QString directory =
        cacheDirectory() + QLatin1Char('/') + kStreamsDirectory;
    QDir().mkpath(directory);
    const QString path =
        directory + QLatin1Char('/') + selection->videoId + QStringLiteral(".edl");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        file.write(youtube::edlDocument(selection->primaryUrl,
                                        selection->audioUrl)) < 0) {
      window.controller()->postError(
          QStringLiteral("Could not prepare the YouTube stream."));
      return;
    }
    file.close();
    playable = QUrl::fromLocalFile(path);
  }

  qInfo().noquote() << "WAM: YouTube" << selection->videoId << "streaming"
                    << selection->primaryFormatId
                    << (selection->separateAudio() ? QStringLiteral("+ ") +
                                                         selection->audioFormatId
                                                   : QStringLiteral("(combined)"))
                    << "height" << selection->primaryHeight;
  window.playResolved(playable,
                      selection->live ? QString()
                                      : youtube::canonicalUrl(link.videoId),
                      selection->title.isEmpty()
                          ? youtube::canonicalUrl(link.videoId)
                          : selection->title,
                      selection->live ? 0.0 : link.startSeconds);

  if (manager_.settings().youtubeCacheEnabled() && !selection->live)
    startDownload(*selection, json, tools);
}

// ---------------------------------------------------------------------------
// Background cache
// ---------------------------------------------------------------------------

QString YouTubeService::cachedFile(const QString &video_id) const {
  const QDir directory(cacheDirectory());
  for (const QFileInfo &info : directory.entryInfoList(
           {video_id + QStringLiteral(".*")}, QDir::Files)) {
    if (!info.fileName().endsWith(kTitleSuffix) && info.size() > 0)
      return info.absoluteFilePath();
  }
  return {};
}

void YouTubeService::startDownload(const youtube::Selection &selection,
                                   const QByteArray &json,
                                   const YouTubeTools::Tools &tools) {
  const QString &id = selection.videoId;
  const QString &ytdlp = tools.ytdlp.path;
  if (ytdlp.isEmpty() || id.isEmpty() || downloads_.contains(id) ||
      !cachedFile(id).isEmpty())
    return;

  // Merging separate streams needs FFmpeg: the app's own, else the host's.
  // Without one, only a single pre-merged format can be cached.
  const auto ffmpeg_search = ::wam::executableSearch("FFmpeg", "ffmpeg", nullptr);
  const QString ffmpeg = QString::fromStdString(
      ::wam::resolveTool(ffmpeg_search, ::wam::toolIsExecutable).string());
  QString format;
  if (!ffmpeg.isEmpty() && selection.separateAudio()) {
    // yt-dlp's "/" is "else": the native-playable pair first, the streamed
    // pair if that one cannot be fetched.
    format = selection.primaryFormatId + QLatin1Char('+') + selection.audioFormatId;
    if (!selection.nativeCacheFormat.isEmpty() &&
        selection.nativeCacheFormat != format)
      format = selection.nativeCacheFormat + QLatin1Char('/') + format;
  } else if (!selection.separateAudio()) {
    format = selection.primaryFormatId;
  } else {
    format = selection.combinedFormatId;
  }
  if (format.isEmpty()) {
    qInfo().noquote() << "WAM: YouTube" << id
                      << "not cached: no FFmpeg to merge and no combined format";
    return;
  }

  // Written under a hidden work directory and moved into place only when
  // yt-dlp reports the finished file, so a cache hit is always complete.
  const QString work_dir = cacheDirectory() + QLatin1Char('/') + kWorkPrefix + id;
  QDir(work_dir).removeRecursively();
  if (!QDir().mkpath(work_dir))
    return;
  // The resolve already extracted everything; reuse it rather than asking
  // YouTube a second time.
  QFile info(work_dir + QStringLiteral("/info.json"));
  if (!info.open(QIODevice::WriteOnly) || info.write(json) != json.size()) {
    QDir(work_dir).removeRecursively();
    return;
  }
  info.close();

  const QStringList arguments = youtube::downloadArguments(
      manager_.settings().youtubeCookiesBrowser(), info.fileName(), format,
      work_dir + QLatin1Char('/') + id + QStringLiteral(".%(ext)s"), ffmpeg, tools.deno);

  auto *process = new QProcess(this);
  process->setProgram(ytdlp);
  process->setArguments(arguments);
  downloads_.insert(id, Download{process, work_dir, selection.title});
  connect(process, &QProcess::errorOccurred, this,
          [this, id](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
              finishDownload(id, false);
          });
  connect(process, &QProcess::finished, this,
          [this, id](int exit_code, QProcess::ExitStatus status) {
            finishDownload(id, status == QProcess::NormalExit && exit_code == 0);
          });
  qInfo().noquote() << "WAM: YouTube" << id << "caching format" << format
                    << "into" << cacheDirectory();
  startInGroup(*process, true);
}

void YouTubeService::finishDownload(const QString &video_id, bool succeeded) {
  const Download download = downloads_.take(video_id);
  if (download.process == nullptr)
    return;
  QProcess &process = *download.process;
  process.disconnect(this);
  process.deleteLater();

  QString finished;
  if (succeeded) {
    const QStringList lines = QString::fromUtf8(process.readAllStandardOutput())
                                  .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const QFileInfo reported(lines.isEmpty() ? QString() : lines.constLast().trimmed());
    // Only a file yt-dlp put inside this download's own work directory is
    // accepted; anything else (a user config's -P, say) is not ours to move.
    if (reported.isFile() &&
        QFileInfo(reported.absolutePath()).canonicalFilePath() ==
            QFileInfo(download.workDir).canonicalFilePath()) {
      const QString target = cacheDirectory() + QLatin1Char('/') + video_id +
                             QLatin1Char('.') + reported.suffix();
      QFile::remove(target);
      if (QFile::rename(reported.absoluteFilePath(), target)) {
        finished = target;
        QFile title(cacheDirectory() + QLatin1Char('/') + video_id + kTitleSuffix);
        if (title.open(QIODevice::WriteOnly | QIODevice::Truncate))
          title.write(download.title.toUtf8());
      }
    }
  }
  QDir(download.workDir).removeRecursively();
  if (finished.isEmpty()) {
    qInfo().noquote() << "WAM: YouTube" << video_id << "cache download failed:"
                      << lastErrorLine(process.readAllStandardError());
    return;
  }
  qInfo().noquote() << "WAM: YouTube" << video_id << "cached" << finished;
  evict();
}

void YouTubeService::cancelAllDownloads() {
  for (auto it = downloads_.begin(); it != downloads_.end(); ++it) {
    abandon(it->process);
    QDir(it->workDir).removeRecursively();
  }
  downloads_.clear();
}

void YouTubeService::cleanStaleWork() {
  const QDir directory(cacheDirectory());
  for (const QFileInfo &info :
       directory.entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
    if (!info.fileName().startsWith(kWorkPrefix) && info.fileName() != kStreamsDirectory)
      continue;
    // A symlink goes as a link: removeRecursively would empty its target.
    if (info.isSymLink())
      QFile::remove(info.absoluteFilePath());
    else
      QDir(info.absoluteFilePath()).removeRecursively();
  }
}

void YouTubeService::evict() {
  const AppSettings &settings = manager_.settings();
  evictWithin(std::chrono::hours(24) * settings.youtubeKeepDays(),
              static_cast<std::uintmax_t>(
                  std::llround(settings.youtubeCacheLimitGb() * 1000.0)) *
                  1'000'000U);
}

void YouTubeService::evictWithin(std::chrono::seconds max_age,
                                 std::uintmax_t max_bytes) {
  QSet<QString> open;
  for (const PlayerWindow *window : manager_.windows()) {
    if (window->controller() != nullptr && window->controller()->source().isLocalFile())
      open.insert(QFileInfo(window->controller()->source().toLocalFile())
                      .absoluteFilePath());
  }

  std::vector<youtube::CacheEntry> entries;
  const QDir directory(cacheDirectory());
  for (const QFileInfo &info : directory.entryInfoList(QDir::Files)) {
    if (info.fileName().endsWith(kTitleSuffix))
      continue;
    entries.push_back(
        {info.absoluteFilePath().toStdString(),
         static_cast<std::uintmax_t>(std::max<qint64>(0, info.size())),
         std::chrono::system_clock::time_point(std::chrono::milliseconds(
             info.lastModified().toMSecsSinceEpoch())),
         open.contains(info.absoluteFilePath())});
  }
  if (entries.empty())
    return;
  const auto doomed = youtube::chooseEvictions(
      std::move(entries), {max_age, max_bytes}, std::chrono::system_clock::now());
  for (const auto &path : doomed) {
    const QFileInfo info(QString::fromStdString(path.string()));
    QFile::remove(info.absoluteFilePath());
    QFile::remove(info.absolutePath() + QLatin1Char('/') + info.completeBaseName() +
                  kTitleSuffix);
    qInfo().noquote() << "WAM: YouTube evicted" << info.fileName();
  }
  emit cacheUsageChanged();
}

void YouTubeService::clearCache() {
  // Clearing is eviction with every limit at zero: the policy already knows
  // never to touch a file that is open. In-flight downloads are untouched.
  evictWithin(std::chrono::seconds(-1), 0);
}

QString YouTubeService::clipboardUrl() const {
  const QClipboard *clipboard = QGuiApplication::clipboard();
  if (clipboard == nullptr)
    return {};
  QUrl url;
  if (const QMimeData *mime = clipboard->mimeData(); mime != nullptr && mime->hasUrls())
    url = mime->urls().value(0);
  if (url.isEmpty()) {
    const QString text = clipboard->text().trimmed();
    if (text.isEmpty() || text.contains(QLatin1Char('\n')) ||
        text.contains(QLatin1Char(' ')))
      return {};
    url = QUrl::fromUserInput(text);
  }
  const QString scheme = url.scheme().toLower();
  if (!url.isValid() ||
      (scheme != QLatin1String("https") && scheme != QLatin1String("http")))
    return {};
  return url.toString();
}

} // namespace wam::qt
