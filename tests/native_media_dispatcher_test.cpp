#include "support/dispatcher_rig.hpp"

namespace {

using namespace wam::media;

void checkPreparedContextIdentity() {
  int legacyOrder = 0;
  TestRig missing = makeRig({});
  missing.source->omitPreparedContext = true;
  missing.source->omitPreparedContextOnSeek = true;
  missing.source->order = &legacyOrder;
  missing.video->order = &legacyOrder;
  missing.audio->order = &legacyOrder;
  const NativeMediaDispatcherOpenOutcome missingOutcome =
      missing.dispatcher->openLocalFile("missing.mp4", requiredAvOptions(),
                                        1);
  require(missingOutcome.status == NativeMediaDispatcherOpenStatus::Ready &&
             missing.dispatcher->preparedContext() == nullptr &&
             missing.video->configureCalls == 1 &&
             missing.audio->configureCalls == 1,
         "legacy context-free injected sources remain usable during the "
         "prepared-context migration");
  const NativeMediaDispatcherSeekOutcome missingSeek =
      missing.dispatcher->seek(
          MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  require(missingSeek.status == NativeMediaDispatcherSeekStatus::Accepted &&
             missing.dispatcher->stats().generation == 2 &&
             missing.dispatcher->preparedContext() == nullptr &&
             missing.source->seekOrder == 1 &&
             missing.video->firstFlushOrder == 2 &&
             missing.audio->firstFlushOrder == 3,
         "a legacy null-open/null-seek source remains accepted while source "
         "seek still commits before either consumer flush");

  TestRig forged = makeRig({});
  forged.source->contextUsesClonedDescriptor = true;
  const NativeMediaDispatcherOpenOutcome forgedOutcome =
      forged.dispatcher->openLocalFile("forged.mp4", requiredAvOptions(), 1);
  require(forgedOutcome.status == NativeMediaDispatcherOpenStatus::Failed &&
             forged.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::InvalidDescriptor &&
             forged.source->preparedContext != nullptr &&
             *forged.source->preparedContext->descriptor() ==
                 *forged.source->admittedDescriptor() &&
             forged.source->preparedContext->descriptor().get() !=
                 forged.source->admittedDescriptor().get() &&
             forged.video->configureCalls == 0 &&
             forged.audio->configureCalls == 0,
         "a deep-equal but pointer-distinct descriptor cannot forge prepared "
         "identity");

  TestRig replaced = makeRig({});
  openRig(replaced);
  const auto admitted = replaced.dispatcher->preparedContext();
  replaced.source->replacePreparedContextOnSeek = true;
  const NativeMediaDispatcherSeekOutcome replacedOutcome =
      replaced.dispatcher->seek(
          MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  expect(replacedOutcome.status == NativeMediaDispatcherSeekStatus::Failed &&
             replaced.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::Seek &&
             replaced.dispatcher->stats().generation == 1 &&
             replaced.dispatcher->preparedContext().get() == admitted.get() &&
             replaced.source->preparedContext.get() != admitted.get() &&
             replaced.video->flushCalls == 0 &&
             replaced.audio->flushCalls == 0,
         "a seek that replaces prepared identity fails before either consumer "
         "flushes");

  TestRig omittedSeek = makeRig({});
  openRig(omittedSeek);
  omittedSeek.source->omitPreparedContextOnSeek = true;
  const NativeMediaDispatcherSeekOutcome omittedSeekOutcome =
      omittedSeek.dispatcher->seek(
          MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  expect(omittedSeekOutcome.status ==
                 NativeMediaDispatcherSeekStatus::Failed &&
             omittedSeek.video->flushCalls == 0 &&
             omittedSeek.audio->flushCalls == 0,
         "an accepted seek cannot omit the exact prepared context");

  TestRig closing = makeRig({});
  openRig(closing);
  std::weak_ptr<const MediaSourcePreparedContext> lifetime =
      closing.dispatcher->preparedContext();
  expect(closing.dispatcher->close(1).status ==
             NativeMediaDispatcherLifecycleStatus::Done,
         "prepared-context lifetime fixture closes exactly");
  require(closing.dispatcher->preparedContext() == nullptr &&
             lifetime.expired(),
         "terminal close releases the dispatcher and source context owners");
}

void checkExactGenerationTimelines() {
  TestRig initial = makeRig({});
  initial.source->openActualDecodeStart = {2, 1};
  initial.source->openAudioWindow =
      MediaAudioGenerationWindow{{2, 1}, {5, 1}, false};
  MediaSourceOpenOptions positioned = requiredAvOptions();
  positioned.initialPosition =
      MediaSourceInitialPosition{{5, 1}, MediaSeekMode::Accurate};
  const NativeMediaDispatcherOpenOutcome opened =
      initial.dispatcher->openLocalFile("positioned.mp4", positioned, 7);
  const NativeMediaGenerationTimeline accurate{
      7, MediaSeekMode::Accurate, {5, 1}, {2, 1}, {5, 1}, false,
      {{2, 1}, {5, 1}, false}};
  expect(opened.status == NativeMediaDispatcherOpenStatus::Ready &&
             opened.timeline == accurate &&
             opened.actualDecodeStart == MediaTime{2, 1} &&
             initial.dispatcher->timeline() == accurate &&
             initial.video->configuredTimeline == accurate &&
             initial.audio->configuredTimeline == accurate &&
             initial.source->lastOpenOptions &&
             initial.source->lastOpenOptions->initialPosition ==
                 positioned.initialPosition,
         "nonzero initial open publishes exact accurate-preroll facts to both "
         "consumers without reopening at zero");

  initial.video->flushResults = {NativeMediaConsumerProgress::Quiescing,
                                 NativeMediaConsumerProgress::Done};
  initial.audio->flushResults = {NativeMediaConsumerProgress::Quiescing,
                                 NativeMediaConsumerProgress::Done};
  initial.source->seekActualDecodeStart = MediaTime{6, 1};
  const NativeMediaDispatcherSeekOutcome seeking = initial.dispatcher->seek(
      MediaSourceSeekRequest{8, {8, 1}, MediaSeekMode::KeyFrame});
  const NativeMediaGenerationTimeline keyFrame{
      8, MediaSeekMode::KeyFrame, {8, 1}, {6, 1}, {6, 1}, false,
      {{6, 1}, {6, 1}, false}};
  expect(seeking.status == NativeMediaDispatcherSeekStatus::Pending &&
             seeking.timeline == keyFrame &&
             initial.dispatcher->timeline() == accurate &&
             initial.video->flushTimelines ==
                 std::vector<NativeMediaGenerationTimeline>{keyFrame} &&
             initial.audio->flushTimelines ==
                 std::vector<NativeMediaGenerationTimeline>{keyFrame},
         "quiescing seek retains old public timeline and sends the exact "
         "source-proved candidate timeline to both ports");
  const NativeMediaDispatcherStep committed = initial.dispatcher->step();
  expect(committed.action == NativeMediaDispatcherAction::SeekCommitted &&
             initial.dispatcher->timeline() == keyFrame &&
             initial.video->flushTimelines ==
                 std::vector<NativeMediaGenerationTimeline>{keyFrame,
                                                            keyFrame} &&
             initial.audio->flushTimelines ==
                 std::vector<NativeMediaGenerationTimeline>{keyFrame,
                                                            keyFrame},
         "every lifecycle retry receives an identical immutable timeline and "
         "only dual Done publishes it");

  TestRig badOpen = makeRig({});
  badOpen.source->openActualDecodeStart = {1, 1};
  const NativeMediaDispatcherOpenOutcome badOpenOutcome =
      badOpen.dispatcher->openLocalFile("origin.mp4", requiredAvOptions(), 3);
  expect(badOpenOutcome.status == NativeMediaDispatcherOpenStatus::Failed &&
             badOpen.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::InvalidTimeline &&
             !badOpen.dispatcher->timeline() &&
             badOpen.video->configureCalls == 0 &&
             badOpen.audio->configureCalls == 0,
         "an unpositioned open whose source decode start is not exact zero "
         "fails before timeline publication or consumer configuration");

  TestRig badSeek = makeRig({});
  openRig(badSeek);
  badSeek.source->seekActualDecodeStart = MediaTime{5, 1};
  const NativeMediaDispatcherSeekOutcome badSeekOutcome =
      badSeek.dispatcher->seek(
          MediaSourceSeekRequest{2, {4, 1}, MediaSeekMode::Accurate});
  expect(badSeekOutcome.status == NativeMediaDispatcherSeekStatus::Failed &&
             badSeek.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::InvalidTimeline &&
             badSeek.dispatcher->timeline() ==
                 NativeMediaGenerationTimeline{1, MediaSeekMode::Accurate,
                                               {0, 1}, {0, 1000}, {0, 1},
                                               true,
                                               {{0, 1}, {0, 1}, true}} &&
             badSeek.video->flushCalls == 0 &&
             badSeek.audio->flushCalls == 0,
         "inconsistent source seek facts fail closed before either consumer "
         "sees a new timeline");

  TestRig negativeStart = makeRig({});
  negativeStart.source->openActualDecodeStart = {-1, 1000};
  MediaSourceOpenOptions origin = requiredAvOptions();
  origin.initialPosition =
      MediaSourceInitialPosition{{0, 1}, MediaSeekMode::Accurate};
  const NativeMediaDispatcherOpenOutcome negativeStartOutcome =
      negativeStart.dispatcher->openLocalFile("negative.mp4", origin, 4);
  expect(negativeStartOutcome.status ==
                 NativeMediaDispatcherOpenStatus::Failed &&
             negativeStart.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::InvalidTimeline &&
             negativeStart.video->configureCalls == 0 &&
             negativeStart.audio->configureCalls == 0,
         "a negative decode start cannot masquerade as accurate preroll in "
         "the admitted nonnegative presentation timeline");
}

void checkExactAudioGenerationWindows() {
  auto descriptor44100 =
      std::make_shared<MediaSourceDescriptor>(*descriptor());
  descriptor44100->tracks[1] = audioTrack(44'100.0);
  TestRig offGrid44100 = makeRigWithDescriptor(descriptor44100, {});
  offGrid44100.source->openAudioWindow =
      MediaAudioGenerationWindow{{0, 1}, {5513, 44'100}, true};
  MediaSourceOpenOptions options44100 = requiredAvOptions();
  options44100.initialPosition =
      MediaSourceInitialPosition{{1, 8}, MediaSeekMode::Accurate};
  const NativeMediaDispatcherOpenOutcome admitted44100 =
      offGrid44100.dispatcher->openLocalFile(
          "off-grid-44100.mp4", options44100, 1);
  expect(admitted44100.status == NativeMediaDispatcherOpenStatus::Ready &&
             admitted44100.timeline.presentationFloor == MediaTime{1, 8} &&
             admitted44100.timeline.audioWindow.presentationStart ==
                 MediaTime{5513, 44'100},
         "44.1 kHz target 1/8 retains visual T while audio starts at exact "
         "ceil frame 5513");

  MediaSourceOpenOptions offGridOptions = requiredAvOptions();
  offGridOptions.initialPosition =
      MediaSourceInitialPosition{{1, 7}, MediaSeekMode::Accurate};
  TestRig offGrid = makeRig({});
  const NativeMediaDispatcherOpenOutcome admitted =
      offGrid.dispatcher->openLocalFile("off-grid.mp4", offGridOptions, 1);
  expect(admitted.status == NativeMediaDispatcherOpenStatus::Ready &&
             admitted.timeline.presentationFloor == MediaTime{1, 7} &&
             admitted.timeline.audioWindow.presentationStart ==
                 MediaTime{1143, 8000} &&
             exactAudioFrameIndex(
                 admitted.timeline.audioWindow.presentationStart,
                 48'000) == 6858,
         "accurate off-grid target retains exact visual T and independently "
         "ceilings audio to source frame A");

  TestRig missing = makeRig({});
  missing.source->omitOpenAudioWindow = true;
  expect(missing.dispatcher
                 ->openLocalFile("missing-window.mp4", requiredAvOptions(), 1)
                 .status == NativeMediaDispatcherOpenStatus::Failed &&
             missing.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::InvalidTimeline &&
             missing.video->configureCalls == 0 &&
             missing.audio->configureCalls == 0,
         "selected audio without a source-proved window fails before either "
         "consumer is exposed");

  const auto rejectAccurateWindow = [](MediaAudioGenerationWindow window) {
    TestRig rig = makeRig({});
    rig.source->openAudioWindow = window;
    MediaSourceOpenOptions options = requiredAvOptions();
    options.initialPosition =
        MediaSourceInitialPosition{{1, 7}, MediaSeekMode::Accurate};
    return rig.dispatcher->openLocalFile("forged-window.mp4", options, 1)
               .status == NativeMediaDispatcherOpenStatus::Failed &&
           rig.dispatcher->stats().failure ==
               NativeMediaDispatcherFailure::InvalidTimeline &&
           rig.audio->configureCalls == 0;
  };
  expect(rejectAccurateWindow({{0, 1}, {6857, 48'000}, true}) &&
             rejectAccurateWindow({{0, 1}, {6859, 48'000}, true}) &&
             rejectAccurateWindow(
                 {{6858, 48'000}, {6857, 48'000}, false}) &&
             rejectAccurateWindow({{1, 7}, {6858, 48'000}, false}) &&
             rejectAccurateWindow(
                 {{0, 1}, {6858, 48'000}, false}),
         "dispatcher rejects floor/late A, D>A, non-grid D, and forged "
         "stream-origin proof");

  TestRig capBoundary = makeRig({});
  capBoundary.source->openAudioWindow =
      MediaAudioGenerationWindow{{0, 1}, {1, 1}, true};
  MediaSourceOpenOptions oneSecond = requiredAvOptions();
  oneSecond.limits.maximumAudioSeekPrerollSeconds = 1;
  oneSecond.initialPosition =
      MediaSourceInitialPosition{{1, 1}, MediaSeekMode::Accurate};
  expect(capBoundary.dispatcher
                 ->openLocalFile("cap-boundary.mp4", oneSecond, 1)
                 .status == NativeMediaDispatcherOpenStatus::Ready,
         "exact one-second audio preroll is admitted at the configured cap");

  TestRig overCap = makeRig({});
  overCap.source->openAudioWindow =
      MediaAudioGenerationWindow{{0, 1}, {48'001, 48'000}, true};
  MediaSourceOpenOptions overOneSecond = oneSecond;
  overOneSecond.initialPosition =
      MediaSourceInitialPosition{{48'001, 48'000},
                                 MediaSeekMode::Accurate};
  expect(overCap.dispatcher
                 ->openLocalFile("over-cap.mp4", overOneSecond, 1)
                 .status == NativeMediaDispatcherOpenStatus::Ready &&
             overCap.audio->configureCalls == 1,
         "audio preroll beyond the fast threshold retains the bounded pipeline");

  TestRig missingSeek = makeRig({});
  openRig(missingSeek);
  missingSeek.source->omitSeekAudioWindow = true;
  expect(missingSeek.dispatcher
                 ->seek({2, {1, 7}, MediaSeekMode::Accurate})
                 .status == NativeMediaDispatcherSeekStatus::Failed &&
             missingSeek.video->flushCalls == 0 &&
             missingSeek.audio->flushCalls == 0,
         "accepted source seek cannot omit its immutable audio window");

  TestRig keyFrame = makeRig({});
  openRig(keyFrame);
  keyFrame.source->seekActualDecodeStart = MediaTime{1, 8};
  keyFrame.source->seekAudioWindow =
      MediaAudioGenerationWindow{{1, 8}, {6001, 48'000}, false};
  expect(keyFrame.dispatcher
                 ->seek({2, {1, 7}, MediaSeekMode::KeyFrame})
                 .status == NativeMediaDispatcherSeekStatus::Failed &&
             keyFrame.audio->flushCalls == 0,
         "KeyFrame mode requires exact A=D/RAP and never applies Accurate "
         "target ceiling");

  auto videoOnlyValue =
      std::make_shared<MediaSourceDescriptor>(*descriptor());
  videoOnlyValue->selectedAudio.reset();
  TestRig noAudio = makeRigWithDescriptor(videoOnlyValue, {});
  noAudio.source->openAudioWindow =
      MediaAudioGenerationWindow{{0, 1}, {0, 1}, true};
  MediaSourceOpenOptions videoOnlyOptions;
  videoOnlyOptions.selection.requireVideo = true;
  expect(noAudio.dispatcher
                 ->openLocalFile("video-only.mp4", videoOnlyOptions, 1)
                 .status == NativeMediaDispatcherOpenStatus::Failed,
         "a generation without selected audio rejects a nonempty audio "
         "window instead of publishing stale facts");
}

void checkExactPreEntryCancellationAndPublicationOrder() {
  TestRig opening = makeRig({});
  opening.source->observedDispatcher = opening.dispatcher.get();
  opening.source->cancelAtArmCommit = true;

  const NativeMediaDispatcherOpenOutcome cancelledOpen =
      opening.dispatcher->openLocalFile("cancel-open.mp4",
                                        requiredAvOptions(), 10);
  expect(cancelledOpen.status == NativeMediaDispatcherOpenStatus::Cancelled &&
             opening.source->armCalls == 1 &&
             opening.source->openCalls == 1 &&
             opening.source->dispatcherOperationAtArmCommit == 0 &&
             opening.source->dispatcherOperationAtOpenEntry == 10 &&
             opening.source->armedGeneration == 0 &&
             opening.source->generationHighWater == 10 &&
             opening.dispatcher->stats().operationGeneration == 0,
         "open arms first, publishes the exact operation, and consumes one "
         "pre-entry cancellation");
  expect(opening.source->cancelGenerations ==
                 std::vector<MediaGeneration>{9, 11, 10} &&
             opening.source->effectiveCancelGenerations ==
                 std::vector<MediaGeneration>{10} &&
             opening.video->configureCalls == 0 &&
             opening.audio->configureCalls == 0,
         "open forwards stale, future, and exact nonzero cancels while only "
         "the source accepts the exact armed generation");

  TestRig seeking = makeRig({});
  openRig(seeking);
  seeking.source->observedDispatcher = seeking.dispatcher.get();
  seeking.source->cancelAtArmCommit = true;

  const NativeMediaDispatcherSeekOutcome cancelledSeek =
      seeking.dispatcher->seek(
          MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  const NativeMediaDispatcherStats seekStats = seeking.dispatcher->stats();
  expect(cancelledSeek.status == NativeMediaDispatcherSeekStatus::Failed &&
             seeking.source->armCalls == 2 &&
             seeking.source->seekCalls == 1 &&
             seeking.source->dispatcherOperationAtArmCommit == 1 &&
             seeking.source->dispatcherOperationAtSeekEntry == 2 &&
             seeking.source->armedGeneration == 0 &&
             seeking.source->generationHighWater == 2 &&
             seekStats.state == NativeMediaDispatcherState::Failed &&
             seekStats.failure == NativeMediaDispatcherFailure::Seek &&
             seekStats.generation == 1 && seekStats.consumerGeneration == 1 &&
             seekStats.operationGeneration == 0 &&
             seeking.video->flushCalls == 0 &&
             seeking.audio->flushCalls == 0,
         "seek arms first, publishes the next operation before entry, and "
         "fails closed on exact pre-entry cancellation");
  expect(seeking.source->cancelGenerations ==
                 std::vector<MediaGeneration>{1, 3, 2, 2} &&
             seeking.source->effectiveCancelGenerations ==
                 std::vector<MediaGeneration>{2},
         "seek forwards stale, future, and exact nonzero cancels while the "
         "source keeps stale and future generations inert");
}

void checkArmFailureNeverEntersAndHighWaterNeverReuses() {
  TestRig opening = makeRig({});
  opening.source->generationHighWater = 7;
  const NativeMediaDispatcherOpenOutcome rejectedOpen =
      opening.dispatcher->openLocalFile("stale-open.mp4",
                                        requiredAvOptions(), 7);
  const NativeMediaDispatcherStats openStats = opening.dispatcher->stats();
  expect(rejectedOpen.status == NativeMediaDispatcherOpenStatus::Failed &&
             openStats.state == NativeMediaDispatcherState::Failed &&
             openStats.failure == NativeMediaDispatcherFailure::SourceOpen &&
             openStats.operationGeneration == 0 &&
             opening.source->armCalls == 1 &&
             opening.source->armAttempts ==
                 std::vector<MediaGeneration>{7} &&
             opening.source->openCalls == 0 &&
             opening.source->unarmedOperationEntries == 0 &&
             opening.source->cancelGenerations.empty() &&
             opening.source->generationHighWater == 7,
         "an open generation at the source high water fails without entering "
         "or cancelling another operation");

  TestRig seeking = makeRig({});
  openRig(seeking);
  expect(seeking.source->armedGeneration == 0 &&
             seeking.source->generationHighWater == 1,
         "successful open consumes its one arm while retaining high water");
  seeking.source->generationHighWater = 2;
  const NativeMediaDispatcherSeekOutcome rejectedSeek =
      seeking.dispatcher->seek(
          MediaSourceSeekRequest{2, {4, 1}, MediaSeekMode::Accurate});
  const NativeMediaDispatcherStats seekStats = seeking.dispatcher->stats();
  expect(rejectedSeek.status == NativeMediaDispatcherSeekStatus::Failed &&
             seekStats.state == NativeMediaDispatcherState::Failed &&
             seekStats.failure == NativeMediaDispatcherFailure::Seek &&
             seekStats.generation == 1 && seekStats.consumerGeneration == 1 &&
             seekStats.operationGeneration == 0 &&
             seeking.source->armCalls == 2 &&
             seeking.source->armAttempts ==
                 std::vector<MediaGeneration>{1, 2} &&
             seeking.source->seekCalls == 0 &&
             seeking.source->unarmedOperationEntries == 0 &&
             seeking.source->cancelGenerations.empty() &&
             seeking.source->currentGeneration == 1 &&
             seeking.source->sourceOperationGeneration.load(
                 std::memory_order_acquire) == 1 &&
             seeking.video->flushCalls == 0 &&
             seeking.audio->flushCalls == 0,
         "a seek generation at the source high water fails without consuming "
         "an arm, entering seek, or disturbing old media");
}

// The clock follows the sound. Where a reader does not say what comes after a
// sound that ends before the file does (only AVFoundation's does), the
// timeline says it: silence to the end, on open and after a seek alike.
void checkSoundThatEndsFirst() {
  const auto opened = [](MediaTime soundEnd, MediaTime fileEnd, bool picture,
                         std::optional<MediaAudioGenerationWindow> stated = std::nullopt,
                         std::optional<MediaTime> pictureEnd = std::nullopt) {
    auto value = std::make_shared<MediaSourceDescriptor>(*descriptor());
    value->duration = fileEnd;
    value->tracks[0].duration = pictureEnd.value_or(fileEnd);
    value->tracks[1].duration = soundEnd;
    MediaSourceOpenOptions options = requiredAvOptions();
    if (!picture) {
      value->tracks.erase(value->tracks.begin());
      value->selectedVideo.reset();
      value->inventory.video = 0;
      value->inventory.total = 1;
      options.selection.requireVideo = false;
    }
    TestRig rig = makeRigWithDescriptor(std::move(value), {});
    rig.source->openAudioWindow = stated;
    const auto outcome = rig.dispatcher->openLocalFile("sound.mkv", options, 1);
    require(outcome.status == NativeMediaDispatcherOpenStatus::Ready, "the fixture opens");
    return std::pair(std::move(rig), outcome.timeline.audioWindow);
  };
  {
    auto [rig, window] = opened({987, 100}, {10, 1}, true);
    expect(window.audioEnd == MediaTime{987, 100} && window.presentationEnd == MediaTime{10, 1},
           "sound that ends first is followed by silence to the end of the file");
    const auto sought = rig.dispatcher->seek({2, {3, 1}, MediaSeekMode::Accurate});
    expect(sought.status == NativeMediaDispatcherSeekStatus::Accepted &&
               sought.timeline.audioWindow.audioEnd == MediaTime{987, 100} &&
               sought.timeline.audioWindow.presentationEnd == MediaTime{10, 1},
           "and so it is after a seek");
  }
  {
    // 10.0003 s is between two samples: the last whole one before it.
    const auto window = opened({987, 100}, {100'003, 10'000}, true).second;
    const auto frame = exactAudioFrameIndex(window.presentationEnd, 48'000);
    expect(frame && *frame == 480'014, "the stated end never passes the file's own");
  }
  expect(!opened({10, 1}, {10, 1}, true).second.presentationEnd.valid(),
         "sound as long as the file needs no silence");
  // A subtitle, second sound or timecode track makes the file longer than
  // what plays. The end is the picture's, never that track's.
  expect(!opened({505, 100}, {30, 1}, true, std::nullopt, MediaTime{5, 1}).second.presentationEnd.valid(),
         "a longer track that does not play adds no silence");
  expect(opened({487, 100}, {30, 1}, true, std::nullopt, MediaTime{5, 1}).second.presentationEnd == MediaTime{5, 1},
         "and silence after a short sound ends with the picture");
  expect(!opened({987, 100}, {10, 1}, false).second.presentationEnd.valid(),
         "sound alone ends where it ends");
  const MediaAudioGenerationWindow own{{0, 1}, {0, 1}, true, {0, 1}, {99, 10}, {98, 10}};
  expect(opened({987, 100}, {10, 1}, true, own).second == own,
         "an end the reader states itself stands");
}

void checkCapacityGateAndSingleOpen() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedVideo, 1, 7, destructions));
  TestRig rig = makeRig(std::move(events));
  openRig(rig);

  rig.audio->capacityResult = NativeMediaConsumeResult::Backpressure;
  NativeMediaDispatcherStep blocked = rig.dispatcher->step();
  expect(blocked.action == NativeMediaDispatcherAction::BlockedAudio &&
             rig.source->readCalls == 0,
         "a live audio capacity gate prevents any merged source read");

  rig.audio->capacityResult = NativeMediaConsumeResult::Accepted;
  NativeMediaDispatcherStep delivered = rig.dispatcher->step();
  const NativeMediaDispatcherStats deliveredStats = rig.dispatcher->stats();
  expect(delivered.action == NativeMediaDispatcherAction::VideoSample &&
             rig.source->readCalls == 1 &&
             rig.video->acceptedBytes == std::vector<std::uint8_t>{7} &&
             deliveredStats.pending == NativeMediaPendingKind::None &&
             deliveredStats.pendingGeneration == 0 &&
             deliveredStats.pendingPayloadBytes == 0 &&
             deliveredStats.peakPendingPayloadBytes == 4,
         "one admitted read routes one selected encoded video sample while "
         "recording its same-step transient ownership high water");

  const NativeMediaDispatcherOpenOutcome repeated =
      rig.dispatcher->openLocalFile("again.mp4", requiredAvOptions(), 2);
  expect(repeated.status == NativeMediaDispatcherOpenStatus::Rejected &&
             rig.source->openCalls == 1,
         "dispatcher never opens or probes its sole source twice");
}

void checkLosslessSampleBackpressureAndProtocolGuard() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  auto byteSizeCalls = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 19, destructions, 1,
             byteSizeCalls));
  TestRig rig = makeRig(std::move(events));
  rig.audio->sampleResults = {NativeMediaConsumeResult::Backpressure,
                              NativeMediaConsumeResult::Accepted};
  openRig(rig);

  NativeMediaDispatcherStep first = rig.dispatcher->step();
  const std::uint64_t callsAfterStep =
      byteSizeCalls->load(std::memory_order_relaxed);
  NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(first.action == NativeMediaDispatcherAction::BlockedAudio &&
             stats.pending == NativeMediaPendingKind::AudioSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             stats.peakPendingPayloadBytes == 4 &&
             byteSizeCalls->load(std::memory_order_relaxed) == callsAfterStep &&
             rig.source->readCalls == 1 &&
             destructions->load(std::memory_order_relaxed) == 0,
         "audio backpressure retains the exact sole sample lease and stats "
         "reads only cached owner facts");

  NativeMediaDispatcherStep second = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(second.action == NativeMediaDispatcherAction::AudioSample &&
             stats.pending == NativeMediaPendingKind::None &&
             stats.pendingGeneration == 0 &&
             stats.pendingPayloadBytes == 0 &&
             stats.peakPendingPayloadBytes == 4 &&
             stats.audioSamples == 1 && rig.source->readCalls == 1 &&
             rig.audio->acceptedBytes == std::vector<std::uint8_t>{19} &&
             destructions->load(std::memory_order_relaxed) == 1,
         "retry transfers the original audio sample without a second read");

  auto badDestructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> badEvents;
  badEvents.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 23, badDestructions));
  TestRig bad = makeRig(std::move(badEvents));
  bad.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  bad.audio->takeOnBackpressure = true;
  openRig(bad);
  NativeMediaDispatcherStep violated = bad.dispatcher->step();
  const NativeMediaDispatcherStats violatedStats = bad.dispatcher->stats();
  expect(violated.action == NativeMediaDispatcherAction::Failed &&
             violated.failure ==
                 NativeMediaDispatcherFailure::ConsumerProtocol &&
             violatedStats.lifecycle ==
                 NativeMediaDispatcherLifecycleKind::FailureCancel &&
             violatedStats.pendingGeneration == 0 &&
             violatedStats.pendingPayloadBytes == 0 &&
             violatedStats.peakPendingPayloadBytes == 4 &&
             bad.source->readCalls == 1,
         "taking ownership while claiming backpressure fails closed");
  NativeMediaDispatcherStep retired = bad.dispatcher->step();
  expect(retired.action == NativeMediaDispatcherAction::Failed &&
             retired.wait == NativeMediaDispatcherWait::Terminal &&
             bad.source->readCalls == 1,
         "protocol failure retires consumers without reading again");
}

void checkDiscontinuityEndAndPerTrackCapacity() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(MediaDiscontinuity{1, 1, {5, 1000}});
  events.emplace_back(MediaDiscontinuity{1, 2, {5, 1000}});
  events.emplace_back(MediaEndOfStream{1, 2});
  events.emplace_back(
      sample(MediaSampleKind::EncodedVideo, 1, 31, destructions));
  events.emplace_back(MediaEndOfStream{1, 1});
  events.emplace_back(MediaSourceExhausted{1});
  TestRig rig = makeRig(std::move(events));
  rig.video->discontinuityResult = NativeMediaConsumeResult::Backpressure;
  openRig(rig);

  expect(rig.dispatcher->step().action ==
                 NativeMediaDispatcherAction::BlockedVideo &&
             rig.dispatcher->stats().pending ==
                 NativeMediaPendingKind::VideoDiscontinuity &&
             rig.dispatcher->stats().pendingGeneration == 1 &&
             rig.dispatcher->stats().pendingPayloadBytes == 0 &&
             rig.source->readCalls == 1,
         "discontinuity backpressure retains the sole source event");
  rig.video->discontinuityResult = NativeMediaConsumeResult::Accepted;
  expect(rig.dispatcher->step().action ==
                 NativeMediaDispatcherAction::VideoDiscontinuity &&
             rig.source->readCalls == 1,
         "video discontinuity retries without another source read");
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::AudioDiscontinuity,
         "audio discontinuity reaches only the audio consumer");
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::AudioEndOfStream,
         "audio EOS is routed exactly once");
  const std::uint64_t audioCapacityAtEnd = rig.audio->capacityCalls;
  rig.audio->capacityResult = NativeMediaConsumeResult::Backpressure;
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::VideoSample &&
             rig.audio->capacityCalls == audioCapacityAtEnd,
         "an ended audio track no longer gates remaining video reads");
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::VideoEndOfStream,
         "video EOS is routed exactly once");
  NativeMediaDispatcherStep exhausted = rig.dispatcher->step();
  const NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(exhausted.action == NativeMediaDispatcherAction::Exhausted &&
             stats.state == NativeMediaDispatcherState::Exhausted &&
             stats.videoDiscontinuities == 1 &&
             stats.audioDiscontinuities == 1 &&
             stats.videoEndMarkers == 1 && stats.audioEndMarkers == 1 &&
             rig.video->endCalls == 1 && rig.audio->endCalls == 1,
         "source exhaustion requires both exact EOS and drain proofs");
}

// A blocked video consumer must not close the audio lane's source reads. This
// is the structural break in the deadlock cycle "video full -> no reads -> PCM
// ring empties -> audio-owned clock freezes -> video never becomes due -> video
// stays full". The dispatcher absorbs refused video events into a bounded
// per-lane read-ahead queue, keeps pulling, and still routes the queued video
// events in exact source order once the video consumer reopens.
// Draining with a waiting audio drain must still pump the video drain. During
// an accurate seek the audio route is paused at the target and its terminal
// drain cannot finish until the clock runs; the clock runs only after video
// draws the frame covering the target; and when that frame sits behind the
// codec's reorder floor it is released by the video end-of-stream drain alone.
// Returning the blocked audio drain without pumping video was a deadlock for
// every seek into a file's last reorder window, broken only by the owner's
// watchdog. When video has nothing left to drain the blocked audio drain is
// reported as before, never the undrained-consumer protocol fault.
void checkDrainingAudioBlockDoesNotStarveVideoDrain() {
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(MediaEndOfStream{1, 2});
  events.emplace_back(MediaEndOfStream{1, 1});
  events.emplace_back(MediaSourceExhausted{1});
  TestRig rig = makeRig(std::move(events));
  // Both ports answer EOS with Draining, so each still owes a drain() proof
  // when the source is exhausted; both drains wait until the scripts below.
  rig.audio->endResult = NativeMediaConsumeResult::Draining;
  rig.video->endResult = NativeMediaConsumeResult::Draining;
  rig.audio->drainResults.assign(8, NativeMediaConsumerProgress::Quiescing);
  rig.video->drainResults.assign(8, NativeMediaConsumerProgress::Quiescing);
  openRig(rig);

  bool exhaustedSource = false;
  for (unsigned pass = 0; pass != 8 && !exhaustedSource; ++pass) {
    const NativeMediaDispatcherStep step = rig.dispatcher->step();
    exhaustedSource =
        step.action == NativeMediaDispatcherAction::SourceExhausted;
    expect(step.action != NativeMediaDispatcherAction::Failed,
           "the walk into Draining never fails");
  }
  expect(exhaustedSource && rig.dispatcher->stats().state ==
                                NativeMediaDispatcherState::Draining,
         "both EOS markers and exhaustion enter Draining with both drains "
         "still owed");

  rig.video->drainResults = {NativeMediaConsumerProgress::Quiescing,
                             NativeMediaConsumerProgress::Progress,
                             NativeMediaConsumerProgress::Done};
  rig.video->drainCursor = 0;
  rig.audio->drainResults.assign(6, NativeMediaConsumerProgress::Quiescing);
  rig.audio->drainCursor = 0;
  const std::uint64_t videoDrainsBefore = rig.video->drainCalls;
  NativeMediaDispatcherStep first = rig.dispatcher->step();
  expect(first.action == NativeMediaDispatcherAction::BlockedVideo &&
             first.wait == NativeMediaDispatcherWait::VideoConsumer &&
             rig.video->drainCalls == videoDrainsBefore + 1 &&
             rig.audio->drainCalls >= 1,
         "a waiting audio drain pumps the video drain before it is reported");
  NativeMediaDispatcherStep second = rig.dispatcher->step();
  expect(second.action == NativeMediaDispatcherAction::VideoProgress &&
             second.wait == NativeMediaDispatcherWait::CallAgain &&
             rig.video->drainCalls == videoDrainsBefore + 2,
         "video drain progress is reported while audio still waits");
  NativeMediaDispatcherStep third = rig.dispatcher->step();
  expect(third.action == NativeMediaDispatcherAction::VideoProgress &&
             rig.video->drainCalls == videoDrainsBefore + 3 &&
             rig.dispatcher->stats().videoDrained &&
             !rig.dispatcher->stats().audioDrained,
         "the video drain completes with the audio drain still owed");
  NativeMediaDispatcherStep fourth = rig.dispatcher->step();
  expect(fourth.action == NativeMediaDispatcherAction::BlockedAudio &&
             fourth.wait == NativeMediaDispatcherWait::AudioConsumer &&
             rig.video->drainCalls == videoDrainsBefore + 3 &&
             rig.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Draining,
         "with video drained the waiting audio drain is reported, not a "
         "protocol fault");
  rig.audio->drainResults.clear();
  rig.audio->drainCursor = 0;
  NativeMediaDispatcherStep exhausted = rig.dispatcher->step();
  expect(exhausted.action == NativeMediaDispatcherAction::Exhausted &&
             rig.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Exhausted,
         "the audio drain's completion exhausts the dispatcher");
}

void checkVideoLaneDecouplingKeepsAudioReadsAdmitted() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedVideo, 1, 11, destructions));
  events.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 21, destructions));
  events.emplace_back(
      sample(MediaSampleKind::EncodedVideo, 1, 12, destructions));
  events.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 22, destructions));
  TestRig rig = makeRig(std::move(events));
  openRig(rig);

  rig.video->capacityResult = NativeMediaConsumeResult::Backpressure;
  rig.video->sampleResults = {NativeMediaConsumeResult::Backpressure};

  const NativeMediaDispatcherStep deferred = rig.dispatcher->step();
  NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(deferred.action == NativeMediaDispatcherAction::BlockedVideo &&
             deferred.wait == NativeMediaDispatcherWait::CallAgain &&
             stats.pending == NativeMediaPendingKind::VideoSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             rig.source->readCalls == 1 &&
             destructions->load(std::memory_order_relaxed) == 0,
         "a refused video sample is deferred losslessly into the video lane "
         "and leaves no head-of-line blocker");

  const NativeMediaDispatcherStep audioThrough = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(audioThrough.action == NativeMediaDispatcherAction::AudioSample &&
             rig.source->readCalls == 2 &&
             rig.audio->acceptedBytes == std::vector<std::uint8_t>{21} &&
             stats.audioSamples == 1 && stats.videoSamples == 0 &&
             stats.pending == NativeMediaPendingKind::VideoSample &&
             stats.pendingPayloadBytes == 4,
         "a video consumer at capacity does not close the audio lane's reads");

  const NativeMediaDispatcherStep queued = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(queued.action == NativeMediaDispatcherAction::BlockedVideo &&
             queued.wait == NativeMediaDispatcherWait::CallAgain &&
             rig.source->readCalls == 3 && stats.pendingPayloadBytes == 8 &&
             rig.video->sampleCalls == 1,
         "a second video sample joins the lane without a second consumer "
         "offer, so per-lane order cannot be inverted");

  const NativeMediaDispatcherStep secondAudio = rig.dispatcher->step();
  expect(secondAudio.action == NativeMediaDispatcherAction::AudioSample &&
             rig.source->readCalls == 4 &&
             rig.audio->acceptedBytes ==
                 (std::vector<std::uint8_t>{21, 22}),
         "audio keeps flowing for as long as the video lane owns read-ahead");

  rig.video->capacityResult = NativeMediaConsumeResult::Accepted;
  rig.video->sampleResults.clear();
  const NativeMediaDispatcherStep firstDrain = rig.dispatcher->step();
  expect(firstDrain.action == NativeMediaDispatcherAction::VideoSample &&
             rig.video->acceptedBytes == std::vector<std::uint8_t>{11} &&
             rig.source->readCalls == 4,
         "a reopened video consumer drains the oldest deferred event first "
         "and without another source read");

  const NativeMediaDispatcherStep secondDrain = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(secondDrain.action == NativeMediaDispatcherAction::VideoSample &&
             rig.video->acceptedBytes ==
                 (std::vector<std::uint8_t>{11, 12}) &&
             stats.pending == NativeMediaPendingKind::None &&
             stats.pendingPayloadBytes == 0 &&
             stats.peakPendingPayloadBytes == 12,
         "the lane drains in exact source order and releases its whole lease, "
         "and the ownership high water counts the head-of-line lease plus the "
         "whole deferred lane");
}

// Per-lane order is one rule, not three: a sample, a discontinuity and an
// end-of-stream marker that arrive while older events of their own lane are
// still queued are all appended rather than offered. This pins the two arms the
// sample case above does not reach, including the proof that a queued marker
// latches no end-of-stream fact until it is actually routed.
void checkEveryEventKindQueuesBehindANonEmptyLane() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedVideo, 1, 61, destructions));
  events.emplace_back(MediaDiscontinuity{1, 1, {7, 1000}});
  events.emplace_back(MediaEndOfStream{1, 1});
  TestRig rig = makeRig(std::move(events));
  openRig(rig);

  rig.video->capacityResult = NativeMediaConsumeResult::Backpressure;
  rig.video->sampleResults = {NativeMediaConsumeResult::Backpressure};

  const NativeMediaDispatcherStep deferred = rig.dispatcher->step();
  expect(deferred.action == NativeMediaDispatcherAction::BlockedVideo &&
             deferred.wait == NativeMediaDispatcherWait::CallAgain &&
             rig.video->sampleCalls == 1,
         "a refused video sample makes the video lane non-empty");

  const NativeMediaDispatcherStep queuedDiscontinuity = rig.dispatcher->step();
  NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(queuedDiscontinuity.action ==
                 NativeMediaDispatcherAction::BlockedVideo &&
             queuedDiscontinuity.wait ==
                 NativeMediaDispatcherWait::CallAgain &&
             queuedDiscontinuity.track == 1 && rig.source->readCalls == 2 &&
             rig.video->discontinuityCalls == 0 &&
             stats.videoDiscontinuities == 0,
         "a discontinuity behind a non-empty video lane joins the queue "
         "without a consumer offer");

  const NativeMediaDispatcherStep queuedEnd = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(queuedEnd.action == NativeMediaDispatcherAction::BlockedVideo &&
             queuedEnd.wait == NativeMediaDispatcherWait::CallAgain &&
             queuedEnd.track == 1 && rig.source->readCalls == 3 &&
             rig.video->endCalls == 0 && stats.videoEndMarkers == 0 &&
             !stats.videoEndOfStream,
         "an end-of-stream marker behind a non-empty video lane joins the "
         "queue without a consumer offer and latches no end fact early");

  rig.video->capacityResult = NativeMediaConsumeResult::Accepted;
  rig.video->sampleResults.clear();
  expect(rig.dispatcher->step().action ==
                 NativeMediaDispatcherAction::VideoSample &&
             rig.video->acceptedBytes == std::vector<std::uint8_t>{61},
         "the lane drains its oldest event first");
  expect(rig.dispatcher->step().action ==
                 NativeMediaDispatcherAction::VideoDiscontinuity &&
             rig.video->discontinuityCalls == 1,
         "the queued discontinuity reaches the consumer in source order");
  const NativeMediaDispatcherStep drainedEnd = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(drainedEnd.action == NativeMediaDispatcherAction::VideoEndOfStream &&
             rig.video->endCalls == 1 && stats.videoEndMarkers == 1 &&
             stats.videoEndOfStream && rig.source->readCalls == 3,
         "the queued end-of-stream marker is routed last, and draining the "
         "lane needs no further source read");
}

void checkSourceFirstSeekCommitAndFailedSeekPreservation() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 41, destructions));
  int order = 0;
  TestRig rig = makeRig(std::move(events));
  rig.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  rig.video->flushResults = {NativeMediaConsumerProgress::Done};
  rig.audio->flushResults = {NativeMediaConsumerProgress::Quiescing,
                             NativeMediaConsumerProgress::Done};
  rig.source->order = &order;
  rig.video->order = &order;
  rig.audio->order = &order;
  openRig(rig);
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::BlockedAudio,
         "seek fixture retains one old-generation sample");

  NativeMediaDispatcherSeekOutcome seeking = rig.dispatcher->seek(
      MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(seeking.status == NativeMediaDispatcherSeekStatus::Pending &&
             stats.state == NativeMediaDispatcherState::Seeking &&
             stats.generation == 1 && stats.operationGeneration == 2 &&
             stats.consumerGeneration == 1 &&
             stats.lifecycleTargetGeneration == 2 &&
             stats.lifecycleVideoDone && !stats.lifecycleAudioDone &&
             stats.pending == NativeMediaPendingKind::AudioSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             stats.peakPendingPayloadBytes == 4 &&
             destructions->load(std::memory_order_relaxed) == 0,
         "seek remains unpublished while either consumer flush quiesces");
  expect(rig.source->seekOrder == 1 && rig.video->firstFlushOrder == 2 &&
             rig.audio->firstFlushOrder == 3,
         "source seek succeeds before either consumer flush begins");

  NativeMediaDispatcherStep committed = rig.dispatcher->step();
  stats = rig.dispatcher->stats();
  expect(committed.action == NativeMediaDispatcherAction::SeekCommitted &&
             stats.state == NativeMediaDispatcherState::Ready &&
             stats.generation == 2 && stats.consumerGeneration == 2 &&
             stats.pending == NativeMediaPendingKind::None &&
             stats.pendingGeneration == 0 &&
             stats.pendingPayloadBytes == 0 &&
             stats.peakPendingPayloadBytes == 4 &&
             rig.video->flushCalls == 1 && rig.audio->flushCalls == 2 &&
             rig.video->flushGenerations.front() ==
                 std::pair<MediaGeneration, MediaGeneration>{1, 2} &&
             rig.audio->flushGenerations.front() ==
                 std::pair<MediaGeneration, MediaGeneration>{1, 2} &&
             destructions->load(std::memory_order_relaxed) == 1,
         "both Done facts atomically publish seek and release old pending data");

  auto failedDestructions =
      std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> failedEvents;
  failedEvents.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 43, failedDestructions));
  TestRig failed = makeRig(std::move(failedEvents));
  failed.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  failed.source->seekAccepted = false;
  openRig(failed);
  static_cast<void>(failed.dispatcher->step());
  const NativeMediaDispatcherSeekOutcome rejected = failed.dispatcher->seek(
      MediaSourceSeekRequest{2, {4, 1}, MediaSeekMode::Accurate});
  stats = failed.dispatcher->stats();
  expect(rejected.status == NativeMediaDispatcherSeekStatus::Failed &&
             stats.state == NativeMediaDispatcherState::Failed &&
             stats.generation == 1 && stats.consumerGeneration == 1 &&
             stats.pending == NativeMediaPendingKind::AudioSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             stats.peakPendingPayloadBytes == 4 &&
             failed.video->flushCalls == 0 && failed.audio->flushCalls == 0 &&
             failed.video->cancelCalls == 0 &&
             failed.audio->cancelCalls == 0 &&
             failedDestructions->load(std::memory_order_relaxed) == 0,
         "failed source seek preserves the old consumer generation and sample");
  const NativeMediaDispatcherLifecycleOutcome closed =
      failed.dispatcher->close(1);
  expect(closed.status == NativeMediaDispatcherLifecycleStatus::Done &&
             failedDestructions->load(std::memory_order_relaxed) == 1,
         "exact old-generation close retires a failed seek safely");
}

