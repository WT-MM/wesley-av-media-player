#include "platform/macos/avfoundation_asset_context.hpp"
#include "platform/macos/native_media_session.hpp"
#include "platform/macos/native_presentation_admission.hpp"
#include "media/playback_router.hpp"
#include "platform/macos/mpegts_media_source.hpp"

#include "support/expect.hpp"
#include "support/process_wait.hpp"
#include "support/session_rig.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace wam;
using namespace wam::macos;
namespace protocol = media::native_playback;

void testObservationQueueRejectionRetriesWithoutPolling() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->observationRejectsRemaining.store(1, std::memory_order_release);
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "observation retry Prepare accepted");
  waitUntil(
      [&] {
        return state->observationQueueAttempts.load(
                   std::memory_order_acquire) >= 2 &&
               state->observationQueues.load(std::memory_order_acquire) >= 1;
      },
      "rejected observation queue is retried by the worker wake");
  const protocol::Prepared prepared = waitFact<protocol::Prepared>(
      *session, "retried observation retains exact Prepared fact");
  expect(prepared.stamp == prepareCommand().stamp,
         "observation retry preserves lifecycle lineage");
}

void testEveryWorkerWakeOwnsOneDrainedAutoreleasePool() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);

  constexpr std::uint64_t kWakeCount = 128;
  const NativeMediaSessionTestWorkerPoolFacts baseline =
      NativeMediaSessionTestAccess::workerPoolFacts(*session);
  expect(baseline.entered == baseline.drained && baseline.active == 0,
         "idle worker retains no autorelease pool between wakes");
  for (std::uint64_t wakeIndex = 1; wakeIndex <= kWakeCount; ++wakeIndex) {
    wake->video().signal(wake->video().context);
    const std::uint64_t expected = baseline.drained + wakeIndex;
    waitUntil(
        [&] {
          return NativeMediaSessionTestAccess::workerPoolFacts(*session)
                     .drained >= expected;
        },
        "each explicit worker wake drains its autorelease pool");
    const NativeMediaSessionTestWorkerPoolFacts facts =
        NativeMediaSessionTestAccess::workerPoolFacts(*session);
    expect(facts.entered == expected && facts.drained == expected &&
               facts.active == 0 && facts.peakActive == 1,
           "worker wakes use distinct non-overlapping autorelease pools");
  }
}


void prepareStartedPausedForPreview(NativeMediaSession& session) {
  expect(prepare(session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview completion race Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      session, "preview completion race Prepared"));
  expect(session.start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview completion race Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      session, "preview completion race Started"));
  expect(session.setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview completion race pause accepted");
  static_cast<void>(waitFact<NativeMediaSessionRunStateApplied>(
      session, "preview completion race pause applied"));
}

enum class PreviewRaceOutcome : std::uint8_t {
  Success,
  FailureOrEmpty,
};

void runStopAfterPreviewChildReturn(
    NativeMediaSessionTestPreviewCompletionPoint point,
    PreviewRaceOutcome outcome) {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  installExactAssetContext(*state);
  if (outcome == PreviewRaceOutcome::FailureOrEmpty) {
    switch (point) {
    case NativeMediaSessionTestPreviewCompletionPoint::Quiesce:
      state->failPreviewQuiesce.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Construction:
      state->failPreviewConstruction.store(true,
                                           std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Request:
      state->failPreviewRequest.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Pump:
      state->failPreviewPump.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::TakePresented:
      state->dropPreviewPresentation.store(true,
                                           std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::None:
      fail("preview completion race requires a concrete point");
    }
  }
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  prepareStartedPausedForPreview(*session);

  const bool needsRequest =
      point == NativeMediaSessionTestPreviewCompletionPoint::Request ||
      point == NativeMediaSessionTestPreviewCompletionPoint::Pump ||
      point == NativeMediaSessionTestPreviewCompletionPoint::TakePresented;
  if (needsRequest) {
    expect(session->preparePreviewHandoff() ==
               NativeMediaSessionCommandStatus::Accepted,
           "preview child race prewarm accepted");
    waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
              "preview child race prewarm becomes ready");
  }

  std::atomic<bool> completionEntered{false};
  std::atomic<bool> completionRelease{false};
  NativeMediaSessionTestAccess::installPreviewCompletionBarrier(
      *session, point, &completionEntered, &completionRelease);
  if (needsRequest) {
    auto target = session->preflightPreviewTarget(2.0);
    require(target.has_value() &&
               session->previewFrame(
                   {{{1}, {4}}, {7}, {81}, {1}, 2.0},
                   std::move(*target)) ==
                   NativePreviewFrameRequestStatus::Accepted,
           "preview child race frame accepted");
  } else {
    expect(session->preparePreviewHandoff() ==
               NativeMediaSessionCommandStatus::Accepted,
           "preview child race handoff accepted");
  }
  waitUntil(
      [&] { return completionEntered.load(std::memory_order_acquire); },
      "preview child returns before its completion transaction");
  expect(session->stop(stopCommand(needsRequest ? 5 : 4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop wins after preview child return");
  completionRelease.store(true, std::memory_order_release);
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "preview child completion cannot defeat Stop"));
  const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
  const NativeMediaSessionObservations observations =
      session->takeObservations();
  require(!facts.previewHandoffPending && !facts.previewHandoffReady &&
             !facts.previewPending && !facts.previewPresentedPending &&
             !facts.previewFailedPending && !facts.liveFailed &&
             !observations.previewPresented.has_value() &&
             !observations.previewFailed.has_value(),
         "late preview child result cannot resurrect state after Stop");
}

void testStopWinsEveryPreviewChildCompletion() {
  const NativeMediaSessionTestPreviewCompletionPoint points[] = {
      NativeMediaSessionTestPreviewCompletionPoint::Quiesce,
      NativeMediaSessionTestPreviewCompletionPoint::Construction,
      NativeMediaSessionTestPreviewCompletionPoint::Request,
      NativeMediaSessionTestPreviewCompletionPoint::Pump,
      NativeMediaSessionTestPreviewCompletionPoint::TakePresented,
  };
  for (const auto point : points) {
    runStopAfterPreviewChildReturn(point, PreviewRaceOutcome::Success);
    runStopAfterPreviewChildReturn(point,
                                   PreviewRaceOutcome::FailureOrEmpty);
  }
}

void testCommitWinsAfterPresentedChildReturn() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  installExactAssetContext(*state);
  auto session = sessionFor(&state);
  prepareStartedPausedForPreview(*session);
  const auto commitTarget = session->preflightCommitTarget(secondsTime(3.0));
  require(commitTarget.has_value() &&
             session->preparePreviewHandoff() ==
                 NativeMediaSessionCommandStatus::Accepted,
         "preview/commit completion target and prewarm accepted");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
            "preview/commit completion prewarm ready");
  std::atomic<bool> completionEntered{false};
  std::atomic<bool> completionRelease{false};
  NativeMediaSessionTestAccess::installPreviewCompletionBarrier(
      *session, NativeMediaSessionTestPreviewCompletionPoint::TakePresented,
      &completionEntered, &completionRelease);
  auto previewTarget = session->preflightPreviewTarget(2.0);
  require(previewTarget.has_value() &&
             session->previewFrame(
                 {{{1}, {4}}, {7}, {91}, {1}, 2.0},
                 std::move(*previewTarget)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "preview/commit completion frame accepted");
  waitUntil(
      [&] { return completionEntered.load(std::memory_order_acquire); },
      "presented child returns before commit completion transaction");
  const protocol::CommitSeek commit = {
      {{1}, {5}}, {7}, {8}, {91}, {2}, 3.0};
  expect(session->commitSeek(commit, *commitTarget) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Commit wins after presented child return");
  completionRelease.store(true, std::memory_order_release);
  waitUntil([&] {
    return state->sourceSeeks.load(std::memory_order_acquire) == 1;
  }, "Commit progresses without a resurrected preview");
  require(!NativeMediaSessionTestAccess::facts(*session).previewPresentedPending &&
             !session->takeObservations().previewPresented.has_value(),
         "late presented completion cannot escape accepted Commit");
  expect(session->stop({{{1}, {6}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview/commit race fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "preview/commit race fixture retires"));
}

void testPreviewHandoffPrewarmsBeforeFirstMotion() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  installExactAssetContext(*state);
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview prewarm Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "preview prewarm Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview prewarm Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "preview prewarm Started"));

  const std::uint64_t pauseCallsBefore =
      state->pauseCalls.load(std::memory_order_acquire);
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "begin-scrub physical pause is published before preview prewarm");
  const NativeMediaSessionCommandStatus handoffStatus =
      session->preparePreviewHandoff();
  const NativeMediaSessionFacts handoffFacts = NativeMediaSessionTestAccess::facts(*session);
  expect(handoffStatus == NativeMediaSessionCommandStatus::Accepted &&
             (handoffFacts.previewHandoffPending ||
              handoffFacts.previewHandoffReady),
         "begin-scrub preview handoff publishes one worker command");
  waitUntil(
      [&] {
        const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
        return facts.previewHandoffReady &&
               state->previewQuiesces.load(std::memory_order_acquire) == 1;
      },
      "begin-scrub handoff quiesces main video and prepares preview lane");
  expect(state->previewBindingObservations.load(
             std::memory_order_acquire) == 1 &&
             state->previewBindingExact.load(std::memory_order_acquire) &&
             state->previewRequests.load(std::memory_order_acquire) == 0 &&
             state->previewPumps.load(std::memory_order_acquire) == 0 &&
             state->pauseCalls.load(std::memory_order_acquire) ==
                 pauseCallsBefore + 1 &&
             state->firstPreviewPauseOrder.load(
                 std::memory_order_acquire) <
                 state->firstPreviewQuiesceOrder.load(
                     std::memory_order_acquire) &&
             NativeMediaSessionTestAccess::facts(*session).generation == 7 &&
             session->takeObservations().previewPresented == std::nullopt,
         "handoff carries the exact retained main asset context, adds no "
         "audio mutation beyond pause, and changes neither generation nor "
         "preview visibility");
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Ignored,
         "duplicate begin-scrub prewarm is idempotent");

  auto target = session->preflightPreviewTarget(2.0);
  require(target.has_value(), "first post-prewarm preview target preflights");
  expect(session->previewFrame(
             {{{1}, {4}}, {7}, {21}, {1}, 2.0}, std::move(*target)) ==
             NativePreviewFrameRequestStatus::Accepted,
         "first post-prewarm PreviewFrame is accepted");
  const NativeMediaSessionObservations presented = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& value) {
        return value.previewPresented.has_value();
      },
      "first post-prewarm PreviewFrame presents");
  expect(presented.previewPresented->gesture == protocol::GestureId{21} &&
             presented.previewPresented->request == protocol::RequestId{1} &&
             state->previewQuiesces.load(std::memory_order_acquire) == 1 &&
             state->firstPreviewQuiesceOrder.load(
                 std::memory_order_acquire) != 0 &&
             state->firstPreviewQuiesceOrder.load(
                 std::memory_order_acquire) <
                 state->firstPreviewRequestOrder.load(
                     std::memory_order_acquire),
         "first motion reuses completed handoff instead of paying it again");
  expect(session->stop(stopCommand(5)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "prewarmed preview Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "prewarmed preview Stop retires exactly"));
}

void testPreviewHandoffStopWinsQuiescingPrewarm() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->quiesceFirstPreview.store(true, std::memory_order_release);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing prewarm Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "quiescing prewarm Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing prewarm Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "quiescing prewarm Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted &&
             session->preparePreviewHandoff() ==
                 NativeMediaSessionCommandStatus::Accepted,
         "quiescing preview handoff follows physical pause");
  waitUntil(
      [&] {
        return state->previewQuiesceEntered.load(std::memory_order_acquire);
      },
      "preview handoff reaches main consumer quiescence");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop is accepted while begin-scrub prewarm is quiescing");
  state->releasePreviewQuiesce.store(true, std::memory_order_release);
  wake->video().signal(wake->video().context);
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "Stop wins quiescing preview handoff"));
  require(state->previewRequests.load(std::memory_order_acquire) == 0 &&
             state->previewPumps.load(std::memory_order_acquire) == 0 &&
             state->sourceCloses.load(std::memory_order_acquire) == 1 &&
             !session->takeObservations().previewPresented.has_value(),
         "Stop retires without publishing or pumping a prewarmed preview");
}

void testStopWinsSuccessfulPreviewConstructionWindow() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction-race Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "construction-race Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction-race Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "construction-race Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction-race physical pause accepted");
  std::atomic<bool> constructionEntered{false};
  std::atomic<bool> constructionRelease{false};
  NativeMediaSessionTestAccess::installPreviewConstructionBarrier(
      *session, &constructionEntered, &constructionRelease);
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction-race prewarm accepted");
  waitUntil(
      [&] { return constructionEntered.load(std::memory_order_acquire); },
      "preview lane construction succeeds before terminal recheck");
  auto previewTarget = session->preflightPreviewTarget(2.0);
  require(previewTarget.has_value() &&
             session->previewFrame(
                 {{{1}, {4}}, {7}, {31}, {1}, 2.0},
                 std::move(*previewTarget)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "first motion becomes pending during preview construction");
  expect(session->stop(stopCommand(5)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop linearizes during successful preview construction");
  constructionRelease.store(true, std::memory_order_release);
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "post-construction recheck gives Stop precedence"));
  const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
  expect(!facts.previewHandoffPending && !facts.previewHandoffReady &&
             !facts.previewPending && !facts.previewPresentedPending &&
             state->previewRequests.load(std::memory_order_acquire) == 0,
         "successful construction cannot resurrect preview after Stop");
}

