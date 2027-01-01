#pragma once

#include <QBasicTimer>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QWindow>

#include <functional>

class QSurfaceFormat;

namespace wam::macos {

// Redraws in step with the display, and no wake-ups without a redraw.
//
// Qt (6.11) starts a display link at its first redraw and stops it only when no
// window can be seen, which is 120 wake-ups a second in a window where nothing
// moves. With a swap interval of 0 Qt asks for redraws through a timer instead.
// This application-wide event filter lets a lone request through at once and
// holds one that follows another closely until the display's next refresh, with
// a link of its own that runs only while such requests keep coming.
//
// Ceiling: one link, on the display of the window that started it, so windows
// animating on two displays at once share one display's pace.
class FramePacer final : public QObject {
 public:
  // Keeps the link running on that window's display, or stops it (null). False
  // when this window must not wait for it, which is asked for every request.
  using Link = std::function<bool(QWindow*)>;

  FramePacer();
  explicit FramePacer(Link link) : link_(std::move(link)) {}
  ~FramePacer() override;

  // Before QGuiApplication exists: hands the pacing of every window over.
  static void adopt(QSurfaceFormat& format);

  // The display has refreshed. GUI thread.
  void refreshed();

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  void timerEvent(QTimerEvent* event) override;

 private:
  void stop();
  void deliver();

  Link link_;
  QList<QPointer<QWindow>> waiting_;
  QElapsedTimer last_redraw_;
  QBasicTimer watchdog_;
  int idle_refreshes_ = 0;
  int silent_checks_ = 0;
  bool trusted_ = true;
  bool running_ = false;
  bool delivering_ = false;
};

}  // namespace wam::macos
