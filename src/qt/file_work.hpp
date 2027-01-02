#pragma once

#include <QFuture>
#include <QObject>
#include <QPromise>
#include <QThreadPool>

#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace wam::qt {

// A stalled mount must neither create unbounded threads nor hold up process exit.
// Qt expires idle workers. The pool itself intentionally outlives the application.
inline QThreadPool &fileWorkPool() {
  static auto *pool = [] {
    auto *pool = new QThreadPool;
    pool->setMaxThreadCount(16);
    return pool;
  }();
  return *pool;
}

// `work` as a task for any thread. Its result reaches `done` on the receiver's
// thread, or nobody if the receiver is gone by then.
template<class Work, class Done>
std::function<void()> fileTask(QObject *receiver, Work work, Done done) {
  using Result = std::invoke_result_t<Work>;
  auto promise = std::make_shared<QPromise<Result>>();
  promise->future().then(receiver, [done = std::move(done)](QFuture<Result> result) mutable {
    if (!result.isCanceled())
      done(result.takeResult());
  });
  return [promise, work = std::move(work)]() mutable {
    promise->start();
    promise->addResult(work());
    promise->finish();
  };
}

// The newest read of one consumer. A replacement can start while an old read is
// blocked, but replaces any work still waiting for a worker. Results are only
// delivered to the live receiver for the most recent request.
class LatestFileRead {
public:
  LatestFileRead() = default;
  LatestFileRead(const LatestFileRead &) = delete;
  LatestFileRead &operator=(const LatestFileRead &) = delete;
  ~LatestFileRead() { cancel(); }

  void cancel() {
    ++generation_;
    std::lock_guard lock(slot_->mutex);
    slot_->work = {};
  }

  template<class Work, class Done>
  void start(QObject *receiver, Work work, Done done) {
    const auto generation = ++generation_;
    auto task = fileTask(receiver, std::move(work),
                         [this, generation, done = std::move(done)](auto result) mutable {
                           if (generation == generation_)
                             done(std::move(result));
                         });
    std::lock_guard lock(slot_->mutex);
    slot_->work = std::move(task);
    if (slot_->workers == kMaximumWorkers)
      return;
    ++slot_->workers;
    fileWorkPool().start([slot = slot_] {
      for (;;) {
        std::function<void()> next;
        {
          std::lock_guard lock(slot->mutex);
          next = std::exchange(slot->work, {});
          if (!next) {
            --slot->workers;
            return;
          }
        }
        next();
      }
    });
  }

private:
  // One stalled read plus its replacement, so a window on a dead mount cannot
  // take every worker from the others.
  static constexpr int kMaximumWorkers = 2;
  struct Slot {
    std::mutex mutex;
    std::function<void()> work;
    int workers = 0;
  };
  std::shared_ptr<Slot> slot_ = std::make_shared<Slot>();
  quint64 generation_ = 0;
};

} // namespace wam::qt
