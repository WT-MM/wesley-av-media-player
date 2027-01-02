// Save Screenshot's naming and its never-overwrite PNG writer (src/qt/screenshot.hpp).
#include "qt/screenshot.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QTemporaryDir>

#include <limits>
#include <random>

#include "support/expect.hpp"

namespace {

using wam::qt::screenshot::copyPng;
using wam::qt::screenshot::fileName;
using wam::qt::screenshot::writePng;

void naming() {
  EXPECT(fileName(QStringLiteral("Holiday.mp4"), 3723.4567) == QStringLiteral("Holiday 01-02-03.456.png"));
  EXPECT(fileName(QStringLiteral("clip.final.mkv"), 0) == QStringLiteral("clip.final 00-00-00.000.png"));
  EXPECT(fileName(QString(), 1.0) == QStringLiteral("WAM 00-00-01.000.png"));
  EXPECT(fileName(QStringLiteral("a/b:c.mov"), 0).startsWith(QStringLiteral("a-b-c ")));
  EXPECT(fileName(QStringLiteral(".hidden.mp4"), 0).startsWith(QStringLiteral("hidden ")));
  EXPECT(fileName(QStringLiteral("x.mp4"), -5) == QStringLiteral("x 00-00-00.000.png"));
  EXPECT(fileName(QStringLiteral("x.mp4"), std::numeric_limits<double>::quiet_NaN()) ==
         QStringLiteral("x 00-00-00.000.png"));
  // Hostile titles: control characters, very long multi-byte names. The name
  // always fits the 255-byte limit and never contains a separator.
  std::mt19937 rng(0x5C2EE7);
  const QStringList pieces = {QStringLiteral("a"), QStringLiteral("é"), QStringLiteral("漢"),
                              QStringLiteral("😀"), QStringLiteral("/"), QStringLiteral(":"),
                              QStringLiteral("\n"), QStringLiteral("."), QStringLiteral(" "),
                              QString(QChar(0xFFFD))};
  for (int round = 0; round < 500; ++round) {
    QString title;
    const int length = std::uniform_int_distribution<int>(0, 400)(rng);
    for (int i = 0; i < length; ++i)
      title += pieces[std::uniform_int_distribution<int>(0, int(pieces.size()) - 1)(rng)];
    const QString name = fileName(title + QStringLiteral(".mkv"), 59.9);
    EXPECT(name.toUtf8().size() <= 240);
    EXPECT(!name.contains(QLatin1Char('/')) && !name.contains(QLatin1Char(':')) &&
           !name.contains(QLatin1Char('\n')));
    EXPECT(!name.startsWith(QLatin1Char('.')) && name.endsWith(QStringLiteral(" 00-00-59.900.png")));
    EXPECT(QString::fromUtf8(name.toUtf8()) == name); // no broken surrogate
  }
}

void writing() {
  QTemporaryDir folder(QDir::currentPath() + QStringLiteral("/screenshot-test-XXXXXX"));
  require(folder.isValid(), "temporary folder");
  QDir dir(folder.path());
  QImage image(64, 36, QImage::Format_RGBA8888);
  image.fill(QColor(200, 30, 40));

  QString error;
  const QString first = writePng(image, dir, QStringLiteral("shot.png"), &error);
  EXPECT(first == dir.filePath(QStringLiteral("shot.png")));
  const QString second = writePng(image, dir, QStringLiteral("shot.png"), &error);
  EXPECT(second == dir.filePath(QStringLiteral("shot 2.png")));
  // An existing file of any kind is never replaced.
  {
    QFile taken(dir.filePath(QStringLiteral("other.png")));
    require(taken.open(QIODevice::WriteOnly), "fixture");
    taken.write("keep me");
  }
  const QString third = writePng(image, dir, QStringLiteral("other.png"), &error);
  EXPECT(third == dir.filePath(QStringLiteral("other 2.png")));
  QFile kept(dir.filePath(QStringLiteral("other.png")));
  EXPECT(kept.open(QIODevice::ReadOnly) && kept.readAll() == "keep me");

  const QImage back(first);
  EXPECT(back.size() == image.size() && back.pixelColor(10, 10) == QColor(200, 30, 40));
  // An encoded PNG is placed under the same rules, byte for byte.
  const QString copy = copyPng(first, dir, QStringLiteral("shot.png"), &error);
  EXPECT(copy == dir.filePath(QStringLiteral("shot 3.png")));
  QFile original(first), copied(copy);
  EXPECT(original.open(QIODevice::ReadOnly) && copied.open(QIODevice::ReadOnly) &&
         original.readAll() == copied.readAll());
  error.clear();
  EXPECT(copyPng(dir.filePath(QStringLiteral("other.png")), dir, QStringLiteral("x.png"), &error).isEmpty() &&
         !error.isEmpty());
  // No staging file is left behind.
  EXPECT(dir.entryList(QStringList{QStringLiteral(".wam-screenshot-*")},
                       QDir::Files | QDir::Hidden).isEmpty());

  // Failures are reported, not silent.
  error.clear();
  EXPECT(writePng(QImage(), dir, QStringLiteral("x.png"), &error).isEmpty() && !error.isEmpty());
  error.clear();
  EXPECT(writePng(image, QDir(folder.path() + QStringLiteral("/missing")), QStringLiteral("x.png"), &error)
             .isEmpty() &&
         !error.isEmpty());
}

} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  naming();
  writing();
  return failures == 0 ? 0 : 1;
}
