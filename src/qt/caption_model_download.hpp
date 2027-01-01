#pragma once

#include <QObject>
#include <QString>
#include <QThread>
#include <QUrl>

#include <atomic>
#include <filesystem>
#include <memory>

namespace wam::qt {

// One file, pinned: these bytes from this revision, or nothing.
struct CaptionModel {
  QString file;
  QUrl url;
  qint64 bytes = 0;
  QByteArray sha256; // hex
};

// The model "better captions" means. Another one is another entry here; the
// numbers behind the choice are in docs/captions/CAPTION_ENGINES.md.
[[nodiscard]] const CaptionModel &betterCaptionModel();

// Where the user's own models live: never in the app, which updates replace.
[[nodiscard]] std::filesystem::path captionModelFolder();

// The optional better caption model: whether it is here, and its download, of
// which the app has one. Nothing is fetched before download(). What has
// arrived stays in "<file>.part", so a break, a cancel or a quit costs nothing;
// the file gets its name only once its checksum is right.
class CaptionModelDownload final : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool installed READ installed NOTIFY changed)
  Q_PROPERTY(bool downloading READ downloading NOTIFY changed)
  // The bytes are all here and are being checked.
  Q_PROPERTY(bool verifying READ verifying NOTIFY changed)
  // 0 to 1, also of a download that was broken off.
  Q_PROPERTY(double progress READ progress NOTIFY changed)
  // Why the last download ended early; "" after a cancel.
  Q_PROPERTY(QString error READ error NOTIFY changed)
  // "1.62 GB", "1,624,555,275 bytes" and "huggingface.co".
  Q_PROPERTY(QString size READ size CONSTANT)
  Q_PROPERTY(QString exactSize READ exactSize CONSTANT)
  Q_PROPERTY(QString source READ source CONSTANT)

public:
  explicit CaptionModelDownload(QObject *parent = nullptr);
  CaptionModelDownload(CaptionModel model, std::filesystem::path folder, QObject *parent = nullptr);
  ~CaptionModelDownload() override;

  // The better model when it is here, for the captioner; empty otherwise.
  [[nodiscard]] static std::filesystem::path installedModel();

  [[nodiscard]] bool installed() const { return installed_; }
  [[nodiscard]] bool downloading() const { return thread_ != nullptr; }
  [[nodiscard]] bool verifying() const { return downloading() && received_ == model_.bytes; }
  [[nodiscard]] double progress() const;
  [[nodiscard]] QString error() const { return error_; }
  [[nodiscard]] QString size() const;
  [[nodiscard]] QString exactSize() const;
  [[nodiscard]] QString source() const { return model_.url.host(); }

  // Starts, or goes on from where it was.
  Q_INVOKABLE void download();
  Q_INVOKABLE void cancel();
  // Deletes the model, or what there is of it.
  Q_INVOKABLE void remove();

signals:
  void changed();

private:
  void look();

  const CaptionModel model_;
  const std::filesystem::path folder_;
  bool installed_ = false;
  qint64 received_ = 0;
  QString error_;
  std::unique_ptr<QThread> thread_;
  std::shared_ptr<std::atomic<bool>> cancel_;
};

} // namespace wam::qt
