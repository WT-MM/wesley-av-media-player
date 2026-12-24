// Implicit invariants of the playback router state machine and the small
// pure predicates of the playback contract, catalogued in docs/invariants.md
// (ids M1..M6). The router sweep is a seeded random walk against an
// environment that answers each action truthfully, late, or not at all --
// TESTED, not proved: the router's counters make its state space unbounded.

#include "media/native_playback_contract.hpp"
#include "media/playback_router.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <optional>
#include <set>

#include "support/expect.hpp"

#define CHECK(...) EXPECT((__VA_ARGS__))

namespace {

namespace router = wam::media::playback_router;
namespace native = wam::media::native_playback;
using router::ActionKind;
using router::State;
using router::Status;

struct Random {
  std::uint64_t state;
  std::uint64_t next() noexcept {
    std::uint64_t z = (state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30U)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31U);
  }
  std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }
};

constexpr std::array<State, 12> kStates{
    State::Idle,           State::NativePreparing,  State::NativeStarting,
    State::NativeActive,   State::NativeSeeking,    State::NativeEnded,
    State::NativeStopping, State::NativeStopFailed, State::FallbackCreating,
    State::FallbackOpening, State::FallbackActive,  State::FallbackStopping};

// The router no longer exports a fallback-range predicate (production reads
// only ownsNativeTransport); state it here so the partition stays checked.
constexpr bool ownsFallbackTransport(State state) noexcept {
  return state >= State::FallbackCreating && state <= State::FallbackStopping;
}

// M1: the state predicates partition the enum. EXHAUSTIVE (12 states).
void testStatePartition() {
  for (const auto state : kStates) {
    const int owners = (state == State::Idle ? 1 : 0) +
                       (router::ownsNativeTransport(state) ? 1 : 0) +
                       (ownsFallbackTransport(state) ? 1 : 0);
    CHECK(owners == 1);
    if (router::isBoundedNativePhase(state) ||
        router::nativeGenerationLive(state)) {
      CHECK(router::ownsNativeTransport(state));
    }
    if (router::fallbackPlaying(state)) {
      CHECK(ownsFallbackTransport(state));
    }
    // A live generation is never in a watchdog-bounded phase except Starting.
    if (router::nativeGenerationLive(state) && state != State::NativeStarting) {
      CHECK(!router::isBoundedNativePhase(state));
    }
  }
}

// M2: reservation predicates. EXHAUSTIVE over the boundary set; they never
// admit a value that would wrap or collide with the terminal stop value.
void testReservationBoundaries() {
  const std::uint64_t edge[] = {0,
                                1,
                                2,
                                native::kMaximumLiveValue - 1,
                                native::kMaximumLiveValue,
                                native::kTerminalStopValue - 1,
                                native::kTerminalStopValue,
                                UINT64_MAX - 1,
                                UINT64_MAX};
  for (const auto current : edge) {
    const native::GenerationHighWater highWater{current};
    if (native::canReserveLiveGenerationAfter(highWater)) {
      CHECK(current < UINT64_MAX);
      CHECK(native::freshLiveGeneration(native::Generation{current + 1}, highWater));
    }
    if (native::canReserveStopInvalidationAfter(highWater)) {
      CHECK(current < UINT64_MAX);
      CHECK(native::freshStopInvalidation(native::Generation{current + 1}, highWater));
    }
    for (const auto candidate : edge) {
      const native::Generation generation{candidate};
      if (native::freshLiveGeneration(generation, highWater)) {
        CHECK(candidate > current && candidate <= native::kMaximumLiveValue &&
              candidate != 0);
      }
      if (native::freshStopInvalidation(generation, highWater)) {
        CHECK(candidate > current && candidate != 0);
      }
    }
  }
  CHECK(native::kMaximumLiveValue < native::kTerminalStopValue);
}

// The environment: remembers the action it owes an answer to.
struct Harness {
  router::PlaybackRouter machine;
  std::uint64_t tick{0};
  std::optional<router::Action> owed;
  std::optional<router::Action> stale;  // the action before `owed`
  std::map<std::uint64_t, std::uint64_t> lastSerial;  // per attempt
  std::uint64_t attemptHighWater{0};
  std::uint64_t generationHighWater{0};
  std::set<int> statesSeen;
  std::uint64_t invalid{0};

  router::Tick now() { return {++tick}; }

