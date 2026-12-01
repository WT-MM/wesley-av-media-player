#pragma once
#import <AppKit/AppKit.h>
#include <QGuiApplication>
#include <QScreen>
#include <QWindow>
#include <cstdio>

namespace wam::test {
// These hardware fixtures inspect real CGL fences and migrate textures across
// windows. Keep their specified sizes while placing each behind the desktop.
inline void showGlWindow(QWindow& window) {
  if (qEnvironmentVariableIntValue("WAM_TEST_BACKGROUND") &&
      qEnvironmentVariableIntValue("WAM_TEST_ALL_WINDOW_GEOMETRY")) {
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    const QRect screen = QGuiApplication::primaryScreen()->availableGeometry();
    int x = screen.right() - 12, y = screen.bottom() - 12;
    const auto geometry = qgetenv("WAM_TEST_GEOMETRY");
    int width, height;
    if (std::sscanf(geometry.constData(), "%dx%d+%d+%d", &width, &height, &x, &y) != 4) {
      x = screen.right() - 12;
      y = screen.bottom() - 12;
    }
    window.setFlag(Qt::WindowDoesNotAcceptFocus);
    window.setPosition(qMin(x, screen.right() - 12), qMin(y, screen.bottom() - 12));
    NSView* view = (__bridge NSView*)(void*)window.winId();
    view.window.level = NSNormalWindowLevel - 1;
    window.show();
    [view.window orderBack:nil];
    return;
  }
  window.show();
}
}
