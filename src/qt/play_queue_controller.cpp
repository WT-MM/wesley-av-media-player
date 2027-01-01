#include "play_queue_controller.hpp"

#include "app_settings.hpp"
#include "player_controller.hpp"
#include "subtitle_sources.hpp"
#include "test_seams.hpp"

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
    : QObject(parent), player_(player), settings_(settings) {
  // First connection, so QML reading `revision` on `changed` sees the new one.
  connect(this, &PlayQueueController::changed, this, [this] {
    ++revision_;
    syncRepeat();
  });
  connect(&settings_, &AppSettings::atEndChosen, this, [this] {
    chosen_repeat_.reset();
    emit changed();
  });
  syncRepeat();
  connect(&player_, &PlayerController::sourceChanged, this,
          &PlayQueueController::followSource);
  connect(&player_, &PlayerController::endReached, this,
          &PlayQueueController::finishEntry);
  connect(this, &PlayQueueController::changed, this, &PlayQueueController::refreshCanPrevious);
  connect(&player_, &PlayerController::positionChanged, this,
          &PlayQueueController::refreshCanPrevious);
}

bool PlayQueueController::restartsCurrent() const {
  return player_.hasMedia() && player_.position() > kRestartThresholdSeconds;
}

void PlayQueueController::refreshCanPrevious() {
  if (canPrevious() == could_previous_)
    return;
  could_previous_ = !could_previous_;
  emit canPreviousChanged();
}

void PlayQueueController::setRepeatMode(int mode) {
  if (mode < 0 || mode > 2 || mode == repeatMode())
    return;
  provisional_ = false;
  chosen_repeat_ = static_cast<::wam::RepeatMode>(mode);
  emit changed();
}

void PlayQueueController::syncRepeat() {
  const bool loop = ::wam::atEnd(settings_.atEnd()) == ::wam::AtEnd::Loop &&
                    !(explicit_ && queue_.size() > 1);
  queue_.setRepeat(chosen_repeat_.value_or(loop ? ::wam::RepeatMode::One : ::wam::RepeatMode::Off));
}

QString PlayQueueController::titleAt(int index) const {
  if (index < 0 || index >= queue_.size())
    return {};
  return fallbackTitle(urlFor(queue_.entries()[static_cast<std::size_t>(index)]));
}