  static native::Stamp stampOf(const router::Action& action) {
    switch (action.kind) {
    case ActionKind::NativePrepare: return action.prepare.stamp;
    case ActionKind::NativeStart: return action.start.stamp;
    case ActionKind::NativeSetRunState: return action.runState.stamp;
    case ActionKind::NativePreviewFrame: return action.previewFrame.stamp;
    case ActionKind::NativeCommitSeek: return action.commitSeek.stamp;
    case ActionKind::NativeStop: return action.stop.stamp;
    case ActionKind::CreateFallback:
    case ActionKind::OpenFallback:
    case ActionKind::SetFallbackRunState:
    case ActionKind::StopFallback: return action.fallback.stamp;
    case ActionKind::None: break;
    }
    return {};
  }

  void observe(const router::Transition& transition) {
    if (transition.status == Status::Invalid) ++invalid;
    if (transition.action && transition.action->kind != ActionKind::None) {
      // M3: one strictly increasing command-serial domain per attempt.
      const auto stamp = stampOf(*transition.action);
      CHECK(stamp.attempt.value != 0 && stamp.serial.value != 0);
      auto& last = lastSerial[stamp.attempt.value];
      if (stamp.serial.value <= last) CHECK(stamp.serial.value > last);
      last = stamp.serial.value;
      CHECK(transition.status == Status::Applied);
      stale = owed;
      owed = transition.action;
      if (owed->kind == ActionKind::NativeStop ||
          owed->kind == ActionKind::StopFallback) {
        stopInFlight = owed;
      }
    }
    const auto snapshot = machine.snapshot();
    statesSeen.insert(static_cast<int>(snapshot.state));
    // M4: lineage high-waters never move backwards and bound what is live.
    CHECK(snapshot.attemptHighWater.value >= attemptHighWater);
    CHECK(snapshot.generationHighWater.value >= generationHighWater);
    CHECK(snapshot.attempt.value <= snapshot.attemptHighWater.value);
    if (snapshot.generationHighWater.value != native::kTerminalStopValue) {
      CHECK(snapshot.generation.value <= snapshot.generationHighWater.value);
    }
    attemptHighWater = snapshot.attemptHighWater.value;
    generationHighWater = snapshot.generationHighWater.value;
    if (snapshot.state == State::Idle) {
      CHECK(!snapshot.hasPendingOpen);
    }
    if (!snapshot.hasPendingOpen) {
      CHECK(snapshot.pendingSourceKey == native::SourceKey{});
    }
  }

  // Answers `action` the way a healthy backend would.
  void answer(const router::Action& action, bool succeed) {
    switch (action.kind) {
    case ActionKind::NativePrepare:
      if (succeed) {
        observe(machine.onNativePrepared({action.prepare.stamp,
                                          action.prepare.sourceKey,
                                          {120.0, true, true},
                                          action.prepare.reservedGeneration},
                                         now()));
      } else {
        observe(machine.onNativeUnsupported(
            {action.prepare.stamp, action.prepare.sourceKey}, now()));
      }
      break;
    case ActionKind::NativeStart:
      if (succeed) {
        observe(machine.onNativeStarted(
            {action.start.stamp, action.start.preparedGeneration, 0}, now()));
      } else {
        observe(machine.onNativeFailed(
            {action.start.stamp, native::FailureReason::Startup}, now()));
      }
      break;
    case ActionKind::NativeSetRunState:
      if (succeed) {
        observe(machine.onNativeEnded(
            {action.runState.stamp, action.runState.generation, 120.0}, now()));
      } else {
        observe(machine.onNativeFailed(
            {action.runState.stamp, native::FailureReason::Decode}, now()));
      }
      break;
    case ActionKind::NativeCommitSeek:
    case ActionKind::NativePreviewFrame:
      observe(machine.onNativeFailed(
          {stampOf(action), native::FailureReason::CommitSeek}, now()));
      break;
    case ActionKind::NativeStop:
      if (succeed) {
        observe(machine.onNativeStopped(
            {action.stop.stamp, action.stop.invalidationGeneration}, now()));
      } else {
        observe(machine.onNativeFailed(
            {action.stop.stamp, native::FailureReason::Stop}, now()));
      }
      break;
    case ActionKind::CreateFallback:
      if (succeed) {
        observe(machine.onFallbackCreated({action.fallback.stamp}, now()));
      } else {
        observe(machine.onFallbackFailed({action.fallback.stamp}, now()));
      }
      break;
    case ActionKind::OpenFallback:
      if (succeed) {
        observe(machine.onFallbackOpened(
            {action.fallback.stamp, action.fallback.sourceKey}, now()));
      } else {
        observe(machine.onFallbackFailed({action.fallback.stamp}, now()));
      }
      break;
    case ActionKind::StopFallback:
      observe(machine.onFallbackStopped({action.fallback.stamp}, now()));
      break;
    case ActionKind::SetFallbackRunState:
    case ActionKind::None:
      break;
    }
  }

