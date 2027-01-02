// Review fixes on the play queue and Open Recent: the opened file is listed
// once whatever Unicode form its name takes on disk, and Open Recent never
// stat()s a path that may sit on a network volume.
#include "qt/app_settings.hpp"
#include "qt/play_queue_controller.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QString>
#include <QTemporaryDir>

#include <QFile>

#include "support/expect.hpp"

namespace {

void nfdSiblingListedOnce() {
  QTemporaryDir folder(QDir::currentPath() + QStringLiteral("/queue-nfc-XXXXXX"));
  require(folder.isValid(), "temporary folder");
  const QString nfc = QStringLiteral("Café 1.mp4");
  const QString nfd = nfc.normalized(QString::NormalizationForm_D);
  require(nfc != nfd, "the two forms differ");
  // Create the file under its NFD bytes, as Finder and most copies do.
  for (const QString &name : {nfd, QStringLiteral("Café 2.mp4").normalized(QString::NormalizationForm_D)})
  {
    QFile file(folder.filePath(name));
    require(file.open(QIODevice::WriteOnly) && file.write("x") == 1, "write Unicode filename");
  }
  // The player hands the queue the NFC spelling.
#ifdef Q_OS_MACOS
  const std::string opened = folder.filePath(nfc).toStdString();
#else
  // On Linux and Windows the spelling on disk is significant.
  const std::string opened = folder.filePath(nfd).toStdString();
#endif
  const std::vector<std::string> entries = wam::qt::queueSiblingMediaFiles(opened);
  EXPECT(entries.size() == 2);
  EXPECT(!entries.empty() && entries.front() == opened);
}

void clearsSystemRecentDocuments() {
  QTemporaryDir folder(QDir::currentPath() + "/recent-clear-XXXXXX");
  REQUIRE(folder.isValid());
  wam::StateStore store(folder.filePath("state.tsv").toStdString());
  wam::qt::AppSettings settings(store);
  bool registered = true;
  int clears = 0;
  settings.setSystemRecentDocuments([&] { return registered; }, [&] {
    registered = false;
    ++clears;
  });
  for (bool privateEntry : {false, true}) {
    registered = true;
    if (privateEntry)
      settings.noteRecentFile(folder.filePath("movie.mp4"));
    EXPECT(settings.canClearRecentFiles());
    settings.clearRecentFiles();
    EXPECT(!registered && settings.recentFiles().isEmpty() && !settings.canClearRecentFiles());
  }
  EXPECT(clears == 2);
}

void recentPathsOnNetworkVolumesAreNotChecked() {
  using wam::qt::AppSettings;
  const QString home = QStringLiteral("/Users/me");
  EXPECT(AppSettings::recentPathCheapToCheck(QStringLiteral("/Users/me/a.mp4"), home, true));
  EXPECT(AppSettings::recentPathCheapToCheck(QStringLiteral("/tmp/a.mp4"), home, true));
  for (const char *path : {"/Volumes/NAS/a.mp4", "/net/server/a.mp4", "/Network/Servers/a.mp4",
                           "/System/Volumes/Data/net/a.mp4", "/private/var/automount/a.mp4", "relative.mp4"})
    EXPECT(!AppSettings::recentPathCheapToCheck(QString::fromLatin1(path), home, true));
  // A network home: nothing under it is stat()ed, a sibling home still is.
  EXPECT(!AppSettings::recentPathCheapToCheck(QStringLiteral("/Users/me/a.mp4"), home, false));
  EXPECT(AppSettings::recentPathCheapToCheck(QStringLiteral("/Users/meg/a.mp4"), home, false));
}

} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  nfdSiblingListedOnce();
  clearsSystemRecentDocuments();
  recentPathsOnNetworkVolumesAreNotChecked();
  return failures == 0 ? 0 : 1;
}
