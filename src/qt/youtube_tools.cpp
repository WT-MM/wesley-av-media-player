#include "youtube_tools.hpp"

#include "jobs.hpp"
#include "test_seams.hpp"
#include "window_manager.hpp"

#if defined(Q_OS_MACOS)
#include "caption_download_prompt.hpp"
#endif

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSysInfo>
#include <QTimer>

#include <algorithm>
#include <chrono>

#if defined(Q_OS_MACOS)
#include <sys/xattr.h>
#endif

namespace wam::qt {

// Where an asset comes from: fixed https URLs on the projects' own GitHub
// releases, and the published checksum file that names it. Known ceiling:
// "latest" is resolved separately for the file and its checksum, so a release
// published between the two requests fails the check (and the next open
// retries); the checksum file's GPG signature is not verified.
struct YouTubeTools::Asset {
  QString tool;      // the managed file's name, and how the UI names it
  QString shownName; // "yt-dlp", "Deno"
  QString url;
  QString sumsUrl;
  QString sumsName;  // the file's name inside the checksum file
  bool zipped = false;
  int approximateMb = 0;
};

namespace {

constexpr int kChecksumTimeoutMs = 60'000;
constexpr int kDownloadTimeoutMs = 900'000;
constexpr int kUnpackTimeoutMs = 120'000;
constexpr int kUpdateTimeoutMs = 300'000;
constexpr int kVersionTimeoutMs = 60'000;
const QString kUpdateStamp = QStringLiteral(".update-checked");
const QString kDenoStamp = QStringLiteral(".deno-checked");
// The SHA-256 WAM's Deno verified as when installed: ".deno.sha256".
QString installedSumFile(const QString &tool) { return QLatin1Char('.') + tool + QStringLiteral(".sha256"); }
// Partial work an earlier launch may have left behind.
const QString kDownloadPrefix = QStringLiteral(".download-");
const QString kUnpackPrefix = QStringLiteral(".unpack-");

// https only, redirects included (GitHub serves assets from its CDN).
const QStringList kCurl{QStringLiteral("--fail"), QStringLiteral("--silent"),
                        QStringLiteral("--show-error"), QStringLiteral("--location"),
                        QStringLiteral("--proto"), QStringLiteral("=https"),
                        QStringLiteral("--proto-redir"), QStringLiteral("=https")};

// A release URL, or under the test seam the same path on a local fake.
QString fromGitHub(const QString &url) {
  static const QString github = QStringLiteral("https://github.com/");
  const TestSeams *seams = testSeams();
  if (seams == nullptr || seams->toolsUrl.isEmpty() || !url.startsWith(github))
    return url;
  return seams->toolsUrl + url.sliced(github.size());
}

void touch(const QString &path) {
  QFile file(path);
  if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    file.close();
}

std::optional<std::chrono::system_clock::time_point> stampTime(const QString &path) {
  if (const QFileInfo info(path); info.exists())
    return std::chrono::system_clock::time_point(
        std::chrono::milliseconds(info.lastModified().toMSecsSinceEpoch()));
  return std::nullopt;
}

// The universal2 PyInstaller build: one file, yt-dlp-ejs and curl_cffi
// bundled, self-updating with -U.
const QString kYtDlpRelease = QStringLiteral("https://github.com/yt-dlp/yt-dlp/releases/latest/download/");

const YouTubeTools::Asset *ytDlpAsset();
const YouTubeTools::Asset *denoAsset();

bool usable(const QString &path) {
  return ::wam::toolIsExecutable(std::filesystem::path(path.toStdString()));
}

QStringList systemCandidates(const char *tool, const char *file, const QString &skip) {
  QStringList result;
  for (const auto &candidate : ::wam::executableSearch(tool, file, nullptr).candidates) {
    const QString path = QString::fromStdString(candidate.string());
    if (path != skip)
      result << path;
  }
  // pipx and `pip install --user` put tools here.
  result << QDir::homePath() + QStringLiteral("/.local/bin/") + QString::fromLatin1(file);
  return result;
}

QString sourceLabel(const youtube::ToolChoice &choice) {
  switch (choice.source) {
  case youtube::ToolSource::Preferences:
    return QStringLiteral("your chosen copy");
  case youtube::ToolSource::Environment:
    return QStringLiteral("WAM_YT_DLP");
  case youtube::ToolSource::Managed:
    return QStringLiteral("WAM’s copy");
  case youtube::ToolSource::System:
    break;
  }
  if (choice.path.startsWith(QLatin1String("/opt/homebrew/")) ||
      choice.path.startsWith(QLatin1String("/usr/local/")))
    return QStringLiteral("Homebrew");
  if (choice.path.startsWith(QLatin1String("/opt/local/")))
    return QStringLiteral("MacPorts");
  return choice.path;
}

void consent(const std::vector<const YouTubeTools::Asset *> &assets,
             std::function<void(bool)> answer) {
  if (const TestSeams *seams = testSeams(); seams != nullptr && !seams->downloadConsent.isEmpty()) {
    // "decline,accept": one answer per sheet, the last one repeating.
    static int asked = 0;
    const QStringList answers = seams->downloadConsent.split(QLatin1Char(','));
    answer(answers.value(std::min<int>(asked++, answers.size() - 1)) == QStringLiteral("accept"));
    return;
  }
  int megabytes = 0;
  QStringList names;
  for (const auto *asset : assets) {
    megabytes += asset->approximateMb;
    names << asset->shownName;
  }
  const QString title =
      QStringLiteral("WAM needs %1 (about %2 MB) from GitHub to play YouTube links. Download?")
          .arg(names.join(QStringLiteral(" and ")))
          .arg(megabytes);
  const QString text =
      assets.size() > 1
          ? QStringLiteral("WAM downloads them from the projects’ own GitHub releases, checks "
                           "each against its published checksum and keeps them up to date.")
          : QStringLiteral("WAM downloads it from the project’s own GitHub releases, checks it "
                           "against the published checksum and keeps it up to date.");
#if defined(Q_OS_MACOS)
  ::wam::showDownloadConsentPrompt(title.toStdString(), text.toStdString(), "Download",
                                   "Not Now", std::move(answer));
#else
  Q_UNUSED(title);
  Q_UNUSED(text);
  answer(false);
#endif
}

const YouTubeTools::Asset *ytDlpAsset() {
  static const YouTubeTools::Asset asset{
      QStringLiteral("yt-dlp"), QStringLiteral("yt-dlp"),
      kYtDlpRelease + QStringLiteral("yt-dlp_macos"),
      kYtDlpRelease + QStringLiteral("SHA2-256SUMS"),
      QStringLiteral("yt-dlp_macos"), false, 38};
  return &asset;
}

const YouTubeTools::Asset *denoAsset() {
  // Deno's builds are per architecture; WAM's own decides.
  static const YouTubeTools::Asset asset = [] {
    const QString zip = youtube::denoAssetName(QSysInfo::currentCpuArchitecture());
    const QString base = QStringLiteral("https://github.com/denoland/deno/releases/latest/download/");
    return YouTubeTools::Asset{QStringLiteral("deno"), QStringLiteral("Deno"), base + zip,
                               base + zip + QStringLiteral(".sha256sum"), zip, true, 40};
  }();
  return &asset;
}

} // namespace

YouTubeTools::YouTubeTools(WindowManager &manager, QObject *parent)
    : QObject(parent), manager_(manager) {
  // A download or unpack an earlier launch did not finish is garbage. A
  // symlink is removed as a link, never followed.
  const QDir tools(managedDirectory());
  for (const QFileInfo &info :
       tools.entryInfoList({kDownloadPrefix + QLatin1Char('*'), kUnpackPrefix + QLatin1Char('*')},
                           QDir::Files | QDir::Dirs | QDir::Hidden | QDir::System |
                               QDir::NoDotAndDotDot)) {
    if (info.isDir() && !info.isSymLink())
      QDir(info.absoluteFilePath()).removeRecursively();
    else
      QFile::remove(info.absoluteFilePath());
  }
}

YouTubeTools::~YouTubeTools() {
  for (const QPointer<QProcess> &process : running_) {
    if (process) {
      process->disconnect();
      process->kill();
      process->waitForFinished(2000);
    }
  }
}

QString YouTubeTools::managedDirectory() const {
  // Beside the state file, so it follows the same HOME-derived location.
  return QString::fromStdString(manager_.stateStore().path().parent_path().string()) +
         QStringLiteral("/Tools");
}

bool YouTubeTools::systemAllowed() const {
  const TestSeams *seams = testSeams();
  return seams == nullptr || !seams->noSystemTools;
}

std::optional<youtube::ToolChoice> YouTubeTools::ytDlp() const {
  const QString environment = qEnvironmentVariable("WAM_YT_DLP");
  return youtube::chooseTool(manager_.settings().youtubeYtDlpPath(), environment,
                             managedDirectory() + QStringLiteral("/yt-dlp"),
                             systemCandidates("yt-dlp", "yt-dlp", environment),
                             systemAllowed(), usable);
}

QString YouTubeTools::deno() const {
  const QString environment = qEnvironmentVariable("WAM_DENO");
  const auto choice = youtube::chooseTool({}, environment, managedDirectory() + QStringLiteral("/deno"),
                                          systemCandidates("Deno", "deno", environment),
                                          systemAllowed(), usable);
  return choice ? QFileInfo(choice->path).absoluteFilePath() : QString();
}

bool YouTubeTools::updatable() const {
  if (busy())
    return false;
  const auto choice = ytDlp();
  return !choice || choice->source == youtube::ToolSource::Managed;
}

void YouTubeTools::run(const QString &program, const QStringList &arguments, int timeoutMs,
                       Finished finished) {
  auto *process = new QProcess(this);
  process->setProgram(program);
  process->setArguments(arguments);
  running_.push_back(process);
  auto done = std::make_shared<bool>(false);
  auto complete = [this, process, done, finished](bool ok) {
    if (std::exchange(*done, true))
      return;
    std::erase(running_, QPointer<QProcess>(process));
    const QByteArray out = process->readAllStandardOutput();
    const QByteArray err = process->readAllStandardError();
    process->deleteLater();
    finished(ok, out, err);
  };
  auto *timer = new QTimer(process);
  timer->setSingleShot(true);
  connect(timer, &QTimer::timeout, this, [process, complete] {
    process->kill();
    complete(false);
  });
  connect(process, &QProcess::errorOccurred, this, [complete](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart)
      complete(false);
  });
  connect(process, &QProcess::finished, this, [complete](int code, QProcess::ExitStatus status) {
    complete(status == QProcess::NormalExit && code == 0);
  });
  timer->start(timeoutMs);
  process->start();
}