  // M5: every state has an exit. A cooperative environment (stop, then answer
  // every action truthfully; a failed native stop is abandoned by the owner)
  // reaches Idle in a bounded number of steps from wherever the walk stands.
  [[nodiscard]] bool drainsToIdle() {
    for (int step = 0; step < 16; ++step) {
      const auto state = machine.snapshot().state;
      if (state == State::Idle) return true;
      owed.reset();
      if (state == State::NativeStopFailed) {
        observe(machine.abandonNativeAfterSynchronousRetirement(now()));
      } else {
        observe(machine.stop(now()));
      }
      // A stop issued while one is already in flight yields no new action;
      // the outstanding stop still has to be answered.
      if (!owed && stopInFlight) owed = stopInFlight;
      if (owed) {
        const auto pending = *owed;
        owed.reset();
        answer(pending, true);
      }
    }
    return machine.snapshot().state == State::Idle;
  }
  std::optional<router::Action> stopInFlight;
};

void walk(std::uint64_t seed) {
  Harness harness;
  Random random{seed};
  for (int step = 0; step < 400; ++step) {
    auto& machine = harness.machine;
    switch (random.below(18)) {
    case 0:
    case 1:
      harness.observe(machine.open({{1 + random.below(3)},
                                    random.below(3) == 0
                                        ? router::Route::FallbackOnly
                                        : router::Route::NativeEligibleLocal,
                                    0.0, random.below(2) != 0},
                                   harness.now()));
      break;
    case 2:
      harness.observe(machine.stop(harness.now()));
      break;
    case 3:
      harness.observe(machine.setPaused(random.below(2) != 0, harness.now()));
      break;
    case 4:
      harness.observe(machine.setRate(random.below(4) == 0 ? 9.0 : 1.5, harness.now()));
      break;
    case 5:
      harness.observe(machine.setPreservePitch(random.below(2) != 0, harness.now()));
      break;
    case 6:
      harness.observe(machine.commitSeek(
          {{1 + random.below(2)}, {1 + random.below(50)}, {5, 1}, 0},
          harness.now()));
      break;
    case 7:
      harness.observe(machine.previewFrame(
          {{1 + random.below(2)}, {1 + random.below(50)}, 5.0}, harness.now()));
      break;
    case 8:
      harness.observe(machine.expirePhase(harness.now()));
      break;
    case 9:
      harness.observe(machine.advance(harness.now()));
      break;
    case 10:
      // A stale answer (to the action before the owed one) must never move
      // the machine into a state that has no exit; the drain below checks.
      if (harness.stale) harness.answer(*harness.stale, random.below(2) != 0);
      break;
    case 11:
      if (machine.snapshot().state == State::NativeStopFailed) {
        harness.observe(
            machine.abandonNativeAfterSynchronousRetirement(harness.now()));
      }
      break;
    default:
      if (harness.owed) {
        const auto pending = *harness.owed;
        harness.answer(pending, random.below(5) != 0);
      }
      break;
    }
    // A non-monotone tick is refused and changes nothing.
    if (harness.tick > 1 && random.below(40) == 0) {
      const auto before = machine.snapshot();
      CHECK(machine.stop({0}).status == Status::Invalid);
      CHECK(machine.snapshot().state == before.state);
    }
  }
  if (!harness.drainsToIdle()) {
    std::cerr << "seed " << seed << " ended in state "
              << static_cast<int>(harness.machine.snapshot().state) << '\n';
    CHECK(harness.machine.snapshot().state == State::Idle);
  }
  static std::set<int> everSeen;
  everSeen.insert(harness.statesSeen.begin(), harness.statesSeen.end());
  if (seed == 4000) CHECK(everSeen.size() == kStates.size());
}

// M6: exhausted lineage never wraps: the router stops minting instead.
void testLineageExhaustion() {
  router::PlaybackRouter machine({}, {{UINT64_MAX}, {0}});
  const auto transition = machine.open(
      {{1}, router::Route::NativeEligibleLocal, 0.0, true}, {1});
  CHECK(transition.status == Status::Exhausted && !transition.action);
  CHECK(machine.snapshot().state == State::Idle);
  CHECK(machine.snapshot().attemptHighWater.value == UINT64_MAX);
}

}  // namespace

int main() {
  testStatePartition();
  testReservationBoundaries();
  for (std::uint64_t seed = 1; seed <= 4000; ++seed) walk(seed);
  testLineageExhaustion();
  if (failures != 0) {
    std::cerr << failures << " router invariant expectation(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "router invariants: all expectations passed\n";
  return EXIT_SUCCESS;
}
