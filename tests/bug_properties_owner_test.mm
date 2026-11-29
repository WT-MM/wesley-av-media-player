// Property tests for fixed NativePlaybackOwner bugs. Ledger:
// docs/bug-properties.md.
//
// The owner is driven through tests/support/owner_rig.hpp: its router is
// advanced directly, a fake-graph session from tests/support/session_rig.hpp
// is planted where Prepare would have created one, the test delivers the
// session facts, and the test is the wall clock (it fires the armed watchdog
// epoch). Retirement is the real NativeRetirement, completed by pumping the
// main queue. ObjC++.

#include "support/session_rig.hpp"
#include "support/owner_rig.hpp"
#include "support/property.hpp"

#include "platform/macos/native_retirement.hpp"

#include <cstring>

int bugPropertiesOwnerWamkitMain();

namespace {

using wam::test::Random;
using wam::test::forAll;
namespace router = wam::media::playback_router;

const char* stateName(router::State state) {
  switch (state) {
    case router::State::NativeStopping: return "NativeStopping";
    case router::State::NativePreparing: return "NativePreparing";
    case router::State::NativeStarting: return "NativeStarting";
    case router::State::NativeSeeking: return "NativeSeeking";
    case router::State::NativeActive: return "NativeActive";
    case router::State::Idle: return "Idle";
    default: return "other";
  }
}

// The native phases whose exit waits on a session fact, restated rather than
// read from router::isBoundedNativePhase (which is what B379 left short).
bool factDependent(router::State state) {
  return state == router::State::NativePreparing ||
         state == router::State::NativeStarting ||
         state == router::State::NativeSeeking ||
         state == router::State::NativeStopping;
}

// OW-01 (B379, 1f8853a): NativeStopping had no watchdog. Its Stopped proof
// needs the video output to observe a render pass, so a window that stopped
// compositing parked a stop or a replacement open forever on the old frame.
// Rule: for any interleaving of stop / replacement open, exact and stale
// Stopped proofs, stale watchdog expiries and the armed one, (a) every
// fact-dependent native phase that is not already retiring has an armed
// wall-clock bound, (b) a stale expiry changes nothing, (c) firing the armed
// bound in NativeStopping force-retires, and (d) once the clock has run out
// the route has left NativeStopping, the session is gone and its retirement
// slot is returned (no charge outlives the stop).
void stoppingPhaseIsBoundedAndForceRetires() {
  forAll("OW-01 NativeStopping is wall-clock bounded and force-retires",
         0xB9000, 120, [](Random& random, std::ostream& describe) {
    const unsigned baseline = wam::macos::NativeRetirement::charged();
    bool ok = true;
    {
      OwnerHost host;
      static_cast<void>(host.activate());
      auto state = std::make_shared<GraphState>();
      if (!host.plant(std::shared_ptr<NativeMediaSession>(
              sessionFor(&state, nullptr, false)))) {
        describe << "no retirement slot";
        return false;
      }
      const auto check = [&](const char* step) {
        const auto snapshot = host.snapshot();
        if (factDependent(snapshot.state) && !host.retiring() &&
            !host.armedWatchdog()) {
          describe << " !unbounded " << stateName(snapshot.state) << " after "
                   << step;
          ok = false;
        }
      };
      const bool replace = random.chance(1, 2);
      describe << (replace ? "open" : "stop");
      if (replace) {
        host.open(2);
      } else {
        host.stop();
      }
      check("entry");
      const int steps = static_cast<int>(random.range(0, 8));
      for (int i = 0; i < steps && ok; ++i) {
        switch (random.range(0, 5)) {
          case 0: {  // the wall clock runs out
            describe << " fire";
            if (const auto epoch = host.armedWatchdog()) {
              const bool stopping =
                  host.snapshot().state == router::State::NativeStopping;
              host.fireWatchdog(*epoch);
              if (stopping && !host.retiring() &&
                  host.snapshot().state == router::State::NativeStopping) {
                describe << " !expiry did not retire";
                ok = false;
              }
            }
            check("fire");
            break;
          }
          case 1: {  // an expiry from a disarmed or re-armed watchdog
            describe << " stale";
            const auto before = host.snapshot();
            const auto armed = host.armedWatchdog();
            host.fireWatchdog(armed ? *armed + 1 + random.range(0, 3)
                                    : random.range(0, 3));
            if (host.snapshot().state != before.state ||
                host.snapshot().serial != before.serial ||
                host.armedWatchdog() != armed) {
              describe << " !stale expiry acted";
              ok = false;
            }
            break;
          }
          case 2:  // the exact proof
          case 3: {  // a proof for another command
            const bool exact = i % 2 == 0 || random.chance(1, 2);
            describe << (exact ? " stopped" : " stopped'");
            if (const auto& stop = host.pendingStop()) {
              protocol::Stopped stopped{stop->stamp,
                                        stop->invalidationGeneration};
              if (!exact) ++stopped.stamp.serial.value;
              NativeMediaSessionObservations observations;
              observations.lifecycle = stopped;
              host.deliver(std::move(observations));
            }
            check("stopped");
            break;
          }
          case 4:
            describe << " again";
            if (random.chance(1, 2)) {
              host.stop();
            } else {
              host.open(3);
            }
            check("again");
            break;
          default:
            describe << " pump";
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, true);
            check("pump");
            break;
        }
      }
      // The clock runs out: nothing may still be parked behind the stop.
      for (int round = 0; round < 4 && ok; ++round) {
        host.pumpUntil([&] { return !host.retiring(); });
        if (host.snapshot().state != router::State::NativeStopping) break;
        if (const auto epoch = host.armedWatchdog()) host.fireWatchdog(*epoch);
      }
      if (!host.pumpUntil([&] { return !host.retiring(); })) {
        describe << " !retirement never completed";
        ok = false;
      }
      if (host.snapshot().state == router::State::NativeStopping ||
          host.sessionHeld()) {
        describe << " !parked in " << stateName(host.snapshot().state);
        ok = false;
      }
    }
    // The slot is returned when the retirement worker drops its last
    // reference, which may trail the main-queue completion by a moment.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (wam::macos::NativeRetirement::charged() != baseline &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    if (wam::macos::NativeRetirement::charged() != baseline) {
      describe << " !charged " << wam::macos::NativeRetirement::charged()
               << " != " << baseline;
      ok = false;
    }
    return ok;
  });
}

}  // namespace

int main() {
  stoppingPhaseIsBoundedAndForceRetires();
  if (bugPropertiesOwnerWamkitMain() != 0) {
    ++failures;
  }
  if (failures == 0) {
    std::cout << "owner bug properties passed\n";
  }
  return failures == 0 ? 0 : 1;
}