// ---------------------------------------------------------------------------
// First use
// ---------------------------------------------------------------------------

void YouTubeTools::ensure(Ready ready) {
  pending_.push_back(std::move(ready));
  if (pending_.size() > 1)
    return; // already asking or downloading; answered together
  std::vector<const Asset *> missing;
  if (!ytDlp())
    missing.push_back(ytDlpAsset());
  if (deno().isEmpty() && !deno_declined_)
    missing.push_back(denoAsset());
  if (missing.empty()) {
    finishEnsure({});
    return;
  }
  emit statusChanged();
  consent(missing, [this, self = QPointer(this), missing](bool accepted) {
    if (!self)
      return; // the sheet's window closed because the app is quitting
    if (!accepted) {
      // Declining Deno alone is asked once per launch and still plays. A
      // sheet that also offered yt-dlp is not a no to Deno: "open the link
      // again" must offer both again, or yt-dlp arrives without its runtime.
      if (missing.size() == 1 && missing.front() == denoAsset())
        deno_declined_ = true;
      finishEnsure({});
      return;
    }
    status_ = QStringLiteral("Downloading from GitHub…");
    emit statusChanged();
    install(missing, [this](const QString &error) { finishEnsure(error); });
  });
}

void YouTubeTools::finishEnsure(const QString &error) {
  const auto ytdlp = ytDlp();
  const QString runtime = deno();
  if (!error.isEmpty())
    qWarning().noquote() << "WAM: YouTube tools:" << error;
  std::vector<Ready> waiting;
  waiting.swap(pending_);
  for (const Ready &ready : waiting) {
    if (ytdlp)
      ready(Tools{*ytdlp, runtime}, {});
    else
      ready(std::nullopt,
            !error.isEmpty() ? error
                             : QStringLiteral("YouTube links need yt-dlp. Open the link again "
                                              "to download it from GitHub."));
  }
  showSource();
}

