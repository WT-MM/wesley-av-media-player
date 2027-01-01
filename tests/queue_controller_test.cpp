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
  settings.setAutoAdvance(true);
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
  for (int i = 0; i < 9; ++i)
    queue.addFolder(QUrl::fromLocalFile(dir.path()));
  EXPECT(player.lastNotice().contains("folder", Qt::CaseInsensitive));
  return failures ? 1 : 0;
}
