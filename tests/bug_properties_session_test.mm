// Bug properties over the native session's stateful pieces: the video
// consumer (fake clock + fake tracked output) and the media session (fake
// source, consumers, ports and preview lane), docs/bug-properties.md.
// ObjC++: the rigs in tests/support/ are lifted from the example tests.

#include "media/media_time.hpp"

#include "support/property.hpp"
#include "support/session_rig.hpp"
#include "support/video_consumer_rig.hpp"

#include <CoreMedia/CoreMedia.h>

#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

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

// VC-05, B357 (e56a6f5) and NEW-5: setDueHint dropped the deadline the exact
// comparison proved. The scheduler decides a frame is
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


// B212 (622eb30): the video port's seek flush decided before exposing its
// target, so a flush refused at its own timeline gate left the port's highest
// exposed generation behind the one the dispatcher hands retire(); the exact
// retirement pair could never match and the route died unretired. Rule: after
// any number of completed flushes, a flush refused for a target past the
// track still exposes its target: retire(target, invalidation) completes with
// the exact invalidation generation published on consumer and output, and the
// pre-flush generation is stale for retirement.
void refusedFlushStillRetiresExactly() {
  forAll("VC-04 a refused seek flush still exposes its target for retirement",
         0xB6100, 150, [](Random& random, std::ostream& describe) {
           Fixture fixture;
           if (fixture.consumer->armFirstGeneration(7) !=
                   NativeVideoConsumerArmProgress::Done ||
               !NativeVideoConsumerTestAccess::installSchedulerGeneration(
                   *fixture.consumer, timeline(7, {0, 1}))) {
             describe << "fixture did not install";
             return false;
           }
           std::uint64_t generation = 7;
           for (auto n = random.range(0, 4); n != 0; --n) {
             const std::uint64_t next = generation + 1 + static_cast<std::uint64_t>(random.range(0, 3));
             if (fixture.consumer->flush(
                     generation, next,
                     timeline(next, {random.range(0, 59'000), 1000})) !=
                 media::NativeMediaConsumerProgress::Done) {
               describe << "completed flush refused";
               return false;
             }
             describe << " flush(" << generation << ',' << next << ')';
             generation = next;
           }
           const std::uint64_t target = generation + 1 + static_cast<std::uint64_t>(random.range(0, 3));
           const media::MediaTime past{random.range(60'001, 600'000), 1000};
           const auto refused =
               fixture.consumer->flush(generation, target, timeline(target, past));
           describe << " refused flush(" << generation << ',' << target
                    << ") at " << past.value << "ms=" << static_cast<int>(refused);
           if (refused == media::NativeMediaConsumerProgress::Done) return false;
           const std::uint64_t invalidation =
               target + 1 + static_cast<std::uint64_t>(random.range(0, 40));
           if (fixture.consumer->retire(generation, invalidation) !=
               media::NativeMediaConsumerProgress::StaleGeneration) {
             describe << " pre-flush generation retired";
             return false;
           }
           auto retired = media::NativeMediaConsumerProgress::Quiescing;
           for (int attempt = 0;
                attempt != 4 && retired == media::NativeMediaConsumerProgress::Quiescing;
                ++attempt) {
             retired = fixture.consumer->retire(target, invalidation);
           }
           const auto facts = fixture.consumer->facts();
           describe << " retire(" << target << ',' << invalidation
                    << ")=" << static_cast<int>(retired);
           return retired == media::NativeMediaConsumerProgress::Done &&
                  facts.closed && facts.generation == invalidation &&
                  facts.output.closed && facts.output.generation == invalidation;
         });
}

// ---- media session ------------------------------------------------------

// Non-fatal wait for the property bodies: it returns when the condition the
// worker is driving holds, not when a wall-clock budget runs out. Every
// condition waited on here becomes true on a correct session (each is a fact
// the worker publishes or a fake-graph call it makes after one wake), and with
// the bound at 2 ms instead of 1-3 s, or with every fixed sleep in this file
// removed, all properties still hold -- so the outcome is decided by events,
// not latency. The guard only turns a genuine stall into a named failure
// instead of a silent ctest timeout; it is far beyond any scheduling delay a
// loaded machine produces.
template <typename Predicate>
bool within(Predicate predicate) {
  constexpr auto kStallGuard = std::chrono::seconds(60);
  if (::waitUntil(predicate, kStallGuard)) return true;
  std::cerr << "FAIL: a session property wait saw no progress in 60 s\n";
  return false;
}

// Prepared and Started, paused, on generation 7 (serials 1 and 2).
void startPaused(NativeMediaSession& session) {
  require(prepare(session, prepareCommand()) ==
              NativeMediaSessionCommandStatus::Accepted,
          "property fixture Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(session, "property Prepared"));
  require(session.start({{{1}, {2}}, {7}, true}) ==
              NativeMediaSessionCommandStatus::Accepted,
          "property fixture Start accepted");
  static_cast<void>(waitFact<protocol::Started>(session, "property Started"));
}

// Commits generation 8 at `seconds` and waits for CommitReady (non-fatal).
bool commitLands(NativeMediaSession& session, GraphState& state,
                 NativeMediaSessionWake& wake, std::uint64_t serial,
                 double seconds) {
  const auto target = session.preflightCommitTarget(secondsTime(seconds));
  if (!target) return false;
  state.beginCommitLifecycle(8);
  if (session.commitSeek({{{1}, {serial}}, {7}, {8}, {1}, {1}, seconds},
                         *target) != NativeMediaSessionCommandStatus::Accepted ||
      !within([&] { return state.sourceSeeks.load() == 1; })) {
    return false;
  }
  wake.video().signal(wake.video().context);
  publishCommitDraw(state, 8, 1, seconds);
  wake.video().signal(wake.video().context);
  return within([&] {
    return NativeMediaSessionTestAccess::facts(session).commitReadyPending &&
           session.takeObservations().commitReady.has_value();
  });
}

bool stopRetires(NativeMediaSession& session, std::uint64_t serial) {
  return session.stop({{{1}, {serial}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted &&
         within([&] {
           return NativeMediaSessionTestAccess::facts(session)
               .stoppedProofPublished;
         });
}

// B054 (0e4a901): a scrub whose commit never reached the session left the
// preview lane holding main video, and a later SetRunState(play) was accepted
// and ran audio over a frozen picture. Rule: from the preview handoff (pending
// or ready) until a commit lands, every playing run command is refused and
// every pausing one admitted, at any rate and worker timing; the commit then
// recovers and play is admitted again.
void playIsRefusedWhileThePreviewLaneHoldsVideo() {
  forAll("SS-01 play is refused while the preview lane holds main video",
         0xB5400, 16, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           std::uint64_t serial = 3;
           if (session->setRunState({{{1}, {serial++}}, {7}, true, 1.0}) !=
                   NativeMediaSessionCommandStatus::Accepted ||
               session->preparePreviewHandoff() !=
                   NativeMediaSessionCommandStatus::Accepted) {
             describe << "scrub setup refused";
             return false;
           }
           const bool ready = random.chance(1, 2);
           describe << (ready ? "ready" : "pending");
           if (ready &&
               !within([&] {
                 return NativeMediaSessionTestAccess::facts(*session)
                     .previewHandoffReady;
               })) {
             describe << " handoff never ready";
             return false;
           }
           const double rates[] = {0.5, 1.0, 1.25, 2.0};
           bool held = true;
           for (auto n = random.range(1, 6); n != 0; --n) {
             const bool paused = ready && random.chance(1, 3);
             const double rate = random.pick(rates);
             if (random.chance(1, 2)) wake->video().signal(wake->video().context);
             const auto status =
                 session->setRunState({{{1}, {serial++}}, {7}, paused, rate});
             describe << (paused ? " pause" : " play") << '@' << rate << '='
                      << static_cast<int>(status);
             held &= paused ? status == NativeMediaSessionCommandStatus::Accepted
                            : status == NativeMediaSessionCommandStatus::Invalid;
           }
           if (!held) return false;
           if (!commitLands(*session, *state, *wake, serial++, 2.0)) {
             describe << " commit did not land";
             return false;
           }
           const auto play =
               session->setRunState({{{1}, {serial++}}, {8}, false, 1.0});
           describe << " post-commit play=" << static_cast<int>(play);
           return play == NativeMediaSessionCommandStatus::Accepted &&
                  stopRetires(*session, serial++);
         });
}

// B223 (7d8900e): a failed thumbnail lane vetoed a commit seek or a stop.
// Rule: whether the lane's own terminal stop fails or not, with or without a
// preview handoff first, a commit seek still seeks the source and lands, and a
// Stop still retires.
void previewLaneFailureNeverBlocksTheTransport() {
  forAll("SS-02 a failed preview lane never blocks commit or stop", 0xB5500,
         16, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           state->previewStopFails.store(random.chance(2, 3));
           state->quiesceFirstVideoFlush.store(random.chance(1, 2));
           const bool handoff = random.chance(1, 2);
           const bool commit = random.chance(2, 3);
           describe << "laneStopFails " << state->previewStopFails.load()
                    << " quiesceFlush " << state->quiesceFirstVideoFlush.load()
                    << " handoff " << handoff << (commit ? " commit" : " stop");
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           std::uint64_t serial = 3;
           if (handoff &&
               (session->setRunState({{{1}, {serial++}}, {7}, true, 1.0}) !=
                    NativeMediaSessionCommandStatus::Accepted ||
                session->preparePreviewHandoff() !=
                    NativeMediaSessionCommandStatus::Accepted)) {
             describe << " handoff refused";
             return false;
           }
           if (commit && !commitLands(*session, *state, *wake, serial++,
                                      static_cast<double>(random.range(1, 8)))) {
             describe << " commit blocked";
             return false;
           }
           if (!stopRetires(*session, serial++)) {
             describe << " stop blocked";
             return false;
           }
           return true;
         });
}

// B327 (15122a0): near-EOF commit. Ending used to be suppressed only while
// the commit was pending, which clears at publication, so media running out
// inside the handshake latched Ended, the promised SetRunState was Ignored and
// escalated to a Protocol failure. Rule: for any commit target near the end
// and any moment of exhaustion after CommitReady, Ending never latches before
// the promised run command, that command is admitted, and the session never
// fails live.
void nearEndCommitHoldsEndingForItsRunCommand() {
  forAll("SS-03 a near-end commit holds Ending until its run command lands",
         0xB5600, 10, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           // Eighths of a second: exact as MediaTime and in the 600 Hz proof.
           const double target = 10.0 - static_cast<double>(random.range(1, 16)) / 8.0;
           const auto holdMs = random.range(5, 40);
           const bool paused = random.chance(1, 3);
           describe << "target " << target << " hold " << holdMs << "ms"
                    << (paused ? " pause" : " play");
           if (!commitLands(*session, *state, *wake, 3, target)) {
             describe << " commit did not land";
             return false;
           }
           state->clockPosition.store(target, std::memory_order_release);
           state->blockCapacity.store(false, std::memory_order_release);
           const auto until = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(holdMs);
           while (std::chrono::steady_clock::now() < until) {
             wake->video().signal(wake->video().context);
             wake->audio().signal(wake->audio().context);
             const auto facts = NativeMediaSessionTestAccess::facts(*session);
             if (facts.ending || facts.endedProofPublished || facts.liveFailed) {
               describe << " ending latched inside the handshake";
               return false;
             }
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
           }
           const auto run =
               session->setRunState({{{1}, {4}}, {8}, paused, 1.0});
           describe << " run=" << static_cast<int>(run);
           if (run != NativeMediaSessionCommandStatus::Accepted) return false;
           for (int pass = 0; pass != 10; ++pass) {
             wake->video().signal(wake->video().context);
             wake->audio().signal(wake->audio().context);
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
           }
           if (NativeMediaSessionTestAccess::facts(*session).liveFailed) {
             describe << " live failure";
             return false;
           }
           return stopRetires(*session, 5);
         });
}

// B064 (4ca0360): every metrics() read re-armed publication, and the seek
// watchdog shared the host stream's switch, so a host disabling metrics
// mid-seek stopped the watchdog's counter. Rule: over any sequence of
// metrics() reads, host and seek switch changes and worker passes, a session
// whose host-or-seek reason was never on never publishes, and one whose final
// host-or-seek reason is on does publish.
void metricsPublishIffAReasonIsArmed() {
  forAll("SS-04 metrics publish iff the host or the seek reason is armed",
         0xB5700, 16, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           if (session->setRunState({{{1}, {3}}, {7}, true, 1.0}) !=
                   NativeMediaSessionCommandStatus::Accepted ||
               !within([&] { return state->clockCurrent.load(); })) {
             describe << "run state did not apply";
             return false;
           }
           // Half the cases never arm a reason; the other half end with one
           // reason on, the other possibly switched off after it.
           const bool armable = random.chance(1, 2);
           bool host = false;
           bool seek = false;
           bool everArmed = false;
           for (auto n = random.range(2, 10); n != 0; --n) {
             switch (random.range(0, 3)) {
             case 0:
               describe << " read";
               static_cast<void>(session->metrics());
               break;
             case 1:
               host = armable && random.chance(1, 2);
               describe << " host=" << host;
               session->setMetricsEnabled(host);
               break;
             case 2:
               seek = armable && random.chance(1, 2);
               describe << " seek=" << seek;
               session->setSeekMetricsEnabled(seek);
               break;
             default:
               describe << " pass";
               wake->video().signal(wake->video().context);
               std::this_thread::sleep_for(std::chrono::milliseconds(1));
               break;
             }
             everArmed |= host || seek;
           }
           if (armable) {
             const bool viaSeek = random.chance(1, 2);
             (viaSeek ? seek : host) = true;
             describe << (viaSeek ? " seek=1" : " host=1");
             (viaSeek ? session->setSeekMetricsEnabled(true)
                      : session->setMetricsEnabled(true));
             if (random.chance(1, 2)) {
               (viaSeek ? host : seek) = false;
               describe << (viaSeek ? " host=0" : " seek=0");
               (viaSeek ? session->setMetricsEnabled(false)
                        : session->setSeekMetricsEnabled(false));
             }
           }
           const auto published = [&] {
             wake->video().signal(wake->video().context);
             static_cast<void>(session->metrics());
             return session->metrics().clockValid;
           };
           if (host || seek) {
             return within(published);
           }
           if (!everArmed) {
             for (int pass = 0; pass != 10; ++pass) {
               if (published()) {
                 describe << " published while never armed";
                 return false;
               }
               std::this_thread::sleep_for(std::chrono::milliseconds(1));
             }
           }
           return true;
         });
}

// B224 (7d8900e): a long-GOP seek refused by the source left a dead clock
// behind a window claiming to be playing. Rule: whatever the run state
// before it and wherever its target, a commit the source refuses publishes a
// Failed fact naming CommitSeek with the commit's own stamp, latches the live
// failure (the owner's fallback trigger), and a Stop still retires.
void refusedCommitSeekIsANamedFailure() {
  forAll("SS-05 a commit the source refuses is a named CommitSeek failure",
         0xB5B00, 12, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           std::uint64_t serial = 3;
           const bool playing = random.chance(1, 2);
           const double rates[] = {0.5, 1.0, 2.0};
           const double rate = random.pick(rates);
           describe << (playing ? "playing" : "paused") << '@' << rate;
           if (session->setRunState({{{1}, {serial++}}, {7}, !playing, rate}) !=
               NativeMediaSessionCommandStatus::Accepted) {
             describe << " run state refused";
             return false;
           }
           const double seconds =
               static_cast<double>(random.range(0, 9 * 8)) / 8.0;
           describe << " target " << seconds;
           const auto target = session->preflightCommitTarget(secondsTime(seconds));
           if (!target) {
             describe << " target refused";
             return false;
           }
           state->refuseSeek.store(true);
           const protocol::Stamp stamp{{1}, {serial++}};
           if (session->commitSeek({stamp, {7}, {8}, {1}, {1}, seconds},
                                   *target) !=
               NativeMediaSessionCommandStatus::Accepted) {
             describe << " commit refused at admission";
             return false;
           }
           std::optional<protocol::Failed> failed;
           const bool published = within([&] {
             wake->video().signal(wake->video().context);
             if (!NativeMediaSessionTestAccess::facts(*session).factPending) {
               return false;
             }
             const auto observations = session->takeObservations();
             if (observations.lifecycle) {
               if (const auto* f =
                       std::get_if<protocol::Failed>(&*observations.lifecycle)) {
                 failed = *f;
               }
             }
             return failed.has_value();
           });
           if (!published) {
             describe << " no Failed published";
             return false;
           }
           describe << " reason " << static_cast<int>(failed->reason);
           return failed->reason == protocol::FailureReason::CommitSeek &&
                  failed->stamp == stamp &&
                  NativeMediaSessionTestAccess::facts(*session).liveFailed &&
                  stopRetires(*session, serial++);
         });
}

// Captures this process's stderr (fd 2) into an anonymous file while alive.
class StderrCapture {
 public:
  StderrCapture() : file_(std::tmpfile()) {
    std::fflush(stderr);
    saved_ = ::dup(2);
    if (file_ != nullptr) ::dup2(::fileno(file_), 2);
  }
  ~StderrCapture() { restore(); if (file_ != nullptr) std::fclose(file_); }
  std::string take() {
    restore();
    std::string text;
    if (file_ == nullptr) return text;
    std::rewind(file_);
    char buffer[512];
    while (std::fgets(buffer, sizeof buffer, file_) != nullptr) text += buffer;
    return text;
  }

 private:
  void restore() {
    if (saved_ < 0) return;
    std::fflush(stderr);
    ::dup2(saved_, 2);
    ::close(saved_);
    saved_ = -1;
  }
  std::FILE* file_;
  int saved_{-1};
};

// Waits for the Failed lifecycle fact (non-fatal).
std::optional<protocol::Failed> awaitFailed(NativeMediaSession& session,
                                            NativeMediaSessionWake& wake) {
  std::optional<protocol::Failed> failed;
  static_cast<void>(within([&] {
    wake.video().signal(wake.video().context);
    if (!NativeMediaSessionTestAccess::facts(session).factPending) return false;
    const auto observations = session.takeObservations();
    if (observations.lifecycle) {
      if (const auto* f = std::get_if<protocol::Failed>(&*observations.lifecycle)) {
        failed = *f;
      }
    }
    return failed.has_value();
  }));
  return failed;
}

// B103 (f1d9f0b): clock, audio output, stop and silent-timebase activation
// failures were published without any stderr record. Rule: whichever stage
// fails (start, the decode path, a commit's source seek, a run-state pause),
// the terminal failure leaves exactly one "WAM: native failure" stderr line,
// and it names a stage and the published reason.
void everyTerminalFailureLogsOneLine() {
  forAll("SS-06 every terminal failure logs exactly one stderr line", 0xB5C00,
         16, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           const auto kind = random.range(0, 3);
           const char* kinds[] = {"start", "decode", "commit-seek", "pause"};
           describe << kinds[kind];
           std::shared_ptr<NativeMediaSessionWake> wake;
           std::optional<protocol::Failed> failed;
           std::string log;
           {
             StderrCapture capture;
             auto session = sessionFor(&state, &wake);
             if (kind == 0) state->failStart.store(true);
             require(prepare(*session, prepareCommand()) ==
                         NativeMediaSessionCommandStatus::Accepted,
                     "SS-06 Prepare accepted");
             if (kind == 1) {
               state->failCapacity.store(true);
               state->blockCapacity.store(false);
               failed = awaitFailed(*session, *wake);
             } else {
               static_cast<void>(
                   waitFact<protocol::Prepared>(*session, "SS-06 Prepared"));
               require(session->start({{{1}, {2}}, {7}, true}) ==
                           NativeMediaSessionCommandStatus::Accepted,
                       "SS-06 Start accepted");
               if (kind != 0) {
                 static_cast<void>(
                     waitFact<protocol::Started>(*session, "SS-06 Started"));
               }
               if (kind == 2) {
                 const double seconds =
                     static_cast<double>(random.range(1, 72)) / 8.0;
                 const auto target =
                     session->preflightCommitTarget(secondsTime(seconds));
                 state->refuseSeek.store(true);
                 if (target) {
                   static_cast<void>(session->commitSeek(
                       {{{1}, {3}}, {7}, {8}, {1}, {1}, seconds}, *target));
                 }
               } else if (kind == 3) {
                 state->failPause.store(true);
                 static_cast<void>(
                     session->setRunState({{{1}, {3}}, {7}, random.chance(1, 2),
                                           1.0}));
               }
               failed = awaitFailed(*session, *wake);
             }
             if (failed) {
               static_cast<void>(stopRetires(*session, 9));
             }
             session.reset();
             log = capture.take();
           }
           if (!failed) {
             describe << " no Failed published";
             return false;
           }
           const std::string reason =
               protocol::failureReasonName(failed->reason);
           std::size_t lines = 0;
           bool named = false;
           for (std::size_t at = log.find("WAM: native failure");
                at != std::string::npos;
                at = log.find("WAM: native failure", at + 1)) {
             ++lines;
             const auto end = log.find('\n', at);
             const std::string line = log.substr(at, end - at);
             named = line.find("stage= ") == std::string::npos &&
                     line.find("reason=" + reason + ' ') != std::string::npos;
           }
           describe << " reason " << reason << " lines " << lines
                    << " log: " << log;
           return lines == 1 && named;
         });
}

// B056 (0e4a901): a pending run command was applied only before a
// handoff-requested preview quiesce, not before one already in progress, so
// main video could release its surfaces while the audio clock still ran.
// Rule: whether the scrub's pause is published before the handoff or while
// the lane's quiesce is in progress, the quiesce that completes runs only
// after that pause has reached the audio port.
void pendingRunPrecedesAnyPreviewQuiesce() {
  forAll("SS-07 a pending run command precedes any preview quiesce", 0xB5D00,
         16, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           const bool duringQuiesce = random.chance(2, 3);
           state->quiesceFirstPreview.store(duringQuiesce);
           describe << (duringQuiesce ? "pause during quiesce"
                                      : "pause before handoff");
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           std::uint64_t serial = 3;
           const double rates[] = {0.5, 1.0, 2.0};
           const double rate = random.pick(rates);
           describe << " rate " << rate;
           if (session->setRunState({{{1}, {serial++}}, {7}, false, rate}) !=
               NativeMediaSessionCommandStatus::Accepted) {
             describe << " play refused";
             return false;
           }
           static_cast<void>(waitFact<NativeMediaSessionRunStateApplied>(
               *session, "SS-07 play applied"));
           const auto pausesBefore = state->pauseCalls.load();
           const auto pause = [&] {
             return session->setRunState(
                        {{{1}, {serial++}}, {7}, true, rate}) ==
                    NativeMediaSessionCommandStatus::Accepted;
           };
           if (!duringQuiesce && !pause()) {
             describe << " pause refused";
             return false;
           }
           if (session->preparePreviewHandoff() !=
               NativeMediaSessionCommandStatus::Accepted) {
             describe << " handoff refused";
             return false;
           }
           if (duringQuiesce) {
             if (!within([&] { return state->previewQuiesceEntered.load(); })) {
               describe << " quiesce never entered";
               return false;
             }
             for (auto n = random.range(0, 3); n != 0; --n) {
               std::this_thread::sleep_for(std::chrono::milliseconds(1));
             }
             if (!pause()) {
               describe << " pause refused";
               return false;
             }
             state->releasePreviewQuiesce.store(true);
             wake->video().signal(wake->video().context);
           }
           if (!within([&] {
                 wake->video().signal(wake->video().context);
                 return NativeMediaSessionTestAccess::facts(*session)
                     .previewHandoffReady;
               })) {
             describe << " handoff never ready";
             return false;
           }
           const auto atQuiesce = state->pauseCallsAtPreviewQuiesceDone.load();
           describe << " pauses before " << pausesBefore << " at quiesce "
                    << atQuiesce;
           return atQuiesce > pausesBefore && stopRetires(*session, serial++);
         });
}

// B158 (f0996cc): after a seek, pause suspension stopped the output the
// commit had just primed, so it started twice and audio lagged the picture.
// Rule: between CommitReady and the promised run command the primed output is
// never suspended, however many worker passes run, and the seek starts the
// output exactly once; a paused run command may then suspend it.
void primedOutputIsNotSuspendedBeforeItsRunCommand() {
  forAll("SS-08 a commit's primed output is not suspended before its run state",
         0xB5E00, 12, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           state->observePauseSuspend = true;
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           const double seconds = static_cast<double>(random.range(1, 72)) / 8.0;
           const auto passes = random.range(0, 20);
           const bool paused = random.chance(1, 2);
           describe << "target " << seconds << " passes " << passes
                    << (paused ? " pause" : " play");
           const auto startsBefore = state->audioStartCalls.load();
           if (!commitLands(*session, *state, *wake, 3, seconds)) {
             describe << " commit did not land";
             return false;
           }
           const auto suspendsAtReady = state->audioSuspendCalls.load();
           for (auto n = passes; n != 0; --n) {
             wake->video().signal(wake->video().context);
             wake->audio().signal(wake->audio().context);
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
           }
           const auto suspendsInHandshake =
               state->audioSuspendCalls.load() - suspendsAtReady;
           const auto run = session->setRunState({{{1}, {4}}, {8}, paused, 1.0});
           for (int n = 0; n != 5; ++n) {
             wake->video().signal(wake->video().context);
             std::this_thread::sleep_for(std::chrono::milliseconds(1));
           }
           const auto starts = state->audioStartCalls.load() - startsBefore;
           describe << " suspends in handshake " << suspendsInHandshake
                    << " starts " << starts << " run "
                    << static_cast<int>(run);
           return suspendsInHandshake == 0 && starts == 1 &&
                  run == NativeMediaSessionCommandStatus::Accepted &&
                  stopRetires(*session, 5);
         });
}

