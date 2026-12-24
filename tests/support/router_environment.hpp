#pragma once

#include "media/playback_router.hpp"

#include <cstdint>
#include <deque>
#include <optional>

// A backend that answers the playback router's commands, for generated
// sequences: by default faithfully (Prepared for Prepare, Started for Start,
// Stopped for Stop, the fallback's Created/Opened/Stopped), or with the
// misfortune the caller picks for one command.
namespace wam::test {

namespace router = wam::media::playback_router;
namespace native = wam::media::native_playback;

enum class Misfortune : std::uint8_t {
  None,
  Unsupported,  // Prepare answered with UnsupportedSource
  Failed,       // the command answered with Failed
  Silent,       // no answer; the host expires the phase
  FallbackFailed,
};

class RouterEnvironment {
 public:
  explicit RouterEnvironment(router::PlaybackRouter& target) : router_(target) {}

  [[nodiscard]] router::Tick tick() noexcept { return {++now_}; }

  // Records what the router asked for.
  void take(const router::Transition& transition) {
    if (transition.action) {
      pending_.push_back(*transition.action);
    }
  }

  [[nodiscard]] bool idle() const noexcept { return pending_.empty(); }
  [[nodiscard]] std::uint64_t commands() const noexcept { return commands_; }

  // Answers the oldest outstanding command.
  void answer(Misfortune misfortune = Misfortune::None) {
    const router::Action action = pending_.front();
    pending_.pop_front();
    ++commands_;
    using Kind = router::ActionKind;
    const native::Failed failed{stampOf(action),
                                static_cast<native::FailureReason>(1)};
    switch (action.kind) {
      case Kind::NativePrepare:
        if (misfortune == Misfortune::Unsupported) {
          take(router_.onNativeUnsupported(
              {action.prepare.stamp, action.prepare.sourceKey}, tick()));
        } else if (misfortune == Misfortune::Failed) {
          take(router_.onNativeFailed(failed, tick()));
        } else if (misfortune == Misfortune::Silent) {
          take(router_.expirePhase(tick()));
        } else {
          take(router_.onNativePrepared(
              {action.prepare.stamp, action.prepare.sourceKey,
               {120.0, true, true}, action.prepare.reservedGeneration},
              tick()));
        }
        break;
      case Kind::NativeStart:
        if (misfortune == Misfortune::Failed) {
          take(router_.onNativeFailed(failed, tick()));
        } else if (misfortune == Misfortune::Silent) {
          take(router_.expirePhase(tick()));
        } else {
          take(router_.onNativeStarted(
              {action.start.stamp, action.start.preparedGeneration, 0},
              tick()));
        }
        break;
      case Kind::NativeStop:
        take(router_.onNativeStopped(
            {action.stop.stamp, action.stop.invalidationGeneration}, tick()));
        break;
      case Kind::CreateFallback:
        if (misfortune == Misfortune::FallbackFailed) {
          take(router_.onFallbackFailed({action.fallback.stamp}, tick()));
        } else {
          take(router_.onFallbackCreated({action.fallback.stamp}, tick()));
        }
        break;
      case Kind::OpenFallback:
        take(router_.onFallbackOpened(
            {action.fallback.stamp, action.fallback.sourceKey}, tick()));
        break;
      case Kind::StopFallback:
        take(router_.onFallbackStopped({action.fallback.stamp}, tick()));
        break;
      default:
        break;  // run-state and preview commands have no reply
    }
  }

  // Answers everything faithfully until the router asks for nothing more.
  // False when it is still asking after `limit` commands.
  [[nodiscard]] bool settle(std::uint64_t limit = 64) {
    for (std::uint64_t step = 0; step < limit && !pending_.empty(); ++step) {
      answer();
    }
    return pending_.empty();
  }

 private:
  [[nodiscard]] static native::Stamp stampOf(const router::Action& action) {
    switch (action.kind) {
      case router::ActionKind::NativePrepare: return action.prepare.stamp;
      case router::ActionKind::NativeStart: return action.start.stamp;
      case router::ActionKind::NativeStop: return action.stop.stamp;
      default: return action.fallback.stamp;
    }
  }

  router::PlaybackRouter& router_;
  std::deque<router::Action> pending_;
  std::uint64_t now_{0};
  std::uint64_t commands_{0};
};

}  // namespace wam::test
