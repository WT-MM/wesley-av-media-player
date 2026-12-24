#include "screenshot.hpp"

#include "test_seams.hpp"

#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryFile>

#include <algorithm>
#include <cmath>

namespace wam::qt::screenshot {

namespace {
// Long titles are cut, leaving room for the time, a collision suffix and the
// extension inside the 255-byte (UTF-8) name limit of APFS and HFS+.
constexpr qsizetype kMaximumStemBytes = 200;
constexpr int kMaximumCollisionSuffix = 999;
} // namespace

QString safeStem(const QString &title) {
  QString clean;
  clean.reserve(title.size());
  for (const QChar c : title) {
    if (c == QLatin1Char('/') || c == QLatin1Char(':') || c == QLatin1Char('\\'))
      clean.append(QLatin1Char('-'));
    else if (c.category() != QChar::Other_Control && c != QChar::ReplacementCharacter)
      clean.append(c);
  }
  clean = clean.trimmed();
  // A leading dot would hide the file in Finder.
  while (clean.startsWith(QLatin1Char('.')))
    clean.remove(0, 1);
  if (clean.toUtf8().size() > kMaximumStemBytes) {
    while (!clean.isEmpty() && clean.toUtf8().size() > kMaximumStemBytes)
      clean.chop(1);
    // Never end on half of a surrogate pair.
    if (!clean.isEmpty() && clean.back().isHighSurrogate())
      clean.chop(1);
    clean = clean.trimmed();
  }
  return clean.isEmpty() ? QStringLiteral("WAM") : clean;
}

QString fileName(const QString &mediaTitle, double positionSeconds) {
  // The title is a file name, not a path: only the last extension goes.
  const qsizetype dot = mediaTitle.lastIndexOf(QLatin1Char('.'));
  const QString stem = dot > 0 ? mediaTitle.left(dot) : mediaTitle;

  const double bounded =
      std::isfinite(positionSeconds) ? std::clamp(positionSeconds, 0.0, 359999.999) : 0.0;
  const auto milliseconds = static_cast<qint64>(std::floor(bounded * 1000.0));
  const qint64 hours = milliseconds / 3600000;
  const qint64 minutes = milliseconds / 60000 % 60;
  const qint64 seconds = milliseconds / 1000 % 60;
  return QStringLiteral("%1 %2-%3-%4.%5.png")
      .arg(safeStem(stem))
      .arg(hours, 2, 10, QLatin1Char('0'))
      .arg(minutes, 2, 10, QLatin1Char('0'))
      .arg(seconds, 2, 10, QLatin1Char('0'))
      .arg(milliseconds % 1000, 3, 10, QLatin1Char('0'));
}

QString writePng(const QImage &image, const QDir &directory, const QString &name,
                 QString *error) {
  const auto fail = [error](const QString &why) {
    if (error)
      *error = why;
    return QString();
  };
  if (image.isNull())
    return fail(QStringLiteral("there is no picture to save"));
  if (!directory.exists())
    return fail(QStringLiteral("the folder %1 does not exist").arg(directory.path()));

  QTemporaryFile staging(directory.filePath(QStringLiteral(".wam-screenshot-XXXXXX")));
  if (!staging.open())
    return fail(QStringLiteral("could not write to %1 (%2)")
                    .arg(directory.path(), staging.errorString()));
  if (!image.save(&staging, "PNG") || !staging.flush())
    return fail(QStringLiteral("could not write the PNG (%1)").arg(staging.errorString()));

  const QString stem = QFileInfo(name).completeBaseName();
  for (int attempt = 1; attempt <= kMaximumCollisionSuffix; ++attempt) {
    const QString candidate =
        attempt == 1 ? name : QStringLiteral("%1 %2.png").arg(stem).arg(attempt);
    const QString target = directory.filePath(candidate);
    if (QFileInfo::exists(target))
      continue;
    // QTemporaryFile::rename never replaces an existing file; a file that
    // appeared since the check makes it fail and the next name is tried.
    if (staging.rename(target)) {
      staging.setAutoRemove(false);
      return target;
    }
    if (!QFileInfo::exists(target))
      return fail(QStringLiteral("could not move the PNG into place (%1)")
                      .arg(staging.errorString()));
  }
  return fail(QStringLiteral("too many screenshots named %1").arg(name));
}

QDir defaultDirectory() {
  if (const TestSeams *seams = testSeams()) {
    // A seam launch never writes to the real Desktop: HOME is the test's.
    if (!seams->screenshotDirectory.isEmpty())
      return QDir(seams->screenshotDirectory);
    return QDir(QDir::homePath() + QStringLiteral("/Desktop"));
  }
  const QString desktop = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
  return QDir(desktop.isEmpty() ? QDir::homePath() : desktop);
}

} // namespace wam::qt::screenshot