void YouTubeTools::install(std::vector<const Asset *> assets,
                           std::function<void(QString error)> done) {
  if (assets.empty()) {
    done({});
    return;
  }
  const Asset *asset = assets.front();
  assets.erase(assets.begin());
  fetch(*asset, [this, assets, done](const QString &error) {
    if (!error.isEmpty())
      done(error);
    else
      install(assets, done);
  });
}

void YouTubeTools::fetch(const Asset &asset, std::function<void(QString error)> done) {
  const QString directory = managedDirectory();
  if (!QDir().mkpath(directory)) {
    done(QStringLiteral("Could not create %1.").arg(directory));
    return;
  }
  const QStringList &curl = kCurl;
  const QString download = directory + QLatin1Char('/') + kDownloadPrefix + asset.sumsName;
  const QString failed = QStringLiteral("Could not download %1 from GitHub").arg(asset.shownName);
  qInfo().noquote() << "WAM: YouTube tools: downloading" << fromGitHub(asset.url);
  run(QStringLiteral("/usr/bin/curl"), curl + QStringList{fromGitHub(asset.sumsUrl)}, kChecksumTimeoutMs,
      [=, this](bool ok, const QByteArray &sums, const QByteArray &err) {
        const auto expected = ok ? youtube::sha256For(sums, asset.sumsName) : std::nullopt;
        if (!expected) {
          done(failed + QStringLiteral(": no published checksum (%1).")
                            .arg(QString::fromUtf8(err).trimmed()));
          return;
        }
        QFile::remove(download);
        run(QStringLiteral("/usr/bin/curl"),
            curl + QStringList{QStringLiteral("--output"), download, fromGitHub(asset.url)},
            kDownloadTimeoutMs,
            [=, this](bool fetched, const QByteArray &, const QByteArray &fetchErr) {
              QFile file(download);
              const bool verified = fetched && file.open(QIODevice::ReadOnly) &&
                                    youtube::sha256Matches(file, *expected);
              file.close();
              if (!verified) {
                QFile::remove(download);
                done(fetched ? QStringLiteral("The %1 download did not match its published "
                                              "checksum and was deleted. Please try again.")
                                   .arg(asset.shownName)
                             : failed + QStringLiteral(": %1").arg(QString::fromUtf8(fetchErr).trimmed()));
                return;
              }
              qInfo().noquote() << "WAM: YouTube tools: verified" << asset.sumsName
                                << "sha256" << *expected;
              const QString target = directory + QLatin1Char('/') + asset.tool;
              auto place = [=](const QString &from) {
                QFile::remove(target);
                if (!QFile::rename(from, target)) {
                  done(QStringLiteral("Could not install %1.").arg(asset.shownName));
                  return;
                }
                QFile::setPermissions(target, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                                  QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                                                  QFileDevice::ExeGroup | QFileDevice::ReadOther |
                                                  QFileDevice::ExeOther);
#if defined(Q_OS_MACOS)
                // curl sets no quarantine; clear it only on our own file if
                // anything did.
                ::removexattr(target.toUtf8().constData(), "com.apple.quarantine", XATTR_NOFOLLOW);
#endif
                if (asset.tool == ytDlpAsset()->tool) {
                  touch(directory + QLatin1Char('/') + kUpdateStamp);
                } else {
                  // What updateDenoIfDue compares the published checksum with.
                  touch(directory + QLatin1Char('/') + kDenoStamp);
                  if (QFile sum(directory + QLatin1Char('/') + installedSumFile(asset.tool));
                      sum.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    sum.write(*expected);
                }
                qInfo().noquote() << "WAM: YouTube tools: installed" << target;
                done({});
              };
              if (!asset.zipped) {
                place(download);
                return;
              }
              const QString unpack = directory + QLatin1Char('/') + kUnpackPrefix + asset.tool;
              QDir(unpack).removeRecursively();
              run(QStringLiteral("/usr/bin/ditto"),
                  {QStringLiteral("-x"), QStringLiteral("-k"), download, unpack}, kUnpackTimeoutMs,
                  [=](bool unpacked, const QByteArray &, const QByteArray &) {
                    QFile::remove(download);
                    const QString binary = unpack + QLatin1Char('/') + asset.tool;
                    if (!unpacked || !QFileInfo(binary).isFile()) {
                      QDir(unpack).removeRecursively();
                      done(QStringLiteral("Could not unpack %1.").arg(asset.shownName));
                      return;
                    }
                    place(binary);
                    QDir(unpack).removeRecursively();
                  });
            });
      });
}

// ---------------------------------------------------------------------------
// Updates and status
// ---------------------------------------------------------------------------

void YouTubeTools::updateIfDue(bool afterExtractorError, std::function<void(bool)> done) {
  updateDenoIfDue();
  const auto choice = ytDlp();
  const QString stamp = managedDirectory() + QLatin1Char('/') + kUpdateStamp;
  const auto last = stampTime(stamp);
  if (updating_ || !choice ||
      !youtube::updateDue(choice->source, last, std::chrono::system_clock::now(),
                          afterExtractorError)) {
    if (done)
      done(false);
    return;
  }
  touch(stamp);
  updating_ = true;
  emit statusChanged();
  qInfo().noquote() << "WAM: YouTube tools: yt-dlp -U";
  // --ignore-config here too: a user config's --update-to must not switch
  // WAM's copy to another channel or repository.
  run(choice->path, {QStringLiteral("--ignore-config"), QStringLiteral("-U")}, kUpdateTimeoutMs,
      [this, done](bool ok, const QByteArray &out, const QByteArray &err) {
        updating_ = false;
        const bool updated = ok && out.contains("Updated yt-dlp to");
        qInfo().noquote() << "WAM: YouTube tools: update"
                          << (updated ? "installed" : ok ? "not needed" : "failed")
                          << QString::fromUtf8(ok ? out : err).trimmed().split(QLatin1Char('\n')).constLast();
        refreshStatus();
        if (done)
          done(updated);
      });
}

// Deno has no `-U` that checks what it installs, so WAM's copy is updated
// through the same verified download as the first install: on the same
// three-day cadence, the tiny published checksum is fetched and compared with
// the one the installed copy verified as; only a different one downloads
// (about 40 MB). A copy installed before that record existed is replaced once.
void YouTubeTools::updateDenoIfDue() {
  const QString directory = managedDirectory();
  const QString managed = directory + QStringLiteral("/deno");
  const QString stamp = directory + QLatin1Char('/') + kDenoStamp;
  if (deno_updating_ || deno() != QFileInfo(managed).absoluteFilePath() ||
      !youtube::updateDue(youtube::ToolSource::Managed, stampTime(stamp),
                          std::chrono::system_clock::now(), false))
    return;
  touch(stamp);
  deno_updating_ = true;
  run(QStringLiteral("/usr/bin/curl"), kCurl + QStringList{fromGitHub(denoAsset()->sumsUrl)},
      kChecksumTimeoutMs, [this, directory](bool ok, const QByteArray &sums, const QByteArray &) {
        QFile record(directory + QLatin1Char('/') + installedSumFile(denoAsset()->tool));
        const QByteArray installed =
            record.open(QIODevice::ReadOnly) ? record.readAll().trimmed() : QByteArray();
        const auto latest = ok ? youtube::sha256For(sums, denoAsset()->sumsName) : std::nullopt;
        if (!latest || *latest == installed) {
          deno_updating_ = false;
          qInfo().noquote() << "WAM: YouTube tools: Deno update"
                            << (latest ? "not needed" : "check failed");
          return;
        }
        qInfo().noquote() << "WAM: YouTube tools: Deno update available";
        fetch(*denoAsset(), [this](const QString &error) {
          deno_updating_ = false;
          qInfo().noquote() << "WAM: YouTube tools: Deno update"
                            << (error.isEmpty() ? QStringLiteral("installed") : error);
        });
      });
}

// The yt-dlp in use without its version, which only running it can tell; a
// status that already names this source keeps the version it shows.
QString YouTubeTools::showSource() {
  const auto choice = ytDlp();
  const QString source =
      choice ? QStringLiteral(" · ") + sourceLabel(*choice) +
                   (deno().isEmpty() ? QStringLiteral(" · no JavaScript runtime") : QString())
             : QStringLiteral(" is not installed yet; WAM downloads it from GitHub "
                              "the first time you open a YouTube link.");
  if (!status_.endsWith(source))
    status_ = QStringLiteral("yt-dlp") + source;
  emit statusChanged();
  return source;
}

void YouTubeTools::refreshStatus() {
  // The one-file build unpacks itself before it answers (seconds on a cold
  // start), so the source shows at once and the version follows.
  const QString source = showSource();
  const auto choice = ytDlp();
  if (!choice)
    return;
  run(choice->path, {QStringLiteral("--version")}, kVersionTimeoutMs,
      [this, source](bool ok, const QByteArray &out, const QByteArray &) {
        status_ = QStringLiteral("yt-dlp ") +
                  (ok ? QString::fromUtf8(out).trimmed() : QStringLiteral("(not responding)")) + source;
        emit statusChanged();
      });
}

void YouTubeTools::updateNow() {
  if (!ytDlp()) {
    ensure([this](std::optional<Tools> tools, const QString &) {
      if (tools)
        refreshStatus();
    });
    return;
  }
  updateIfDue(true);
}

} // namespace wam::qt
