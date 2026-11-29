#include "play_queue_controller.hpp"

#include "app_settings.hpp"
#include "player_controller.hpp"

#include <QCoreApplication>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QSet>

#include <algorithm>
#include <mutex>
#include <thread>
#include <utility>

namespace wam::qt {
namespace {

// Local files are queued as absolute paths, anything else as its URL.
std::string entryFor(const QUrl &source) {
  if (source.isLocalFile())
    return QFileInfo(source.toLocalFile()).absoluteFilePath().toStdString();
  return source.toString(QUrl::FullyEncoded).toStdString();
}

QUrl urlFor(const std::string &entry) {
  const QString text = QString::fromStdString(entry);
  return text.startsWith(QLatin1Char('/')) ? QUrl::fromLocalFile(text)
                                           : QUrl(text, QUrl::StrictMode);
}

} // namespace

PlayQueueController::PlayQueueController(PlayerController &player,
                                         const AppSettings &settings,
                                         QObject *parent)
    : QObject(parent), player_(player), settings_(settings) {
  connect(&player_, &PlayerController::sourceChanged, this,
          &PlayQueueController::followSource);
  connect(&player_, &PlayerController::endReached, this,
          &PlayQueueController::finishEntry);
}

void PlayQueueController::setRepeatMode(int mode) {
  if (mode < 0 || mode > 2 || mode == repeatMode())
    return;
  queue_.setRepeat(static_cast<::wam::RepeatMode>(mode));
  emit changed();
}

QString PlayQueueController::titleAt(int index) const {
  if (index < 0 || index >= queue_.size())
    return {};
  const std::string &entry = queue_.entries()[static_cast<std::size_t>(index)];
  const QUrl url = urlFor(entry);
  return url.isLocalFile() ? QFileInfo(url.toLocalFile()).fileName()
                           : url.toDisplayString();
}

void PlayQueueController::followSource() {
  const QUrl source = player_.source();
  // A stop or a failed open empties the player but keeps the queue: Next
  // File still moves on from the entry that failed.
  if (source.isEmpty())
    return;
  const std::string entry = entryFor(source);
  if (const std::string *current = queue_.currentEntry();
      current != nullptr && *current == entry)
    return;
  if (const int index = queue_.indexOf(entry); index >= 0) {
    queue_.jumpTo(index);
    emit changed();
    return;
  }
  // A file from outside the queue becomes the queue; its folder follows.
  explicit_ = false;
  ++scan_generation_;
  queue_.replace({entry}, 0);
  emit changed();
  if (source.isLocalFile() &&
      ::wam::isQueueableMediaName(QFileInfo(source.toLocalFile()).fileName().toStdString()))
    startScan(entry);
}

namespace {
// Worker threads post their listing to the application object, which a quit
// can destroy at any moment; the post and the teardown share this lock, so a
// listing that finishes late is simply dropped.
struct ApplicationGate {
  std::mutex mutex;
  bool open = true;
};
ApplicationGate &applicationGate() {
  static ApplicationGate gate;
  return gate;
}
} // namespace

std::vector<std::string> nfcSiblingMediaFiles(const std::string &path) {
  std::vector<std::string> entries = ::wam::siblingMediaFiles(path);
  for (std::string &entry : entries)
    entry = QString::fromStdString(entry).normalized(QString::NormalizationForm_C).toStdString();
  std::sort(entries.begin(), entries.end(), [](const std::string &a, const std::string &b) {
    return ::wam::naturalLess(a, b);
  });
  entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
  return entries;
}

void PlayQueueController::startScan(const std::string &path) {
  ++scans_in_flight_;
  const quint64 generation = scan_generation_;
  if (QCoreApplication *app = QCoreApplication::instance()) {
    static const bool connected = [app] {
      QObject::connect(app, &QCoreApplication::aboutToQuit, [] {
        std::lock_guard lock(applicationGate().mutex);
        applicationGate().open = false;
      });
      return true;
    }();
    Q_UNUSED(connected);
  }
  // Off the GUI thread: a network volume can take seconds to list, and the
  // listing itself is bounded (wam::siblingMediaFiles). Detached rather than
  // pooled so a hung volume can never hold up quitting; the result returns
  // through the application object, and the QPointer drops it if this
  // window is gone by then.
  QPointer<PlayQueueController> self(this);
  std::thread([self = std::move(self), generation, path]() mutable {
    std::vector<std::string> entries = nfcSiblingMediaFiles(path);
    std::lock_guard lock(applicationGate().mutex);
    if (QCoreApplication *app = applicationGate().open ? QCoreApplication::instance() : nullptr)
      QMetaObject::invokeMethod(
          app,
          [self = std::move(self), generation, path,
           entries = std::move(entries)]() mutable {
            if (self)
              self->adoptScan(generation, path, std::move(entries));
          },
          Qt::QueuedConnection);
  }).detach();
}

void PlayQueueController::adoptScan(quint64 generation, const std::string &path,
                                    std::vector<std::string> entries) {
  --scans_in_flight_;
  // Adopt only if the queue is still the one file this listing was for.
  const std::string *current = queue_.currentEntry();
  if (generation != scan_generation_ || explicit_ || queue_.size() != 1 ||
      current == nullptr || *current != path)
    return;
  int index = 0;
  for (std::size_t i = 0; i < entries.size(); ++i)
    if (entries[i] == path)
      index = static_cast<int>(i);
  queue_.replace(std::move(entries), index);
  emit changed();
}

void PlayQueueController::finishEntry(const QUrl &source) {
  if (source != player_.source())
    return;
  const int target = queue_.endOfEntryIndex();
  if (target < 0)
    return;
  if (target == queue_.current()) {
    // Play at the end restarts the file on both routes.
    player_.play();
    return;
  }
  if (!explicit_ && queue_.repeat() == ::wam::RepeatMode::Off &&
      !settings_.autoAdvance())
    return;
  playIndex(target);
}

bool PlayQueueController::playIndex(int index) {
  if (!queue_.jumpTo(index))
    return false;
  emit changed();
  // The current index moves first, so a file that fails to open is still
  // the one Next File moves on from.
  return player_.open(urlFor(*queue_.currentEntry()));
}

bool PlayQueueController::next() { return playIndex(queue_.nextIndex()); }

bool PlayQueueController::previous() {
  if (player_.hasMedia() && player_.position() > kRestartThresholdSeconds) {
    player_.seekTo(0.0);
    return true;
  }
  return playIndex(queue_.previousIndex());
}

bool PlayQueueController::jumpTo(int index) {
  if (index == queue_.current() && player_.hasMedia()) {
    player_.seekTo(0.0);
    return true;
  }
  return playIndex(index);
}

bool PlayQueueController::openUrls(const QList<QUrl> &urls) {
  std::vector<std::string> entries;
  QSet<QString> seen;
  for (const QUrl &url : urls) {
    if (!url.isLocalFile() || entries.size() >= ::wam::PlayQueue::kMaxEntries)
      continue;
    const QFileInfo info(url.toLocalFile());
    if (!::wam::isQueueableMediaName(info.fileName().toStdString()) ||
        seen.contains(info.absoluteFilePath()))
      continue;
    seen.insert(info.absoluteFilePath());
    entries.push_back(info.absoluteFilePath().toStdString());
  }
  if (entries.size() < 2)
    return false;
  explicit_ = true;
  ++scan_generation_;
  queue_.replace(std::move(entries), 0);
  return playIndex(0);
}

} // namespace wam::qt