void testCommitWinsSuccessfulPreviewConstructionWindow() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction/commit Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "construction/commit Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction/commit Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "construction/commit Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction/commit physical pause accepted");
  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  auto previewTarget = session->preflightPreviewTarget(1.5);
  require(target.has_value() && previewTarget.has_value(),
         "construction/commit targets preflight");
  std::atomic<bool> constructionEntered{false};
  std::atomic<bool> constructionRelease{false};
  NativeMediaSessionTestAccess::installPreviewConstructionBarrier(
      *session, &constructionEntered, &constructionRelease);
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction/commit prewarm accepted");
  waitUntil(
      [&] { return constructionEntered.load(std::memory_order_acquire); },
      "construction/commit lane creation reaches terminal window");
  expect(session->previewFrame(
             {{{1}, {4}}, {7}, {31}, {1}, 1.5},
             std::move(*previewTarget)) ==
             NativePreviewFrameRequestStatus::Accepted,
         "construction/commit retains a pending first motion");
  const protocol::CommitSeek commit = {
      {{1}, {5}}, {7}, {8}, {31}, {2}, 2.0};
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "CommitSeek linearizes during successful preview construction");
  constructionRelease.store(true, std::memory_order_release);
  waitUntil(
      [&] {
        return state->sourceSeeks.load(std::memory_order_acquire) == 1;
      },
      "post-construction recheck stops preview before exact seek");
  const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
  expect(facts.commitPending && !facts.previewHandoffPending &&
             !facts.previewHandoffReady && !facts.previewPending &&
             !facts.previewPresentedPending &&
             state->previewRequests.load(std::memory_order_acquire) == 0 &&
             state->previewStops.load(std::memory_order_acquire) != 0,
         "successful construction cannot issue preview after CommitSeek");
  expect(session->stop({{{1}, {6}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "construction/commit fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "construction/commit fixture retires exactly"));
}

void testPreviewLatestWinsAndStopQuiescesLane() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview fixture Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "preview fixture Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "preview fixture Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "preview fixture Started"));

  std::atomic<bool> pulledFirstPreview{false};
  std::atomic<bool> releaseFirstPreview{false};
  NativeMediaSessionTestAccess::installPreviewPullBarrier(
      *session, &pulledFirstPreview, &releaseFirstPreview);
  auto firstTarget = session->preflightPreviewTarget(2.0);
  require(firstTarget.has_value(), "first preview target preflights");
  expect(session->previewFrame(
             {{{1}, {3}}, {7}, {11}, {1}, 2.0},
             std::move(*firstTarget)) ==
             NativePreviewFrameRequestStatus::Accepted,
         "first preview request accepted");
  waitUntil([&] { return pulledFirstPreview.load(std::memory_order_acquire); },
            "worker pulls preview A before preview B is accepted");
  auto latestTarget = session->preflightPreviewTarget(3.0);
  require(latestTarget.has_value(), "latest preview target preflights");
  expect(session->previewFrame(
             {{{1}, {4}}, {7}, {11}, {2}, 3.0},
             std::move(*latestTarget)) ==
             NativePreviewFrameRequestStatus::Replaced,
         "same-gesture preview replaces capacity-one request");
  releaseFirstPreview.store(true, std::memory_order_release);

  const NativeMediaSessionObservations observations = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& value) {
        return value.previewPresented.has_value() &&
               value.previewPresented->stamp == protocol::Stamp{{1}, {4}};
      },
      "latest exact preview draw is published");
  expect(observations.previewPresented->request == protocol::RequestId{2} &&
             observations.previewPresented->actualPresentationTimeSeconds ==
                 3.0,
         "preview observation preserves latest exact identity and timing");
  expect(state->previewQuiesces.load(std::memory_order_acquire) != 0,
         "main video is quiesced before preview pumping");
  expect(state->previewRequests.load(std::memory_order_acquire) == 2 &&
             !NativeMediaSessionTestAccess::facts(*session).liveFailed,
         "pull-A/accept-B issues both without a false self-stale failure");

  expect(session->stop(stopCommand(5)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop after preview accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "Stop after preview publishes exact retirement"));
  expect(state->previewStops.load(std::memory_order_acquire) != 0,
         "Stop fully stops preview lane before main retirement");
}

void testAcceptedPreviewFailuresPublishExactTerminal() {
  struct FailureCase {
    NativeMediaSessionTestPreviewCompletionPoint point;
    const char* label;
  };
  const FailureCase cases[] = {
      {NativeMediaSessionTestPreviewCompletionPoint::Quiesce, "quiesce"},
      {NativeMediaSessionTestPreviewCompletionPoint::Construction,
       "construction"},
      {NativeMediaSessionTestPreviewCompletionPoint::Request, "request"},
      {NativeMediaSessionTestPreviewCompletionPoint::Pump, "pump"},
  };

  for (const FailureCase failure : cases) {
    auto state = std::make_shared<GraphState>();
    state->descriptor = descriptor();
    installExactAssetContext(*state);
    auto session = sessionFor(&state);
    prepareStartedPausedForPreview(*session);

    const bool prewarm =
        failure.point == NativeMediaSessionTestPreviewCompletionPoint::Request ||
        failure.point == NativeMediaSessionTestPreviewCompletionPoint::Pump;
    if (prewarm) {
      expect(session->preparePreviewHandoff() ==
                 NativeMediaSessionCommandStatus::Accepted,
             "preview-failure prewarm accepted");
      waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
                "preview-failure prewarm reaches Ready");
    }

    switch (failure.point) {
    case NativeMediaSessionTestPreviewCompletionPoint::Quiesce:
      state->failPreviewQuiesce.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Construction:
      state->failPreviewConstruction.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Request:
      state->failPreviewRequest.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::Pump:
      state->failPreviewPump.store(true, std::memory_order_release);
      break;
    case NativeMediaSessionTestPreviewCompletionPoint::TakePresented:
    case NativeMediaSessionTestPreviewCompletionPoint::None:
      fail("exact preview-failure case is invalid");
    }

    auto target = session->preflightPreviewTarget(2.0);
    auto refusedTarget = session->preflightPreviewTarget(3.0);
    const protocol::PreviewFrame preview = {
        {{1}, {4}}, {7}, {91}, {1}, 2.0};
    require(target.has_value() && refusedTarget.has_value() &&
               session->previewFrame(preview, std::move(*target)) ==
                   NativePreviewFrameRequestStatus::Accepted,
           failure.label);
    const NativeMediaSessionObservations observations = waitObservations(
        *session,
        [](const NativeMediaSessionObservations& value) {
          return value.previewFailed.has_value();
        },
        "accepted preview failure publishes a terminal observation");
    require(observations.previewFailed.has_value() &&
               protocol::previewFailedMatches(preview,
                                              *observations.previewFailed) &&
               !observations.previewPresented.has_value() &&
               !NativeMediaSessionTestAccess::facts(*session).previewPending &&
               !NativeMediaSessionTestAccess::facts(*session).liveFailed,
           "preview failure echoes exact identity without failing playback");
    expect(session->previewFrame(
               {{{1}, {5}}, {7}, {91}, {2}, 3.0},
               std::move(*refusedTarget)) ==
               NativePreviewFrameRequestStatus::Failed,
           "a failed preview lane refuses later work synchronously");
    expect(session->stop(stopCommand(5)) ==
               NativeMediaSessionCommandStatus::Accepted,
           "preview-failure fixture accepts exact Stop");
    static_cast<void>(waitFact<protocol::Stopped>(
        *session, "preview-failure fixture retires exactly"));
  }
}

