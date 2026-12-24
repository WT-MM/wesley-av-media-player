// Media Info (player_controller.hpp, media_info.hpp).
#include "player_controller.hpp"

#include "media_info.hpp"

#include <QFileInfo>

namespace wam::qt {

QVariantList PlayerController::mediaInfo() const {
  if (!hasMedia())
    return {};
  media_info::Common common;
  common.path = source_.isLocalFile() ? source_.toLocalFile() : source_.toString();
  common.fileName = media_title_.isEmpty() ? QFileInfo(common.path).fileName() : media_title_;
  if (source_.isLocalFile()) {
    // The file is open already, so this stat is served from the cache.
    const QFileInfo file(common.path);
    common.fileBytes = file.exists() ? file.size() : -1;
  }
  common.durationSeconds = duration_;
  common.subtitleTracks = static_cast<int>(subtitleTracks().size());

  if (nativeRouteActive()) {
    if (const auto descriptor = native_->mediaDescriptor()) {
      const auto *frame = std::get_if<NativeFrame>(&native_frame_);
      return media_info::nativeRows(common, *descriptor, frame ? frame->duration : 0.0);
    }
  }
  const QString reason = native_ ? native_->fallbackReason() : QString();
  return media_info::mpvRows(
      common, [this](const char *name) { return mpv_.stringProperty(name); },
      native_ ? reason : QStringLiteral("This build has no native route."));
}

} // namespace wam::qt
