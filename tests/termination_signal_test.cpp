#include <QCoreApplication>
#include <QTimer>
#include <sys/wait.h>

#include "support/expect.hpp"
#include "termination_signal.hpp"

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  wam::qt::TerminationSignal termination;

  // Cancellation can deliver SIGTERM between the worker's fork and exec.
  const pid_t child = fork();
  require(child >= 0, "fork the background child");
  if (child == 0) {
    raise(SIGTERM);
    _exit(0);
  }
  int status = 0;
  pid_t waited;
  do {
    waited = waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  require(waited == child, "reap the background child");

  bool signalledParent = false;
  QTimer::singleShot(100, &app, [&] {
    signalledParent = true;
    raise(SIGTERM);
  });
  app.exec();
  expect(signalledParent, "only SIGTERM delivered to the app requests Qt quit");
  return failures == 0 ? 0 : 1;
}
