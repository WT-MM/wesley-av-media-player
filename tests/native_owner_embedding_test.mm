#include "platform/macos/native_playback_owner.hpp"
#include "support/expect.hpp"
#include "support/owner_rig.hpp"
#include <vector>

namespace native = wam::media::native_playback;
namespace router = wam::media::playback_router;
using namespace wam::macos;
int main() {
  OwnerHost host;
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
