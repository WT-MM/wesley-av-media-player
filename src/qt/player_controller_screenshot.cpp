// Save Screenshot / Copy Screenshot (player_controller.hpp).
#include "player_controller.hpp"

#include "screenshot.hpp"
#include "test_seams.hpp"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <QTransform>
#include <QColorSpace>

namespace wam::qt {

namespace {
// mpv answers in well under a second; past this the screenshot is reported
// as failed rather than left hanging (a hidden window renders nothing).
constexpr int kMpvScreenshotTimeoutMilliseconds = 5000;
} // namespace

void PlayerController::saveScreenshot() { captureScreenshot(false); }
void PlayerController::copyScreenshot() { captureScreenshot(true); }

void PlayerController::captureScreenshot(bool copy) {
  const QString verb = copy ? QStringLiteral("Screenshot not copied") : QStringLiteral("Screenshot not saved");
  if (!hasMedia() || loading())
    return setLastNotice(verb + QStringLiteral(": nothing is playing"));
  if (video_display_size_.isEmpty())
    return setLastNotice(verb + QStringLiteral(": this file has no video"));

  if (nativeRouteActive()) {
    if (!native_->presentsOutsideScene())
      return setLastNotice(verb + QStringLiteral(": unavailable with scene-graph presentation"));
    QString why;
    const QImage image = native_->captureVideoFrame(&why);
    if (image.isNull())
      return setLastNotice(verb + QStringLiteral(": ") + why);
    deliverScreenshot(image, copy, media_title_, position_);
    return;
  }

  if (pending_screenshot_)
    return; // One at a time; the one in flight reports.
  const QString staging = QDir::temp().filePath(
      QStringLiteral("wam-screenshot-%1-%2.png")
          .arg(QCoreApplication::applicationPid())
          .arg(reinterpret_cast<quintptr>(this), 0, 16));
  QFile::remove(staging);
  // mpv's screenshot carries the vf chain (the flips) but neither the file's
  // rotation metadata nor video-rotate, both applied only at output, and an
  // HDR frame is still PQ or HLG. All of it is this frame's, not the reply's.
  // Read before the request: a synchronous read while mpv takes the picture
  // can wait on the render thread.
  const int turn = (static_cast<int>(mpv_.intProperty("video-dec-params/rotate").value_or(0)) +
                    video_rotation_) % 360;
  const bool hlg = mpv_.stringProperty("video-params/gamma").value_or(QString()) == QLatin1String("hlg");
  const std::uint64_t id = mpv_.requestScreenshot(staging);
  if (id == 0)
    return setLastNotice(verb + QStringLiteral(": the player did not accept the request"));
  pending_screenshot_ = PendingScreenshot{id, staging, copy, media_title_, position_, turn, video_hdr_, hlg};
  QTimer::singleShot(kMpvScreenshotTimeoutMilliseconds, this, [this, id] {
    if (pending_screenshot_ && pending_screenshot_->id == id)
      mpvScreenshotFinished(id, -1);
  });
}

void PlayerController::mpvScreenshotFinished(std::uint64_t id, int error) {
  if (!pending_screenshot_ || pending_screenshot_->id != id)
    return;
  const PendingScreenshot pending = std::move(*pending_screenshot_);
  pending_screenshot_.reset();
  QImage image;
  if (error >= 0)
    image.load(pending.staging, "PNG");
  QFile::remove(pending.staging);
  if (!image.isNull() && pending.turn % 90 == 0 && pending.turn != 0)
    image = image.transformed(QTransform().rotate(pending.turn));
  // mpv writes an HDR frame as a high-bit-depth PNG still in its PQ/HLG
  // BT.2020 encoding. Converted here to 8-bit sRGB through Qt's colour
  // management, so a screenshot is SDR sRGB on both routes (the native route
  // tone-maps with Core Image).
  if (!image.isNull() && pending.hdr) {
    image.setColorSpace(QColorSpace(pending.hlg ? QColorSpace::Bt2100Hlg : QColorSpace::Bt2100Pq));
    image = image.convertedToColorSpace(QColorSpace(QColorSpace::SRgb), QImage::Format_RGBA8888);
  }
  if (image.isNull())
    return setLastNotice((pending.copy ? QStringLiteral("Screenshot not copied")
                                       : QStringLiteral("Screenshot not saved")) +
                         QStringLiteral(": the player could not capture the frame"));
  deliverScreenshot(image, pending.copy, pending.title, pending.position);
}

void PlayerController::deliverScreenshot(const QImage &image, bool copy,
                                         const QString &title, double position) {
  if (copy) {
    if (const TestSeams *seams = testSeams()) {
      // A test launch never touches the user's pasteboard: it says what it
      // would have put there.
      Q_UNUSED(seams);
      qInfo().noquote() << QJsonDocument(QJsonObject{{QStringLiteral("record"), QStringLiteral("test_clipboard")},
                                                     {QStringLiteral("width"), image.width()},
                                                     {QStringLiteral("height"), image.height()}})
                               .toJson(QJsonDocument::Compact);
    } else if (QClipboard *clipboard = QGuiApplication::clipboard()) {
      clipboard->setImage(image);
    }
    return setLastNotice(QStringLiteral("Screenshot copied"));
  }
  QString why;
  const QString path = screenshot::writePng(image, screenshot::defaultDirectory(),
                                            screenshot::fileName(title, position), &why);
  if (path.isEmpty())
    return setLastNotice(QStringLiteral("Screenshot not saved: ") + why);
  last_screenshot_path_ = path;
  setLastNotice(QStringLiteral("Screenshot saved — ") + QFileInfo(path).fileName());
}

} // namespace wam::qt