void testPreviewFailureNamesLatestPublicReplacement() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  installExactAssetContext(*state);
  auto session = sessionFor(&state);
  prepareStartedPausedForPreview(*session);
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "replacement-failure prewarm accepted");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
            "replacement-failure prewarm reaches Ready");

  state->failPreviewPump.store(true, std::memory_order_release);
  std::atomic<bool> failureEntered{false};
  std::atomic<bool> failureRelease{false};
  NativeMediaSessionTestAccess::installPreviewCompletionBarrier(
      *session, NativeMediaSessionTestPreviewCompletionPoint::Pump,
      &failureEntered, &failureRelease);
  auto firstTarget = session->preflightPreviewTarget(2.0);
  const protocol::PreviewFrame first = {
      {{1}, {4}}, {7}, {101}, {1}, 2.0};
  require(firstTarget.has_value() &&
             session->previewFrame(first, std::move(*firstTarget)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "replacement-failure A accepted");
  waitUntil([&] { return failureEntered.load(std::memory_order_acquire); },
            "replacement-failure A pump returns before completion");

  auto latestTarget = session->preflightPreviewTarget(3.0);
  const protocol::PreviewFrame latest = {
      {{1}, {5}}, {7}, {101}, {2}, 3.0};
  require(latestTarget.has_value() &&
             session->previewFrame(latest, std::move(*latestTarget)) ==
                 NativePreviewFrameRequestStatus::Replaced,
         "replacement-failure B replaces A while A is failing");
  failureRelease.store(true, std::memory_order_release);

  const NativeMediaSessionObservations observations = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& value) {
        return value.previewFailed.has_value();
      },
      "replacement-failure publishes one latest terminal");
  require(observations.previewFailed.has_value() &&
             protocol::previewFailedMatches(latest,
                                            *observations.previewFailed) &&
             !protocol::previewFailedMatches(first,
                                             *observations.previewFailed) &&
             !observations.previewPresented.has_value(),
         "failure clears active A and queued B under B's public identity");
  expect(session->stop(stopCommand(6)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "replacement-failure fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "replacement-failure fixture retires"));
}

void testCommitBurnsQueuedPreviewFailure() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  installExactAssetContext(*state);
  auto session = sessionFor(&state);
  prepareStartedPausedForPreview(*session);
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure Commit prewarm accepted");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
            "queued-failure Commit prewarm reaches Ready");

  auto previewTarget = session->preflightPreviewTarget(2.0);
  auto commitTarget = session->preflightCommitTarget(secondsTime(3.0));
  const protocol::PreviewFrame preview = {
      {{1}, {4}}, {7}, {111}, {1}, 2.0};
  state->failPreviewPump.store(true, std::memory_order_release);
  require(previewTarget.has_value() && commitTarget.has_value() &&
             session->previewFrame(preview, std::move(*previewTarget)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "queued-failure Commit preview accepted");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).previewFailedPending; },
            "preview failure remains queued before Commit");

  const protocol::CommitSeek commit = {
      {{1}, {5}}, {7}, {8}, {111}, {2}, 3.0};
  expect(session->commitSeek(commit, std::move(*commitTarget)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Commit follows and burns the queued preview failure");
  const NativeMediaSessionObservations observations =
      session->takeObservations();
  require(!NativeMediaSessionTestAccess::facts(*session).previewFailedPending &&
             !observations.previewFailed.has_value() &&
             !observations.previewPresented.has_value(),
         "no preview terminal escapes after exact Commit admission");
  expect(session->stop({{{1}, {6}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure Commit fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "queued-failure Commit fixture retires"));
}


void expectExactCommitLifecycle(
    const std::vector<CommitLifecycleEvent>& events,
    const char* message) {
  const std::vector<CommitLifecycleEvent> expected = {
      CommitLifecycleEvent::SourceSeek,
      CommitLifecycleEvent::AudioFlush,
      CommitLifecycleEvent::AudioStart,
      CommitLifecycleEvent::TargetPause,
      CommitLifecycleEvent::ClockProof,
      CommitLifecycleEvent::VideoProof,
  };
  if (events != expected) {
    std::cerr << "commit lifecycle:";
    for (const CommitLifecycleEvent event : events) {
      std::cerr << ' ' << static_cast<unsigned>(event);
    }
    std::cerr << '\n';
    fail(message);
  }
}

using CommitPhase = NativeMediaSessionCommitPhase;

// The one admitted walk: every commit enters these phases in this order and
// nothing else, whether the dispatcher accepts the seek synchronously or
// reports it Pending first.
const std::vector<CommitPhase> kCommitRing = {
    CommitPhase::PausingSource,      CommitPhase::IssuingSeek,
    CommitPhase::AwaitingSeekCommit, CommitPhase::ActivatingTimebase,
    CommitPhase::StartingAudio,      CommitPhase::PausingTarget,
    CommitPhase::AwaitingProofs,     CommitPhase::Idle,
};

std::vector<CommitPhase> commitPhaseTrace(const NativeMediaSession& session) {
  const NativeMediaSessionTestCommitPhaseTrace trace =
      NativeMediaSessionTestAccess::commitPhaseTrace(session);
  return {trace.phases.begin(), trace.phases.begin() + trace.length};
}

// Waits for the worker to have entered at least `expected.size()` phases
// (the final Idle is recorded after CommitReady is published, so it can trail
// the fact by one worker pass), then requires the trace to be exactly it.
void expectCommitPhaseTrace(const NativeMediaSession& session,
                            const std::vector<CommitPhase>& expected,
                            const char* message) {
  waitUntil(
      [&] { return commitPhaseTrace(session).size() >= expected.size(); },
      message);
  const std::vector<CommitPhase> actual = commitPhaseTrace(session);
  if (actual != expected) {
    std::cerr << "commit phases:";
    for (const CommitPhase phase : actual) {
      std::cerr << ' ' << nativeMediaSessionCommitPhaseName(phase);
    }
    std::cerr << '\n';
    fail(message);
  }
}

// Every pair of phases against the step table: exactly the ring's eight steps
// are admitted, and the 56 others (self-steps, skips, reversals, an early
// return to Idle) are refused.
void testCommitPhaseStepTable() {
  constexpr std::size_t kPhaseCount = 8;
  std::size_t admitted = 0;
  for (std::size_t from = 0; from < kPhaseCount; ++from) {
    for (std::size_t to = 0; to < kPhaseCount; ++to) {
      const bool step = nativeMediaSessionCommitStepAdmitted(
          static_cast<CommitPhase>(from), static_cast<CommitPhase>(to));
      const bool successor = to == (from + 1) % kPhaseCount;
      expect(step == successor,
             "the commit step table admits exactly each phase's successor");
      admitted += step ? 1 : 0;
    }
  }
  expect(admitted == kPhaseCount,
         "the commit step table admits exactly eight steps");
  for (std::size_t index = 1; index < kCommitRing.size(); ++index) {
    expect(nativeMediaSessionCommitStepAdmitted(kCommitRing[index - 1],
                                                kCommitRing[index]),
           "the expected ring is the table's own walk");
  }
  expect(nativeMediaSessionCommitStepAdmitted(CommitPhase::Idle,
                                              kCommitRing.front()),
         "the ring opens from Idle");
  for (std::size_t phase = 0; phase < kPhaseCount; ++phase) {
    const char* name =
        nativeMediaSessionCommitPhaseName(static_cast<CommitPhase>(phase));
    require(name != nullptr && name[0] != '?',
           "every commit phase has a diagnostic name");
  }
}

// A step the table refuses is applied to nothing and surfaces as a CommitSeek
// failure carrying the commit's own stamp; the walk stays where it was.
void testCommitPhaseRefusedStepIsANamedFailure() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  std::atomic<bool> fault{false};
  NativeMediaSessionTestAccess::installCommitPhaseFault(*session, &fault);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "refused-step Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "refused-step Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "refused-step Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "refused-step Started"));
  expect(commitPhaseTrace(*session).empty() &&
             NativeMediaSessionTestAccess::commitPhase(*session) ==
                 CommitPhase::Idle,
         "no commit phase is entered before a commit is accepted");

  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(), "refused-step commit target preflights");
  const protocol::CommitSeek commit = commitCommand();
  fault.store(true, std::memory_order_release);
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "refused-step CommitSeek accepted");
  const protocol::Failed failed = waitFact<protocol::Failed>(
      *session, "a refused commit step publishes a CommitSeek failure");
  expect(failed.reason == protocol::FailureReason::CommitSeek &&
             failed.stamp == commit.stamp,
         "the refused step names CommitSeek and the commit's own stamp");
  expect(!fault.load(std::memory_order_acquire),
         "the fault was consumed by exactly the step it replaced");
  expect(NativeMediaSessionTestAccess::facts(*session).liveFailed && !NativeMediaSessionTestAccess::facts(*session).commitPending,
         "a refused step latches the live failure and clears the commit");
  expectCommitPhaseTrace(*session, {CommitPhase::PausingSource},
                         "a refused step is never applied");
  expect(NativeMediaSessionTestAccess::commitPhase(*session) ==
             CommitPhase::PausingSource,
         "the walk stays in the phase whose step was refused");
  expect(state->sourceSeeks.load() == 0,
         "no seek is issued after the refused step");
  expect(session->stop({{{1}, {4}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop after a refused step accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "refused-step Stopped"));
  expectCommitPhaseTrace(*session,
                         {CommitPhase::PausingSource, CommitPhase::Idle},
                         "Stop resets the refused walk to Idle");
}

// Stop latched while the worker is inside the commit's first child mutation
// resets the walk from that phase straight to Idle: the terminal reset, which
// is not one of the table's steps.
void testStopDuringCommitResetsPhaseToIdle() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "mid-commit Stop Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "mid-commit Stop Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "mid-commit Stop Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "mid-commit Stop Started"));

  const std::uint64_t pausesBefore =
      state->pauseCalls.load(std::memory_order_acquire);
  state->pauseEntered.store(false, std::memory_order_release);
  state->blockPause.store(true, std::memory_order_release);
  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(), "mid-commit Stop target preflights");
  expect(session->commitSeek(commitCommand(), *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "mid-commit Stop CommitSeek accepted");
  waitUntil(
      [&] {
        return state->pauseEntered.load(std::memory_order_acquire) &&
               state->pauseCalls.load(std::memory_order_acquire) ==
                   pausesBefore + 1;
      },
      "the commit's source pause is the next audio mutation");
  expect(NativeMediaSessionTestAccess::commitPhase(*session) ==
             CommitPhase::PausingSource,
         "the worker is inside PausingSource");
  expect(session->stop({{{1}, {4}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop is accepted while the source pause is in flight");
  state->releasePause.store(true, std::memory_order_release);
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "mid-commit Stop retires"));
  expectCommitPhaseTrace(*session,
                         {CommitPhase::PausingSource, CommitPhase::Idle},
                         "Stop resets the walk from PausingSource to Idle");
  expect(state->sourceSeeks.load() == 0,
         "a commit reset by Stop never issues its seek");
}

// A Quiescing answer to the commit's source pause parks the walk in
// PausingSource until the child's own wake, then the same pause is retried:
// no failure, no phase movement, and the ring is still walked exactly once.
void testQuiescingCommitPauseIsRetriedNotFailed() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing-pause Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "quiescing-pause Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing-pause Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "quiescing-pause Started"));

  const std::uint64_t pausesBefore =
      state->pauseCalls.load(std::memory_order_acquire);
  state->quiescePauseCall.store(pausesBefore + 1, std::memory_order_release);
  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(), "quiescing-pause target preflights");
  const protocol::CommitSeek commit = commitCommand();
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing-pause CommitSeek accepted");
  waitUntil(
      [&] {
        return state->pauseCalls.load(std::memory_order_acquire) ==
               pausesBefore + 1;
      },
      "the commit's source pause is asked once and answers Quiescing");
  expect(NativeMediaSessionTestAccess::commitPhase(*session) ==
                 CommitPhase::PausingSource &&
             state->sourceSeeks.load() == 0 && !NativeMediaSessionTestAccess::facts(*session).liveFailed,
         "a Quiescing pause parks the walk in PausingSource without failing");
  wake->audio().signal(wake->audio().context);
  waitUntil([&] { return state->sourceSeeks.load() == 1; },
            "the parked pause is retried on the child's wake and the seek "
            "follows");
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  const protocol::CommitReady ready = waitFact<protocol::CommitReady>(
      *session, "a commit whose pause quiesced once reaches readiness");
  expect(protocol::commitReadyMatches(commit, target->exact(), target->drawBaseline(), ready),
         "quiescing-pause CommitReady is exact");
  expect(state->pauseCalls.load(std::memory_order_acquire) ==
             pausesBefore + 3,
         "source pause twice (Quiescing, then Done) and target pause once");
  expectCommitPhaseTrace(*session, kCommitRing,
                         "a retried pause does not re-enter any phase");
  expect(session->stop({{{1}, {5}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "quiescing-pause Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "quiescing-pause Stopped"));
}

void testPendingSeekIsSuperseded(bool publishFirstReady) {
  auto state = std::make_shared<GraphState>();
  auto longDescriptor = std::make_shared<media::MediaSourceDescriptor>(*descriptor());
  longDescriptor->duration = {40, 1};
  for (auto& track : longDescriptor->tracks) track.duration = {40, 1};
  state->descriptor = longDescriptor;
  state->singleGop = true;
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
         "supersession prepares");
  static_cast<void>(waitFact<protocol::Prepared>(*session, "supersession Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
         "supersession starts");
  static_cast<void>(waitFact<protocol::Started>(*session, "supersession Started"));
  const auto firstTarget = session->preflightCommitTarget(secondsTime(30.0));
  require(firstTarget.has_value(), "first target is valid");
  expect(session->commitSeek(commitCommand(3, 8, 30.0), *firstTarget) == NativeMediaSessionCommandStatus::Accepted,
         "first seek starts");
  waitUntil([&] { return NativeMediaSessionTestAccess::commitPhase(*session) == CommitPhase::AwaitingProofs; },
            "first seek is pending video proof");
  const auto newer = session->preflightCommitTarget(secondsTime(3.0));
  require(newer.has_value(), "pending slow seek accepts a newer exact target");
  if (newer) {
    if (publishFirstReady) {
      // The router still names generation 7 until it takes this observation.
      publishCommitDraw(*state, 8, 1, 30.0);
      wake->video().signal(wake->video().context);
      waitUntil([&] { return NativeMediaSessionTestAccess::facts(*session).commitReadyPending; },
                "first readiness is queued between preflight and commit");
    }
    const auto command = commitCommand(4, 9, 3.0);
    require(session->commitSeek(command, *newer) == NativeMediaSessionCommandStatus::Accepted,
           "newer seek supersedes the pending generation");
    waitUntil([&] { return state->sourceSeeks.load() == 2; }, "new seek reaches source");
    if (!publishFirstReady) {
      publishCommitDraw(*state, 8, 1, 30.0);
      wake->video().signal(wake->video().context);
    }
    publishCommitDraw(*state, 9, 2, 3.0);
    wake->video().signal(wake->video().context);
    const auto ready = waitFact<protocol::CommitReady>(*session, "new seek reaches exact ready");
    expect(protocol::commitReadyMatches(command, newer->exact(), newer->drawBaseline(), ready),
           "only newest target can publish commit readiness");
  }
  expect(session->stop({{{1}, {5}}, {10}}) == NativeMediaSessionCommandStatus::Accepted,
         "supersession retires all burned generations");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "supersession stopped"));
}

void testCommitSeekPendingReadyAndStopHighWater() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  state->quiesceFirstVideoFlush.store(true);
  state->observePauseSuspend = true;
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "commit Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(*session,
                                                  "commit Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "commit Start accepted");
  static_cast<void>(waitFact<protocol::Started>(*session, "commit Started"));

  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value() && target->drawBaseline() == 0,
         "session reserves exact pre-commit physical draw baseline");
  const protocol::CommitSeek commit = commitCommand();
  state->beginCommitLifecycle(commit.targetGeneration.value);
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "exact CommitSeek accepted");
  waitUntil([&] { return state->sourceSeeks.load() == 1; },
            "CommitSeek calls source exactly once while flush is pending");
  expect(NativeMediaSessionTestAccess::facts(*session).generationHighWater == 8 &&
             NativeMediaSessionTestAccess::facts(*session).commitPending,
         "accepted commit immediately burns target high-water");
  wake->video().signal(wake->video().context);
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  const protocol::CommitReady ready = waitFact<protocol::CommitReady>(
      *session, "commit publishes exact clock/draw readiness");
  expect(protocol::commitReadyMatches(commit, target->exact(), target->drawBaseline(), ready) &&
             NativeMediaSessionTestAccess::facts(*session).generation == 8 &&
             state->sourceSeeks.load() == 1 &&
             state->audioPhysicallyStarted.load(std::memory_order_acquire) &&
             state->audioStartedGeneration.load(std::memory_order_acquire) ==
                 8,
         "commit readiness advances generation with target audio started");
  expectExactCommitLifecycle(
      state->finishCommitLifecycle(),
      "ordinary commit flushes before one target start, then pause and proofs");
  expectCommitPhaseTrace(
      *session, kCommitRing,
      "a commit whose seek reports Pending walks the ring exactly once");
  // Keep the GUI side of the CommitReady handshake parked while the worker
  // processes fresh wakes. The target must not be mistaken for a user pause.
  const auto suspendedBefore = state->audioSuspendCalls.load();
  for (int i = 0; i < 20; ++i) {
    wake->video().signal(wake->video().context);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  expect(state->audioSuspendCalls.load() == suspendedBefore,
         "CommitReady awaiting run intent keeps the primed output alive");
  expect(session->setRunState({{{1}, {4}}, {8}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "post-commit run state addresses the active target generation");
  static_cast<void>(waitFact<NativeMediaSessionRunStateApplied>(
      *session, "post-commit run state acknowledges target generation"));
  waitUntil([&] { return state->audioSuspendCalls.load() > suspendedBefore; },
            "explicit post-commit paused intent still suspends idle output");
  publishCommitDraw(*state, 8, 2, 2.0);
  wake->video().signal(wake->video().context);
  const NativeMediaSessionObservations postCommitDraw = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& observations) {
        return observations.videoDraw.has_value();
      },
      "post-commit general draw proof uses active generation");
  expect(postCommitDraw.videoDraw->generation == protocol::Generation{8},
         "post-commit draw proof never regresses to reserved generation");
  expect(session->stop({{{1}, {5}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop strictly above committed target accepted");
  static_cast<void>(waitFact<protocol::Stopped>(*session,
                                                 "commit Stop retires"));
}

// A preview lane that has latched a failure answers its terminal stop with
// Failed. That lane holds nothing the commit needs -- the commit flush IS the
// recovery -- so the commit must proceed to readiness rather than publish a
// CommitSeek failure and leave the transport dead.
void testCommitSeekProceedsPastFailedPreviewLane() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  state->quiesceFirstVideoFlush.store(true);
  state->previewStopFails.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failed-lane commit Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "failed-lane commit Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failed-lane commit Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "failed-lane commit Started"));

  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(), "failed-lane commit target preflights");
  const protocol::CommitSeek commit = commitCommand();
  state->beginCommitLifecycle(commit.targetGeneration.value);
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failed-lane CommitSeek accepted");
  waitUntil([&] { return state->sourceSeeks.load() == 1; },
            "a failed preview lane does not veto the source seek");
  expect(state->previewStops.load(std::memory_order_acquire) != 0,
         "the terminal stop was asked of the failed lane");
  wake->video().signal(wake->video().context);
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  const protocol::CommitReady ready = waitFact<protocol::CommitReady>(
      *session, "commit reaches readiness past a failed preview lane");
  expect(protocol::commitReadyMatches(commit, target->exact(), target->drawBaseline(), ready) &&
             NativeMediaSessionTestAccess::facts(*session).generation == 8,
         "readiness advances the generation past a failed preview lane");
  expect(session->stop({{{1}, {5}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop after a failed-lane commit accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "Stop after a failed-lane commit retires"));
}

// A scrub whose commit is refused before it reaches the session (for example
// a target at or past the presentable ceiling) leaves the preview lane holding
// main video, and only a commit or Stop gives it back. A run command that
// would play there would run audio over a frozen picture with the dispatcher
// gated; the session refuses it instead, and a later commit still recovers.
void testPlayRefusedWhilePreviewHoldsMainVideo() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "held-lane Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "held-lane Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "held-lane Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "held-lane Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "held-lane scrub pause accepted");
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "held-lane handoff accepted");
  waitUntil(
      [&] {
        return NativeMediaSessionTestAccess::facts(*session)
            .previewHandoffReady;
      },
      "held-lane handoff releases main video to the lane");
  expect(!session->preflightCommitTarget(
             secondsTime(session->seekCeilingSeconds())),
         "a commit at the ceiling is refused before it reaches the session");
  expect(session->setRunState({{{1}, {4}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Invalid,
         "play is refused while the preview lane holds main video");
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "pause stays admissible while the lane holds main video");
  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(), "held-lane recovery target preflights");
  state->beginCommitLifecycle(8);
  expect(session->commitSeek({{{1}, {5}}, {7}, {8}, {31}, {2}, 2.0},
                             *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "a later commit is still admitted");
  waitUntil([&] { return state->sourceSeeks.load() == 1; },
            "the commit retires the lane and seeks");
  wake->video().signal(wake->video().context);
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  static_cast<void>(waitFact<protocol::CommitReady>(
      *session, "the commit lands past the held lane"));
  expect(session->setRunState({{{1}, {6}}, {8}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "play is admitted once the commit has retired the lane");
  expect(session->stop({{{1}, {7}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "held-lane Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "held-lane Stop retires"));
}

void testCommitSeekAdmittedDuringStarting() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Starting commit Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(*session,
                                                  "Starting commit Prepared"));
  const auto target = session->preflightCommitTarget(secondsTime(2.0));
  require(target.has_value(),
         "prepared session reserves commit target before Started");
  expect(session->commitSeek(commitCommand(3, 8, 2.0), *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "CommitSeek is admitted during Router NativeStarting reentrancy");
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "already-created Start is admitted below newer CommitSeek lineage");
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  static_cast<void>(waitFact<protocol::CommitReady>(
      *session, "Starting commit reaches exact readiness without Start"));
  expect(state->sourceSeeks.load() == 1,
         "Starting commit issues exactly one source seek");
  expectCommitPhaseTrace(
      *session, kCommitRing,
      "a commit whose seek is accepted synchronously walks the same ring");
  expect(session->stop({{{1}, {4}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Starting commit target retires exactly");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "Starting commit stopped proof"));
}

void testExactTimeAndSequencing() {
  const auto halfSecond =
      NativeMediaSession::preflightInitialPosition(secondsTime(0.5));
  require(halfSecond.has_value() &&
             halfSecond->exact() == media::MediaTime{1, 2} &&
             !NativeMediaSession::preflightInitialPosition(secondsTime(0.1)) &&
             !NativeMediaSession::preflightInitialPosition(secondsTime(
                 std::numeric_limits<double>::quiet_NaN())),
         "public initial-position preflight is the exact shared conversion");

  auto unboundState = std::make_shared<GraphState>();
  unboundState->descriptor = descriptor();
  auto unbound = sessionFor(&unboundState, nullptr, false);
  expect(prepare(*unbound, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Invalid &&
             unboundState->factoryCalls.load() == 0,
         "Prepare requires a retained outbound observation edge");
  expect(unbound->bindObservationEdge(
             {std::make_shared<int>(1), &queueObservations,
              unboundState.get()}),
         "observation edge binds exactly once before Prepare");

  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand(0.1)) ==
             NativeMediaSessionCommandStatus::Invalid,
         "unrepresentable exact binary64 time fails before graph creation");
  expect(state->factoryCalls.load() == 0,
         "failed exact time preflight creates no resource");
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "exact half-second prepare is accepted");
  waitUntil(
      [&] {
        return state->observationQueues.load(std::memory_order_acquire) != 0;
      },
      "lifecycle publication requests queued controller observation");
  {
    std::lock_guard lock(state->observationMutex);
    expect(!state->queuedObservationTickets.empty(),
           "queued controller work retains its lifetime ticket");
  }
  const protocol::Prepared prepared =
      waitFact<protocol::Prepared>(*session, "expected Prepared fact");
  expect(prepared.stamp == protocol::Stamp{{1}, {1}} &&
             prepared.generation == protocol::Generation{7},
         "Prepared echoes exact command stamp and generation");
  expect(session->start({{{2}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Invalid,
         "wrong-attempt Start is rejected");
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "following Start is accepted");
  const protocol::Started started =
      waitFact<protocol::Started>(*session, "expected Started fact");
  expect(started.stamp == protocol::Stamp{{1}, {2}},
         "Started echoes exact Start stamp");
  expect(session->setRunState({{{2}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Invalid,
         "wrong-attempt run state is rejected");
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "following run state is accepted");
  waitUntil(
      [&] {
        return NativeMediaSessionTestAccess::facts(*session).appliedRunStateStamp ==
               protocol::Stamp{{1}, {3}};
      },
      "run-state application becomes observable");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "following Stop is accepted");
  const protocol::Stopped stopped =
      waitFact<protocol::Stopped>(*session, "expected Stopped fact");
  expect(stopped.stamp == protocol::Stamp{{1}, {4}} &&
             stopped.invalidationGeneration == protocol::Generation{9},
         "Stopped echoes exact Stop pair");
}

void testMpegTsRefusalFallback() {
  namespace router = media::playback_router;
  const char* root = std::getenv("WAM_MPEGTS_FIXTURES");
  require(root != nullptr, "MPEG-TS session fixtures are required");
  for (const char* name : {"dts-only.ts", "rejected-aac.ts", "opus.ts"}) {
    auto state = std::make_shared<GraphState>();
    state->transportPath = std::filesystem::path(root) / name;
    expect(std::filesystem::is_regular_file(state->transportPath), "required soundtrack fixture exists");
    auto session = sessionFor(&state);
    router::PlaybackRouter route;
    const auto opened = route.open({{1}, router::Route::NativeEligibleLocal, 0.0, false}, {1});
    expect(opened.action && prepare(*session, opened.action->prepare) ==
               NativeMediaSessionCommandStatus::Accepted, "real transport source accepts Prepare");
    const auto failed = waitFact<protocol::Failed>(*session, "unadmitted transport source fails startup");
    expect(failed.reason == protocol::FailureReason::Startup &&
               state->videoConfigures == 0 && state->audioConfigures == 0,
           "real transport refusal configures neither consumer");
    const auto stopping = route.onNativeFailed(failed, {2});
    expect(stopping.action && stopping.action->kind == router::ActionKind::NativeStop &&
               session->stop(stopping.action->stop) == NativeMediaSessionCommandStatus::Accepted,
           "transport refusal retires native before compatibility playback");
    const auto stopped = waitFact<protocol::Stopped>(*session, "real transport source retires");
    const auto fallback = route.onNativeStopped(stopped, {3});
    expect(fallback.action && fallback.action->kind == router::ActionKind::CreateFallback &&
               fallback.action->fallback.sourceKey == protocol::SourceKey{1},
           "unsupported transport releases mpv fallback for the same source");
  }
  for (const char* name : {"hevc-main10-pq.ts", "hevc-main10-hlg.ts"}) {
    auto state = std::make_shared<GraphState>();
    state->transportPath = std::filesystem::path(root) / name;
    auto session = sessionFor(&state);
    expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
           "real HDR source accepts Prepare");
    static_cast<void>(waitFact<protocol::Prepared>(*session, "real HDR source is admitted"));
  }
}

void testPresentationAdmissionAndFallback() {
  namespace router = media::playback_router;
  struct Case {
    media::MediaTransferFunction transfer;
    media::MediaColorPrimaries primaries;
    int rotation;
    media::MediaCodec codec;
    const char* refusal;
    const char* macos13Refusal;
  };
  constexpr const char* rotated = "PresentationRotationUnsupported";
  constexpr const char* hdr4444 = "ProRes4444OpaqueRgbHdrUnsupported";
  const Case cases[] = {
      {media::MediaTransferFunction::Pq, media::MediaColorPrimaries::Bt2020,
       0, media::MediaCodec::H264, nullptr, "HdrRequiresMacOS14"},
      {media::MediaTransferFunction::Hlg, media::MediaColorPrimaries::Bt2020,
       0, media::MediaCodec::H264, nullptr, "HdrRequiresMacOS14"},
      {media::MediaTransferFunction::Bt709, media::MediaColorPrimaries::Bt601,
       0, media::MediaCodec::H264, nullptr, nullptr},
      {media::MediaTransferFunction::Unknown, media::MediaColorPrimaries::Unknown,
       0, media::MediaCodec::H264, nullptr, nullptr},
      {media::MediaTransferFunction::Bt709, media::MediaColorPrimaries::Bt709,
       90, media::MediaCodec::H264, nullptr, nullptr},
      {media::MediaTransferFunction::Bt709, media::MediaColorPrimaries::Bt709,
       45, media::MediaCodec::H264, rotated, rotated},
      {media::MediaTransferFunction::Pq, media::MediaColorPrimaries::Bt2020,
       0, media::MediaCodec::ProRes4444, hdr4444, hdr4444},
  };
  for (const bool macos13 : {false, true}) for (const auto& entry : cases) {
    nativeLayerPredatesMacOS14ForTesting.store(macos13);
    const char* const expected = macos13 ? entry.macos13Refusal : entry.refusal;
    auto state = std::make_shared<GraphState>();
    auto source = std::make_shared<media::MediaSourceDescriptor>(*descriptor());
    auto& video = *source->tracks.front().video;
    source->tracks.front().codec = entry.codec;
    video.transferFunction = entry.transfer;
    video.colorPrimaries = entry.primaries;
    video.rotationDegrees = static_cast<std::int16_t>(entry.rotation);
    video.identityTransform = entry.rotation == 0;
    state->descriptor = source;
    const char* refusal = nativePresentationRefusal(video, entry.codec);
    require(expected != nullptr
                ? refusal && std::string(refusal) == expected
                : refusal == nullptr,
            "the track gets the exact named presentation verdict");
    auto session = sessionFor(&state);
    router::PlaybackRouter route;
    const auto opened = route.open({{1}, router::Route::NativeEligibleLocal,
                                    0.0, false}, {1});
    expect(opened.action && prepare(*session, opened.action->prepare) ==
                                  NativeMediaSessionCommandStatus::Accepted,
           "presentation session accepts router Prepare");
    if (expected != nullptr) {
      const auto failed = waitFact<protocol::Failed>(*session,
                                                   "presentation refusal fails startup");
      expect(failed.reason == protocol::FailureReason::Startup &&
                 state->videoConfigures == 0 && state->audioConfigures == 0,
             "presentation refusal precedes either consumer configuration");
      const auto stopping = route.onNativeFailed(failed, {2});
      expect(stopping.action && stopping.action->kind == router::ActionKind::NativeStop,
             "presentation failure requires native retirement");
      expect(session->stop(stopping.action->stop) == NativeMediaSessionCommandStatus::Accepted,
             "session accepts router retirement");
      const auto stopped = waitFact<protocol::Stopped>(*session, "presentation retirement completes");
      const auto fallback = route.onNativeStopped(stopped, {3});
      expect(fallback.action && fallback.action->kind == router::ActionKind::CreateFallback &&
                 fallback.action->fallback.sourceKey == protocol::SourceKey{1},
             "named presentation refusal releases mpv fallback for the same source");
    } else {
      static_cast<void>(waitFact<protocol::Prepared>(*session, "supported presentation prepares"));
      expect(state->videoConfigures == 1, "supported presentation reaches video configuration");
    }
  }
  nativeLayerPredatesMacOS14ForTesting.store(false);
}

void testUnobservedDirectRetireBarrier() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->openStatus = media::MediaSourceOpenStatus::Unsupported;
  state->quiesceFirstVideoRetire.store(true);
  state->blockFirstVideoRetire.store(true, std::memory_order_release);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "unsupported fixture accepts Prepare command");
  bool admissionRouteChoice = false;
  const protocol::Failed failed =
      waitFact<protocol::Failed>(*session, "expected post-prearm failure", &admissionRouteChoice);
  require(admissionRouteChoice, "source refusal is an admission route choice after exact retirement");
  expect(failed.reason == protocol::FailureReason::Startup,
         "post-prearm Unsupported is Startup, never UnsupportedSource");
  expect(state->videoConfigures.load() == 0 &&
             state->audioConfigures.load() == 0,
         "source Unsupported exposes no dispatcher configure");
  expect(session->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "unobserved Stop accepted");
  waitUntil([&] { return state->videoRetires.load() == 1; },
            "first video retirement reaches Quiescing");
  expect(state->audioRetires.load() == 0 && state->sourceCloses.load() == 0,
         "Quiescing video blocks audio retirement and dispatcher close");
  state->releaseFirstVideoRetire.store(true, std::memory_order_release);
  wake->video().signal(wake->video().context);
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "expected direct Stopped proof"));
  expect(state->videoPair == std::pair<media::MediaGeneration,
                                      media::MediaGeneration>{7, 9} &&
             state->audioPair == std::pair<media::MediaGeneration,
                                      media::MediaGeneration>{0, 9},
         "direct barrier exact-retires prearmed video and fresh audio");
  expect(state->sourceCloseOrder.load() > state->videoRetireOrder.load() &&
             state->sourceCloseOrder.load() >
                 state->audioRetireOrder.load(),
         "dispatcher emergency close follows both direct retire proofs");
  const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
  expect(!facts.dispatcherObservedVideo && facts.directVideoRetired &&
             facts.directAudioRetired,
         "unobserved phase is explicit in public facts");
}

void testObservedUsesDispatcherRetireOnly() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "observed fixture accepts Prepare");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "expected observed Prepared"));
  expect(state->videoConfigures.load() == 1 &&
             state->audioConfigures.load() == 1,
         "dispatcher observed both configure calls");
  expect(session->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "observed Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "expected observed Stopped"));
  expect(state->videoRetires.load() == 1 &&
             state->audioRetires.load() == 1 &&
             state->videoPair == std::pair<media::MediaGeneration,
                                          media::MediaGeneration>{7, 9} &&
             state->audioPair == std::pair<media::MediaGeneration,
                                          media::MediaGeneration>{7, 9},
         "dispatcher alone supplies both observed retire pairs");
  expect(state->sourceCloseOrder.load() < state->videoRetireOrder.load() &&
             state->sourceCloseOrder.load() <
                 state->audioRetireOrder.load(),
         "dispatcher closes source before observed consumer retirement");
  const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
  expect(facts.dispatcherObservedVideo && !facts.directVideoRetired &&
             !facts.directAudioRetired,
         "observed phase never records direct retirement");
}

void testAdmissionGateBeforeConfigure() {
  auto state = std::make_shared<GraphState>();
  // The shortfall bound is 5 s because the clock advances across
  // container-declared trailing silence, so a 5 s audio track under a 10 s
  // video sits exactly AT the bound and is admitted. This fixture must state
  // a shortfall the bound refuses, or it stops
  // exercising the duration gate at all. 3 s of audio under 10 s of video is a
  // 7 s shortfall: content that genuinely does not cover its video.
  state->descriptor = descriptor({3, 1});
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "short-audio fixture accepts command");
  const protocol::Failed failed =
      waitFact<protocol::Failed>(*session, "expected duration-gate failure");
  expect(failed.reason == protocol::FailureReason::Startup,
         "post-prearm duration rejection requires Stop");
  expect(state->videoConfigures.load() == 0 &&
             state->audioConfigures.load() == 0,
         "A/V duration gate precedes dispatcher configure");
  expect(session->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "duration rejection Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "duration rejection retires exactly"));
}

void testTerminalFailuresLatchAllLiveControls() {
  auto prepareState = std::make_shared<GraphState>();
  prepareState->descriptor = descriptor();
  prepareState->openStatus = media::MediaSourceOpenStatus::Failed;
  auto prepareSession = sessionFor(&prepareState);
  expect(prepare(*prepareSession, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failure latch Prepare accepted");
  bool admissionRouteChoice = true;
  static_cast<void>(waitFact<protocol::Failed>(
      *prepareSession, "prepare failure publishes", &admissionRouteChoice));
  expect(!admissionRouteChoice, "genuine source failure keeps the diagnostic notice");
  expect(NativeMediaSessionTestAccess::facts(*prepareSession).liveFailed &&
             prepareSession->start({{{1}, {2}}, {7}, true}) ==
                 NativeMediaSessionCommandStatus::Ignored &&
             prepareSession->setGain(0.2F) ==
                 NativeMediaSessionCommandStatus::Ignored &&
             prepareSession->setMuted(true) ==
                 NativeMediaSessionCommandStatus::Ignored,
         "prepare/runtime Failed atomically burns every live control");
  expect(prepareSession->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failed Prepare still exact-retires exposed resources");
  static_cast<void>(waitFact<protocol::Stopped>(
      *prepareSession, "failed Prepare Stopped"));

  auto startState = std::make_shared<GraphState>();
  startState->descriptor = descriptor();
  startState->failStart.store(true, std::memory_order_release);
  auto startSession = sessionFor(&startState);
  expect(prepare(*startSession, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "start failure Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *startSession, "start failure Prepared"));
  expect(startSession->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failing Start accepted");
  static_cast<void>(waitFact<protocol::Failed>(
      *startSession, "Start failure publishes"));
  expect(NativeMediaSessionTestAccess::facts(*startSession).liveFailed &&
             startSession->setRunState(
                 {{{1}, {3}}, {7}, false, 1.0}) ==
                 NativeMediaSessionCommandStatus::Ignored,
         "startup Failed latches before later run control");
  expect(startSession->stop(stopCommand(3)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "failed Start still exact-retires");
  static_cast<void>(waitFact<protocol::Stopped>(
      *startSession, "failed Start Stopped"));
}

void testCancelBeforeSourceArmAndMailboxPrecedence() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockVideoArm.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "blocked-arm Prepare accepted");
  waitUntil([&] { return state->videoArms.load() != 0; },
            "video prearm reaches deterministic barrier");
  expect(session->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop wins while prearm quiesces");
  state->releaseVideoArm.store(true);
  wake->video().signal(wake->video().context);
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "prearm Stop retires"));
  expect(state->sourceArms.load() == 0 && state->sourceOpens.load() == 0,
         "cancel-before-arm latch prevents source operation entry");

  auto factoryRaceState = std::make_shared<GraphState>();
  factoryRaceState->descriptor = descriptor();
  factoryRaceState->blockFactory.store(true);
  auto factoryRaceSession = sessionFor(&factoryRaceState);
  expect(prepare(*factoryRaceSession, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "factory-race Prepare accepted");
  waitUntil([&] { return factoryRaceState->factoryEntered.load(); },
            "factory construction enters after worker snapshot");
  expect(factoryRaceSession->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop wins while graph factory is active");
  factoryRaceState->releaseFactory.store(true);
  static_cast<void>(waitFact<protocol::Stopped>(
      *factoryRaceSession, "factory race reaches exact Stopped"));
  expect(factoryRaceState->videoArms.load() == 0 &&
             factoryRaceState->sourceArms.load() == 0,
         "post-snapshot Stop prevents video prearm and source arm");
  expect(factoryRaceState->videoPair ==
                 std::pair<media::MediaGeneration,
                           media::MediaGeneration>{0, 9} &&
             factoryRaceState->audioPair ==
                 std::pair<media::MediaGeneration,
                           media::MediaGeneration>{0, 9},
         "factory-created unexposed ports retire exactly before Stopped");

  auto armRaceState = std::make_shared<GraphState>();
  armRaceState->descriptor = descriptor();
  armRaceState->blockSourceArm.store(true);
  auto armRaceSession = sessionFor(&armRaceState);
  expect(prepare(*armRaceSession, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "source-arm race fixture accepts Prepare");
  waitUntil([&] { return armRaceState->sourceArmEntered.load(); },
            "source arm enters before operation publication");
  expect(armRaceSession->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop latches across source arm publication gap");
  armRaceState->releaseSourceArm.store(true);
  static_cast<void>(waitFact<protocol::Stopped>(
      *armRaceSession, "source-arm race reaches exact Stopped"));
  expect(armRaceState->sourceCancels.load() != 0 &&
             armRaceState->cancelledGeneration.load() == 7,
         "latched exact cancellation reaches the newly armed source");

  auto mailboxState = std::make_shared<GraphState>();
  mailboxState->descriptor = descriptor();
  auto mailboxSession = sessionFor(&mailboxState);
  expect(prepare(*mailboxSession, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "mailbox fixture accepts Prepare");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*mailboxSession).factPending; },
            "Prepared occupies capacity-one mailbox");
  expect(mailboxSession->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop supersedes occupied live mailbox");
  const auto stopped = waitFact<protocol::Stopped>(
      *mailboxSession, "Stop proof replaces unconsumed live fact");
  expect(stopped.stamp == protocol::Stamp{{1}, {2}},
         "terminal mailbox preserves exact Stop stamp");
}

void testLateFailureCannotHideStop() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "late-failure fixture accepts Prepare");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "late-failure Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "late-failure Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "late-failure Started"));
  state->blockPause.store(true);
  state->failPause.store(true);
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "blocking run state accepted");
  waitUntil([&] { return state->pauseEntered.load(); },
            "run state enters before Stop");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop accepted while live operation is blocked");
  state->releasePause.store(true);
  const protocol::Stopped stopped = waitFact<protocol::Stopped>(
      *session, "late live Failed must not replace Stopped");
  expect(stopped.stamp == protocol::Stamp{{1}, {4}},
         "late-failure race retains exact Stop stamp");
  expect(NativeMediaSessionTestAccess::facts(*session).stoppedProofPublished,
         "public terminal snapshot precedes consumable Stopped fact");
}

void testRunIntentCoalescesAcrossQuiescing() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->quiesceFirstPause.store(true);
  state->blockPause.store(true, std::memory_order_release);
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "run-coalescing Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "run-coalescing Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "run-coalescing Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "run-coalescing Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "first run intent accepted");
  waitUntil([&] { return state->pauseEntered.load(std::memory_order_acquire); },
            "first run intent enters the exact audio callback");
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "newer run intent replaces behind quiescing command");
  state->releasePause.store(true, std::memory_order_release);
  waitUntil(
      [&] {
        const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
        return facts.appliedRunStateStamp == protocol::Stamp{{1}, {4}} &&
               facts.appliedPaused;
      },
      "newer queued run intent is self-rearmed and applied");
  const NativeMediaSessionRunStateApplied applied =
      waitFact<NativeMediaSessionRunStateApplied>(
          *session, "latest coalesced run acknowledgement is durable");
  expect(applied.command.stamp == protocol::Stamp{{1}, {4}} &&
             applied.command.paused && state->pauseCalls.load() == 2,
         "superseded A is never retried or acknowledged before B");
  const NativeMediaSessionFacts runFacts = NativeMediaSessionTestAccess::facts(*session);
  expect(runFacts.requestedRunStateStamp == protocol::Stamp{{1}, {4}} &&
             runFacts.issuedRunStateStamp == protocol::Stamp{{1}, {4}} &&
             runFacts.appliedRunStateStamp == protocol::Stamp{{1}, {4}},
         "requested, issued, and physical run stages converge on B");
  expect(session->stop(stopCommand(5)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "run-coalescing Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "run-coalescing Stopped"));
}

void testWakeClearBeforeDrainPreservesLateRun() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-race Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "wake-race Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-race Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "wake-race Started"));

  std::atomic<bool> commandDrainDone{false};
  std::atomic<bool> releaseDrain{false};
  NativeMediaSessionTestAccess::installCommandDrainBarrier(
      *session, &commandDrainDone, &releaseDrain);
  // Wake an already-blocked pass. The barrier stops that pass after the wake
  // gates are clear and after its empty public-command drain has completed.
  wake->video().signal(wake->video().context);
  waitUntil([&] { return commandDrainDone.load(std::memory_order_acquire); },
            "worker clears wake gates and completes an empty command drain");
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "run B is accepted after the current command drain");
  releaseDrain.store(true, std::memory_order_release);

  const NativeMediaSessionRunStateApplied applied =
      waitFact<NativeMediaSessionRunStateApplied>(
          *session, "late run B owns a preserved follow-up wake");
  expect(applied.command.stamp == protocol::Stamp{{1}, {3}} &&
             !applied.command.paused &&
             state->pauseCalls.load(std::memory_order_acquire) == 1,
         "clear-before-drain handshake applies and acknowledges run B");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-race Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "wake-race Stopped"));
}

void testWakeConsumeRaceAbsorbsRunIntoCurrentDrain() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-consume Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "wake-consume Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-consume Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "wake-consume Started"));

  std::atomic<bool> tokenConsumed{false};
  std::atomic<bool> releaseGateClear{false};
  NativeMediaSessionTestAccess::installWakeConsumeBarrier(
      *wake, &tokenConsumed, &releaseGateClear);
  wake->video().signal(wake->video().context);
  waitUntil([&] { return tokenConsumed.load(std::memory_order_acquire); },
            "worker consumes a token before clearing its wake gates");
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "run B publishes between token consume and gate exchange");
  releaseGateClear.store(true, std::memory_order_release);

  const NativeMediaSessionRunStateApplied applied =
      waitFact<NativeMediaSessionRunStateApplied>(
          *session, "consume-race run B is absorbed into the current drain");
  expect(applied.command.stamp == protocol::Stamp{{1}, {3}} &&
             !applied.command.paused &&
             state->pauseCalls.load(std::memory_order_acquire) == 1,
         "post-consume acquire applies and acknowledges run B");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "wake-consume Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "wake-consume Stopped"));
}

