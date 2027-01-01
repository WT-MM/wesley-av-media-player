// AppText against the same letters filled as outlines, which macOS would thicken by
// 10 to 18 % in a light appearance and 20 to 45 % in a dark one. WAM has always
// looked up to a tenth heavier than the outlines, a fifth at 1x; widths stay
// within 0.3 %.
#include "support/expect.hpp"

#include <QGuiApplication>
#include <QPainter>
#include <QPainterPath>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QStyleHints>
#include <private/qguiapplication_p.h>
#include <qpa/qplatformtheme.h>
#include <qpa/qwindowsysteminterface.h>

#include <memory>

namespace {

const QString kSample = QStringLiteral("Stop leaves the last frame on screen 0123456789 QRWgjy");

// Qt picks the thickening by the appearance, which the offscreen platform lacks.
struct DarkTheme : QPlatformTheme {
  Qt::ColorScheme colorScheme() const override { return Qt::ColorScheme::Dark; }
};

double ink(const QImage &image) {
  double sum = 0;
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x) sum += 255 - qGray(image.pixel(x, y));
  return sum;
}

double outlineInk(const QFont &font, qreal scale) {
  QImage image(QSizeF(1400 * scale, 90 * scale).toSize(), QImage::Format_RGB32);
  image.fill(Qt::white);
  QPainter painter(&image);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.scale(scale, scale);
  QPainterPath path;
  path.addText(8, 60, font, kSample);
  painter.fillPath(path, Qt::black);
  painter.end();
  return ink(image);
}

}  // namespace

int main(int argc, char **argv) {
  QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
  qputenv("QT_MAX_CACHED_GLYPH_SIZE", "1000");  // As main.cpp does.
  QGuiApplication app(argc, argv);
  app.setFont(QFont(QStringLiteral(".AppleSystemUIFont")));
  QQmlEngine engine;
  for (const bool dark : {false, true}) {
    if (dark) {
      QGuiApplicationPrivate::platform_theme = new DarkTheme;
      QWindowSystemInterface::handleThemeChange<QWindowSystemInterface::SynchronousDelivery>();
      require(QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark, "the appearance turns dark");
    }
    for (const int weight : {400, 500, 600})
      for (const int size : {9, 11, 12, 13, 14, 16, 17, 22, 31, 55}) {
        QQmlComponent component(&engine);
        component.setData(
            QStringLiteral("import QtQuick\nimport \"file://%1\"\nWindow { visible: true; width: 1400; height: 90; "
                           "color: 'white'; AppText { objectName: 'text'; x: 8; y: 8; color: 'black'; "
                           "font.pixelSize: %2; font.weight: %3; text: '%4' } }")
                .arg(QStringLiteral(WAM_QML_DIR)).arg(size).arg(weight).arg(kSample).toUtf8(),
            QUrl(QStringLiteral("qrc:/test.qml")));
        const std::unique_ptr<QObject> root(component.create());
        auto *window = qobject_cast<QQuickWindow *>(root.get());
        require(window != nullptr, qPrintable(component.errorString()));
        QCoreApplication::processEvents();
        QFont plain = app.font();
        plain.setPixelSize(size);
        plain.setWeight(QFont::Weight(weight));
        const double strokes = ink(window->grabWindow()) / outlineInk(plain, window->devicePixelRatio()) - 1;
        const double width = window->findChild<QQuickItem *>(QStringLiteral("text"))->implicitWidth() /
                                 QFontMetricsF(plain).horizontalAdvance(kSample) - 1;
        const std::string what = (dark ? "dark, weight " : "light, weight ") + std::to_string(weight) + ", size " +
                                 std::to_string(size) + ": strokes " + std::to_string(100 * strokes) + " %, width " +
                                 std::to_string(100 * width) + " %";
        expect(strokes > -0.03 && strokes < (window->devicePixelRatio() < 1.5 ? 0.21 : 0.13) && std::abs(width) < 0.003, what);
      }
  }
  return failures == 0 ? 0 : 1;
}
