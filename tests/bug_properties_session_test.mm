// Bug properties over the native session's stateful pieces: the video
// consumer (fake clock + fake tracked output), docs/bug-properties.md.
// ObjC++: the rigs in tests/support/ are lifted from the example tests.

#include "media/media_time.hpp"

#include "support/property.hpp"
#include "support/video_consumer_rig.hpp"

#include <CoreMedia/CoreMedia.h>

#include <cmath>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

namespace {

using wam::test::forAll;
using wam::test::Random;

struct GeneratedFrame {
  std::int64_t pts;
  std::int64_t duration;
};

// Millisecond frames in presentation order. Gaps between starts are 15..42 ms
// and a frame lasts its gap or up to 2 ms less, so stated intervals need not
// tile -- the Matroska/FLV shape (1000 ms lasting 16, next at 1017).
std::vector<GeneratedFrame> generateFrames(Random& random,
                                           std::int64_t firstPts) {
  std::vector<GeneratedFrame> frames;
  std::int64_t pts = firstPts;
  const auto count = random.range(2, 8);
  for (std::int64_t i = 0; i != count; ++i) {
    const std::int64_t gap = random.range(15, 42);
    const std::int64_t shortBy = random.chance(1, 2) ? random.range(1, 2) : 0;
    frames.push_back({pts, gap - shortBy});
    pts += gap;
  }
  return frames;
}

void describeFrames(std::ostream& describe,
                    const std::vector<GeneratedFrame>& frames,
                    media::MediaTime target) {
  describe << "target " << target.value << '/' << target.timescale
           << " frames(ms)";
  for (const auto& f : frames) {
    describe << " [" << f.pts << '+' << f.duration << ']';
  }
}

// A paused commit at `target` over `frames`: feeds the cap-one sink in order
// and pumps until the scheduler submits, then lets the fake draw it and keeps
// pumping, so a second submission would be seen. Returns the draw event.
struct PausedCommit {
  std::uint64_t submitted{0};
  std::optional<NativeTrackedVideoEvent> drawn;
};

PausedCommit runPausedCommit(const std::vector<GeneratedFrame>& frames,
                             media::MediaTime target) {
  PausedCommit result;
  Fixture fixture;
  fixture.clock.snapshot.mediaSeconds = *media::mediaTimeSeconds(target);
  fixture.clock.snapshot.exactPausedTarget = target;
  if (fixture.consumer->armFirstGeneration(7) !=
          NativeVideoConsumerArmProgress::Done ||
      !NativeVideoConsumerTestAccess::installSchedulerGeneration(
          *fixture.consumer, timeline(7, target))) {
    return result;
  }
  std::deque<std::vector<std::byte>> pixels;  // outlive the CPU-backed leases
  std::size_t next = 0;
  for (int pass = 0; pass != 64; ++pass) {
    if (next != frames.size()) {
      pixels.emplace_back();
      if (NativeVideoConsumerTestAccess::injectDecodedFrame(
              *fixture.consumer, frame(7, frames[next].pts,
                                       frames[next].duration, &pixels.back()))) {
        ++next;
      }
    }
    static_cast<void>(NativeVideoConsumerTestAccess::pumpScheduler(
        *fixture.consumer));
    if (!result.drawn && fixture.consumer->facts().submittedFrames == 1) {
      fixture.output->draw();
      result.drawn = fixture.consumer->takeOutputEvent();
    }
  }
  result.submitted = fixture.consumer->facts().submittedFrames;
  return result;
}

bool drawnAt(const PausedCommit& commit, media::MediaTime start,
             media::MediaTime end) {
  if (commit.submitted != 1 || !commit.drawn ||
      commit.drawn->kind != NativeTrackedVideoEventKind::FrameDrawn) {
    return false;
  }
  const CMTime drawnStart = commit.drawn->timing.presentationTime;
  const CMTime drawnEnd =
      CMTimeAdd(drawnStart, commit.drawn->timing.duration);
  return CMTimeCompare(drawnStart, CMTimeMake(start.value, start.timescale)) ==
             0 &&
         CMTimeCompare(drawnEnd, CMTimeMake(end.value, end.timescale)) == 0;
}

// B010 (8c2f51f): a paused commit target before the generation's first
// picture (leading empty edit, composition offsets without an edit list,
// video starting after audio) never drew, so the seek never completed.
// Rule: for a paused target T before the first frame F, exactly one picture
// is presented, F drawn from T to F's own end.
void pausedTargetBeforeFirstPictureDraws() {
  forAll("VC-01 a paused target before the first picture draws it from T",
         0xB5000, 120, [](Random& random, std::ostream& describe) {
           const auto frames = generateFrames(random, random.range(1, 900));
           // Targets at 1/3 ms resolution, strictly before the first frame.
           const media::MediaTime target{
               random.range(0, frames.front().pts * 3 - 1), 3000};
           describeFrames(describe, frames, target);
           const PausedCommit commit = runPausedCommit(frames, target);
           describe << " submitted " << commit.submitted;
           const auto& first = frames.front();
           return drawnAt(commit, target,
                          {first.pts + first.duration, 1000});
         });
}

// B135 (9ab23ed): an accurate seek to a target inside a timestamp gap (frame
// at 1000 ms lasting 16, next at 1017, target in [1016, 1017)) retired every
// frame ending at/before the floor, so nothing covered the target and the
// commit never drew. Rule: for every paused target within the stream, exactly
// one frame is presented: the last one starting at or before T, shown to its
// own end or, when T falls in the gap after it, extended to its successor.
void pausedTargetInsideTheStreamDrawsTheCoveringFrame() {
  forAll("VC-02 a paused target in the stream draws the frame covering it",
         0xB5100, 200, [](Random& random, std::ostream& describe) {
           const auto frames = generateFrames(random, random.range(0, 900));
           const auto& last = frames.back();
           std::int64_t targetMs3;
           const auto gapFrame = static_cast<std::size_t>(
               random.range(0, static_cast<std::int64_t>(frames.size()) - 2));
           const auto& g = frames[gapFrame];
           const std::int64_t gapEnd = frames[gapFrame + 1].pts;
           if (g.pts + g.duration < gapEnd && random.chance(1, 2)) {
             // Inside the gap [end, next start).
             targetMs3 = random.range((g.pts + g.duration) * 3, gapEnd * 3 - 1);
           } else {
             targetMs3 = random.range(frames.front().pts * 3,
                                      (last.pts + last.duration) * 3 - 1);
           }
           const media::MediaTime target{targetMs3, 3000};
           describeFrames(describe, frames, target);
           std::size_t covering = 0;
           for (std::size_t i = 0; i != frames.size(); ++i) {
             if (frames[i].pts * 3 <= targetMs3) covering = i;
           }
           const auto& c = frames[covering];
           const std::int64_t ownEnd = c.pts + c.duration;
           const std::int64_t end =
               ownEnd * 3 > targetMs3 ? ownEnd : frames[covering + 1].pts;
           const PausedCommit commit = runPausedCommit(frames, target);
           describe << " submitted " << commit.submitted << " expected ["
                    << c.pts << ',' << end << ')';
           return drawnAt(commit, {c.pts, 1000}, {end, 1000});
         });
}

// B049 (2166154): a replayed seek flush answered Done after the consumer had
// closed. Rule: over any interleaving of seek flushes (fresh, exact replays,
// stale pairs), scheduler pumps, retire and close, once close() or retire()
// has answered Done no flush call answers Done; and while running, an exact
// replay of the completed flush does answer Done (so the rule is not vacuous).
int gReplayDoneWhileRunning = 0;

void noFlushIsDoneAfterTermination() {
  forAll("VC-03 no flush reports Done after close or retirement", 0xB5200, 150,
         [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (fixture.consumer->armFirstGeneration(7) !=
                   NativeVideoConsumerArmProgress::Done ||
               !NativeVideoConsumerTestAccess::installSchedulerGeneration(
                   *fixture.consumer, timeline(7, {0, 1}))) {
             describe << "fixture did not install";
             return false;
           }
           std::uint64_t generation = 7;
           std::uint64_t lastRetired = 0;
           media::MediaTime lastFloor{0, 1};
           bool terminated = false;
           const auto steps = random.range(3, 14);
           for (std::int64_t step = 0; step != steps; ++step) {
             const auto op = random.range(0, 9);
             if (op <= 3) {
               // Fresh flush from the current generation.
               const media::MediaTime floor{random.range(0, 50'000), 1000};
               describe << " flush(" << generation << ',' << generation + 1
                        << ')';
               const auto progress = fixture.consumer->flush(
                   generation, generation + 1, timeline(generation + 1, floor));
               describe << '=' << static_cast<int>(progress);
               if (terminated &&
                   progress == media::NativeMediaConsumerProgress::Done) {
                 return false;
               }
               if (progress == media::NativeMediaConsumerProgress::Done) {
                 lastRetired = generation;
                 lastFloor = floor;
                 ++generation;
               }
             } else if (op <= 6 && lastRetired != 0) {
               // Exact replay of the last completed flush.
               describe << " replay(" << lastRetired << ',' << lastRetired + 1
                        << ')';
               const auto progress = fixture.consumer->flush(
                   lastRetired, lastRetired + 1,
                   timeline(lastRetired + 1, lastFloor));
               describe << '=' << static_cast<int>(progress);
               if (progress == media::NativeMediaConsumerProgress::Done) {
                 if (terminated) return false;
                 ++gReplayDoneWhileRunning;
               }
             } else if (op == 7) {
               describe << " pump";
               static_cast<void>(NativeVideoConsumerTestAccess::pumpScheduler(
                   *fixture.consumer));
             } else if (op == 8) {
               describe << " retire(" << generation << ',' << generation + 1
                        << ')';
               const auto progress =
                   fixture.consumer->retire(generation, generation + 1);
               describe << '=' << static_cast<int>(progress);
               terminated |=
                   progress == media::NativeMediaConsumerProgress::Done;
             } else {
               describe << " close";
               const auto progress = fixture.consumer->close();
               describe << '=' << static_cast<int>(progress);
               terminated |=
                   progress == media::NativeMediaConsumerProgress::Done;
             }
           }
           return true;
         });
  expect(gReplayDoneWhileRunning > 0,
         "VC-03 generator reaches an exact replay answered Done while running");
}

// NEW (found while writing B357's property, e56a6f5): setDueHint still drops
// the deadline the exact comparison proved. The scheduler decides a frame is
// not yet due by an exact rational-vs-double comparison, but setDueHint then
// computes the delay in double seconds; when the frame's start rounds to the
// very double the running clock reads (T = p/q just above double(T)), the
// delay is 0 ticks, the `ticks <= 0` guard returns, and scheduleHeld answers
// Blocked with no deadline -- the hazard the B357 fix's comment names.
// Rule: a frame blocked as not-yet-due under a running clock always leaves a
// due deadline later than the clock's sample.
bool blockedFrameLeavesADeadline(Random& random, std::ostream& describe) {
  Fixture fixture;
  const std::int32_t scales[] = {3, 7, 30'000, 90'000, 1001};
  const std::int32_t scale = random.pick(scales);
  const media::MediaTime start{random.range(1, 59 * static_cast<std::int64_t>(scale)),
                               scale};
  const double startSeconds = *media::mediaTimeSeconds(start);
  // The clock reads the start's own double, or a few ulps below it.
  double clockSeconds = startSeconds;
  for (auto ulps = random.range(0, 2); ulps != 0; --ulps) {
    clockSeconds = std::nextafter(clockSeconds, 0.0);
  }
  fixture.clock.snapshot.running = true;
  fixture.clock.snapshot.mediaSeconds = clockSeconds;
  describe << "start " << start.value << '/' << start.timescale
           << " clock " << std::hexfloat << clockSeconds << std::defaultfloat;
  if (fixture.consumer->armFirstGeneration(7) !=
          NativeVideoConsumerArmProgress::Done ||
      !NativeVideoConsumerTestAccess::installSchedulerGeneration(
          *fixture.consumer, timeline(7, {0, 1}))) {
    return false;
  }
  std::vector<std::byte> pixels;
  if (!NativeVideoConsumerTestAccess::injectDecodedFrame(
          *fixture.consumer,
          frame(7, start.value, 1, &pixels, start.timescale))) {
    return false;
  }
  static_cast<void>(NativeVideoConsumerTestAccess::pumpScheduler(
      *fixture.consumer));
  const auto facts = fixture.consumer->facts();
  if (facts.submittedFrames != 0) {
    // The exact comparison found the frame already due: no deadline owed.
    return true;
  }
  describe << " due " << fixture.consumer->nextDueHostTicks();
  return fixture.consumer->nextDueHostTicks() >
         fixture.clock.snapshot.sampledHostTicks;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--known-failures-due-hint") {
    forAll("NEW-VC a not-yet-due frame always leaves a due deadline", 0xB5300,
           200, blockedFrameLeavesADeadline);
    return failures != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  pausedTargetBeforeFirstPictureDraws();
  pausedTargetInsideTheStreamDrawsTheCoveringFrame();
  noFlushIsDoneAfterTermination();
  if (failures != 0) {
    std::cerr << failures << " session bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "session bug properties hold\n";
  return EXIT_SUCCESS;
}