void testVideoDeadlineDoesNotWaitForAudioCallback() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->expireVideoDeadline = true;
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake, true, true);
  expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
         "deadline fixture prepares");
  static_cast<void>(waitFact<protocol::Prepared>(*session, "deadline Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
         "deadline fixture starts paused");
  static_cast<void>(waitFact<protocol::Started>(*session, "deadline Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) == NativeMediaSessionCommandStatus::Accepted,
         "deadline fixture runs");
  static_cast<void>(waitFact<NativeMediaSessionRunStateApplied>(*session, "deadline running"));
  const auto due = std::chrono::duration_cast<std::chrono::nanoseconds>(
      (std::chrono::steady_clock::now() + std::chrono::milliseconds(100)).time_since_epoch()).count();
  state->videoDueHostTicks.store(due, std::memory_order_release);
  wake->video().signal(wake->video().context);
  waitUntil([&] {return state->videoDeadlineExpired.load(std::memory_order_acquire);},
            "video deadline wakes an audio-authoritative worker without an audio callback");
  expect(session->stop(stopCommand(4)) == NativeMediaSessionCommandStatus::Accepted,
         "deadline fixture stops");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "deadline Stopped"));
}

void testVideoDueHintPublishesSharedDeadline() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "video-due fixture Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "video-due fixture Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "video-due fixture Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "video-due fixture Started"));

  state->videoDueHostTicks.store(42'000, std::memory_order_release);
  wake->video().signal(wake->video().context);
  waitUntil(
      [&] {
        return NativeMediaSessionTestAccess::videoDueHostTicks(*wake) ==
               42'000;
      },
      "worker publishes the exact future video deadline to AudioUnit");

  state->videoDueHostTicks.store(0, std::memory_order_release);
  wake->video().signal(wake->video().context);
  waitUntil(
      [&] {
        return NativeMediaSessionTestAccess::videoDueHostTicks(*wake) == 0;
      },
      "worker clears the shared video deadline when no frame is due");
  expect(session->stop(stopCommand(3)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "video-due fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "video-due fixture Stopped"));
}

void testMetricsReportRequestedRate() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->sampledClockRate.store(1.0001);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  session->setMetricsEnabled(true);
  expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
         "metrics fixture prepares");
  static_cast<void>(waitFact<protocol::Prepared>(*session, "metrics Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
         "metrics fixture starts");
  static_cast<void>(waitFact<protocol::Started>(*session, "metrics Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) == NativeMediaSessionCommandStatus::Accepted,
         "metrics applies a valid paused clock");
  waitUntil([&] { return state->clockCurrent.load(); }, "metrics run state applies");
  wake->video().signal(wake->video().context);
  waitUntil([&] { return session->metrics().clockValid; }, "metrics publishes a clock");
  expect(session->metrics().clockRate == 1.0,
         "metrics reports the requested rate, preserving drift in the scheduling clock");
  // A rate change while the clock already runs reaches the stretch stage
  // without re-anchoring the clock, whose own state rate (this fixture's
  // requestedRate 1.0) therefore stays stale. The metric must follow the
  // transport rate the audio route accepted instead.
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.5}) == NativeMediaSessionCommandStatus::Accepted,
         "metrics fixture changes rate");
  waitUntil([&] {
    wake->video().signal(wake->video().context);
    return session->metrics().clockRate == 1.5;
  }, "metrics reports a rate changed while the clock runs");
  expect(session->stop(stopCommand(5)) == NativeMediaSessionCommandStatus::Accepted,
         "metrics fixture stops");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "metrics Stopped"));
}

