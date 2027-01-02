// View > Rotate / Flip and Playback > Deinterlace (player_controller.hpp).
#include "player_controller.hpp"

#include <QVariantMap>

#include <utility>

namespace wam::qt {

void PlayerController::publishVideoDisplaySize() {
  media::MediaDisplaySize shown = engine_video_display_size_;
  if (video_rotation_ == 90 || video_rotation_ == 270)
    std::swap(shown.width, shown.height);
  exact_video_display_size_ = shown;
  const QSizeF value = shown.empty() ? QSizeF()
                                     : QSizeF(media::displayScalar(shown.width),
                                              media::displayScalar(shown.height));
  if (video_display_size_ == value)
    return;
  video_display_size_ = value;
  emit videoDisplaySizeChanged();
}

void PlayerController::rotateVideo(int quarterTurns) {
  const int turns = ((quarterTurns % 4) + 4) % 4;
  if (turns == 0)
    return;
  video_rotation_ = (video_rotation_ + turns * 90) % 360;
  applyMpvVideoTransform();
  publishVideoDisplaySize();
  emit videoTransformChanged();
  emit exportStreamCopiesChanged();
}

void PlayerController::flipVideo(bool horizontal) {
  (horizontal ? video_flip_h_ : video_flip_v_) = !(horizontal ? video_flip_h_ : video_flip_v_);
  applyMpvVideoTransform();
  emit videoTransformChanged();
  emit exportStreamCopiesChanged();
}

void PlayerController::resetVideoTransform() { setVideoTransform(0, false, false); }

void PlayerController::setVideoTransform(int rotation, bool flip_h, bool flip_v) {
  if (video_rotation_ == rotation && video_flip_h_ == flip_h && video_flip_v_ == flip_v)
    return;
  video_rotation_ = rotation;
  video_flip_h_ = flip_h;
  video_flip_v_ = flip_v;
  applyMpvVideoTransform();
  publishVideoDisplaySize();
  emit videoTransformChanged();
  emit exportStreamCopiesChanged();
}

void PlayerController::setDeinterlace(bool enabled) {
  if (deinterlace_ == enabled)
    return;
  deinterlace_ = enabled;
  applyMpvVideoTransform();
  emit videoTransformChanged();
}

// video-rotate ADDS to the file's rotation metadata (mpv's rule), so the
// track's own turn is kept, as on the native layer. The flips are the whole
// vf chain: WAM sets no other video filter.
void PlayerController::applyMpvVideoTransform() {
  if (nativeRouteActive() || !engineReady())
    return;
  std::int64_t rotate = video_rotation_;
  mpv_.setPropertyAsync("video-rotate", MPV_FORMAT_INT64, &rotate);
  // The mirrors are in SCREEN axes (as on the native layer), but mpv's vf
  // runs before the file's rotation and video-rotate: under a quarter turn a screen left-right
  // mirror is a top-bottom mirror of the source.
  const int metadata = static_cast<int>(mpv_.intProperty("video-dec-params/rotate").value_or(0));
  const bool quarter = ((metadata + video_rotation_) % 180 + 180) % 180 == 90;
  const bool source_h = quarter ? video_flip_v_ : video_flip_h_;
  const bool source_v = quarter ? video_flip_h_ : video_flip_v_;
  QByteArray chain;
  if (source_h)
    chain += "hflip";
  if (source_v)
    chain += chain.isEmpty() ? "vflip" : ",vflip";
  char *text = chain.data();
  mpv_.setPropertyAsync("vf", MPV_FORMAT_STRING, &text);
  char *deinterlace = const_cast<char *>(deinterlace_ ? "yes" : "no");
  mpv_.setPropertyAsync("deinterlace", MPV_FORMAT_STRING, &deinterlace);
}

void PlayerController::publishRouteState() {
  const bool native = nativeRouteActive();
  if (native == published_native_route_)
    return;
  published_native_route_ = native;
  emit routeStateChanged();
}

QVariantMap PlayerController::mpvVideoTransformState() const {
  if (nativeRouteActive() || !engineReady())
    return {};
  return {{QStringLiteral("rotate"), QVariant::fromValue(mpv_.intProperty("video-rotate").value_or(-1))},
          {QStringLiteral("vf"), mpv_.stringProperty("vf").value_or(QStringLiteral("?"))},
          {QStringLiteral("deinterlace"), mpv_.stringProperty("deinterlace").value_or(QStringLiteral("?"))},
          {QStringLiteral("dwidth"), QVariant::fromValue(mpv_.intProperty("dwidth").value_or(-1))},
          {QStringLiteral("dheight"), QVariant::fromValue(mpv_.intProperty("dheight").value_or(-1))}};
}

} // namespace wam::qt
