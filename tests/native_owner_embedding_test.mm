#include "platform/macos/native_playback_owner.hpp"
#include "support/expect.hpp"
#include <algorithm>
#include <vector>

namespace native = wam::media::native_playback;
namespace router = wam::media::playback_router;
using namespace wam::macos;
namespace {
class Host final : public NativePlaybackOwner {
public:
  std::vector<char> events;
  // When set, the host reenters on Started the way a controller handler does
  // when it seeks as the open lands.
  bool seekOnStarted{false};
  native::SetRunState activate();
  native::Start prepareOnly();
  void reenterWithSeek();
  void deliver(NativeMediaSessionObservations observations) {
    consumeObservations(std::move(observations));
  }
private:
  std::optional<Preparation> preparationFor(native::SourceKey) override { return {}; }
  std::optional<router::Transition> beginFallbackCreate(const router::Action&) override { return {}; }
  bool beginFallbackOpen(const router::Action&) override { return false; }
  bool beginFallbackStop(const router::Action&) override { return false; }
  std::optional<router::Transition> applyFallbackRunState(const router::Action&) override { return {}; }
  void pruneSourceRecords() override {}
  void maybeCompleteFallbackStop() override {}
  void sessionCleared() noexcept override {}
  void surfaceNativeError(wam::macos::NativeOwnerError, const char*) override {
    events.push_back('!');
  }
  void ownerError(const char*) override { events.push_back('!'); }
  void ownerNotice(const char*) override {}
  void seekProgress(std::uint64_t) override {}
  void commitFailed(std::uint64_t, std::uint64_t) override {}
  void publishLifecycle(const NativeMediaSessionFact& fact, bool) override {
    events.push_back('L');
    if (seekOnStarted && std::holds_alternative<native::Started>(fact)) reenterWithSeek();
  }
  void publishRunState(const NativeMediaSessionRunStateApplied&) override { events.push_back('R'); }
  void publishAudioClock(const native::AudioClockProof&) override { events.push_back('A'); }
  void publishVideoDraw(const native::VideoDrawProof&, bool) override { events.push_back('V'); }
  void publishPreviewPresented(const native::PreviewPresented&) override { events.push_back('P'); }
  void publishPreviewFailed(const native::PreviewFailed&) override { events.push_back('F'); }
  void publishCommitReady(const native::CommitReady&) override { events.push_back('C'); }
};

}  // namespace
namespace wam::macos {
// Drives the owner's router through Prepared and Started without a session.
struct NativePlaybackOwnerRouterTestAccess {
  static native::SetRunState activate(NativePlaybackOwner& owner) {
    auto& router = owner.router_;
    const auto prepare = router.open({{1}, router::Route::NativeEligibleLocal, 0, false}, owner.nextTick()).action->prepare;
    const auto start = router.onNativePrepared({prepare.stamp, prepare.sourceKey,
        {30, true, true}, prepare.reservedGeneration}, owner.nextTick()).action->start;
    return router.onNativeStarted({start.stamp, start.preparedGeneration, 0}, owner.nextTick()).action->runState;
  }
  static native::Start prepare(NativePlaybackOwner& owner) {
    auto& router = owner.router_;
    const auto prepare = router.open({{1}, router::Route::NativeEligibleLocal, 0, false}, owner.nextTick()).action->prepare;
    return router.onNativePrepared({prepare.stamp, prepare.sourceKey,
        {30, true, true}, prepare.reservedGeneration}, owner.nextTick()).action->start;
  }
  // The router half of a seek issued from a Started handler.
  static bool seek(NativePlaybackOwner& owner) {
    auto transition = owner.router_.commitSeek(
        {{1}, {1}, wam::media::MediaTime{5, 2}, 0}, owner.nextTick());
    return transition.action &&
           transition.action->kind == router::ActionKind::NativeCommitSeek;
  }
};
}  // namespace wam::macos
namespace {
native::SetRunState Host::activate() {
  return wam::macos::NativePlaybackOwnerRouterTestAccess::activate(*this);
}
native::Start Host::prepareOnly() {
  return wam::macos::NativePlaybackOwnerRouterTestAccess::prepare(*this);
}
void Host::reenterWithSeek() {
  if (!wam::macos::NativePlaybackOwnerRouterTestAccess::seek(*this)) events.push_back('x');
}

// Started is published to the host before the start's run state is sent. A
// host that seeks from that handler has already superseded the start: its
// run state is for the old generation while the commit is pending, which the
// session refuses as a protocol violation. It must not be sent. With no
// session attached, sending any run state surfaces an error ('!'), which is
// what makes "was it sent" observable here.
void testStartRunStateSupersededByReentrantSeek() {
  for (const bool reenter : {false, true}) {
    Host host;
    host.seekOnStarted = reenter;
    const native::Start start = host.prepareOnly();
    NativeMediaSessionObservations observations;
    observations.lifecycle = native::Started{start.stamp, start.preparedGeneration, 0};
    host.deliver(observations);
    const bool sent = std::find(host.events.begin(), host.events.end(), '!') !=
                      host.events.end();
    expect(!host.events.empty() && host.events.front() == 'L' && sent != reenter,
           reenter ? "a start superseded by a seek from its Started handler "
                     "sends no stale run state"
                   : "an unsuperseded start sends its run state");
  }
}
}
int main() {
  testStartRunStateSupersededByReentrantSeek();
  Host host;
  const auto command = host.activate();
  NativeMediaSessionObservations observations;
  observations.audioClock = native::AudioClockProof{command.stamp, command.generation, {1}, 0, true, 1};
  observations.videoDraw = native::VideoDrawProof{command.stamp, command.generation, 1, 0, 1.0/30};
  host.deliver(observations);
  expect(host.events == std::vector<char>({'A', 'V'}), "current facts are delivered in audio/video order");
  host.events.clear();
  observations.audioClock->stamp.serial.value--;
  host.deliver(observations);
  expect(host.events.empty(), "stale audio serial and duplicate draw cannot be republished");
  observations.audioClock.reset();
  observations.videoDraw->drawSequence = 2;
  observations.videoDraw->generation.value++;
  host.deliver(observations);
  expect(host.events.empty(), "foreign-generation draw cannot reach the host");
  observations.videoDraw->generation = command.generation;
  observations.lifecycle = native::Ended{command.stamp, command.generation, 30};
  host.deliver(observations);
  expect(host.events == std::vector<char>({'L'}), "terminal lifecycle invalidates coalesced generic draws before delivery");
  return failures == 0 ? 0 : 1;
}