// A metrics read has no side effect, and the seek watchdog's reason keeps
// publication running after a host stream turns its own reason off.
void testMetricsReasonsAreIndependent() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  static_cast<void>(session->metrics());
  expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
         "metrics-reason fixture prepares");
  static_cast<void>(waitFact<protocol::Prepared>(*session, "metrics-reason Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
         "metrics-reason fixture starts");
  static_cast<void>(waitFact<protocol::Started>(*session, "metrics-reason Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) == NativeMediaSessionCommandStatus::Accepted,
         "metrics-reason run state accepted");
  waitUntil([&] { return state->clockCurrent.load(); }, "metrics-reason run state applies");
  for (int pass = 0; pass < 20; ++pass) {
    wake->video().signal(wake->video().context);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  expect(!session->metrics().clockValid,
         "reading metrics never arms worker publication");
  session->setMetricsEnabled(true);
  session->setSeekMetricsEnabled(true);
  session->setMetricsEnabled(false);
  wake->video().signal(wake->video().context);
  waitUntil([&] { return session->metrics().clockValid; },
            "the seek reason keeps publication armed after the host turns metrics off");
  expect(session->stop(stopCommand(4)) == NativeMediaSessionCommandStatus::Accepted,
         "metrics-reason fixture stops");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "metrics-reason Stopped"));
}

