#pragma once

// YouTube links, end to end: resolve a page to streams with yt-dlp (found or
// downloaded by youtube_tools.*; WAM's mpv is built without Lua, so mpv's
// ytdl_hook does not exist), stream immediately through the compatibility
// engine, keep a background download of the same video for offline replay,
// and evict those downloads by age and size. Pure decisions live in
// youtube_policy.*; this file is the process/filesystem/settings half.
//
// One instance per application, owned by WindowManager and published to QML
// as the `youtube` context property (Preferences shows its cache usage). Its
// settings live in AppSettings (`appSettings`) like every other preference.

#include "youtube_tools.hpp"

#include <QFileInfo>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

class QTimer;

namespace wam::qt {

class PlayerWindow;
class WindowManager;

namespace youtube {
struct Link;
struct Selection;
} // namespace youtube

class YouTubeService final : public QObject {
  Q_OBJECT

  Q_PROPERTY(QString cacheUsage READ cacheUsage NOTIFY cacheUsageChanged)
  // The yt-dlp in use, its version and Update now (Preferences).
  Q_PROPERTY(QObject *tools READ toolsObject CONSTANT)

public:
  explicit YouTubeService(WindowManager &manager);
  ~YouTubeService() override;

  YouTubeService(const YouTubeService &) = delete;
  YouTubeService &operator=(const YouTubeService &) = delete;

  // PlayerController's open interceptor for `window`. Every open of that
  // window first cancels its pending resolve; a YouTube link is then claimed
  // (true) and played asynchronously, anything else is left to the engine.
  bool interceptOpen(PlayerWindow &window, const QUrl &source);
  // True while `window` is waiting on yt-dlp: it is not empty for the
  // purposes of WindowManager's claim-an-empty-window rule.
  [[nodiscard]] bool resolving(const PlayerWindow *window) const {
    auto *key = const_cast<PlayerWindow *>(window);
    return resolves_.contains(key) || waiting_.contains(key);
  }
  [[nodiscard]] QObject *toolsObject() const { return tools_; }

  [[nodiscard]] QString cacheUsage() const;

  // Deletes every cached download that is not open in a window.
  Q_INVOKABLE void clearCache();
  // Where to suggest saving something made from `source` when it plays from
  // the cache folder: the Movies folder, named by the video's title. Empty
  // for any other source.
  Q_INVOKABLE QUrl suggestedOutput(const QUrl &source, const QString &suffix) const;
  // The http(s) URL or YouTube link on the clipboard (youtube::pastedUrl), or "".
  Q_INVOKABLE QString clipboardUrl() const;

  [[nodiscard]] QString cacheDirectory() const;

signals:
  void cacheUsageChanged();

private:
  struct Download {
    QPointer<QProcess> process;
    QString workDir;
    QString title;
  };

  void cancelResolve(PlayerWindow *window);
  // Runs once the tools are ready; `token` is the open this belongs to.
  void withTools(PlayerWindow &window, std::function<void(const YouTubeTools::Tools &)> next);
  void startResolve(PlayerWindow &window, const youtube::Link &link,
                    const YouTubeTools::Tools &tools, bool retried);
  void finishResolve(PlayerWindow &window, const youtube::Link &link,
                     const QByteArray &json, const YouTubeTools::Tools &tools);
  void startDownload(const youtube::Selection &selection, const QByteArray &json,
                     const YouTubeTools::Tools &tools);
  void finishDownload(const QString &videoId, bool succeeded);
  void cancelAllDownloads();
  void cleanStaleWork();
  void evict();
  void evictWithin(std::chrono::seconds max_age, std::uintmax_t max_bytes);
  // The downloads WAM recorded in the cache folder, whose files are still the
  // ones it put there. Anything else in the folder is the user's: it is never
  // played as a cached video, replaced or deleted.
  struct CachedFile {
    QFileInfo file;
    QString title;
  };
  [[nodiscard]] std::vector<CachedFile> cachedFiles() const;
  [[nodiscard]] std::optional<CachedFile> cachedFile(const QString &videoId) const;

  WindowManager &manager_;
  YouTubeTools *tools_ = nullptr;
  QHash<PlayerWindow *, QPointer<QProcess>> resolves_;
  // Windows whose open waits on the tools (consent, download, update), by
  // the serial of that open: a later open of the window supersedes it.
  QHash<PlayerWindow *, quint64> waiting_;
  quint64 next_wait_ = 0;
  QHash<QString, Download> downloads_;
  QTimer *eviction_timer_ = nullptr;
};

} // namespace wam::qt
