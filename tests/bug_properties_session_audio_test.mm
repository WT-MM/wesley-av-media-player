// Bug properties over the native audio output, driven through the fake
// AudioUnit backend lifted into tests/support/audio_output_rig.hpp. A second
// translation unit of wam_bug_properties_session_test: the audio rig's
// Fixture would collide with the video consumer rig's in one TU.

#include "support/audio_output_rig.hpp"
#include "support/property.hpp"

#include <ostream>
#include <thread>

namespace {

using wam::test::forAll;
using wam::test::Random;

const char* progressName(NativeAudioOutputProgress progress) {
  switch (progress) {
  case NativeAudioOutputProgress::Done: return "Done";
  case NativeAudioOutputProgress::Quiescing: return "Quiescing";
  case NativeAudioOutputProgress::Invalid: return "Invalid";
  case NativeAudioOutputProgress::Failed: return "Failed";
  default: return "other";
  }
}

// B055 (0e4a901): close() waiting on a draining bridge published Stopping
// over Detaching, so a later stop() could complete to Stopped and start()
// could reopen admission over a detached bridge. Rule: once a close has begun
// detaching while a device-listener wake still pins its bridge, every stop(),
// quiesceForSeek(), start() and close() before the pin releases leaves the
// output Detaching, none of them answers Done, and close completes once the
// pin is gone.
void detachingIsAbsorbingUntilCloseCompletes() {
  forAll("AO-01 Detaching is absorbing until close completes", 0xB5800, 40,
         [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (!fixture.start()) {
             describe << "fixture did not start";
             return false;
           }
           // A device-listener wake pinned inside its bridge: the close
           // detaches the bridges and must wait for it. (A pinned render
           // wake holds close in Stopping instead, before any detach.)
           if (random.chance(1, 2)) {
             describe << "stopped first ";
             if (fixture.output->stop() != NativeAudioOutputProgress::Done) {
               describe << "pre-stop failed";
               return false;
             }
           }
           BlockingHook afterListenerWake;
           NativeAudioOutputTestAccess::setAfterListenerWakeHook(
               *fixture.output, &BlockingHook::run, &afterListenerWake);
           const double rate = random.chance(1, 2) ? 44100.0 : kSampleRate;
           describe << "listener pin rate=" << rate;
           std::thread pinner([&fixture, rate] {
             fixture.fake.changeDeviceRate(rate);
           });
           while (!afterListenerWake.entered.load(std::memory_order_acquire)) {
             std::this_thread::yield();
           }
           const auto release = [&] {
             afterListenerWake.release.store(true, std::memory_order_release);
             pinner.join();
             NativeAudioOutputTestAccess::setAfterListenerWakeHook(
                 *fixture.output, nullptr, nullptr);
           };
           const auto first = fixture.output->close();
           describe << " close=" << progressName(first);
           bool holds = first == NativeAudioOutputProgress::Quiescing &&
                        fixture.output->facts().state ==
                            NativeAudioOutputState::Detaching;
           for (auto n = random.range(1, 6); holds && n != 0; --n) {
             NativeAudioOutputProgress progress{};
             switch (random.range(0, 3)) {
             case 0:
               describe << " stop";
               progress = fixture.output->stop();
               break;
             case 1:
               describe << " quiesce";
               progress = fixture.output->quiesceForSeek();
               break;
             case 2:
               describe << " start";
               progress = fixture.output->start();
               break;
             default:
               describe << " close";
               progress = fixture.output->close();
               break;
             }
             describe << '=' << progressName(progress);
             holds = progress != NativeAudioOutputProgress::Done &&
                     fixture.output->facts().state ==
                         NativeAudioOutputState::Detaching;
           }
           release();
           if (!holds) {
             describe << " left Detaching";
             return false;
           }
           for (int attempt = 0; attempt != 4; ++attempt) {
             if (fixture.output->close() == NativeAudioOutputProgress::Done) {
               return true;
             }
           }
           describe << " close never completed";
           return false;
         });
}

// B325 (15122a0): the StreamFormat listener latched DeviceRateMismatch on any
// notification without reading the format; the HAL republishes an unchanged
// format on cold devices. Rule: over any sequence of format notifications
// (republishes, rate moves, moves back), each reconciliation is fatal iff the
// device rate it re-reads differs from the rate configure latched, and an
// unchanged reconciliation stops cleanly and starts again.
void deviceChangeIsFatalIffTheRateMoved() {
  forAll("AO-02 a device notification is fatal iff the re-read rate moved",
         0xB5900, 60, [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (!fixture.start()) {
             describe << "fixture did not start";
             return false;
           }
           const double rates[] = {44100.0, 48000.0, 48000.0, 96000.0};
           for (auto round = random.range(1, 5); round != 0; --round) {
             for (auto n = random.range(1, 3); n != 0; --n) {
               if (random.chance(1, 2)) {
                 describe << " republish";
                 fixture.fake.republishDeviceFormat();
               } else {
                 const double rate = random.pick(rates);
                 describe << " rate=" << rate;
                 fixture.fake.changeDeviceRate(rate);
               }
             }
             const bool moved = fixture.fake.deviceRate != kSampleRate;
             const auto reconciled = fixture.output->reconcileDeviceChange();
             describe << " reconcile=" << progressName(reconciled);
             if (moved) {
               return reconciled == NativeAudioOutputProgress::Failed &&
                      fixture.output->facts().failure ==
                          NativeAudioOutputFailure::DeviceRateMismatch;
             }
             if (reconciled != NativeAudioOutputProgress::Done ||
                 fixture.output->facts().failure !=
                     NativeAudioOutputFailure::None) {
               return false;
             }
             const auto restarted = fixture.output->start();
             describe << " start=" << progressName(restarted);
             if (restarted != NativeAudioOutputProgress::Done) return false;
           }
           return true;
         });
}

// B053 (0e4a901), output half: a StreamFormat notification landing inside
// start() revoked admission and the start failed fatally, so a seek's paused
// start near the built-in speaker's ~2.5 s republish fell back. Rule: a
// notification that overtakes a start's commit fails it iff the device rate
// moved; with the rate unchanged the start answers Quiescing, and after the
// owner reconciles, the retried start succeeds.
void startOvertakenByAnUnchangedFormatRetries() {
  forAll("AO-03 a start overtaken by a notification fails iff the rate moved",
         0xB5A00, 40, [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (!fixture.configure()) {
             describe << "fixture did not configure";
             return false;
           }
           fixture.core.setPaused(false);
           const double rates[] = {44100.0, 48000.0, 96000.0};
           const bool republish = random.chance(1, 3);
           const double rate = republish ? kSampleRate : random.pick(rates);
           describe << (republish ? "republish rate=" : "rate=") << rate;
           BlockingHook hook;
           NativeAudioOutputTestAccess::setBeforeStartCommitHook(
               *fixture.output, &BlockingHook::run, &hook);
           NativeAudioOutputProgress started = NativeAudioOutputProgress::Done;
           std::thread starter([&] { started = fixture.output->start(); });
           while (!hook.entered.load(std::memory_order_acquire)) {
             std::this_thread::yield();
           }
           if (republish) {
             fixture.fake.republishDeviceFormat();
           } else {
             fixture.fake.changeDeviceRate(rate);
           }
           hook.release.store(true, std::memory_order_release);
           starter.join();
           NativeAudioOutputTestAccess::setBeforeStartCommitHook(
               *fixture.output, nullptr, nullptr);
           describe << " start=" << progressName(started);
           if (rate != kSampleRate) {
             return started == NativeAudioOutputProgress::Failed &&
                    fixture.output->facts().failure ==
                        NativeAudioOutputFailure::DeviceRateMismatch;
           }
           if (started != NativeAudioOutputProgress::Quiescing ||
               fixture.output->facts().failure !=
                   NativeAudioOutputFailure::None) {
             return false;
           }
           for (int attempt = 0; attempt != 4; ++attempt) {
             const auto reconciled = fixture.output->reconcileDeviceChange();
             describe << " reconcile=" << progressName(reconciled);
             if (reconciled == NativeAudioOutputProgress::Done) break;
             if (reconciled != NativeAudioOutputProgress::Quiescing) return false;
           }
           const auto retried = fixture.output->start();
           describe << " retry=" << progressName(retried);
           return retried == NativeAudioOutputProgress::Done;
         });
}

// B175 (1fd371e): a seek's flush left an audio-device invalidation pending,
// so the next generation's activation refused during device recovery. Rule:
// for any format notifications landing after a seek's quiesce (around the
// ring flush and clock seek), activating the next generation reconciles them:
// with the rate unchanged it reaches Done and the output starts; only a moved
// rate fails, as DeviceRateMismatch.
void activationAfterSeekReconcilesTheDevice() {
  forAll("AO-04 activation after a seek reconciles pending device changes",
         0xB5B80, 40, [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (!fixture.start() || !publishConstant(fixture.ring, 32)) {
             describe << "fixture did not start";
             return false;
           }
           fixture.core.setPaused(true);
           if (fixture.output->quiesceForSeek() !=
                   NativeAudioOutputProgress::Done ||
               !fixture.clock.pause(1) ||
               !fixture.core.settlePausedAfterStop(1)) {
             describe << "seek quiesce failed";
             return false;
           }
           const double rates[] = {44100.0, 48000.0, 48000.0, 96000.0};
           const auto notify = [&] {
             for (auto n = random.range(0, 2); n != 0; --n) {
               if (random.chance(1, 2)) {
                 describe << " republish";
                 fixture.fake.republishDeviceFormat();
               } else {
                 const double rate = random.pick(rates);
                 describe << " rate=" << rate;
                 fixture.fake.changeDeviceRate(rate);
               }
             }
           };
           notify();
           const std::int64_t targetSeconds = random.range(0, 9);
           if (!fixture.ring.flush(2) ||
               !fixture.clock.seek(1, 2, MediaTime{targetSeconds, 1})) {
             describe << " ring/clock seek failed";
             return false;
           }
           notify();
           describe << " (forced)";
           fixture.fake.republishDeviceFormat();
           const bool moved = fixture.fake.deviceRate != kSampleRate;
           NativeAudioOutputProgress activated = NativeAudioOutputProgress::Quiescing;
           for (int attempt = 0;
                attempt != 4 && activated == NativeAudioOutputProgress::Quiescing;
                ++attempt) {
             activated = fixture.output->activate(2, 0, {targetSeconds, 1},
                                                  {targetSeconds, 1});
           }
           describe << " activate=" << progressName(activated);
           if (moved) {
             return activated == NativeAudioOutputProgress::Failed &&
                    fixture.output->facts().failure ==
                        NativeAudioOutputFailure::DeviceRateMismatch;
           }
           if (activated != NativeAudioOutputProgress::Done ||
               !publishConstant(fixture.ring, 32, 1.0F, 2)) {
             return false;
           }
           const auto started = fixture.output->start();
           describe << " start=" << progressName(started);
           return started == NativeAudioOutputProgress::Done;
         });
}

}  // namespace

namespace wam::test {

void audioOutputBugProperties() {
  detachingIsAbsorbingUntilCloseCompletes();
  deviceChangeIsFatalIffTheRateMoved();
  startOvertakenByAnUnchangedFormatRetries();
  activationAfterSeekReconcilesTheDevice();
}

}  // namespace wam::test
