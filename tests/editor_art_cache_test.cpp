#include "qt/editor_media_art.hpp"
#include "wam_editor_core.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>

using wam::qt::EditorMediaArt;

template<class Predicate>
bool waitFor(Predicate ready) {
  QElapsedTimer timer;
  timer.start();
  while (!ready() && timer.elapsed() < 5000) {
    QCoreApplication::processEvents();
    QThread::msleep(1);
  }
  return ready();
}

int main(int argc, char** argv) {
  QTemporaryDir home(QDir::current().absoluteFilePath("editor-art-XXXXXX"));
  if (!home.isValid()) return 1;
  qputenv("HOME", home.path().toUtf8());
  QCoreApplication app(argc, argv);
  EditorMediaArt art;
  const QString cache = home.filePath("Library/Caches/WAM/editor/");
  if (!QDir().mkpath(cache)) return 1;
  QImage strip(8, 8, QImage::Format_ARGB32);
  strip.fill(Qt::transparent);
  constexpr int bytes = 1 << 20;
  const int entries = int(EditorMediaArt::kResidentPeakBudget / bytes) + 2;
  for (int id = 1; id <= entries; ++id) {
    const auto path = home.filePath(QString::number(id));
    QFile source(path);
    if (!source.open(QIODevice::WriteOnly) || source.write("test") != 4) return 1;
    source.close();
    const QFileInfo info(path);
    const auto utf8 = path.toUtf8();
    const auto key = wam_cache_key(reinterpret_cast<const uint8_t*>(utf8.constData()), utf8.size(),
                                   info.size(), info.lastModified().toMSecsSinceEpoch() * 1000000, WAM_CACHE_PEAKS);
    const auto stem = cache + QString::number(key, 16).rightJustified(16, '0');
    QFile peaks(stem + "-peaks.bin");
    if (!strip.save(stem + "-wave.png") || !strip.save(stem + "-wave-dark.png") ||
        !peaks.open(QIODevice::WriteOnly) || peaks.write(QByteArray(bytes, char(id))) != bytes) return 1;
    peaks.close();
    art.request(id, path, false, true, 90);
  }
  if (!waitFor([&] { return art.art().size() == entries; }) || art.residentPeakBytes() != 0) return 1;
  for (int id = 1; id <= entries; ++id) {
    if (!waitFor([&] { return art.peaks(id) != nullptr; })) return 1;
    if (art.peaks(id)->at(0) != char(id) || art.residentPeakBytes() > EditorMediaArt::kResidentPeakBudget) return 1;
    // Touch 1 each time, so 2 must leave before 1.
    if (!art.peaks(1)) return 1;
  }
  if (art.peaks(2) || !waitFor([&] { return art.peaks(2) != nullptr; }) || art.peaks(2)->at(0) != 2) return 1;
  wam::qt::EditorArtImages images;
  for (int i = 0; i < 6; ++i) {
    const auto name = QString::number(i) + "-wave.png";
    QImage sheet(1024, 1024, QImage::Format_ARGB32);
    sheet.fill(Qt::red);
    sheet.setPixelColor(12, 5, Qt::green);
    if (!sheet.save(cache + name)) return 1;
    QSize size;
    auto crop = images.requestImage(name + "/12/20", &size, {});
    if (size != QSize(20, 1024) || crop.pixelColor(0, 5) != Qt::green ||
        images.residentBytes() > images.kBudget) return 1;
  }
  QFile::remove(cache + "0-wave.png");
  if (!images.requestImage("0-wave.png", nullptr, {}).isNull()) return 1;
  art.cancel();
  if (art.residentPeakBytes() || art.peaks(1) || !art.art().isEmpty()) return 1;
  std::puts("Peak pairs are loaded on demand, evicted by bytes and recovered from disk.");
}