// The same for an open: Start lands paused too, and the router answers Started
// with the run state the user wants. 229 of 308 logged opens stopped the
// output in between, and a playing one then started it again. Rule: nothing
// suspends before that first run command; playing then never suspends, and
// paused suspends as it always did.
void openedOutputIsNotSuspendedBeforeItsRunCommand() {
  forAll("SS-08b an open's primed output is not suspended before its run state",
         0xB5E80, 12, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = descriptor();
           state->blockCapacity.store(true);
           state->observePauseSuspend = true;
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           const auto passes = [&](std::int64_t count) {
             for (; count != 0; --count) {
               wake->video().signal(wake->video().context);
               wake->audio().signal(wake->audio().context);
               std::this_thread::sleep_for(std::chrono::milliseconds(1));
             }
           };
           const bool paused = random.chance(1, 2);
           startPaused(*session);
           passes(random.range(1, 20));
           const auto beforeRun = state->audioSuspendCalls.load();
           const auto run = session->setRunState({{{1}, {3}}, {7}, paused, 1.0});
           const bool suspended =
               paused && within([&] { return state->audioSuspendCalls.load() > beforeRun; });
           passes(5);
           describe << (paused ? "paused" : "playing") << " suspends before the run state "
                    << beforeRun << ", in all " << state->audioSuspendCalls.load();
           return run == NativeMediaSessionCommandStatus::Accepted &&
                  beforeRun == 0 && suspended == paused &&
                  (paused || state->audioSuspendCalls.load() == 0) &&
                  stopRetires(*session, 4);
         });
}

