#include "platform/macos/native_playback_owner.hpp"
#include "support/expect.hpp"
#include "support/owner_rig.hpp"
#include <algorithm>
#include <vector>

namespace native = wam::media::native_playback;
namespace router = wam::media::playback_router;
using namespace wam::macos;
namespace {
// Started is published to the host before the start's run state is sent. A
// host that seeks from that handler has already superseded the start: its
// run state is for the old generation while the commit is pending, which the
// session refuses as a protocol violation. It must not be sent. With no
// session attached, sending any run state surfaces an error ('!'), which is
// what makes "was it sent" observable here.
void testStartRunStateSupersededByReentrantSeek() {
  for (const bool reenter : {false, true}) {
    OwnerHost host;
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
}  // namespace
int main() {
  testStartRunStateSupersededByReentrantSeek();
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