void testGainMuteAndExactProofObservations() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);

  expect(session->setGain(0.25F) ==
             NativeMediaSessionCommandStatus::Accepted &&
             session->setGain(0.75F) ==
                 NativeMediaSessionCommandStatus::Accepted &&
             session->setMuted(true) ==
                 NativeMediaSessionCommandStatus::Accepted,
         "gain and mute intents are accepted before lazy graph creation");
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "proof fixture accepts Prepare");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "proof fixture Prepared"));
  waitUntil(
      [&] {
        return state->gainCalls.load(std::memory_order_acquire) == 1 &&
               state->muteCalls.load(std::memory_order_acquire) == 1;
      },
      "latest gain and mute reach the audio owner");
  expect(state->lastGain.load(std::memory_order_acquire) == 0.75F &&
             state->lastMuted.load(std::memory_order_acquire),
         "pre-graph controls coalesce to their latest independent values");

  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "proof fixture Start accepted");
  const protocol::Started started =
      waitFact<protocol::Started>(*session, "proof fixture Started");
  expect(started.drawBaseline == 0,
         "Started baseline begins in tracked output event-sequence domain");
  state->clockPosition.store(2.5, std::memory_order_release);
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "paused physical state accepted");

  std::optional<NativeMediaSessionRunStateApplied> pausedAck;
  std::optional<protocol::AudioClockProof> pausedClock;
  for (std::uint64_t attempt = 0;
       attempt != 2'000'000 &&
       (!pausedAck.has_value() || !pausedClock.has_value());
       ++attempt) {
    NativeMediaSessionObservations observations =
        session->takeObservations();
    if (observations.runStateApplied.has_value()) {
      pausedAck = observations.runStateApplied;
    }
    if (observations.audioClock.has_value()) {
      pausedClock = observations.audioClock;
    }
    std::this_thread::yield();
  }
  require(pausedAck.has_value() &&
             pausedAck->command.stamp == protocol::Stamp{{1}, {3}} &&
             pausedClock.has_value() && protocol::valid(*pausedClock) &&
             pausedClock->stamp == protocol::Stamp{{1}, {3}} &&
             pausedClock->generation == protocol::Generation{7} &&
             pausedClock->anchor.value != 0 &&
             pausedClock->positionSeconds == 2.5 && pausedClock->paused,
         "paused acknowledgement carries only an exact current clock proof");

  expect(session->setRunState({{{1}, {4}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "running physical state accepted");
  const NativeMediaSessionRunStateApplied runningAck =
      waitFact<NativeMediaSessionRunStateApplied>(
          *session, "running state acknowledgement is durable");
  expect(runningAck.command.stamp == protocol::Stamp{{1}, {4}} &&
             !runningAck.command.paused,
         "running acknowledgement echoes the physical command");
  require(!session->takeObservations().audioClock.has_value(),
         "a running clock can never manufacture paused AudioClockProof");

  {
    std::lock_guard lock(state->videoEventMutex);
    state->videoEvent = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameDrawn,
        41,
        NativeTrackedFrameSequence{1},
        7,
        FrameTiming{CMTimeMake(5, 2), CMTimeMake(1, 30), 7, false}};
  }
  wake->video().signal(wake->video().context);
  const NativeMediaSessionObservations draw = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& observations) {
        return observations.videoDraw.has_value();
      },
      "real tracked FrameDrawn becomes a proof observation");
  expect(draw.videoDraw->stamp == protocol::Stamp{{1}, {4}} &&
             draw.videoDraw->generation == protocol::Generation{7} &&
             draw.videoDraw->drawSequence == 41 &&
             draw.videoDraw->drawSequence > started.drawBaseline &&
             draw.videoDraw->frameStartSeconds == 2.5 &&
             draw.videoDraw->frameDurationSeconds == (1.0 / 30.0),
         "draw proof uses eventSequence and the current physical command");

  expect(session->stop(stopCommand(5)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "proof fixture Stop accepted");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "proof fixture Stopped"));
}

