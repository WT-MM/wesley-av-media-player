#include "play_queue_controller.hpp"

#include "app_settings.hpp"
#include "player_controller.hpp"
#include "subtitle_sources.hpp"
#include "test_seams.hpp"
#include "youtube_policy.hpp"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QSet>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>
#include <utility>

namespace wam::qt {
namespace {

// Local files are queued as absolute paths, anything else as its URL.
std::string entryFor(const QUrl &source) {
  if (source.isLocalFile()) {
    QString path = QFileInfo(source.toLocalFile()).absoluteFilePath();
#ifdef Q_OS_MACOS
    path = path.normalized(QString::NormalizationForm_C);
#endif
    return path.toStdString();
  }
  return source.toString(QUrl::FullyEncoded).toStdString();
}

QUrl urlFor(const std::string &entry) {
  const QString text = QString::fromStdString(entry);
  return QDir::isAbsolutePath(text) ? QUrl::fromLocalFile(text)
                                           : QUrl(text, QUrl::StrictMode);
}

} // namespace

PlayQueueController::PlayQueueController(PlayerController &player,
                                         const AppSettings &settings,
                                         QObject *parent)
    : QObject(parent), player_(player), settings_(settings),
      owner_(std::make_shared<Owner>()) {
  owner_->object = this;
  // First connection, so QML reading `revision` on `changed` sees the new one.
  connect(this, &PlayQueueController::changed, this, [this] { ++revision_; });
  connect(&player_, &PlayerController::sourceChanged, this,
          &PlayQueueController::followSource);
  connect(&player_, &PlayerController::endReached, this,
          &PlayQueueController::finishEntry);
}

PlayQueueController::~PlayQueueController() {
  std::lock_guard lock(owner_->mutex);
  owner_->object = nullptr;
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
  if (::wam::isYouTubeWatchKey(entry)) {
    if (url == player_.logicalSource() && !player_.resolvedTitle().isEmpty())
      return player_.resolvedTitle();
    return settings_.recentTitle(QString::fromStdString(entry));
  }
  return url.isLocalFile() ? QFileInfo(url.toLocalFile()).fileName() : url.toDisplayString();
}

void PlayQueueController::followSource() {
  const QUrl source = player_.logicalSource();
  // A stop or a failed open empties the player but keeps the queue: Next
  // File still moves on from the entry that failed.
  if (source.isEmpty())
    return;
  const std::string entry = entryFor(source);
  start_links_.erase(entry);
  if (const std::string *current = queue_.currentEntry();
      current != nullptr && *current == entry) {
    if (!player_.resolvedTitle().isEmpty()) emit changed();
    return;
  }
  if (const int index = queue_.indexOf(entry); index >= 0) {
    queue_.jumpTo(index);
    emit changed();
    return;
  }
  // A file from outside the queue becomes the queue; its folder follows.
  explicit_ = false;
  dropped_subtitles_.clear();
  start_links_.clear();
  ++scan_generation_;
  queue_.replace({entry}, 0);
  emit changed();
  if (source.isLocalFile() &&
      ::wam::isQueueableMediaName(QFileInfo(source.toLocalFile()).fileName().toStdString()))
    startScan(entry);
}

std::vector<std::string> queueSiblingMediaFiles(const std::string &path) {
  const auto file = QFileInfo(QString::fromStdString(path)).filesystemFilePath();
  std::vector<std::string> entries = ::wam::siblingMediaFiles(file);
#ifdef Q_OS_MACOS
  for (std::string &entry : entries)
    entry = QString::fromStdString(entry).normalized(QString::NormalizationForm_C).toStdString();
  std::sort(entries.begin(), entries.end(), [](const std::string &a, const std::string &b) {
    return ::wam::naturalLess(a, b);
  });
  entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
#endif
  return entries;
}

void PlayQueueController::listOffThread(
    std::function<std::vector<std::string>()> list,
    std::function<void(PlayQueueController &, std::vector<std::string>)> adopt) {
  // A test launch can stretch the listing to prove a late reply is safe.
  const int delay = testSeams() != nullptr
                        ? std::clamp(qEnvironmentVariableIntValue("WAM_TEST_LISTING_DELAY_MS"), 0, 10000)
                        : 0;
  // Off the GUI thread: a network volume can take seconds to list, and the
  // listing itself is bounded (wam::siblingMediaFiles). Detached rather than
  // pooled so a hung volume can never hold up quitting.
  std::thread([owner = owner_, delay, list = std::move(list), adopt = std::move(adopt)]() mutable {
    if (delay > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    std::vector<std::string> entries = list();
    std::lock_guard lock(owner->mutex);
    PlayQueueController *self = owner->object;
    if (self == nullptr)
      return;
    // Qt drops a posted call whose receiver is destroyed before delivery,
    // and the lock keeps the receiver alive while the call is posted.
    QMetaObject::invokeMethod(
        self,
        [self, adopt = std::move(adopt), entries = std::move(entries)]() mutable {
          adopt(*self, std::move(entries));
        },
        Qt::QueuedConnection);
  }).detach();
}

void PlayQueueController::startScan(const std::string &path) {
  ++scans_in_flight_;
  const quint64 generation = scan_generation_;
  listOffThread([path] { return queueSiblingMediaFiles(path); },
                [generation, path](PlayQueueController &self, std::vector<std::string> entries) {
                  self.adoptScan(generation, path, std::move(entries));
                });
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
  if (source != player_.source() || !queue_.currentEntry() ||
      *queue_.currentEntry() != entryFor(player_.logicalSource()))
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
  return openCurrent();
}

bool PlayQueueController::openCurrent() {
  // open may synchronously publish a new source and rebuild the queue.
  const std::string entry = *queue_.currentEntry();
  const auto link = start_links_.find(entry);
  if (!player_.open(link != start_links_.end() ? QUrl(link->second) : urlFor(entry)))
    return false;
  if (const auto found = dropped_subtitles_.find(entry); found != dropped_subtitles_.end())
    player_.setDroppedSubtitles(found->second);
  return true;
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
  // Only when it is really the one playing: a link that failed to resolve is
  // current while the previous video plays on, and a click retries it.
  if (index == queue_.current() && player_.hasMedia() &&
      *queue_.currentEntry() == entryFor(player_.logicalSource())) {
    player_.seekTo(0.0);
    return true;
  }
  return playIndex(index);
}

bool PlayQueueController::openUrls(const QList<QUrl> &urls) {
  std::vector<std::string> entries;
  std::vector<std::filesystem::path> subtitles;
  QSet<QString> seen;
  std::unordered_map<std::string, QUrl> start_links;
  for (const QUrl &url : urls) {
    if (entries.size() >= ::wam::PlayQueue::kMaxEntries) break;
    if (!url.isLocalFile()) {
      if (const auto link = youtube::parseLink(url)) {
        const QString watch = youtube::canonicalUrl(link->videoId);
        if (!seen.contains(watch)) {
          entries.push_back(watch.toStdString());
          if (link->startSeconds > 0.0) start_links.emplace(entries.back(), url);
        }
        seen.insert(watch);
      }
      continue;
    }
    const QFileInfo info(url.toLocalFile());
    const std::filesystem::path path = info.absoluteFilePath().toStdString();
    if (SubtitleSources::isSubtitleFileName(path)) {
      // Bounded like the sidecar scan: a drop is user-sized, not a folder.
      if (subtitles.size() < SubtitleSources::kMaximumSidecarScanEntries)
        subtitles.push_back(path);
      continue;
    }
    if (!::wam::isQueueableMediaName(info.fileName().toStdString()) ||
        seen.contains(info.absoluteFilePath()))
      continue;
    seen.insert(info.absoluteFilePath());
    entries.push_back(info.absoluteFilePath().toStdString());
  }
  if (entries.size() < 2)
    return false;
  // Each subtitle goes to every video it is a sidecar of by name, the exact
  // stem first; one that matches no video is reported, not dropped silently.
  dropped_subtitles_.clear();
  start_links_ = std::move(start_links);
  QStringList unmatched;
  for (const std::filesystem::path &subtitle : subtitles) {
    bool matched = false;
    for (const std::string &entry : entries) {
      if (::wam::isYouTubeWatchKey(entry)) continue;
      const int match = SubtitleSources::sidecarMatch(subtitle, entry);
      if (match == 0)
        continue;
      matched = true;
      auto &files = dropped_subtitles_[entry];
      if (files.size() >= SubtitleSources::kMaximumSidecars)
        continue;
      if (match == 1)
        files.insert(files.begin(), subtitle);
      else
        files.push_back(subtitle);
    }
    if (!matched)
      unmatched.append(QString::fromStdString(subtitle.filename().string()));
  }
  explicit_ = true;
  ++scan_generation_;
  queue_.replace(std::move(entries), 0);
  const bool opened = playIndex(0);
  if (!unmatched.isEmpty())
    player_.announce(unmatched.size() == 1
                         ? QStringLiteral("No dropped video is named like %1, so it was not attached")
                               .arg(unmatched.first())
                         : QStringLiteral("%1 dropped subtitle files match no dropped video (%2), so they "
                                          "were not attached")
                               .arg(unmatched.size())
                               .arg(unmatched.join(QStringLiteral(", "))));
  return opened;
}

} // namespace wam::qt

namespace wam::qt {

QString PlayQueueController::pathAt(int index) const {
  if (index < 0 || index >= queue_.size())
    return {};
  const QUrl url = urlFor(queue_.entries()[static_cast<std::size_t>(index)]);
  return url.isLocalFile() ? url.toLocalFile() : QString();
}

void PlayQueueController::edited() {
  explicit_ = true;
  ++scan_generation_;
  emit changed();
}

bool PlayQueueController::move(int from, int to) {
  if (from == to || !queue_.move(from, to))
    return false;
  edited();
  return true;
}

bool PlayQueueController::remove(int index) {
  if (queue_.size() < 2)
    return false;
  const bool playing = index == queue_.current();
  if (!queue_.remove(index))
    return false;
  edited();
  // The entry that took the playing one's place plays, so what is on screen
  // is always the queue's current entry.
  if (playing)
    openCurrent();
  return true;
}

bool PlayQueueController::clear() {
  if (queue_.size() < 2)
    return false;
  std::string playing = *queue_.currentEntry();
  queue_.replace({std::move(playing)}, 0);
  edited();
  return true;
}

bool PlayQueueController::shuffle(quint32 seed) {
  if (queue_.size() < 2)
    return false;
  queue_.shuffle(seed);
  edited();
  return true;
}

void PlayQueueController::appendEntries(std::vector<std::string> entries) {
  bool added = false;
  for (std::string &entry : entries) {
    if (queue_.indexOf(entry) >= 0)
      continue;
    if (!queue_.append(std::move(entry)))
      break;
    added = true;
  }
  if (added)
    edited();
}

int PlayQueueController::addUrls(const QList<QUrl> &urls) {
  std::vector<std::string> entries;
  for (const QUrl &url : urls) {
    if (!url.isLocalFile()) {
      if (const auto link = youtube::parseLink(url)) {
        entries.push_back(youtube::canonicalUrl(link->videoId).toStdString());
        if (link->startSeconds > 0.0 && queue_.indexOf(entries.back()) < 0)
          start_links_[entries.back()] = url;
      }
      continue;
    }
    const QFileInfo info(url.toLocalFile());
    if (::wam::isQueueableMediaName(info.fileName().toStdString()))
      entries.push_back(entryFor(url));
  }
  const int before = queue_.size();
  appendEntries(std::move(entries));
  return queue_.size() - before;
}

void PlayQueueController::addFolder(const QUrl &folder) {
  if (!folder.isLocalFile())
    return;
  ++scans_in_flight_;
  emit changed();
  const auto path = QFileInfo(folder.toLocalFile()).filesystemAbsoluteFilePath();
  listOffThread(
      [path] {
        std::vector<std::string> entries = ::wam::folderMediaFiles(path);
#ifdef Q_OS_MACOS
        for (std::string &entry : entries)
          entry = QString::fromStdString(entry).normalized(QString::NormalizationForm_C).toStdString();
#endif
        return entries;
      },
      [](PlayQueueController &self, std::vector<std::string> entries) {
        --self.scans_in_flight_;
        self.appendEntries(std::move(entries));
        emit self.changed();
      });
}

void PlayQueueController::restore(std::vector<std::string> entries, int current) {
  if (entries.empty() || !queue_.empty())
    return;
  queue_.replace(std::move(entries), current);
  explicit_ = true;
  ++scan_generation_;
  emit changed();
  emit restored();
}

} // namespace wam::qt
