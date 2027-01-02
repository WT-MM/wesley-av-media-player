#include "qt/app_settings.hpp"
#include "qt/play_queue_controller.hpp"
#include "support/expect.hpp"
#include "support/player_controller_access.hpp"

#include "support/process_wait.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QDir>
#include <QTemporaryDir>

#include <clocale>

using namespace wam::qt;

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  std::setlocale(LC_NUMERIC, "C"); // libmpv refuses to start otherwise
  QTemporaryDir dir(QDir::currentPath() + "/queue-controller-XXXXXX");
  REQUIRE(dir.isValid());
  wam::StateStore store(dir.filePath("state.tsv").toStdString());
  AppSettings settings(store);
  settings.setAtEnd(1);
  PlayerController player;
  REQUIRE(PlayerControllerTestAccess::provisionRuntime(player));
  PlayQueueController queue(player, settings);
#ifdef Q_OS_MACOS
  const QString composed = dir.filePath(QStringLiteral("Café.mp4"));
  const auto dropped = QUrl::fromLocalFile(composed.normalized(QString::NormalizationForm_D));
  const auto second = QUrl::fromLocalFile(dir.filePath("elsewhere/b.mp4"));
  REQUIRE(queue.openUrls({dropped, second}));
  PlayerControllerTestAccess::setSource(player, dropped);
  EXPECT(queue.isExplicit());
  EXPECT(queue.count() == 2);
  EXPECT(queue.pathAt(0) == composed && queue.pathAt(1) == second.toLocalFile());
  REQUIRE(queue.openUrls({dropped, QUrl::fromLocalFile(composed), second}));
  EXPECT(queue.count() == 2);
#endif
  const auto a = QUrl::fromLocalFile(dir.filePath("a.mp4"));
  const auto b = QUrl::fromLocalFile(dir.filePath("b.mp4"));
  for (const auto &url : {a, b}) {
    QFile file(url.toLocalFile());
    REQUIRE(file.open(QIODevice::WriteOnly));
  }
  for (const bool pauseAtEnd : {false, true}) {
    PlayerController player;
    REQUIRE(PlayerControllerTestAccess::provisionRuntime(player));
    PlayQueueController queue(player, settings);
    PlayerControllerTestAccess::setSource(player, a);
    REQUIRE(queue.scanning() && queue.count() == 1);
    emit player.endReached(a);
    if (pauseAtEnd)
      player.pause();
    REQUIRE(waitUntil([&] {
      app.processEvents();
      return !queue.scanning();
    }, std::chrono::seconds(5)));
    EXPECT(queue.count() == 2);
    EXPECT(queue.currentIndex() == (pauseAtEnd ? 0 : 1));
  }
  // What the preference, the window's own menu and a hand-built queue each
  // make of the end of a file.
  {
    PlayerController player;
    REQUIRE(PlayerControllerTestAccess::provisionRuntime(player));
    settings.setAtEnd(2);
    PlayQueueController queue(player, settings);
    EXPECT(queue.repeatMode() == 1); // Loop: a new window starts in Repeat One.
    PlayerControllerTestAccess::setSource(player, a);
    REQUIRE(waitUntil([&] {
      app.processEvents();
      return queue.count() == 2;
    }, std::chrono::seconds(5)));
    EXPECT(queue.repeatMode() == 1);
    emit player.endReached(a);
    EXPECT(queue.currentIndex() == 0);
    settings.setAtEnd(0); // Applies to the file that is playing.
    EXPECT(queue.repeatMode() == 0);
    emit player.endReached(a);
    EXPECT(queue.currentIndex() == 0);
    queue.setRepeatMode(1); // This window only.
    EXPECT(queue.repeatMode() == 1 && settings.atEnd() == 0);
    settings.setAtEnd(0); // The same choice again still takes over.
    EXPECT(queue.repeatMode() == 0);
    queue.setRepeatMode(2);
    settings.setAtEnd(1);
    EXPECT(queue.repeatMode() == 0);
    emit player.endReached(a);
    EXPECT(queue.currentIndex() == 1);
    // A queue built by hand plays through whatever the preference says...
    for (const int atEnd : {0, 2}) {
      settings.setAtEnd(atEnd);
      REQUIRE(queue.openUrls({a, b}));
      PlayerControllerTestAccess::setSource(player, a);
      EXPECT(queue.isExplicit() && queue.repeatMode() == 0);
      emit player.endReached(a);
      EXPECT(queue.currentIndex() == 1);
    }
    // ...and is no queue any more once cleared down to the playing file.
    REQUIRE(queue.clear());
    EXPECT(queue.repeatMode() == 1);
    settings.setAtEnd(1);
  }
  // One file alone comes round again under either repeat: mpv is told to do it
  // itself, which leaves no gap. With another file to go to it is not.
  {
    PlayerController player;
    REQUIRE(PlayerControllerTestAccess::initializeEngine(player));
    PlayQueueController queue(player, settings);
    const auto mpvRepeats = [&](const QString &value) {
      return waitUntil([&] { return PlayerControllerTestAccess::mpvString(player, "loop-file") == value; },
                       std::chrono::seconds(5));
    };
    queue.setRepeatMode(2);
    PlayerControllerTestAccess::setSource(player, QUrl("wam-test://alone"));
    EXPECT(queue.count() == 1 && mpvRepeats("inf"));
    REQUIRE(queue.openUrls({a, b}));
    EXPECT(queue.repeatMode() == 2 && mpvRepeats("no"));
    PlayerControllerTestAccess::setSource(player, a);
    REQUIRE(queue.clear() && queue.count() == 1);
    EXPECT(mpvRepeats("inf"));
    queue.setRepeatMode(0);
    EXPECT(mpvRepeats("no"));
  }
  for (int i = 0; i < 9; ++i)
    queue.addFolder(QUrl::fromLocalFile(dir.path()));
  EXPECT(player.lastNotice().contains("folder", Qt::CaseInsensitive));
  return failures ? 1 : 0;
}
