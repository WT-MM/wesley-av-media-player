#pragma once

#include "media/native_media_source.hpp"

#include <QString>
#include <QVariantList>

#include <functional>
#include <optional>

namespace wam::qt::media_info {

// What Media Info shows, as rows of {label, value}. Pure formatting: the
// controller gathers the facts from whichever engine plays the file and these
// turn them into text, so both routes produce the same labels.

// Facts every route states the same way.
struct Common {
  QString fileName;
  QString path;
  qint64 fileBytes = -1; // -1: not known (not a local file).
  double durationSeconds = 0.0;
  int subtitleTracks = 0;
};

// The native route: the session's descriptor. `frameDurationSeconds` is the
// duration of the frame on screen, the only per-frame timing the GUI sees
// (0 when none was proved yet). `fallbackPlaying` is false here.
[[nodiscard]] QVariantList nativeRows(const Common &common,
                                      const media::MediaSourceDescriptor &descriptor,
                                      double frameDurationSeconds);

// The compatibility route: mpv properties by name (nullopt when mpv has no
// value), and the reason the native route gave for handing the file over.
using PropertyReader = std::function<std::optional<QString>(const char *name)>;
[[nodiscard]] QVariantList mpvRows(const Common &common, const PropertyReader &property,
                                   const QString &fallbackReason);

// Pieces, exposed for the unit test.
[[nodiscard]] QString formatDuration(double seconds);
[[nodiscard]] QString formatBitrate(qint64 bytes, double seconds);
[[nodiscard]] QString containerForPath(const QString &path);
[[nodiscard]] QString channelLayout(unsigned channels);
// "High" / "Main 10" ... from an avcC or hvcC record; empty when the record is
// absent, short or unknown.
[[nodiscard]] QString profileName(const media::MediaTrackDescriptor &track);

} // namespace wam::qt::media_info