void checkQuiescingCancelAndCloseProofs() {
  auto cancelDestructions =
      std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> cancelEvents;
  cancelEvents.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 51, cancelDestructions));
  TestRig cancelling = makeRig(std::move(cancelEvents));
  cancelling.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  cancelling.video->cancelResults = {NativeMediaConsumerProgress::Done};
  cancelling.audio->cancelResults = {
      NativeMediaConsumerProgress::Quiescing,
      NativeMediaConsumerProgress::Done};
  openRig(cancelling);
  static_cast<void>(cancelling.dispatcher->step());

  const NativeMediaDispatcherLifecycleOutcome pendingCancel =
      cancelling.dispatcher->cancel(1);
  NativeMediaDispatcherStats stats = cancelling.dispatcher->stats();
  expect(pendingCancel.status == NativeMediaDispatcherLifecycleStatus::Pending &&
             stats.state == NativeMediaDispatcherState::Cancelling &&
             stats.pending == NativeMediaPendingKind::AudioSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             stats.peakPendingPayloadBytes == 4 &&
             cancelDestructions->load(std::memory_order_relaxed) == 0,
         "cancel does not publish or release pending data while audio quiesces");
  NativeMediaDispatcherStep cancelled = cancelling.dispatcher->step();
  const NativeMediaDispatcherStats cancelledStats =
      cancelling.dispatcher->stats();
  expect(cancelled.action == NativeMediaDispatcherAction::Cancelled &&
             cancelledStats.state ==
                 NativeMediaDispatcherState::Cancelled &&
             cancelledStats.pendingGeneration == 0 &&
             cancelledStats.pendingPayloadBytes == 0 &&
             cancelledStats.peakPendingPayloadBytes == 4 &&
             cancelling.video->cancelCalls == 1 &&
             cancelling.audio->cancelCalls == 2 &&
             cancelDestructions->load(std::memory_order_relaxed) == 1,
         "cancel publishes only after both consumer Done facts");

  auto closeDestructions =
      std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> closeEvents;
  closeEvents.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 53, closeDestructions));
  TestRig closing = makeRig(std::move(closeEvents));
  closing.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  closing.video->closeResults = {NativeMediaConsumerProgress::Done};
  closing.audio->closeResults = {NativeMediaConsumerProgress::Quiescing,
                                 NativeMediaConsumerProgress::Done};
  openRig(closing);
  static_cast<void>(closing.dispatcher->step());

  const NativeMediaDispatcherLifecycleOutcome pendingClose =
      closing.dispatcher->close(1);
  stats = closing.dispatcher->stats();
  require(pendingClose.status == NativeMediaDispatcherLifecycleStatus::Pending &&
             stats.state == NativeMediaDispatcherState::Closing &&
             stats.pending == NativeMediaPendingKind::AudioSample &&
             stats.pendingGeneration == 1 &&
             stats.pendingPayloadBytes == 4 &&
             stats.peakPendingPayloadBytes == 4 &&
             closing.dispatcher->descriptor() != nullptr &&
             closeDestructions->load(std::memory_order_relaxed) == 0,
         "close retains state and ownership while one consumer quiesces");
  NativeMediaDispatcherStep closed = closing.dispatcher->step();
  const NativeMediaDispatcherStats closedStats = closing.dispatcher->stats();
  require(closed.action == NativeMediaDispatcherAction::Closed &&
             closedStats.state == NativeMediaDispatcherState::Closed &&
             closedStats.pendingGeneration == 0 &&
             closedStats.pendingPayloadBytes == 0 &&
             closedStats.peakPendingPayloadBytes == 4 &&
             closing.dispatcher->descriptor() == nullptr &&
             closing.source->closeCalls == 1 &&
             closing.video->closeCalls == 1 &&
             closing.audio->closeCalls == 2 &&
             closeDestructions->load(std::memory_order_relaxed) == 1,
         "Closed is published only after both consumers explicitly finish");
}

