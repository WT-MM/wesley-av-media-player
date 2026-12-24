#include "qt/app_settings.hpp"
#include "qt/play_queue_controller.hpp"
#include "support/expect.hpp"
#include "support/player_controller_access.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QTemporaryDir>

using namespace wam::qt;

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  QTemporaryDir dir(QDir::currentPath() + "/queue-controller-XXXXXX");
  REQUIRE(dir.isValid());
  wam::StateStore store(dir.filePath("state.tsv").toStdString());
  AppSettings settings(store);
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
  return failures ? 1 : 0;
}
