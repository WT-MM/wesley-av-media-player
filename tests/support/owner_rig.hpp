#pragma once

// The NativePlaybackOwner rig: OwnerHost, a do-nothing embedding host that
// records what the owner publishes, and NativePlaybackOwnerRouterTestAccess,
// the owner's one test friend (WAM_NATIVE_TEST_SEAMS). Lifted from
// native_owner_embedding_test.mm; shared with bug_properties_owner_test.mm.
//
// The owner reaches no wall clock of its own in a test: its phase watchdog is
// a dispatch_after carrying an epoch, and nothing drains the main queue unless
// the test does. The test is the clock -- armedWatchdog() reads the armed
// epoch and fireWatchdog() delivers that (or any stale) expiry.

#include "platform/macos/native_playback_owner.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <chrono>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace wam::macos {
// Drives the owner's router without a session, and installs a session the
// test built in place of one the owner would have created at Prepare.
struct NativePlaybackOwnerRouterTestAccess {
  static media::native_playback::SetRunState activate(
      NativePlaybackOwner& owner) {
    namespace native = media::native_playback;
    namespace router = media::playback_router;
    auto& route = owner.router_;
    const auto prepare =
        route.open({{1}, router::Route::NativeEligibleLocal, 0, false},
                   owner.nextTick())
            .action->prepare;
    const auto start =
        route.onNativePrepared({prepare.stamp, prepare.sourceKey,
                                {30, true, true}, prepare.reservedGeneration},
                               owner.nextTick())
            .action->start;
    return route
        .onNativeStarted({start.stamp, start.preparedGeneration, 0},
                         owner.nextTick())
        .action->runState;
  }
  // The router through Prepared only, for a test that delivers Started itself.
  static media::native_playback::Start prepare(NativePlaybackOwner& owner) {
    namespace router = media::playback_router;
    auto& route = owner.router_;
    const auto prepare =
        route.open({{1}, router::Route::NativeEligibleLocal, 0, false},
                   owner.nextTick())
            .action->prepare;
    return route
        .onNativePrepared({prepare.stamp, prepare.sourceKey,
                           {30, true, true}, prepare.reservedGeneration},
                          owner.nextTick())
        .action->start;
  }
  // The router half of a seek issued from a Started handler.
  static bool seek(NativePlaybackOwner& owner) {
    namespace router = media::playback_router;
    auto transition = owner.router_.commitSeek(
        {{1}, {1}, media::MediaTime{5, 2}, 0}, owner.nextTick());
    return transition.action &&
           transition.action->kind == router::ActionKind::NativeCommitSeek;
  }
  // What beginNativePrepare does on success, minus the factory: reserve the
  // retirement slot, then own the session. No observation edge is bound, so
  // the session's own facts never reach the owner; the test delivers facts.
  [[nodiscard]] static bool plantSession(
      NativePlaybackOwner& owner, std::shared_ptr<NativeMediaSession> session) {
    owner.retirement_ = NativeRetirement::reserve();
    if (!owner.retirement_) return false;
    owner.nativeSession_ = std::move(session);
    return true;
  }
};
}  // namespace wam::macos

namespace {

class OwnerHost final : public wam::macos::NativePlaybackOwner {
 public:
  using Owner = wam::macos::NativePlaybackOwner;
  std::vector<char> events;
  // When set, an open creates a real session on this presentation.
  std::optional<wam::macos::NativeMediaSessionPresentationFactory> presentation;
  std::optional<wam::macos::NativeOwnerError> lastError;
  unsigned fallbacks{0};
  // When set, the host reenters on Started the way a controller handler does
  // when it seeks as the open lands.
  bool seekOnStarted{false};
  wam::media::native_playback::SetRunState activate() {
    return wam::macos::NativePlaybackOwnerRouterTestAccess::activate(*this);
  }
  wam::media::native_playback::Start prepareOnly() {
    return wam::macos::NativePlaybackOwnerRouterTestAccess::prepare(*this);
  }
  void reenterWithSeek() {
    if (!wam::macos::NativePlaybackOwnerRouterTestAccess::seek(*this)) {
      events.push_back('x');
    }
  }
  void deliver(wam::macos::NativeMediaSessionObservations observations) {
    consumeObservations(std::move(observations));
  }

