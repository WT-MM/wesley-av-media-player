#pragma once

// YouTube links, end to end: resolve a page to streams with the user's own
// yt-dlp (WAM bundles none, and its mpv is built without Lua, so mpv's
// ytdl_hook does not exist), stream immediately through the compatibility
// engine, keep a background download of the same video for offline replay,
// and evict those downloads by age and size. Pure decisions live in
// youtube_policy.*; this file is the process/filesystem/settings half.
//
// One instance per application, owned by WindowManager and published to QML
// as the `youtube` context property (Preferences shows its cache usage). Its
// settings live in AppSettings (`appSettings`) like every other preference.

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <chrono>
#include <cstdint>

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
    return resolves_.contains(const_cast<PlayerWindow *>(window));
  }

  [[nodiscard]] QString cacheUsage() const;

  // Deletes every cached download that is not open in a window.
  Q_INVOKABLE void clearCache();
  // The http(s) URL on the clipboard (a copied link or URL text), or "".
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
  void startResolve(PlayerWindow &window, const youtube::Link &link,
                    const QString &ytdlp);
  void finishResolve(PlayerWindow &window, const youtube::Link &link,
                     const QByteArray &json);
  void startDownload(const youtube::Selection &selection, const QByteArray &json,
                     const QString &ytdlp);
  void finishDownload(const QString &videoId, bool succeeded);
  void cancelAllDownloads();
  void cleanStaleWork();
  void evict();
  void evictWithin(std::chrono::seconds max_age, std::uintmax_t max_bytes);
  [[nodiscard]] QString cachedFile(const QString &videoId) const;
  [[nodiscard]] QString findYtDlp() const;

  WindowManager &manager_;
  QHash<PlayerWindow *, QPointer<QProcess>> resolves_;
  QHash<QString, Download> downloads_;
  QTimer *eviction_timer_ = nullptr;
};

} // namespace wam::qt
