#pragma once

// The yt-dlp (and the Deno it runs YouTube's JavaScript challenges with) that
// WAM uses, and WAM's own copies of them: found in the order
// youtube::chooseTool states, downloaded with consent from the projects'
// GitHub releases and verified against their published SHA-256 when missing,
// and kept current: WAM's copy of yt-dlp with its own `yt-dlp -U`, WAM's copy
// of Deno by the same verified download when its published checksum changes.
//
// Owned by YouTubeService and published to QML as `youtube.tools`
// (Preferences shows the status and an Update now button).

#include "youtube_policy.hpp"

#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <vector>

namespace wam::qt {

class WindowManager;

class YouTubeTools final : public QObject {
  Q_OBJECT

  // "yt-dlp 2026.11.23 · WAM's copy", or why there is none.
  Q_PROPERTY(QString status READ status NOTIFY statusChanged)
  // Whether Update now can act: WAM's copy (update) or none yet (download).
  Q_PROPERTY(bool updatable READ updatable NOTIFY statusChanged)
  Q_PROPERTY(bool busy READ busy NOTIFY statusChanged)

public:
  struct Tools {
    youtube::ToolChoice ytdlp;
    QString deno; // empty: no JavaScript runtime
  };
  // Tools, or (when yt-dlp is still missing) the message to show.
  using Ready = std::function<void(std::optional<Tools>, const QString &error)>;

  explicit YouTubeTools(WindowManager &manager, QObject *parent = nullptr);
  ~YouTubeTools() override;

  // Calls `ready` once yt-dlp is usable, after asking to download whatever is
  // missing (yt-dlp, Deno). Declining Deno alone still opens, without it.
  void ensure(Ready ready);
  [[nodiscard]] std::optional<youtube::ToolChoice> ytDlp() const;
  [[nodiscard]] QString deno() const;

  // Runs WAM's copy's `yt-dlp -U` when youtube::updateDue says so; `done`
  // learns whether a newer yt-dlp was installed. Also checks WAM's copy of
  // Deno on its own three-day stamp.
  void updateIfDue(bool afterExtractorError, std::function<void(bool updated)> done = {});

  [[nodiscard]] QString status() const { return status_; }
  [[nodiscard]] bool updatable() const;
  [[nodiscard]] bool busy() const { return !pending_.empty() || updating_ || deno_updating_; }
  // Re-reads which yt-dlp is in use and its version (Preferences opening).
  Q_INVOKABLE void refreshStatus();
  // Preferences' Update now: updates WAM's copy, or downloads it.
  Q_INVOKABLE void updateNow();

  [[nodiscard]] QString managedDirectory() const;

  // One downloadable tool (youtube_tools.cpp).
  struct Asset;

signals:
  void statusChanged();

private:
  using Finished = std::function<void(bool ok, const QByteArray &out, const QByteArray &err)>;
  void run(const QString &program, const QStringList &arguments, int timeoutMs,
           Finished finished);
  void install(std::vector<const Asset *> assets, std::function<void(QString error)> done);
  void fetch(const Asset &asset, std::function<void(QString error)> done);
  void finishEnsure(const QString &error);
  QString showSource();
  void updateDenoIfDue();
  [[nodiscard]] bool systemAllowed() const;

  WindowManager &manager_;
  std::vector<Ready> pending_;
  std::vector<QPointer<QProcess>> running_;
  bool updating_ = false;
  bool deno_updating_ = false;
  bool deno_declined_ = false;
  QString status_;
};

} // namespace wam::qt