void PlayQueueController::followSource() {
  const QUrl source = player_.source();
  // A stop or a failed open empties the player but keeps the queue: Next
  // File still moves on from the entry that failed.
  if (source.isEmpty())
    return;
  // A Finder open may arrive after the blank launch restored its drawer.
  if (std::exchange(provisional_, false)) {
    queue_.clear();
    emit restoredQueueDismissed();
  }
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
  cancelFolderAdds();
  explicit_ = false;
  dropped_subtitles_.clear();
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

namespace {
int listingDelay() {
  return testSeams() ? std::clamp(qEnvironmentVariableIntValue("WAM_TEST_LISTING_DELAY_MS"), 0, 10000) : 0;
}
} // namespace

void PlayQueueController::startScan(const std::string &path) {
  eof_transport_revision_.reset();
  sibling_pending_ = true;
  sibling_read_.start(this, [path, delay = listingDelay()] {
    if (delay)
      std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    return queueSiblingMediaFiles(path);
  }, [this, generation = scan_generation_, path](auto entries) {
    sibling_pending_ = false;
    adoptScan(generation, path, std::move(entries));
  });
}

void PlayQueueController::adoptScan(quint64 generation, const std::string &path,
                                    std::vector<std::string> entries) {
  // Adopt only if the queue is still the one file this listing was for.
  const std::string *current = queue_.currentEntry();
  if (generation != scan_generation_ || explicit_ || queue_.size() != 1 ||
      current == nullptr || *current != path)
    return;
  int index = 0;
  for (std::size_t i = 0; i < entries.size(); ++i)
    if (entries[i] == path)
      index = static_cast<int>(i);
  const auto pending = std::exchange(eof_transport_revision_, {});
  queue_.replace(std::move(entries), index);
  emit changed();
  if (pending == player_.transportRevision() && generation == scan_generation_ &&
      !player_.source().isEmpty() && entryFor(player_.source()) == path && canNext())
    finishEntry(player_.source());
}

void PlayQueueController::finishEntry(const QUrl &source) {
  if (source != player_.source())
    return;
  const int target = queue_.endOfEntryIndex();
  if (target < 0) {
    if (!explicit_ && scanning() && ::wam::atEnd(settings_.atEnd()) == ::wam::AtEnd::Next)
      eof_transport_revision_ = player_.transportRevision();
    return;
  }
  if (target == queue_.current()) {
    // Play at the end restarts the file on both routes.
    player_.play();
    return;
  }
  if (!explicit_ && queue_.repeat() == ::wam::RepeatMode::Off &&
      ::wam::atEnd(settings_.atEnd()) != ::wam::AtEnd::Next)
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
  provisional_ = false;
  const std::string entry = *queue_.currentEntry();
  if (!player_.open(urlFor(entry)))
    return false;
  if (const auto found = dropped_subtitles_.find(entry); found != dropped_subtitles_.end())
    player_.setDroppedSubtitles(found->second);
  return true;
}

bool PlayQueueController::next() { return playIndex(queue_.nextIndex()); }

bool PlayQueueController::previous() {
  if (restartsCurrent()) {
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
  std::vector<std::filesystem::path> subtitles;
  QSet<std::string> seen;
  for (const QUrl &url : urls) {
    if (!url.isLocalFile() || entries.size() >= ::wam::PlayQueue::kMaxEntries)
      continue;
    const QFileInfo info(url.toLocalFile());
    const std::string entry = entryFor(url);
    const std::filesystem::path path = entry;
    if (SubtitleSources::isSubtitleFileName(path)) {
      // Bounded like the sidecar scan: a drop is user-sized, not a folder.
      if (subtitles.size() < SubtitleSources::kMaximumSidecarScanEntries)
        subtitles.push_back(path);
      continue;
    }
    if (!::wam::isQueueableMediaName(info.fileName().toStdString()) ||
        seen.contains(entry))
      continue;
    seen.insert(entry);
    entries.push_back(entry);
  }
  if (entries.size() < 2)
    return false;
  // Each subtitle goes to every video it is a sidecar of by name, the exact
  // stem first; one that matches no video is reported, not dropped silently.
  dropped_subtitles_.clear();
  QStringList unmatched;
  for (const std::filesystem::path &subtitle : subtitles) {
    bool matched = false;
    for (const std::string &entry : entries) {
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
  cancelFolderAdds();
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
  provisional_ = false;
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
  cancelFolderAdds();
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
    if (!url.isLocalFile())
      continue;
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
  constexpr std::size_t kMaxPendingFolders = 8;
  if (folders_.size() >= kMaxPendingFolders) {
    player_.announce(QStringLiteral("Please wait for the queued folders to finish loading."));
    return;
  }
  provisional_ = false;
  folders_.push_back(QFileInfo(folder.toLocalFile()).filesystemAbsoluteFilePath());
  if (folders_.size() == 1)
    listNextFolder();
  emit changed();
}

void PlayQueueController::cancelFolderAdds() {
  folder_read_.cancel();
  folders_.clear();
}

void PlayQueueController::listNextFolder() {
  folder_read_.start(this,
      [path = folders_.front(), delay = listingDelay()] {
        if (delay)
          std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        std::vector<std::string> entries = ::wam::folderMediaFiles(path);
#ifdef Q_OS_MACOS
        for (std::string &entry : entries)
          entry = QString::fromStdString(entry).normalized(QString::NormalizationForm_C).toStdString();
#endif
        return entries;
      },
      [this](std::vector<std::string> entries) {
        folders_.pop_front();
        if (!folders_.empty())
          listNextFolder();
        appendEntries(std::move(entries));
        emit changed();
      });
}

void PlayQueueController::restore(std::vector<std::string> entries, int current) {
  if (entries.empty() || !queue_.empty())
    return;
  provisional_ = true;
  queue_.replace(std::move(entries), current);
  explicit_ = true;
  ++scan_generation_;
  emit changed();
  emit restored();
}

} // namespace wam::qt