std::shared_ptr<const media::MediaSourceDescriptor> audioOnlyDescriptor() {
  auto value = std::make_shared<media::MediaSourceDescriptor>();
  value->duration = {10, 1};
  value->inventory.audio = 1;
  value->inventory.total = 1;
  value->tracks.push_back(audioTrack());
  value->tracks.back().id = 1;
  value->selectedAudio = 1;
  return value;
}

// B252 (f3a756c): audio-only scrubbing failed once per gesture instead of
// refusing preview at bind time. Rule: on a source with no video, every
// preview handoff answers the typed Unsupported status, every preview frame
// request is refused, no preview failure is ever published, and the
// transport stays live (play and pause admitted) across any number of
// gestures.
void audioOnlyPreviewIsRefusedAtBind() {
  forAll("SS-09 audio-only preview is refused at bind, typed, every gesture",
         0xB5F00, 12, [](Random& random, std::ostream& describe) {
           auto state = std::make_shared<GraphState>();
           state->descriptor = audioOnlyDescriptor();
           state->blockCapacity.store(true);
           std::shared_ptr<NativeMediaSessionWake> wake;
           auto session = sessionFor(&state, &wake);
           startPaused(*session);
           std::uint64_t serial = 3;
           for (auto gesture = random.range(1, 5); gesture != 0; --gesture) {
             const auto handoff = session->preparePreviewHandoff();
             describe << " handoff=" << static_cast<int>(handoff);
             if (handoff != NativeMediaSessionCommandStatus::Unsupported) {
               return false;
             }
             const double seconds =
                 static_cast<double>(random.range(0, 72)) / 8.0;
             if (const auto target =
                     NativePreviewFrameLane::preflightTarget(seconds)) {
               const auto request = session->previewFrame(
                   {{{1}, {serial++}}, {7}, {1}, {1}, seconds}, *target);
               describe << " frame=" << static_cast<int>(request);
               if (request == NativePreviewFrameRequestStatus::Accepted ||
                   request == NativePreviewFrameRequestStatus::Replaced) {
                 return false;
               }
             }
             const bool paused = random.chance(1, 2);
             const auto run =
                 session->setRunState({{{1}, {serial++}}, {7}, paused, 1.0});
             describe << (paused ? " pause=" : " play=") << static_cast<int>(run);
             if (run != NativeMediaSessionCommandStatus::Accepted) return false;
             wake->video().signal(wake->video().context);
           }
           std::this_thread::sleep_for(std::chrono::milliseconds(3));
           const auto facts = NativeMediaSessionTestAccess::facts(*session);
           if (facts.previewFailedPending || facts.liveFailed) {
             describe << " preview failure or live failure";
             return false;
           }
           return stopRetires(*session, serial++);
         });
}

}  // namespace