  // ---- seams for the property tests ----
  [[nodiscard]] bool plant(
      std::shared_ptr<wam::macos::NativeMediaSession> session) {
    return wam::macos::NativePlaybackOwnerRouterTestAccess::plantSession(
        *this, std::move(session));
  }
  void stop() { execute(routeStop()); }
  void open(std::uint64_t source) {
    execute(routeOpen({{source},
                       wam::media::playback_router::Route::NativeEligibleLocal,
                       0, false}));
  }
  [[nodiscard]] wam::media::playback_router::Snapshot snapshot() const {
    return routeSnapshot();
  }
  [[nodiscard]] std::optional<std::uint64_t> armedWatchdog() const {
    return nativePhaseWatchdog_;
  }
  void fireWatchdog(std::uint64_t epoch) { expireNativePhaseWatchdog(epoch); }
  [[nodiscard]] const std::optional<wam::media::native_playback::Stop>&
  pendingStop() const {
    return nativeStop_;
  }
  [[nodiscard]] bool retiring() const { return retirementPending(); }
  [[nodiscard]] bool sessionHeld() const { return hasNativeSession(); }
  // Runs the main queue (retirement completions land there) until `done`
  // holds or a second passes.
  template <typename Predicate>
  bool pumpUntil(Predicate done) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, true);
    }
    return true;
  }

 private:
  std::optional<Preparation> preparationFor(
      wam::media::native_playback::SourceKey) override {
    if (!presentation) return {};
    return Preparation{"/nonexistent.mp4",
                       *wam::macos::NativeMediaSession::preflightInitialPosition({0, 1}),
                       *presentation};
  }
  std::optional<wam::media::playback_router::Transition> beginFallbackCreate(
      const wam::media::playback_router::Action&) override {
    ++fallbacks;
    return {};
  }
  bool beginFallbackOpen(const wam::media::playback_router::Action&) override {
    return false;
  }
  bool beginFallbackStop(const wam::media::playback_router::Action&) override {
    return false;
  }
  std::optional<wam::media::playback_router::Transition> applyFallbackRunState(
      const wam::media::playback_router::Action&) override {
    return {};
  }
  void pruneSourceRecords() override {}
  void maybeCompleteFallbackStop() override {}
  void sessionCleared() noexcept override {}
  void surfaceNativeError(wam::macos::NativeOwnerError error, const char*) override {
    lastError = error;
    events.push_back('!');
  }
  void ownerError(const char*) override { events.push_back('!'); }
  void ownerNotice(const char*) override {}
  void seekProgress(std::uint64_t) override {}
  void commitFailed(std::uint64_t, std::uint64_t) override {}
  void publishLifecycle(const wam::macos::NativeMediaSessionFact& fact,
                        bool) override {
    events.push_back('L');
    if (seekOnStarted &&
        std::holds_alternative<wam::media::native_playback::Started>(fact)) {
      reenterWithSeek();
    }
  }
  void publishRunState(
      const wam::macos::NativeMediaSessionRunStateApplied&) override {
    events.push_back('R');
  }
  void publishAudioClock(
      const wam::media::native_playback::AudioClockProof&) override {
    events.push_back('A');
  }
  void publishVideoDraw(const wam::media::native_playback::VideoDrawProof&,
                        bool) override {
    events.push_back('V');
  }
  void publishPreviewPresented(
      const wam::media::native_playback::PreviewPresented&) override {
    events.push_back('P');
  }
  void publishPreviewFailed(
      const wam::media::native_playback::PreviewFailed&) override {
    events.push_back('F');
  }
  void publishCommitReady(
      const wam::media::native_playback::CommitReady&) override {
    events.push_back('C');
  }
};

}  // namespace