void testExhaustionStopsAudioBeforeOneEnded() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->quiesceFirstAudioStop.store(true, std::memory_order_release);
  state->blockFirstAudioStop.store(true, std::memory_order_release);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS fixture Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(*session,
                                                  "EOS fixture Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS fixture Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "EOS fixture Started"));
  auto endingPreviewTarget = session->preflightPreviewTarget(2.0);
  require(endingPreviewTarget.has_value(),
         "active EOS fixture admits a preview token before exhaustion");

  // Exhaust the dispatcher before the first run issue. The later physical
  // command must not leave a blocking acknowledgement in front of Ended.
  state->blockCapacity.store(false, std::memory_order_release);
  wake->video().signal(wake->video().context);
  state->clockPosition.store(9.75, std::memory_order_release);
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS fixture latest live command accepted");
  waitUntil(
      [&] {
        return state->audioStopCalls.load(std::memory_order_acquire) == 1;
      },
      "dispatcher Exhausted drives the first audio Stop attempt");
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "latest live stamp coalesces atomically while ending quiesces");
  const NativeMediaSessionFacts endingFacts = NativeMediaSessionTestAccess::facts(*session);
  expect(endingFacts.ending &&
             endingFacts.requestedRunStateStamp ==
                 protocol::Stamp{{1}, {4}} &&
             endingFacts.issuedRunStateStamp != protocol::Stamp{{1}, {4}} &&
             endingFacts.appliedRunStateStamp != protocol::Stamp{{1}, {4}},
         "ending accepts the stamp without issuing another child mutation");
  const protocol::PreviewFrame endedPreview = {
      {{1}, {5}}, {7}, {9}, {1}, 2.0};
  require(!session->preflightPreviewTarget(2.0).has_value() &&
             session->preparePreviewHandoff() ==
                 NativeMediaSessionCommandStatus::Ignored &&
             session->previewFrame(endedPreview,
                                   std::move(*endingPreviewTarget)) ==
                 NativePreviewFrameRequestStatus::Closed &&
             state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "transitional ending remains closed until Ended is fully published");
  const NativeMediaSessionObservations endingObservations =
      session->takeObservations();
  require(!endingObservations.lifecycle.has_value() &&
             !endingObservations.runStateApplied.has_value() &&
             !endingObservations.audioClock.has_value() &&
             !endingObservations.videoDraw.has_value(),
         "ending supersedes every outstanding run acknowledgement and proof");
  state->releaseFirstAudioStop.store(true, std::memory_order_release);
  wake->audio().signal(wake->audio().context);
  const protocol::Ended ended =
      waitFact<protocol::Ended>(*session, "audio Stop Done publishes Ended");
  expect(ended.stamp == protocol::Stamp{{1}, {4}} &&
             ended.generation == protocol::Generation{7} &&
             ended.finalPositionSeconds == 9.75 &&
             state->audioStopCalls.load(std::memory_order_acquire) == 2,
         "Ended echoes latest accepted live stamp after audio Stop Done");
  const NativeMediaSessionFacts endedFacts = NativeMediaSessionTestAccess::facts(*session);
  expect(endedFacts.ending && endedFacts.endedProofPublished &&
             endedFacts.ownership ==
                 NativeMediaSessionOwnershipPhase::DispatcherObserved &&
             state->videoRetires.load() == 0 &&
             state->sourceCloses.load() == 0,
         "natural end retains dispatcher, final video frame, and ownership");
  expect(session->setRunState({{{1}, {5}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Ignored &&
             session->setGain(0.2F) ==
                 NativeMediaSessionCommandStatus::Ignored &&
             session->setMuted(false) ==
                 NativeMediaSessionCommandStatus::Ignored,
         "live controls are inert after the Ended latch");
  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "fully published Ended admits preview prewarm");
  waitUntil(
      [&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
      "Ended preview lane prewarms from retained source ownership");
  expect(state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "Ended preview skips the already-drained main consumer quiesce");
  auto endedPreviewTarget = session->preflightPreviewTarget(2.0);
  require(endedPreviewTarget.has_value() &&
             session->previewFrame(endedPreview,
                                   std::move(*endedPreviewTarget)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "Ended accepts exact preview lineage without reviving playback");
  const NativeMediaSessionObservations endedPreviewObservations =
      waitObservations(
          *session,
          [](const NativeMediaSessionObservations& observations) {
            return observations.previewPresented.has_value();
          },
          "Ended preview reaches real presentation");
  require(endedPreviewObservations.previewPresented.has_value() &&
             protocol::previewPresentedMatches(
                 endedPreview,
                 *endedPreviewObservations.previewPresented) &&
             NativeMediaSessionTestAccess::facts(*session).ending &&
             NativeMediaSessionTestAccess::facts(*session).endedProofPublished &&
             state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "Ended preview preserves EOS ownership while presenting the target");
  state->blockCapacity.store(true, std::memory_order_release);
  const auto replayTarget = session->preflightCommitTarget(secondsTime(2.0));
  require(replayTarget.has_value(),
         "Ended session retains a fresh exact seek target");
  const protocol::CommitSeek replay = {
      {{1}, {6}}, {7}, {8}, {9}, {2}, 2.0};
  state->beginCommitLifecycle(replay.targetGeneration.value);
  const std::uint64_t startsBeforeReplay =
      state->audioStartCalls.load(std::memory_order_acquire);
  expect(session->commitSeek(replay, *replayTarget) ==
             NativeMediaSessionCommandStatus::Accepted,
         "CommitSeek follows the presented Ended preview and revives the "
         "retained dispatcher");
  publishCommitDraw(*state, 8, 1, 2.0);
  wake->video().signal(wake->video().context);
  const protocol::CommitReady replayReady = waitFact<protocol::CommitReady>(
      *session, "Ended CommitSeek reaches exact target readiness");
  expect(protocol::commitReadyMatches(
             replay, replayTarget->exact(), replayTarget->drawBaseline(),
             replayReady) &&
             NativeMediaSessionTestAccess::facts(*session).generation == 8 && !NativeMediaSessionTestAccess::facts(*session).ending &&
             !NativeMediaSessionTestAccess::facts(*session).endedProofPublished &&
             state->audioPhysicallyStarted.load(std::memory_order_acquire) &&
             state->audioStartedGeneration.load(std::memory_order_acquire) ==
                 8,
         "Ended CommitReady installs target generation with audio running and "
         "clears EOS gates");
  expectExactCommitLifecycle(
      state->finishCommitLifecycle(),
      "Ended replay flushes before one target start, then pause and proofs");
  expect(state->audioStartCalls.load(std::memory_order_acquire) ==
             startsBeforeReplay + 1,
         "Ended CommitSeek restarts stopped audio exactly once before Ready");
  expect(session->stop({{{1}, {7}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "revived Ended ownership still requires exact Stop");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "Ended fixture Stopped"));
}

// The device goes on in silence for half a second after the last sound, for a
// loop or Space. Then it is stopped, unless playback has gone on.
void testTheDeviceStopsSoonAfterTheEnd() {
  using Clock = std::chrono::steady_clock;
  for (const char* then : {"nothing", "short sound", "seek", "close"}) {
    const bool shortSound = then == std::string_view("short sound");
    auto state = std::make_shared<GraphState>();
    auto media = *descriptor();
    for (auto& track : media.tracks) {
      if (track.audio && shortSound) track.duration = {9, 1};
    }
    state->descriptor = std::make_shared<media::MediaSourceDescriptor>(std::move(media));
    state->observePauseSuspend = true;
    std::shared_ptr<NativeMediaSessionWake> wake;
    auto session = sessionFor(&state, &wake, true, true);
    expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
           "end fixture Prepare accepted");
    static_cast<void>(waitFact<protocol::Prepared>(*session, "end fixture Prepared"));
    expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
           "end fixture Start accepted");
    static_cast<void>(waitFact<protocol::Started>(*session, "end fixture Started"));
    state->blockCapacity.store(false, std::memory_order_release);
    state->clockPosition.store(9.75, std::memory_order_release);
    wake->video().signal(wake->video().context);
    expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
               NativeMediaSessionCommandStatus::Accepted,
           "end fixture plays");
    static_cast<void>(waitFact<protocol::Ended>(*session, "end fixture Ended"));
    const auto ended = Clock::now();
    expect(state->audioStopsKeepingDevice.load() == 1 &&
               (shortSound || state->audioStopCalls.load() == 1),
           "an end leaves the device running");
    if (then == std::string_view("close")) {
      expect(session->stop({{{1}, {4}}, {8}}) == NativeMediaSessionCommandStatus::Accepted,
             "a session can be closed during the silence");
      static_cast<void>(waitFact<protocol::Stopped>(*session, "end fixture Stopped"));
      continue;
    }
    if (then == std::string_view("seek")) {
      state->blockCapacity.store(true, std::memory_order_release);
      auto target = session->preflightCommitTarget(secondsTime(2.0));
      require(target.has_value(), "an ended session can be sought");
      expect(session->commitSeek({{{1}, {4}}, {7}, {8}, {9}, {2}, 2.0}, *target) ==
                 NativeMediaSessionCommandStatus::Accepted,
             "the seek is accepted");
      publishCommitDraw(*state, 8, 1, 2.0);
      wake->video().signal(wake->video().context);
      static_cast<void>(waitFact<protocol::CommitReady>(*session, "the seek arrives"));
      expect(session->setRunState({{{1}, {5}}, {8}, false, 1.0}) ==
                 NativeMediaSessionCommandStatus::Accepted,
             "and plays");
      std::this_thread::sleep_for(std::chrono::milliseconds(700));
      wake->video().signal(wake->video().context);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      expect(state->audioStopCalls.load() == 1 &&
                 state->audioPhysicallyStarted.load(std::memory_order_acquire),
             "playback that goes on keeps the device");
    } else {
      waitUntil([&] { return state->audioStopCalls.load() == 2; }, "the device is stopped");
      const auto after = std::chrono::duration<double>(Clock::now() - ended).count();
      expect(shortSound ? after < 0.3 : after > 0.4,
             "half a second after the last sound: " + std::to_string(after));
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      expect(state->audioStopCalls.load() == 2 && state->audioStopsKeepingDevice.load() == 1,
             "and only once");
    }
  }
}

// A file without sound, started and paused, whose only picture is on screen and
// whose source and decoder have nothing left.
struct OnTheLastPicture {
  std::shared_ptr<GraphState> state = std::make_shared<GraphState>();
  std::shared_ptr<NativeMediaSessionWake> wake;
  std::unique_ptr<NativeMediaSession> session;

  explicit OnTheLastPicture(media::MediaTime pictureEnd) {
    state->descriptor = descriptor({10, 1}, false);
    state->lastPictureEnd = pictureEnd;
    session = sessionFor(&state, &wake, true, true);
    expect(prepare(*session, prepareCommand(0.0)) == NativeMediaSessionCommandStatus::Accepted,
           "silent fixture Prepare accepted");
    static_cast<void>(waitFact<protocol::Prepared>(*session, "silent fixture Prepared"));
    expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
           "silent fixture Start accepted");
    static_cast<void>(waitFact<protocol::Started>(*session, "silent fixture Started"));
    state->blockCapacity.store(false, std::memory_order_release);
    for (int i = 0; i != 10; ++i) {
      wake->video().signal(wake->video().context);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(!NativeMediaSessionTestAccess::facts(*session).ending,
           "paused on its last picture a file has not ended");
  }
};

// Without sound nothing is heard to the end: the last picture is given to the
// screen, and the file has ended when that picture has been shown for as long
// as it lasts. A loop cut it short, and so did the next file of a queue.
void testAFileWithoutSoundEndsWithItsLastPicture() {
  using Clock = std::chrono::steady_clock;
  for (const int rate : {24, 30, 60}) {
    OnTheLastPicture last({1, rate});
    const auto plays = Clock::now();
    expect(last.session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
               NativeMediaSessionCommandStatus::Accepted,
           "silent fixture plays");
    const auto ended = waitFact<protocol::Ended>(*last.session, "silent fixture Ended");
    const double shown = std::chrono::duration<double>(Clock::now() - plays).count();
    expect(shown >= 1.0 / rate, "the last picture is shown for its whole time at " +
                                    std::to_string(rate) + " fps: " + std::to_string(shown * 1000) + " ms");
    expect(ended.finalPositionSeconds == 1.0 / rate, "and the file ends where that picture does");
  }
}

// The picture lane is as drained there as after an end.
void testADragFromTheLastPictureWithoutSound() {
  OnTheLastPicture last({1, 30});
  expect(last.session->preparePreviewHandoff() == NativeMediaSessionCommandStatus::Accepted,
         "a drag can begin on the last picture");
  waitUntil([&] { return NativeMediaSessionTestAccess::facts(*last.session).previewHandoffReady; },
            "its preview lane gets ready");
  expect(last.state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "the drained picture lane is not asked to hand over");
  auto target = last.session->preflightPreviewTarget(2.0);
  require(target.has_value() &&
              last.session->previewFrame({{{1}, {3}}, {7}, {9}, {1}, 2.0}, std::move(*target)) ==
                  NativePreviewFrameRequestStatus::Accepted,
          "the drag asks for a picture");
  static_cast<void>(waitObservations(
      *last.session,
      [](const NativeMediaSessionObservations& seen) { return seen.previewPresented.has_value(); },
      "and gets it"));
}

// A commit that lands inside the last frame's presentation interval. Media
// exhaustion arriving between CommitReady and the Router's promised
// post-commit SetRunState must not latch Ended inside the handshake: Ended
// would carry the stale CommitSeek stamp (dropped by endedMatches), and the
// promised run command would be answered Ignored, which the owner escalates to
// a Protocol failure and an mpv fallback. The public commit handshake holds
// ReadyAwaitingRun until that run command lands. If ending latched early, this
// fails three ways at once -- ending latches, the run command is refused, and
// the lifecycle fact that arrives is not the Ended this test waits for.
void testNearEndCommitHoldsEndingUntilItsRunStateLands() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  // Backpressure keeps the dispatcher fed until the fixture chooses the exact
  // moment media runs out.
  state->blockCapacity.store(true, std::memory_order_release);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "near-EOF commit Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "near-EOF commit Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "near-EOF commit Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "near-EOF commit Started"));

  // A quarter second short of the ten-second timeline, exactly representable
  // both as a MediaTime and in the fake video proof's 600 Hz timescale. The
  // shipping defect was reached with a target inside the final frame's
  // presentation interval, but the sub-frame arithmetic is not what breaks:
  // what breaks is exhaustion arriving between CommitReady and the run
  // command the commit protocol promises, and any near-end commit can lose
  // that race. The end-to-end matrix covers the exact 39.984375 case.
  constexpr double kNearTimelineEnd = 9.75;
  const auto target = session->preflightCommitTarget(secondsTime(kNearTimelineEnd));
  require(target.has_value(),
         "a near-end commit target is exactly representable");
  if (!target.has_value()) {
    return;
  }
  const protocol::CommitSeek commit = commitCommand(3, 8, kNearTimelineEnd);
  state->beginCommitLifecycle(commit.targetGeneration.value);
  expect(session->commitSeek(commit, *target) ==
             NativeMediaSessionCommandStatus::Accepted,
         "near-EOF CommitSeek accepted");
  publishCommitDraw(*state, 8, 1, kNearTimelineEnd);
  wake->video().signal(wake->video().context);
  const protocol::CommitReady ready = waitFact<protocol::CommitReady>(
      *session, "near-EOF commit publishes exact readiness");
  expect(protocol::commitReadyMatches(commit, target->exact(), target->drawBaseline(), ready) &&
             NativeMediaSessionTestAccess::facts(*session).generation == 8,
         "near-EOF CommitReady installs the target generation");
  expectExactCommitLifecycle(
      state->finishCommitLifecycle(),
      "near-EOF commit flushes before one target start, then pause and proofs");

  // The handshake is open: CommitReady has been taken and the Router has not
  // yet issued the run command it promises. Media runs out right here.
  state->clockPosition.store(kNearTimelineEnd, std::memory_order_release);
  state->blockCapacity.store(false, std::memory_order_release);
  const std::uint64_t stopsBeforeExhaustion =
      state->audioStopCalls.load(std::memory_order_acquire);
  bool heldThroughout = true;
  const auto holdUntil =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
  while (std::chrono::steady_clock::now() < holdUntil) {
    wake->video().signal(wake->video().context);
    wake->audio().signal(wake->audio().context);
    const NativeMediaSessionFacts facts = NativeMediaSessionTestAccess::facts(*session);
    if (facts.ending || facts.endedProofPublished || facts.liveFailed) {
      heldThroughout = false;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  require(heldThroughout,
         "exhaustion inside the commit handshake does not latch ending");
  expect(state->audioStopCalls.load(std::memory_order_acquire) ==
             stopsBeforeExhaustion,
         "held ending never begins its audio Stop while the handshake is open");

  // The promised post-commit run command. Pre-fix the ending latch had already
  // captured the CommitSeek stamp, so this was answered Ignored.
  expect(session->setRunState({{{1}, {4}}, {8}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "the promised post-commit SetRunState is accepted, not ignored");

  // Only now may ending latch, and it must carry the run command's stamp --
  // the one the Router is actually waiting on -- so endedMatches admits it.
  const protocol::Ended ended = waitFact<protocol::Ended>(
      *session, "the completed handshake releases a clean Ended");
  expect(ended.stamp == protocol::Stamp{{1}, {4}} &&
             ended.generation == protocol::Generation{8} &&
             ended.finalPositionSeconds == kNearTimelineEnd,
         "Ended echoes the post-commit run stamp on the committed generation");
  const NativeMediaSessionFacts endedFacts = NativeMediaSessionTestAccess::facts(*session);
  expect(endedFacts.ending && endedFacts.endedProofPublished &&
             !endedFacts.liveFailed,
         "the near-EOF commit ends the session without a live failure");
  expect(session->stop({{{1}, {5}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "near-EOF ended ownership still retires on an exact Stop");
  static_cast<void>(
      waitFact<protocol::Stopped>(*session, "near-EOF commit Stopped"));
}

void testStopWinsEndedPreviewPresentationCompletion() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  prepareStartedPausedForPreview(*session);

  state->clockPosition.store(9.5, std::memory_order_release);
  state->blockCapacity.store(false, std::memory_order_release);
  wake->video().signal(wake->video().context);
  const protocol::Ended ended = waitFact<protocol::Ended>(
      *session, "ended-preview Stop fixture publishes Ended");
  expect(ended.stamp == protocol::Stamp{{1}, {3}} &&
             ended.generation == protocol::Generation{7},
         "ended-preview Stop fixture retains active lineage");

  expect(session->preparePreviewHandoff() ==
             NativeMediaSessionCommandStatus::Accepted,
         "ended-preview Stop fixture prewarms");
  waitUntil(
      [&] { return NativeMediaSessionTestAccess::facts(*session).previewHandoffReady; },
      "ended-preview Stop fixture lane becomes ready");
  expect(state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "ended-preview Stop fixture never re-quiesces EOS video");

  std::atomic<bool> completionEntered{false};
  std::atomic<bool> completionRelease{false};
  NativeMediaSessionTestAccess::installPreviewCompletionBarrier(
      *session, NativeMediaSessionTestPreviewCompletionPoint::TakePresented,
      &completionEntered, &completionRelease);
  auto target = session->preflightPreviewTarget(2.5);
  const protocol::PreviewFrame preview = {
      {{1}, {4}}, {7}, {71}, {1}, 2.5};
  require(target.has_value() &&
             session->previewFrame(preview, std::move(*target)) ==
                 NativePreviewFrameRequestStatus::Accepted,
         "ended-preview Stop fixture admits one exact frame");
  waitUntil(
      [&] { return completionEntered.load(std::memory_order_acquire); },
      "ended preview child returns before completion transaction");

  expect(session->stop({{{1}, {5}}, {9}}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop linearizes after ended preview child return");
  completionRelease.store(true, std::memory_order_release);
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "Stop retires ended preview ownership"));
  const NativeMediaSessionFacts stoppedFacts = NativeMediaSessionTestAccess::facts(*session);
  const NativeMediaSessionObservations stoppedObservations =
      session->takeObservations();
  require(!stoppedFacts.previewHandoffPending &&
             !stoppedFacts.previewHandoffReady &&
             !stoppedFacts.previewPending &&
             !stoppedFacts.previewPresentedPending &&
             !stoppedObservations.previewPresented.has_value() &&
             state->previewStops.load(std::memory_order_acquire) != 0 &&
             state->previewQuiesces.load(std::memory_order_acquire) == 0,
         "late ended-preview completion cannot resurrect after exact Stop");
}

// M7 (docs/invariants.md). The Router mints a newer run-state serial (a speed,
// pause or pitch change) after the worker publishes Ended but before the owner
// drains it. The session answers that command Ignored, so the Ended it still
// holds must carry the newer stamp: the Router matches Ended exactly and would
// otherwise discard it as stale, and EOF would never reach the controller.
void testUndrainedEndedTakesNewerRunStamp() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  prepareStartedPausedForPreview(*session);

  state->clockPosition.store(9.5, std::memory_order_release);
  state->blockCapacity.store(false, std::memory_order_release);
  wake->video().signal(wake->video().context);
  waitUntil(
      [&] {
        const NativeMediaSessionFacts facts =
            NativeMediaSessionTestAccess::facts(*session);
        return facts.endedProofPublished && facts.factPending;
      },
      "undrained-Ended fixture holds Ended in the outbox");
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.5}) ==
             NativeMediaSessionCommandStatus::Ignored,
         "a run command after Ended stays inert");
  const protocol::Ended ended = waitFact<protocol::Ended>(
      *session, "undrained-Ended fixture publishes Ended");
  expect(ended.stamp == protocol::Stamp{{1}, {4}} &&
             ended.generation == protocol::Generation{7} &&
             ended.finalPositionSeconds == 9.5,
         "undrained Ended carries the newer run stamp the Router minted");
  expect(session->setRunState({{{1}, {5}}, {7}, true, 1.0}) ==
                 NativeMediaSessionCommandStatus::Ignored &&
             !NativeMediaSessionTestAccess::facts(*session).factPending,
         "a drained Ended is not republished by a later command");
  expect(session->stop(stopCommand(6)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "undrained-Ended fixture Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "undrained-Ended fixture retires"));
}

void testStopPrecedesQuiescingNaturalEnd() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->quiesceFirstAudioStop.store(true, std::memory_order_release);
  state->blockFirstAudioStop.store(true, std::memory_order_release);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS/Stop race Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "EOS/Stop race Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS/Stop race Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "EOS/Stop race Started"));
  state->blockCapacity.store(false, std::memory_order_release);
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "EOS/Stop race run accepted");
  wake->video().signal(wake->video().context);
  waitUntil(
      [&] {
        return state->audioStopCalls.load(std::memory_order_acquire) == 1;
      },
      "EOS/Stop race reaches quiescing audio Stop");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "exact Stop wins while natural-end audio is quiescing");
  state->releaseFirstAudioStop.store(true, std::memory_order_release);
  wake->audio().signal(wake->audio().context);
  const protocol::Stopped stopped = waitFact<protocol::Stopped>(
      *session, "Stop suppresses Ended and retires exactly");
  expect(stopped.stamp == protocol::Stamp{{1}, {4}} &&
             !NativeMediaSessionTestAccess::facts(*session).endedProofPublished,
         "Stop precedence permits only the exact Stopped terminal fact");
}

void testStopAcceptedBeforeLiveIssuePreventsMutation() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "issue-race Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "issue-race Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "issue-race Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "issue-race Started"));

  std::atomic<bool> issueEntered{false};
  std::atomic<bool> issueRelease{false};
  NativeMediaSessionTestAccess::installLiveIssueBarrier(
      *session, &issueEntered, &issueRelease);
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "issue-race run accepted");
  waitUntil([&] { return issueEntered.load(std::memory_order_acquire); },
            "worker pauses before live-issue linearization");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop accepts before child issue permit");
  issueRelease.store(true, std::memory_order_release);
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "issue-race exact Stopped"));
  expect(state->pauseCalls.load(std::memory_order_acquire) == 0,
         "Stop accepted first prevents the pending child mutation");
}

void testPendingAtStartSetsBaselineAndPreRunDrawRetains() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "pending-draw Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "pending-draw Prepared"));
  {
    std::lock_guard lock(state->videoEventMutex);
    state->pendingVideoEvent = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameDrawn,
        40,
        NativeTrackedFrameSequence{1},
        7,
        FrameTiming{CMTimeMake(2, 1), CMTimeMake(1, 30), 7, false}};
  }
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "pending-draw Start accepted");
  const protocol::Started started = waitFact<protocol::Started>(
      *session, "pending-draw Started");
  expect(started.drawBaseline == 40,
         "pending output event is included in the Start baseline");
  wake->video().signal(wake->video().context);
  std::this_thread::yield();
  require(!session->takeObservations().videoDraw.has_value(),
         "pre-Start pending draw can never masquerade as post-Start proof");

  {
    std::lock_guard lock(state->videoEventMutex);
    state->videoEvent = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameDrawn,
        41,
        NativeTrackedFrameSequence{2},
        7,
        FrameTiming{CMTimeMake(5, 2), CMTimeMake(1, 30), 7, false}};
  }
  wake->video().signal(wake->video().context);
  waitUntil(
      [&] {
        return state->lastOutputEventSequence.load(
                   std::memory_order_acquire) >= 41;
      },
      "post-Start draw enters the retained session slot before run");
  require(!session->takeObservations().videoDraw.has_value(),
         "post-Start draw waits while no run command is physically applied");
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "pending proof run accepted");
  std::optional<NativeMediaSessionRunStateApplied> runApplied;
  std::optional<protocol::VideoDrawProof> drawProof;
  for (std::uint64_t attempt = 0;
       attempt != 2'000'000 &&
       (!runApplied.has_value() || !drawProof.has_value());
       ++attempt) {
    NativeMediaSessionObservations observations =
        session->takeObservations();
    if (observations.lifecycle.has_value()) {
      fail("unexpected lifecycle while collecting retained draw proof");
    }
    if (observations.runStateApplied.has_value()) {
      runApplied = observations.runStateApplied;
    }
    if (observations.videoDraw.has_value()) {
      drawProof = observations.videoDraw;
    }
    std::this_thread::yield();
  }
  require(runApplied.has_value() &&
             runApplied->command.stamp == protocol::Stamp{{1}, {3}} &&
             drawProof.has_value() && drawProof->drawSequence == 41 &&
             drawProof->stamp == protocol::Stamp{{1}, {3}},
         "retained draw keeps exact event identity and command association");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "pending proof Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "pending proof Stopped"));
}