void checkExactTerminalRetirement() {
  auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(
      sample(MediaSampleKind::EncodedAudio, 2, 61, destructions));
  int order = 0;
  TestRig rig = makeRig(std::move(events));
  rig.audio->sampleResults = {NativeMediaConsumeResult::Backpressure};
  rig.video->retireResults = {NativeMediaConsumerProgress::Done};
  rig.audio->retireResults = {NativeMediaConsumerProgress::Quiescing,
                              NativeMediaConsumerProgress::Done};
  rig.source->order = &order;
  rig.video->order = &order;
  rig.audio->order = &order;
  rig.video->observedDestructions = destructions;
  rig.audio->observedDestructions = destructions;
  openRig(rig);
  expect(rig.dispatcher->step().action ==
             NativeMediaDispatcherAction::BlockedAudio,
         "retirement fixture retains one source-owned payload");

  const NativeMediaDispatcherLifecycleOutcome wrongExpected =
      rig.dispatcher->retire(2, 9);
  const NativeMediaDispatcherLifecycleOutcome staleInvalidation =
      rig.dispatcher->retire(1, 1);
  expect(wrongExpected.status ==
                 NativeMediaDispatcherLifecycleStatus::Rejected &&
             wrongExpected.generation == 9 &&
             staleInvalidation.status ==
                 NativeMediaDispatcherLifecycleStatus::Rejected &&
             staleInvalidation.generation == 1 &&
             rig.source->closeCalls == 0 && rig.video->retireCalls == 0 &&
             rig.audio->retireCalls == 0,
         "wrong owner generation and stale invalidation are entirely inert");

  const NativeMediaDispatcherLifecycleOutcome pending =
      rig.dispatcher->retire(1, 9);
  NativeMediaDispatcherStats stats = rig.dispatcher->stats();
  expect(pending.status == NativeMediaDispatcherLifecycleStatus::Pending &&
             pending.generation == 9 &&
             stats.state == NativeMediaDispatcherState::Retiring &&
             stats.lifecycle == NativeMediaDispatcherLifecycleKind::Retire &&
             stats.lifecycleTargetGeneration == 9 &&
             stats.retirementExpectedGeneration == 1 &&
             stats.retirementInvalidationGeneration == 9 &&
             stats.pending == NativeMediaPendingKind::None &&
             stats.pendingGeneration == 0 &&
             stats.pendingPayloadBytes == 0 &&
             stats.peakPendingPayloadBytes == 4 &&
             rig.source->effectiveCancelGenerations ==
                 std::vector<MediaGeneration>{1} &&
             rig.source->closeCalls == 1 &&
             rig.source->firstCancelOrder != 0 &&
             rig.source->firstCancelOrder < rig.source->firstCloseOrder &&
             rig.source->firstCloseOrder < rig.video->firstRetireOrder &&
             rig.source->firstCloseOrder < rig.audio->firstRetireOrder &&
             rig.video->payloadReleasedAtFirstRetire &&
             rig.audio->payloadReleasedAtFirstRetire &&
             rig.video->retireGenerations ==
                 std::vector<std::pair<MediaGeneration, MediaGeneration>>{
                     {1, 9}} &&
             rig.audio->retireGenerations ==
                 std::vector<std::pair<MediaGeneration, MediaGeneration>>{
                     {1, 9}},
         "terminal retire cancels then closes the source and releases pending "
         "ownership before exact per-port retirement");

  const NativeMediaDispatcherLifecycleOutcome mismatchedRetry =
      rig.dispatcher->retire(1, 10);
  const NativeMediaDispatcherLifecycleOutcome competingClose =
      rig.dispatcher->close(9);
  const NativeMediaDispatcherLifecycleOutcome competingCancel =
      rig.dispatcher->cancel(1);
  const NativeMediaDispatcherSeekOutcome competingSeek = rig.dispatcher->seek(
      MediaSourceSeekRequest{10, {4, 1}, MediaSeekMode::Accurate});
  expect(mismatchedRetry.status ==
                 NativeMediaDispatcherLifecycleStatus::Rejected &&
             mismatchedRetry.generation == 10 &&
             competingClose.status ==
                 NativeMediaDispatcherLifecycleStatus::Rejected &&
             competingCancel.status ==
                 NativeMediaDispatcherLifecycleStatus::Rejected &&
             competingSeek.status == NativeMediaDispatcherSeekStatus::Rejected &&
             rig.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Retiring &&
             rig.dispatcher->stats().lifecycle ==
                 NativeMediaDispatcherLifecycleKind::Retire &&
             rig.source->closeCalls == 1 && rig.video->retireCalls == 1 &&
             rig.audio->retireCalls == 1,
         "mismatched retirement and competing lifecycle commands cannot "
         "disturb the installed retirement pair");

  const NativeMediaDispatcherLifecycleOutcome done =
      rig.dispatcher->retire(1, 9);
  stats = rig.dispatcher->stats();
  expect(done.status == NativeMediaDispatcherLifecycleStatus::Done &&
             done.generation == 9 &&
             stats.state == NativeMediaDispatcherState::Closed &&
             stats.generation == 9 &&
             stats.lifecycle == NativeMediaDispatcherLifecycleKind::None &&
             stats.pendingGeneration == 0 &&
             stats.pendingPayloadBytes == 0 &&
             stats.peakPendingPayloadBytes == 4 &&
             rig.source->closeCalls == 1 && rig.video->retireCalls == 1 &&
             rig.audio->retireCalls == 2,
         "only an exact dual-Done retry publishes Closed at the invalidation");
  const NativeMediaDispatcherLifecycleOutcome repeatedDone =
      rig.dispatcher->retire(1, 9);
  expect(repeatedDone.status == NativeMediaDispatcherLifecycleStatus::Done &&
             repeatedDone.generation == 9 && rig.audio->retireCalls == 2,
         "the completed exact retirement pair is idempotent");

  TestRig seeking = makeRig({});
  seeking.video->flushResults = {NativeMediaConsumerProgress::Quiescing};
  seeking.audio->flushResults = {NativeMediaConsumerProgress::Quiescing};
  openRig(seeking);
  const NativeMediaDispatcherSeekOutcome seekPending = seeking.dispatcher->seek(
      MediaSourceSeekRequest{2, {3, 1}, MediaSeekMode::Accurate});
  expect(seekPending.status == NativeMediaDispatcherSeekStatus::Pending &&
             seeking.dispatcher->stats().generation == 1 &&
             seeking.dispatcher->stats().videoExposedGeneration == 2 &&
             seeking.dispatcher->stats().audioExposedGeneration == 2,
         "a quiescing seek target is recorded as exposed without publication");
  expect(seeking.dispatcher->retire(1, 2).status ==
             NativeMediaDispatcherLifecycleStatus::Rejected,
         "terminal invalidation must be above a pending seek target");
  const NativeMediaDispatcherLifecycleOutcome superseded =
      seeking.dispatcher->retire(1, 7);
  expect(superseded.status == NativeMediaDispatcherLifecycleStatus::Done &&
             superseded.generation == 7 &&
             seeking.video->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{2, 7} &&
             seeking.audio->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{2, 7} &&
             seeking.dispatcher->stats().generation == 7 &&
             seeking.dispatcher->timeline() == std::nullopt,
         "terminal retirement supersedes a pending seek and prevents its "
         "candidate facts from ever publishing");

  // Partial configure failure under parallel port configuration.
  //
  // openLocalFile() configures audio on a joined worker thread while it
  // configures video on the owner thread, because VTDecompressionSessionCreate
  // and AudioUnitInitialize are independent and both IPC-bound; serializing
  // them charges every open the sum of their latencies. Both ports are
  // called, and both are stamped as exposed at the exact generation on the
  // owner thread before either configure() runs.
  //
  // Exposure accounting must be exact, and there must never be an
  // exposed-but-unaccounted port. The fixture proves that no-leak property on
  // the harder case: audio genuinely configured, video
  // failed, and audio must still be retired exactly once, at generation 4, by
  // the ordinary retirement machinery -- configured ports are always retired
  // ports, whichever port lost the race.
  TestRig partial = makeRig({});
  partial.video->configureResult = NativeMediaConsumeResult::Unsupported;
  const NativeMediaDispatcherOpenOutcome partialOpen =
      partial.dispatcher->openLocalFile("partial.mp4", requiredAvOptions(), 4);
  expect(partialOpen.status == NativeMediaDispatcherOpenStatus::Failed &&
             partial.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Failed &&
             partial.video->configureCalls == 1 &&
             partial.audio->configureCalls == 1 &&
             partial.audio->configuredGeneration == 4 &&
             partial.dispatcher->stats().videoExposedGeneration == 4 &&
             partial.dispatcher->stats().audioExposedGeneration == 4,
         "parallel configuration exposes both ports at the exact generation "
         "even when one of them rejects the open");
  const NativeMediaDispatcherLifecycleOutcome partialRetired =
      partial.dispatcher->retire(4, 8);
  expect(partialRetired.status == NativeMediaDispatcherLifecycleStatus::Done &&
             partial.video->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{4, 8} &&
             partial.audio->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{4, 8} &&
             partial.audio->retireCalls == partial.audio->configureCalls &&
             partial.video->retireCalls == partial.video->configureCalls,
         "a port that configured while its peer failed is retired exactly "
         "once at the generation it was configured with, so the failed open "
         "leaks no configured port");
}

