#pragma once

#include <QFuture>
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
    pool->setMaxThreadCount(4);
    return pool;
  }();
  return *pool;
}

// One pending read per consumer. A replacement can start while an old read is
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
    using Result = std::invoke_result_t<Work>;
    const auto generation = ++generation_;
    auto promise = std::make_shared<QPromise<Result>>();
    promise->future().then(receiver, [this, generation, done = std::move(done)](QFuture<Result> result) mutable {
      if (generation == generation_ && !result.isCanceled())
        done(result.takeResult());
    });
    std::lock_guard lock(slot_->mutex);
    slot_->work = [promise, work = std::move(work)]() mutable {
      promise->start();
      promise->addResult(work());
      promise->finish();
    };
    if (slot_->queued)
      return;
    slot_->queued = true;
    fileWorkPool().start([slot = slot_] {
      std::function<void()> work;
      {
        std::lock_guard lock(slot->mutex);
        slot->queued = false;
        work = std::exchange(slot->work, {});
      }
      if (work)
        work();
    });
  }

private:
  struct Slot {
    std::mutex mutex;
    std::function<void()> work;
    bool queued = false;
  };
  std::shared_ptr<Slot> slot_ = std::make_shared<Slot>();
  quint64 generation_ = 0;
};

} // namespace wam::qt