// A session opened paused may draw its only frame before Start. That frame is
// the picture on screen, so the paused run has to prove it.
void testPausedRunProvesTheFrameDrawnBeforeStart() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "paused-draw Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "paused-draw Prepared"));
  {
    std::lock_guard lock(state->videoEventMutex);
    state->pendingVideoEvent = NativeTrackedVideoEvent{
        NativeTrackedVideoEventKind::FrameDrawn,
        40,
        NativeTrackedFrameSequence{1},
        7,
        FrameTiming{CMTimeMake(2, 1), CMTimeMake(1, 30), 7, false}};
  }
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "paused-draw Start accepted");
  static_cast<void>(waitFact<protocol::Started>(
      *session, "paused-draw Started"));
  expect(session->setRunState({{{1}, {3}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "paused-draw run accepted");
  const NativeMediaSessionObservations draw = waitObservations(
      *session,
      [](const NativeMediaSessionObservations& observations) {
        return observations.videoDraw.has_value();
      },
      "a paused run proves the frame drawn before Start");
  expect(draw.videoDraw->drawSequence == 40 &&
             draw.videoDraw->stamp == protocol::Stamp{{1}, {3}} &&
             draw.videoDraw->frameStartSeconds == 2.0,
         "the proof names that frame and the paused command");
  expect(session->stop(stopCommand(4)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "paused-draw Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "paused-draw Stopped"));
}

void testDispatcherFailureIsPublished() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->failCapacity.store(true);
  state->blockCapacity.store(false);
  auto session = sessionFor(&state);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "dispatcher-failure Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(
      *session, "dispatcher-failure Prepared"));
  const protocol::Failed failed = waitFact<protocol::Failed>(
      *session, "dispatcher terminal failure becomes protocol fact");
  expect(failed.stamp == protocol::Stamp{{1}, {1}} &&
             failed.reason == protocol::FailureReason::Decode,
         "dispatcher failure echoes latest live command stamp");
  expect(NativeMediaSessionTestAccess::facts(*session).liveFailed,
         "dispatcher failure latches false-live suppression");
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Ignored,
         "Start is inert after dispatcher terminal failure");
  expect(state->pauseCalls.load() == 0,
         "no audio run mutation occurs after dispatcher failure");
  expect(session->stop(stopCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "dispatcher failure still requires exact Stop");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "dispatcher failure retires exactly"));
}

void testDispatcherFailureUsesLatestQueuedStamp() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "queued-failure Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "queued-failure Started"));
  state->blockPause.store(true);
  expect(session->setRunState({{{1}, {3}}, {7}, false, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure run A accepted");
  waitUntil([&] { return state->pauseEntered.load(); },
            "run A blocks on worker");
  expect(session->setRunState({{{1}, {4}}, {7}, true, 1.0}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued-failure run B accepted as latest Router stamp");
  std::atomic<bool> latchEntered{false};
  std::atomic<bool> latchRelease{false};
  NativeMediaSessionTestAccess::installFailureLatchBarrier(
      *session, &latchEntered, &latchRelease);
  state->releasePause.store(true);
  const NativeMediaSessionRunStateApplied queuedApplied =
      waitFact<NativeMediaSessionRunStateApplied>(
          *session, "queued run B acknowledges before later runtime failure");
  expect(queuedApplied.command.stamp == protocol::Stamp{{1}, {4}},
         "only latest queued B acknowledges");
  state->failCapacity.store(true);
  state->blockCapacity.store(false);
  wake->video().signal(wake->video().context);
  waitUntil([&] { return latchEntered.load(); },
            "failure transaction holds its linearization lock");
  std::atomic<bool> commandEntered{false};
  std::atomic<int> commandStatus{-1};
  std::thread concurrentCommand([&] {
    commandEntered.store(true, std::memory_order_release);
    commandStatus.store(
        static_cast<int>(session->setRunState(
            {{{1}, {5}}, {7}, false, 1.0})),
        std::memory_order_release);
  });
  waitUntil([&] { return commandEntered.load(); },
            "new run command races failure transaction");
  latchRelease.store(true, std::memory_order_release);
  concurrentCommand.join();
  const protocol::Failed failed = waitFact<protocol::Failed>(
      *session, "queued dispatcher failure publishes");
  // The racing {1,5} reached the session while Failed was still undrained,
  // so the Router has already moved to serial 5: Failed must carry it (M7).
  expect(failed.stamp == protocol::Stamp{{1}, {5}},
         "an undrained dispatcher failure takes the newer run stamp");
  expect(commandStatus.load(std::memory_order_acquire) ==
             static_cast<int>(NativeMediaSessionCommandStatus::Ignored),
         "command blocked on failure transaction becomes inert");
  expect(session->stop(stopCommand(6)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "queued dispatcher failure Stop accepted");
  static_cast<void>(waitFact<protocol::Stopped>(
      *session, "queued dispatcher failure retires"));
}

void testStopInterruptsReadWithoutConsumerCancel() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->interruptRead.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) == NativeMediaSessionCommandStatus::Accepted,
         "interrupted-read Prepare accepted");
  static_cast<void>(waitFact<protocol::Prepared>(*session, "interrupted-read Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) == NativeMediaSessionCommandStatus::Accepted,
         "interrupted-read Start accepted");
  static_cast<void>(waitFact<protocol::Started>(*session, "interrupted-read Started"));
  state->blockCapacity.store(false);
  wake->video().signal(wake->video().context);
  waitUntil([&] { return state->readEntered.load(); }, "worker enters source read");
  expect(session->stop(stopCommand(3)) == NativeMediaSessionCommandStatus::Accepted,
         "Stop interrupts the in-flight source read");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "interrupted-read exact Stopped"));
  expect(state->consumerCancels.load() == 0,
         "interrupted read cannot preempt exact retirement with ordinary Cancel");
}

void testStopWinsDispatcherFailurePublication() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  expect(prepare(*session, prepareCommand()) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop/failure race Prepare accepted");
  static_cast<void>(
      waitFact<protocol::Prepared>(*session, "Stop/failure Prepared"));
  expect(session->start({{{1}, {2}}, {7}, true}) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop/failure Start accepted");
  static_cast<void>(
      waitFact<protocol::Started>(*session, "Stop/failure Started"));
  std::atomic<bool> detectionEntered{false};
  std::atomic<bool> detectionRelease{false};
  NativeMediaSessionTestAccess::installFailureDetectionBarrier(
      *session, &detectionEntered, &detectionRelease);
  state->failCapacity.store(true);
  state->blockCapacity.store(false);
  wake->video().signal(wake->video().context);
  waitUntil([&] { return detectionEntered.load(); },
            "dispatcher failure detected before publication");
  expect(session->stop(stopCommand(3)) ==
             NativeMediaSessionCommandStatus::Accepted,
         "Stop wins terminal ownership before failure transaction");
  detectionRelease.store(true, std::memory_order_release);
  const protocol::Stopped stopped = waitFact<protocol::Stopped>(
      *session, "Stop suppresses live Decode failure");
  expect(stopped.stamp == protocol::Stamp{{1}, {3}},
         "only exact Stopped escapes Stop/failure race");
}

// The shape of test-media/edit-list/audio-empty-edit-trim.mp4: the video
// edit ends at exactly 10 s while the audio edit runs to 10.021333 s
// (481,024 - 48,000 media frames after a 1 s empty edit), so the source
// duration is 3758/375 s. Seek admission must stop at the video's end: a
// target in [10, 10.0213) has no frame to draw, and admitting it against the
// duration alone reaches the video port's flush refusal only after the
// transport has been committed to the seek.
void testSeekAdmissionStopsAtThePresentableCeiling() {
  auto state = std::make_shared<GraphState>();
  auto tail = std::make_shared<media::MediaSourceDescriptor>(
      *descriptor({3758, 375}));
  tail->duration = {3758, 375};
  state->descriptor = tail;
  auto session = sessionFor(&state);
  prepareStartedPausedForPreview(*session);
  expect(session->seekCeilingSeconds() == 10.0,
         "the ceiling is the selected video track's end, not the duration");
  require(!session->preflightCommitTarget(secondsTime(10.015625)).has_value(),
         "a commit target inside the video-less audio tail is refused");
  require(!session->preflightPreviewTarget(10.015625).has_value(),
         "a preview target inside the video-less audio tail is refused");
  require(session->preflightCommitTarget(secondsTime(9.984375)).has_value(),
         "the last grid point below the video's end is admitted");
  require(session->preflightPreviewTarget(9.984375).has_value(),
         "the last grid point below the video's end previews");
}

void testRationalEmbeddingCommit() {
  auto state = std::make_shared<GraphState>();
  state->descriptor = descriptor();
  state->blockCapacity.store(true);
  std::shared_ptr<NativeMediaSessionWake> wake;
  auto session = sessionFor(&state, &wake);
  prepareStartedPausedForPreview(*session);
  const media::MediaTime requested{1001, 30000};
  const auto target = session->preflightCommitTarget(requested);
  expect(target && target->exact() == requested, "rational preflight preserves off-grid input");
  expect(!session->preflightCommitTarget(media::MediaTime{10,1}), "exact ceiling remains half-open");
  const auto command = commitCommand(4,8,target->seconds());
  expect(session->commitSeek(command, *target) == NativeMediaSessionCommandStatus::Accepted,
         "rational commit is admitted");
  waitUntil([&]{return NativeMediaSessionTestAccess::commitPhase(*session) == CommitPhase::AwaitingProofs;},
            "rational commit reaches proof phase");
  {
    std::lock_guard lock(state->videoEventMutex);
    NativeTrackedVideoEvent event;
    event.kind = NativeTrackedVideoEventKind::FrameDrawn;
    event.generation = 8; event.eventSequence = 1; event.timing.generation = 8;
    state->videoEvent = event;
    state->videoEvent->timing.presentationTime = CMTimeMake(0,25);
    state->videoEvent->timing.duration = CMTimeMake(1,25);
  }
  wake->video().signal(wake->video().context);
  const auto observations = waitObservations(*session, [](const auto& facts){return facts.commitReady.has_value();},
                                             "rational commit produces its proof");
  const auto& ready = *observations.commitReady;
  expect(protocol::commitReadyMatches(command, requested, target->drawBaseline(), ready),
         "exact request emits an exact validated completion");
  expect(ready.target == requested &&
         media::compareMediaTime(ready.audioPresentationStart, {267,8000}) == media::MediaTimeOrder::Equal &&
         ready.videoStart == media::MediaTime{0,25} && ready.videoDuration == media::MediaTime{1,25},
         "seek completion preserves source T, A and covering CMTime interval");
  expect(session->stop({{{1},{5}},{9}}) == NativeMediaSessionCommandStatus::Accepted, "rational epoch stops");
  static_cast<void>(waitFact<protocol::Stopped>(*session, "rational epoch retires"));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--mpegts-integration") {
    testMpegTsRefusalFallback();
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  }
  testRationalEmbeddingCommit();
  testEveryWorkerWakeOwnsOneDrainedAutoreleasePool();
  testObservationQueueRejectionRetriesWithoutPolling();
  testStopWinsEveryPreviewChildCompletion();
  testCommitWinsAfterPresentedChildReturn();
  testPreviewHandoffPrewarmsBeforeFirstMotion();
  testPreviewHandoffStopWinsQuiescingPrewarm();
  testStopWinsSuccessfulPreviewConstructionWindow();
  testCommitWinsSuccessfulPreviewConstructionWindow();
  testPreviewLatestWinsAndStopQuiescesLane();
  testAcceptedPreviewFailuresPublishExactTerminal();
  testPreviewFailureNamesLatestPublicReplacement();
  testCommitBurnsQueuedPreviewFailure();
  testCommitPhaseStepTable();
  testCommitPhaseRefusedStepIsANamedFailure();
  testStopDuringCommitResetsPhaseToIdle();
  testQuiescingCommitPauseIsRetriedNotFailed();
  testPendingSeekIsSuperseded(false);
  testPendingSeekIsSuperseded(true);
  testCommitSeekPendingReadyAndStopHighWater();
  testCommitSeekProceedsPastFailedPreviewLane();
  testPlayRefusedWhilePreviewHoldsMainVideo();
  testCommitSeekAdmittedDuringStarting();
  testExactTimeAndSequencing();
  testPresentationAdmissionAndFallback();
  testUnobservedDirectRetireBarrier();
  testObservedUsesDispatcherRetireOnly();
  testAdmissionGateBeforeConfigure();
  testTerminalFailuresLatchAllLiveControls();
  testCancelBeforeSourceArmAndMailboxPrecedence();
  testLateFailureCannotHideStop();
  testRunIntentCoalescesAcrossQuiescing();
  testWakeConsumeRaceAbsorbsRunIntoCurrentDrain();
  testVideoDueHintPublishesSharedDeadline();
  testVideoDeadlineDoesNotWaitForAudioCallback();
  testWakeClearBeforeDrainPreservesLateRun();
  testMetricsReportRequestedRate();
  testMetricsReasonsAreIndependent();
  testGainMuteAndExactProofObservations();
  testExhaustionStopsAudioBeforeOneEnded();
  testTheDeviceStopsSoonAfterTheEnd();
  testAFileWithoutSoundEndsWithItsLastPicture();
  testADragFromTheLastPictureWithoutSound();
  testNearEndCommitHoldsEndingUntilItsRunStateLands();
  testStopWinsEndedPreviewPresentationCompletion();
  testUndrainedEndedTakesNewerRunStamp();
  testStopPrecedesQuiescingNaturalEnd();
  testStopAcceptedBeforeLiveIssuePreventsMutation();
  testPendingAtStartSetsBaselineAndPreRunDrawRetains();
  testPausedRunProvesTheFrameDrawnBeforeStart();
  testDispatcherFailureIsPublished();
  testDispatcherFailureUsesLatestQueuedStamp();
  testStopInterruptsReadWithoutConsumerCancel();
  testStopWinsDispatcherFailurePublication();
  testSeekAdmissionStopsAtThePresentableCeiling();
  if (failures != 0) {
    return EXIT_FAILURE;
  }
  std::cout << "native media session tests passed\n";
  return EXIT_SUCCESS;
}