// Parallel open-time configure: the worker must never outlive openLocalFile,
// and an owner-visible event that lands in the middle of the configure window
// must not be able to observe a half-exposed dispatcher or strand a port.
//
// Each case holds the video port inside configure() while the audio worker is
// running, so the two configures genuinely overlap rather than the worker
// merely finishing first. The requestCancel() that lands in that window is the
// documented cross-thread seam, so this is exactly the "cancel mid-open" shape
// the parallel-configure design has to survive.
void checkParallelConfigureJoinsAndRetiresExactly() {
  // Case 1: cancellation lands mid-open while both ports configure.
  // The open still completes, both ports are configured exactly once at the
  // exact generation, and the worker is joined before openLocalFile returns.
  TestRig cancelled = makeRig({});
  NativeMediaDispatcher* cancelledDispatcher = cancelled.dispatcher.get();
  std::atomic<bool> cancelDelivered{false};
  cancelled.video->configureHook = [cancelledDispatcher, &cancelDelivered]() {
    std::thread canceller([cancelledDispatcher, &cancelDelivered]() {
      cancelledDispatcher->requestCancel(4);
      cancelDelivered.store(true, std::memory_order_release);
    });
    canceller.join();
    // Widen the overlap so the audio worker is still inside configure().
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  };
  const NativeMediaDispatcherOpenOutcome cancelledOpen =
      cancelled.dispatcher->openLocalFile("cancel.mp4", requiredAvOptions(), 4);
  expect(cancelDelivered.load(std::memory_order_acquire) &&
             cancelled.video->configureCalls == 1 &&
             cancelled.audio->configureCalls == 1 &&
             cancelled.video->configuredGeneration == 4 &&
             cancelled.audio->configuredGeneration == 4 &&
             cancelledOpen.generation == 4,
         "a cancellation landing inside the parallel configure window still "
         "joins the audio worker and exposes both ports exactly once");
  // Whatever verdict the open reached, terminal retirement must name both
  // ports exactly once at the generation they were configured with.
  const NativeMediaDispatcherLifecycleOutcome cancelledRetired =
      cancelled.dispatcher->retire(cancelled.dispatcher->stats().generation, 11);
  expect(cancelledRetired.status == NativeMediaDispatcherLifecycleStatus::Done &&
             cancelled.video->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{4, 11} &&
             cancelled.audio->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{4, 11} &&
             cancelled.video->retireCalls == cancelled.video->configureCalls &&
             cancelled.audio->retireCalls == cancelled.audio->configureCalls,
         "a cancelled-mid-open generation is retired exactly once per port");

  // Case 2: the same mid-open cancellation, but video also rejects the open.
  // This is the no-leak case: audio genuinely configured on the worker, video
  // failed on the owner thread, and audio must still be retired exactly.
  TestRig lost = makeRig({});
  NativeMediaDispatcher* lostDispatcher = lost.dispatcher.get();
  lost.video->configureResult = NativeMediaConsumeResult::Unsupported;
  lost.video->configureHook = [lostDispatcher]() {
    std::thread canceller(
        [lostDispatcher]() { lostDispatcher->requestCancel(5); });
    canceller.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  };
  const NativeMediaDispatcherOpenOutcome lostOpen =
      lost.dispatcher->openLocalFile("lost.mp4", requiredAvOptions(), 5);
  expect(lostOpen.status == NativeMediaDispatcherOpenStatus::Failed &&
             lost.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Failed &&
             lost.video->configureCalls == 1 &&
             lost.audio->configureCalls == 1 &&
             lost.audio->configuredGeneration == 5 &&
             lost.dispatcher->stats().audioExposedGeneration == 5,
         "a video rejection during a cancelled parallel configure still joins "
         "and accounts the audio port");
  const NativeMediaDispatcherLifecycleOutcome lostRetired =
      lost.dispatcher->retire(5, 12);
  expect(lostRetired.status == NativeMediaDispatcherLifecycleStatus::Done &&
             lost.audio->retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{5, 12} &&
             lost.audio->retireCalls == lost.audio->configureCalls &&
             lost.video->retireCalls == lost.video->configureCalls,
         "the losing parallel configure leaks no configured audio port");
}

