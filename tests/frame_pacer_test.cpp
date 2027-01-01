// The display link runs while something moves and at no other time, and every
// redraw a window asks for reaches it.
#include "qt/macos/frame_pacer.hpp"
#include "support/expect.hpp"

#include <QElapsedTimer>
#include <QEvent>
#include <QGuiApplication>
#include <QSurfaceFormat>

#include <functional>
#include <memory>

namespace {

struct Window : QWindow {
  int redraws = 0;
  std::function<void()> onRedraw;
  bool event(QEvent *event) override {
    if (event->type() == QEvent::UpdateRequest) {
      ++redraws;
      if (onRedraw) onRedraw();
    }
    return QWindow::event(event);
  }
};

void spin(int milliseconds) {
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < milliseconds) QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
}

}  // namespace

int main(int argc, char **argv) {
  QSurfaceFormat format;
  wam::macos::FramePacer::adopt(format);
  expect(format.swapInterval() == 0, "Qt does not start a display link of its own");
  QGuiApplication app(argc, argv);

  int starts = 0, stops = 0;
  bool running = false, available = true;
  wam::macos::FramePacer pacer([&](QWindow *window) {
    if (window != nullptr && !available) return false;
    if (running != (window != nullptr)) ++(window ? starts : stops);
    running = window != nullptr;
    return true;
  });
  app.installEventFilter(&pacer);

  auto window = std::make_unique<Window>();
  Window other;
  for (Window *each : {window.get(), &other}) each->create();

  window->requestUpdate();
  spin(5);
  expect(window->redraws == 1 && starts == 0, "a lone redraw is drawn at once, without a link");
  spin(30);
  window->requestUpdate();
  spin(5);
  expect(window->redraws == 2 && starts == 0, "so is the next one, a while later");

  // An animation: each redraw asks for the next.
  window->onRedraw = [&] { window->requestUpdate(); };
  window->requestUpdate();
  // On a busy machine the first few may come too far apart to be a movement.
  for (int tries = 0; tries < 500 && starts == 0; ++tries) spin(1);
  expect(starts == 1, "redraws in a row start the link");
  const int before = window->redraws;
  spin(20);
  expect(window->redraws == before, "and wait for the display");
  for (int refresh = 0; refresh < 5; ++refresh) {
    pacer.refreshed();
    spin(3);
  }
  expect(window->redraws == before + 5, "one redraw for each refresh");

  other.requestUpdate();
  spin(3);
  expect(other.redraws == 0, "another window waits for the same refresh");
  pacer.refreshed();
  expect(other.redraws == 1 && window->redraws == before + 6, "which redraws both");

  available = false;
  other.requestUpdate();
  spin(3);
  expect(other.redraws == 2, "a window that must not wait, as in a live resize, is drawn at once");
  available = true;
  other.redraws = 1;

  spin(3);
  other.onRedraw = [&] { window.reset(); };
  other.requestUpdate();
  spin(3);
  pacer.refreshed();
  expect(other.redraws == 2, "a window closed while it waits does no harm");
  other.onRedraw = {};

  spin(3);
  for (int refresh = 0; refresh < 10 && stops == 0; ++refresh) pacer.refreshed();
  expect(stops == 1, "the link stops when nothing moves any more");
  pacer.refreshed();
  expect(stops == 1 && other.redraws == 2, "a refresh that arrives late is ignored");

  // A link that starts but never ticks.
  starts = 0;
  other.onRedraw = [&] { other.requestUpdate(); };
  other.requestUpdate();
  const int drawn = other.redraws;
  for (int tries = 0; tries < 1000 && stops == 1; ++tries) spin(1);
  expect(starts == 1 && stops == 2, "a silent link is given up");
  spin(20);
  expect(other.redraws > drawn + 3, "and its window goes on drawing");
  other.onRedraw = {};
  spin(30);

  wam::macos::FramePacer without([](QWindow *) { return false; });
  app.removeEventFilter(&pacer);
  app.installEventFilter(&without);
  other.redraws = 0;
  other.onRedraw = [&] { if (other.redraws < 10) other.requestUpdate(); };
  other.requestUpdate();
  spin(40);
  expect(other.redraws == 10, "without a link nothing is held back");
  return failures == 0 ? 0 : 1;
}
