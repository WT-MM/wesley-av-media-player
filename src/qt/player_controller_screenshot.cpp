// Save Screenshot / Copy Screenshot (player_controller.hpp).
#include "player_controller.hpp"

#include "file_work.hpp"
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
// Each holds a full decoded picture until its file is written.
constexpr int kMaximumScreenshotsInFlight = 3;
} // namespace

void PlayerController::saveScreenshot() { captureScreenshot(false); }
void PlayerController::copyScreenshot() { captureScreenshot(true); }

void PlayerController::captureScreenshot(bool copy) {
  const QString verb = copy ? QStringLiteral("Screenshot not copied") : QStringLiteral("Screenshot not saved");
  if (!hasMedia() || loading())
    return setLastNotice(verb + QStringLiteral(": nothing is playing"));
  if (video_display_size_.isEmpty())
    return setLastNotice(verb + QStringLiteral(": this file has no video"));
  if (screenshots_in_flight_ >= kMaximumScreenshotsInFlight)
    return setLastNotice(verb + QStringLiteral(": earlier ones are still being saved"));

  if (nativeRouteActive()) {
    if (!native_->presentsOutsideScene())
      return setLastNotice(verb + QStringLiteral(": unavailable with scene-graph presentation"));
    QString why;
    auto picture = native_->captureVideoFrame(&why);
    if (!picture)
      return setLastNotice(verb + QStringLiteral(": ") + why);
    return deliverScreenshot({0, {}, copy, media_title_, position_}, std::move(picture), false);
  }

  if (pending_screenshot_)
    return; // One at a time; the one in flight reports.
  // Its own name each time: a worker may still be reading the previous one.
  const QString staging = QDir::temp().filePath(
      QStringLiteral("wam-screenshot-%1-%2-%3.png")
          .arg(QCoreApplication::applicationPid())
          .arg(reinterpret_cast<quintptr>(this), 0, 16)
          .arg(++screenshot_serial_));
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
  if (error < 0) {
    QFile::remove(pending.staging);
    return setLastNotice((pending.copy ? QStringLiteral("Screenshot not copied")
                                       : QStringLiteral("Screenshot not saved")) +
                         QStringLiteral(": the player could not capture the frame"));
  }
  const bool turned = pending.turn % 90 == 0 && pending.turn != 0;
  deliverScreenshot(pending, [staging = pending.staging, turned, turn = pending.turn, hdr = pending.hdr,
                              hlg = pending.hlg](QString *why) {
    QImage image(staging, "PNG");
    if (image.isNull()) {
      *why = QStringLiteral("the player could not capture the frame");
      return image;
    }
    if (turned)
      image = image.transformed(QTransform().rotate(turn));
    // mpv writes an HDR frame as a high-bit-depth PNG still in its PQ/HLG
    // BT.2020 encoding. Converted here to 8-bit sRGB through Qt's colour
    // management, so a screenshot is SDR sRGB on both routes (the native route
    // tone-maps with Core Image).
    if (hdr) {
      image.setColorSpace(QColorSpace(hlg ? QColorSpace::Bt2100Hlg : QColorSpace::Bt2100Pq));
      image = image.convertedToColorSpace(QColorSpace(QColorSpace::SRgb), QImage::Format_RGBA8888);
    }
    return image;
  }, !turned && !pending.hdr);
}

void PlayerController::deliverScreenshot(const PendingScreenshot &shot,
                                         std::function<QImage(QString *why)> picture, bool asIs) {
  struct Outcome {
    QImage image; // To copy: the pasteboard belongs to the GUI thread.
    QString path;
    QString why;
  };
  ++screenshots_in_flight_;
  screenshot::workers().start(fileTask(
      this,
      [picture = std::move(picture), staging = shot.staging, copy = shot.copy, asIs,
       directory = screenshot::defaultDirectory(),
       name = screenshot::fileName(shot.title, shot.position)] {
        Outcome outcome;
        if (asIs && !copy)
          outcome.path = screenshot::copyPng(staging, directory, name, &outcome.why);
        else if (const QImage image = picture(&outcome.why); !image.isNull()) {
          if (copy)
            outcome.image = image;
          else
            outcome.path = screenshot::writePng(image, directory, name, &outcome.why);
        }
        if (!staging.isEmpty())
          QFile::remove(staging);
        return outcome;
      },
      [this, copy = shot.copy](const Outcome &outcome) {
        --screenshots_in_flight_;
        if (copy ? outcome.image.isNull() : outcome.path.isEmpty())
          return setLastNotice((copy ? QStringLiteral("Screenshot not copied: ")
                                     : QStringLiteral("Screenshot not saved: ")) + outcome.why);
        if (!copy) {
          last_screenshot_path_ = outcome.path;
          const QFileInfo saved(outcome.path);
          return announce(QStringLiteral("Screenshot saved to %1 — %2").arg(saved.dir().dirName(), saved.fileName()),
                          QStringLiteral("showScreenshot"));
        }
        if (testSeams() != nullptr) {
          // A test launch never touches the user's pasteboard: it says what it
          // would have put there.
          qInfo().noquote() << QJsonDocument(QJsonObject{{QStringLiteral("record"), QStringLiteral("test_clipboard")},
                                                         {QStringLiteral("width"), outcome.image.width()},
                                                         {QStringLiteral("height"), outcome.image.height()}})
                                   .toJson(QJsonDocument::Compact);
        } else if (QClipboard *clipboard = QGuiApplication::clipboard()) {
          clipboard->setImage(outcome.image);
        }
        setLastNotice(QStringLiteral("Screenshot copied"));
      }));
}

} // namespace wam::qt