void checkFormatChangeFailsClosed() {
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(MediaFormatChanged{1, videoTrack()});
  TestRig rig = makeRig(std::move(events));
  openRig(rig);
  NativeMediaDispatcherStep failed = rig.dispatcher->step();
  expect(failed.action == NativeMediaDispatcherAction::Failed &&
             failed.failure == NativeMediaDispatcherFailure::FormatChanged &&
             rig.dispatcher->stats().state ==
                 NativeMediaDispatcherState::Failed &&
             rig.dispatcher->stats().lifecycle ==
                 NativeMediaDispatcherLifecycleKind::FailureCancel &&
             rig.source->readCalls == 1,
         "midstream format change fails closed instead of rebuilding");
  failed = rig.dispatcher->step();
  expect(failed.action == NativeMediaDispatcherAction::Failed &&
             failed.wait == NativeMediaDispatcherWait::Terminal &&
             rig.source->readCalls == 1,
         "format failure retires both consumers without another source read");
}

}  // namespace

void backendTrackRetry() {
  const auto candidate = [](MediaTrackId id) {
    auto d = std::make_shared<MediaSourceDescriptor>(*descriptor());
    d->inventory.audio = 3;
    d->inventory.total = 4;
    d->selectedAudio = id;
    for (auto& track : d->tracks)
      if (track.kind == MediaTrackKind::Audio) track.id = id;
    return d;
  };
  for (unsigned mode = 0; mode < 6; ++mode) {
    auto rig = makeRigWithDescriptor(candidate(2), {});
    // A source whose wrapped backend cannot retry (MPEG-TS, libavformat)
    // configures both lanes at once and fails on the first audio refusal.
    if (mode == 5) rig.source->retrySupported = false;
    rig.source->retryDescriptors = {candidate(3), candidate(4)};
    if (mode == 4) rig.source->retryDescriptors = {candidate(3)};
    rig.audio->allowOpenReset = true;
    rig.audio->configureHook = [&] {
      rig.audio->configureResult = rig.audio->configuredTrack == 4
          ? NativeMediaConsumeResult::Accepted : NativeMediaConsumeResult::Failed;
      if (mode != 1 && mode != 5 && rig.audio->configuredTrack != 4)
        expect(rig.video->configureCalls == 0, "video stays unexposed until audio admitted");
      if (mode == 3) rig.dispatcher->requestCancel(1);
    };
    auto options = requiredAvOptions();
    if (mode == 1) options.selection.preferredAudio = 2;
    if (mode == 2) rig.audio->closeResults = {NativeMediaConsumerProgress::Quiescing};
    const auto out = rig.dispatcher->openLocalFile("retry.mka", options, 1);
    if (mode == 0) {
      expect(out.status == NativeMediaDispatcherOpenStatus::Ready &&
             rig.dispatcher->descriptor()->selectedAudio == 4 &&
             rig.audio->configureCalls == 3 && rig.audio->openResets == 2 &&
             rig.source->rejectedTracks == std::vector<MediaTrackId>{2,3} &&
             rig.video->configureCalls == 1 && rig.audio->sampleCalls == 0,
             "two backend refusals retire before third candidate admission");
    } else if (mode == 3) {
      expect(out.status == NativeMediaDispatcherOpenStatus::Cancelled &&
             rig.audio->configureCalls == 1, "cancellation survives retry retirement");
    } else if (mode == 4) {
      const auto stats = rig.dispatcher->stats();
      expect(out.status == NativeMediaDispatcherOpenStatus::Unsupported &&
             stats.state == NativeMediaDispatcherState::Unsupported &&
             stats.failure == NativeMediaDispatcherFailure::None &&
             stats.refusal == MediaRefusalClass::AudioTrackRetryExhausted &&
             std::string_view(nativeMediaDispatcherFailureName(stats)) ==
                 "UnsupportedSource" &&
             rig.dispatcher->failureMessage().starts_with(
                 "AudioBackendConfigurationRefused: track 2: "),
             "exhausted candidates decline the file without a dispatcher failure");
    } else if (mode == 5) {
      expect(out.status == NativeMediaDispatcherOpenStatus::Failed &&
             rig.source->rejectedTracks.empty() &&
             rig.audio->configureCalls == 1 && rig.video->configureCalls == 1 &&
             rig.dispatcher->stats().refusal ==
                 MediaRefusalClass::AudioBackendConfigurationRefused,
             "a source without retry never takes the serial retry path");
    } else {
      expect(out.status == NativeMediaDispatcherOpenStatus::Failed &&
             rig.source->rejectedTracks.empty() && rig.audio->configureCalls == 1 &&
             rig.dispatcher->failureMessage().find("track 2") != std::string::npos,
             "explicit track and pending close refuse by track without switching");
    }
  }
}

