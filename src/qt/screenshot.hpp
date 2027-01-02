#pragma once

#include <QDir>
#include <QImage>
#include <QString>
#include <QThreadPool>
#include <QTime>

namespace wam::qt::screenshot {

// QuickTime's naming: "<title> <hh-mm-ss.mmm>.png", where the time is the
// playback position. The title is the media file name without its extension,
// with path separators and colons (Finder shows ':' as '/') replaced, control
// characters dropped and its length capped; an empty title becomes "WAM".
[[nodiscard]] QString fileName(const QString &mediaTitle, double positionSeconds);

// Writes `image` as a PNG into `directory` under `name`, never replacing a
// file: the PNG is written to a temporary file in the same directory and
// renamed into place without overwriting (QFile::rename refuses an existing
// target, atomically where the platform can). A taken name becomes
// "<stem> 2.png", "<stem> 3.png" ... up to a bound. Returns the path written,
// or an empty string with `error` set.
[[nodiscard]] QString writePng(const QImage &image, const QDir &directory,
                               const QString &name, QString *error);

// The same for a PNG that is already encoded (mpv's own): its bytes are copied.
[[nodiscard]] QString copyPng(const QString &png, const QDir &directory,
                              const QString &name, QString *error);

// The threads screenshots are converted, encoded and written on: their own, so
// a mount that stalls other file work does not hold them up. finishWrites()
// lets one under way at quit reach the disk, within a bound.
[[nodiscard]] QThreadPool &workers();
void finishWrites();

// Where Save Screenshot writes: the test seam's WAM_TEST_SCREENSHOT_DIR when
// set, the test HOME's Desktop in any other seam launch, else the user's
// Desktop.
[[nodiscard]] QDir defaultDirectory();

} // namespace wam::qt::screenshot