namespace wam::test {
void audioOutputBugProperties();  // bug_properties_session_audio_test.mm
}  // namespace wam::test

int main(int argc, char** argv) {
  forAll("VC-05 a not-yet-due frame always leaves a due deadline", 0xB5300,
         200, blockedFrameLeavesADeadline);
  pausedTargetBeforeFirstPictureDraws();
  pausedTargetInsideTheStreamDrawsTheCoveringFrame();
  noFlushIsDoneAfterTermination();
  refusedFlushStillRetiresExactly();
  playIsRefusedWhileThePreviewLaneHoldsVideo();
  previewLaneFailureNeverBlocksTheTransport();
  nearEndCommitHoldsEndingForItsRunCommand();
  metricsPublishIffAReasonIsArmed();
  refusedCommitSeekIsANamedFailure();
  everyTerminalFailureLogsOneLine();
  pendingRunPrecedesAnyPreviewQuiesce();
  primedOutputIsNotSuspendedBeforeItsRunCommand();
  openedOutputIsNotSuspendedBeforeItsRunCommand();
  audioOnlyPreviewIsRefusedAtBind();
  wam::test::audioOutputBugProperties();
  if (failures != 0) {
    std::cerr << failures << " session bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "session bug properties hold\n";
  return EXIT_SUCCESS;
}
