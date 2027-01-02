#include "qt/macos/frame_pacer.hpp"

#import <AppKit/AppKit.h>
#include <CoreVideo/CoreVideo.h>

#include <QCoreApplication>
#include <QEvent>
#include <QSurfaceFormat>
#include <QTimerEvent>

#include <atomic>
#include <memory>
#include <utility>

namespace wam::macos {
namespace {

// Requests closer together than this belong to a movement. Qt's animations ask
// every 16 ms.
constexpr qint64 kMovementMilliseconds = 20;
// Refreshes without a request before the link stops: a 60 Hz animation on a
// 120 Hz display asks at every other one.
constexpr int kIdleRefreshes = 4;
// A link that has not ticked at two of these checks in a row never will.
constexpr int kSilenceMilliseconds = 100;

// Core Video calls back on a thread of its own.
class DisplayLink {
 public:
  explicit DisplayLink(FramePacer* pacer) : pacer_(pacer) {}
  ~DisplayLink() { discard(); }
  DisplayLink(const DisplayLink&) = delete;
  DisplayLink& operator=(const DisplayLink&) = delete;

  bool run(QWindow* window) {
    if (window == nullptr) return link_ != nullptr && CVDisplayLinkStop(link_) == kCVReturnSuccess;
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(window->winId());
    // While AppKit tracks the mouse on a window's edge, a stream of ticks keeps
    // it from seeing the mouse move. Each step is a redraw of its own anyway.
    if (view.inLiveResize) return false;
    const CGDirectDisplayID display =
        [view.window.screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    if (display == 0) return false;
    if (display != display_) {
      // A link made for one display ticks even while that display sleeps; one
      // made for all active displays does not, and its windows would wait.
      discard();
      if (CVDisplayLinkCreateWithCGDisplay(display, &link_) != kCVReturnSuccess) {
        link_ = nullptr;
        return false;
      }
      CVDisplayLinkSetOutputCallback(link_, &DisplayLink::tick, this);
      display_ = display;
    }
    return CVDisplayLinkIsRunning(link_) || CVDisplayLinkStart(link_) == kCVReturnSuccess;
  }

 private:
  static CVReturn tick(CVDisplayLinkRef, const CVTimeStamp*, const CVTimeStamp*, CVOptionFlags,
                       CVOptionFlags*, void* context) {
    auto* self = static_cast<DisplayLink*>(context);
    // One at a time, however long the GUI thread takes.
    if (!self->posted_.exchange(true))
      QMetaObject::invokeMethod(self->pacer_, [self] {
        self->posted_ = false;
        self->pacer_->refreshed();
      }, Qt::QueuedConnection);
    return kCVReturnSuccess;
  }

  // Stopping waits for a callback that is running.
  void discard() {
    if (link_ != nullptr) {
      CVDisplayLinkStop(link_);
      CVDisplayLinkRelease(link_);
    }
    link_ = nullptr;
    display_ = 0;
  }

  FramePacer* const pacer_;
  CVDisplayLinkRef link_ = nullptr;
  CGDirectDisplayID display_ = 0;
  std::atomic<bool> posted_{false};
};

}  // namespace

FramePacer::FramePacer() {
  auto link = std::make_shared<DisplayLink>(this);
  link_ = [link](QWindow* window) { return link->run(window); };
}

FramePacer::~FramePacer() {
  if (running_) link_(nullptr);
}

void FramePacer::adopt(QSurfaceFormat& format) {
  format.setSwapInterval(0);
  // Qt's timer waits 5 ms otherwise, which is most of a 120 Hz refresh.
  qputenv("QT_QPA_UPDATE_IDLE_TIME", "0");
}

bool FramePacer::eventFilter(QObject* watched, QEvent* event) {
  if (event->type() != QEvent::UpdateRequest || delivering_ || !watched->isWindowType())
    return false;
  auto* window = static_cast<QWindow*>(watched);
  if (!running_) {
    const bool alone = !last_redraw_.isValid() || last_redraw_.elapsed() >= kMovementMilliseconds;
    last_redraw_.start();
    if (alone || !trusted_) return false;
  }
  if (!link_(window)) return false;
  if (!running_) {
    running_ = true;
    idle_refreshes_ = 0;
    silent_checks_ = 0;
    watchdog_.start(kSilenceMilliseconds, this);
  }
  if (!waiting_.contains(window)) waiting_.append(window);
  return true;
}

void FramePacer::timerEvent(QTimerEvent* event) {
  if (event->timerId() != watchdog_.timerId()) return QObject::timerEvent(event);
  if (++silent_checks_ < 2) return;
  // A window that waited for it would look frozen. From here on nothing is held.
  trusted_ = false;
  stop();
  deliver();
}

void FramePacer::refreshed() {
  if (!running_) return;  // Posted before the link stopped.
  silent_checks_ = 0;
  if (waiting_.isEmpty()) {
    if (++idle_refreshes_ >= kIdleRefreshes) stop();
    return;
  }
  idle_refreshes_ = 0;
  deliver();
}

void FramePacer::stop() {
  link_(nullptr);
  watchdog_.stop();
  running_ = false;
}

void FramePacer::deliver() {
  last_redraw_.start();
  delivering_ = true;
  // A redraw can close another window of the list.
  for (const QPointer<QWindow>& window : std::exchange(waiting_, {})) {
    if (!window) continue;
    QEvent request(QEvent::UpdateRequest);
    QCoreApplication::sendEvent(window, &request);
  }
  delivering_ = false;
}

}  // namespace wam::macos
