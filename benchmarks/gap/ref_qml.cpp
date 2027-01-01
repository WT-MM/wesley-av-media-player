// What Qt Quick itself costs for an empty window, apart from WAM's own QML.
//   ref_qml            Rectangle + Text
//   ref_qml --controls the imports WAM uses, ten buttons, a slider, a menu bar
//   --animate               a 0.3 s animation first, then idle
//   --metal, --software: another renderer than OpenGL, which WAM uses for libmpv
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSurfaceFormat>
#include <QTimer>
#include <cstdio>
#include <ctime>

static void event(const char *name) {
  std::printf("{\"record\":\"event\",\"event\":\"%s\",\"monotonic_ns\":%llu}\n", name,
              static_cast<unsigned long long>(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)));
  std::fflush(stdout);
}
int main(int argc, char **argv) {
  event("main_entered");
  qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");
  qputenv("QSG_ATLAS_WIDTH", "512");
  qputenv("QSG_ATLAS_HEIGHT", "512");
  const auto has = [&](QByteArrayView flag) { for (int i = 1; i < argc; ++i) if (flag == argv[i]) return true; return false; };
  QQuickWindow::setGraphicsApi(has("--metal") ? QSGRendererInterface::Metal : has("--software") ? QSGRendererInterface::Software : QSGRendererInterface::OpenGL);
  QSurfaceFormat format;
  format.setProfile(QSurfaceFormat::CoreProfile);
  format.setVersion(3, 2);
  format.setDepthBufferSize(0);
  QSurfaceFormat::setDefaultFormat(format);
  QGuiApplication app(argc, argv);
  event("gui_application_constructed");
  const bool controls = has("--controls");
  QQuickStyle::setStyle("Basic");
  QQmlEngine engine;
  QQmlComponent component(&engine);
  QByteArray body = "Rectangle { anchors.fill: parent; color: 'black' } Text { anchors.centerIn: parent; color: 'white'; text: 'Open a video' }";
  QByteArray imports = "import QtQuick\nimport QtQuick.Window\n";
  if (controls) {
    imports += "import QtQuick.Controls\nimport QtQuick.Layouts\nimport QtQuick.Dialogs\nimport Qt.labs.platform as P\n";
    body += "RowLayout { Repeater { model: 10; Button { text: index } } Slider {} } P.MenuBar { P.Menu { title: 'File'; P.MenuItem { text: 'Open' } } }";
  }
  if (has("--animate"))  // one short animation, then nothing: does the display link stop?
    body += "Rectangle { width: 20; height: 20; NumberAnimation on x { to: 200; duration: 300 } }";
  component.setData(imports + "Window { visible: true; flags: Qt.Window | Qt.WindowDoesNotAcceptFocus; x: 1490; y: 675; width: 480; height: 270; " + body + "}", QUrl("qrc:/ref.qml"));
  QObject *root = component.create();
  if (!root) { std::fprintf(stderr, "%s\n", qPrintable(component.errorString())); return 1; }
  event("qml_root_loaded");
  auto *window = qobject_cast<QQuickWindow *>(root);
  QObject::connect(window, &QQuickWindow::frameSwapped, &app, [] { static bool once = (event("first_scene_frame"), true); (void)once; });
  QTimer::singleShot(qEnvironmentVariableIsSet("GAP_QUIT") ? qEnvironmentVariableIntValue("GAP_QUIT") : 1500, &app, &QCoreApplication::quit);
  return app.exec();
}
