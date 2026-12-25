#include "screenshot.hpp"

#include "test_seams.hpp"

#include <QFileInfo>
#include <QImageReader>
#include <QStandardPaths>
#include <QTemporaryFile>

#include <algorithm>
#include <cmath>
#include <functional>

namespace wam::qt::screenshot {

namespace {
// Long titles are cut, leaving room for the time, a collision suffix and the
// extension inside the 255-byte (UTF-8) name limit of APFS and HFS+.
constexpr qsizetype kMaximumStemBytes = 200;
constexpr int kMaximumCollisionSuffix = 999;
} // namespace

QString fileName(const QString &mediaTitle, double positionSeconds) {
  // The title is a file name, not a path: only the last extension goes.
  const qsizetype dot = mediaTitle.lastIndexOf(QLatin1Char('.'));
  const QString stem = dot > 0 ? mediaTitle.left(dot) : mediaTitle;
  QString clean;
  clean.reserve(stem.size());
  for (const QChar c : stem) {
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
  if (clean.isEmpty())
    clean = QStringLiteral("WAM");

  const double bounded =
      std::isfinite(positionSeconds) ? std::clamp(positionSeconds, 0.0, 359999.999) : 0.0;
  const auto milliseconds = static_cast<qint64>(std::floor(bounded * 1000.0));
  const qint64 hours = milliseconds / 3600000;
  const qint64 minutes = milliseconds / 60000 % 60;
  const qint64 seconds = milliseconds / 1000 % 60;
  return QStringLiteral("%1 %2-%3-%4.%5.png")
      .arg(clean)
      .arg(hours, 2, 10, QLatin1Char('0'))
      .arg(minutes, 2, 10, QLatin1Char('0'))
      .arg(seconds, 2, 10, QLatin1Char('0'))
      .arg(milliseconds % 1000, 3, 10, QLatin1Char('0'));
}

// Stages the PNG `write` produces beside its destination and renames it in.
static QString place(const QDir &directory, const QString &name, QString *error,
                     const std::function<bool(QFile &)> &write) {
  const auto fail = [error](const QString &why) {
    if (error)
      *error = why;
    return QString();
  };
  if (!directory.exists())
    return fail(QStringLiteral("the folder %1 does not exist").arg(directory.path()));

  QTemporaryFile staging(directory.filePath(QStringLiteral(".wam-screenshot-XXXXXX")));
  if (!staging.open())
    return fail(QStringLiteral("could not write to %1 (%2)")
                    .arg(directory.path(), staging.errorString()));
  if (!write(staging) || !staging.flush())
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

QString writePng(const QImage &image, const QDir &directory, const QString &name,
                 QString *error) {
  if (image.isNull()) {
    if (error)
      *error = QStringLiteral("there is no picture to save");
    return {};
  }
  return place(directory, name, error, [&](QFile &file) { return image.save(&file, "PNG"); });
}

QString copyPng(const QString &png, const QDir &directory, const QString &name,
                QString *error) {
  QFile source(png);
  if (!QImageReader(png, "PNG").canRead() || !source.open(QIODevice::ReadOnly)) {
    if (error)
      *error = QStringLiteral("the player could not capture the frame");
    return {};
  }
  return place(directory, name, error, [&](QFile &file) {
    while (!source.atEnd()) {
      const QByteArray bytes = source.read(1 << 20);
      if (bytes.isEmpty() || file.write(bytes) != bytes.size())
        return false;
    }
    return true;
  });
}

QThreadPool &workers() {
  // Never destroyed: exit must not wait for a write that cannot finish.
  static auto *pool = [] {
    auto *pool = new QThreadPool;
    pool->setMaxThreadCount(4);
    return pool;
  }();
  return *pool;
}

void finishWrites() { workers().waitForDone(10000); }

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