void checkStopCancellationPreservesRetirementAuthority() {
  std::vector<MediaSourceReadResult> events;
  events.emplace_back(MediaSourceCancelled{1});
  auto rig = makeRig(std::move(events));
  openRig(rig);
  rig.source->duringRead = [&] { rig.dispatcher->requestRetirementCancellation(1); };
  const auto step = rig.dispatcher->step();
  expect(step.action == NativeMediaDispatcherAction::Idle &&
             step.wait == NativeMediaDispatcherWait::Command &&
             rig.video->cancelCalls == 0 && rig.audio->cancelCalls == 0,
         "Stop during read cannot issue an independent consumer Cancel");
  const auto retired = rig.dispatcher->retire(1, 9);
  expect(retired.status == NativeMediaDispatcherLifecycleStatus::Done &&
             rig.video->retireGenerations == std::vector<std::pair<MediaGeneration, MediaGeneration>>{{1, 9}} &&
             rig.audio->retireGenerations == std::vector<std::pair<MediaGeneration, MediaGeneration>>{{1, 9}},
         "Stop retains the exact owner invalidation through interrupted read");
}

int main() {
  {
    MediaSourceDescriptor d;
    d.duration={77,1};
    auto video=videoTrack();
    video.duration={77,1};
    d.selectedVideo=video.id;
    d.tracks.push_back(video);
    auto audio=audioTrack();
    audio.duration={55313608,720000};
    d.selectedAudio=audio.id;
    d.tracks.push_back(audio);
    const auto end=presentableSeekCeiling(d);
    expect(compareMediaTime(end,MediaTime{77*48000-1,48000})==MediaTimeOrder::Equal,
           "a seek reaches past a sound that ends first, to the last frame of the silence after it");
    d.selectedVideo.reset();
    expect(presentableSeekCeiling(d)==MediaTime{3687573,48000},
           "sound alone: the seek ceiling includes fractional AAC audio end and ceiling-frame rounding");
  }

  checkStopCancellationPreservesRetirementAuthority();
  backendTrackRetry();
  static_assert(
      noexcept(std::declval<const NativeMediaDispatcher&>().stats()));
  static_assert(std::is_trivially_copyable_v<NativeMediaDispatcherStep>);
  static_assert(std::is_trivially_copyable_v<NativeMediaDispatcherStats>);
  static_assert(
      std::is_trivially_copyable_v<NativeMediaDispatcherLifecycleOutcome>);

  checkExactPreEntryCancellationAndPublicationOrder();
  checkArmFailureNeverEntersAndHighWaterNeverReuses();
  checkPreparedContextIdentity();
  checkExactGenerationTimelines();
  checkExactAudioGenerationWindows();
  checkSoundThatEndsFirst();
  checkCapacityGateAndSingleOpen();
  checkLosslessSampleBackpressureAndProtocolGuard();
  checkDiscontinuityEndAndPerTrackCapacity();
  checkDrainingAudioBlockDoesNotStarveVideoDrain();
  checkVideoLaneDecouplingKeepsAudioReadsAdmitted();
  checkEveryEventKindQueuesBehindANonEmptyLane();
  checkSourceFirstSeekCommitAndFailedSeekPreservation();
  checkQuiescingCancelAndCloseProofs();
  checkExactTerminalRetirement();
  checkParallelConfigureJoinsAndRetiresExactly();
  checkFormatChangeFailsClosed();
  if (failures != 0) {
    return 1;
  }
  std::cout << "native media dispatcher checks passed\n";
  return 0;
}
