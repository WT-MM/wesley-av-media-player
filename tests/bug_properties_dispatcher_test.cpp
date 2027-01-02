// Property tests for fixed bugs in the native media dispatcher, driven through
// the shared fake source and consumers in support/dispatcher_rig.hpp. Ledger:
// docs/bug-properties.md (D-xx).

#include "media/media_codec_facts.hpp"

#include "support/dispatcher_rig.hpp"
#include "support/property.hpp"

#include <algorithm>

namespace {

using wam::test::forAll;
using wam::test::Random;

std::string randomText(Random& random, int minimum) {
  std::string text;
  const auto length = random.range(minimum, 40);
  for (std::int64_t index = 0; index < length; ++index) {
    text.push_back(static_cast<char>(random.range(0x20, 0x7e)));
  }
  return text;
}

MediaRefusalClass randomRefusal(Random& random) {
  return static_cast<MediaRefusalClass>(random.range(
      1, static_cast<std::int64_t>(
             MediaRefusalClass::AudioTrackRetryUnavailable)));
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

// D-01 (B130, B299, B356, B397): a declined file was recorded as a dispatcher
// failure (and once deadlocked retirement), the Unsupported branch dropped the
// source's text and class, and a failed open kept only a generic Protocol
// message. Rule: whatever text and refusal class the source answers an open
// with, Unsupported leaves the dispatcher terminally Unsupported with no
// failure, the source's class, the source's exact text and the name
// UnsupportedSource, and a terminal retire is then Done at once; Failed
// leaves it Failed at SourceOpen with that same exact text and class.
void sourceVerdictSurvivesUnchanged() {
  forAll("D-01 a source's open verdict, class and text reach the dispatcher",
         0xD101, 1000, [](Random& random, std::ostream& describe) {
    TestRig rig = makeRig({});
    const bool unsupported = random.chance(1, 2);
    rig.source->openStatus = unsupported ? MediaSourceOpenStatus::Unsupported
                                         : MediaSourceOpenStatus::Failed;
    rig.source->openError = randomText(random, 1);
    rig.source->openRefusal = randomRefusal(random);
    const auto generation =
        static_cast<MediaGeneration>(random.range(1, 1'000'000));
    describe << (unsupported ? "Unsupported" : "Failed") << " class "
             << mediaRefusalClassName(rig.source->openRefusal) << " text \""
             << rig.source->openError << "\" generation " << generation;
    const auto opened = rig.dispatcher->openLocalFile(
        "declined.mp4", requiredAvOptions(), generation);
    const NativeMediaDispatcherStats stats = rig.dispatcher->stats();
    describe << " -> status " << static_cast<int>(opened.status) << " state "
             << static_cast<int>(stats.state) << " failure "
             << static_cast<int>(stats.failure) << " class "
             << mediaRefusalClassName(stats.refusal) << " text \""
             << rig.dispatcher->failureMessage() << "\"";
    const bool sameText =
        rig.dispatcher->failureMessage() == rig.source->openError &&
        stats.refusal == rig.source->openRefusal;
    if (unsupported) {
      if (!sameText ||
          opened.status != NativeMediaDispatcherOpenStatus::Unsupported ||
          stats.state != NativeMediaDispatcherState::Unsupported ||
          stats.failure != NativeMediaDispatcherFailure::None ||
          std::string_view(nativeMediaDispatcherFailureName(stats)) !=
              "UnsupportedSource" ||
          rig.dispatcher->step().wait != NativeMediaDispatcherWait::Terminal) {
        return false;
      }
      // B397: the declined file then retires cleanly in bounded calls.
      const auto retired = rig.dispatcher->retire(stats.generation,
                                                  generation + 1);
      describe << "; retire " << static_cast<int>(retired.status);
      return retired.status == NativeMediaDispatcherLifecycleStatus::Done;
    }
    return sameText &&
           opened.status == NativeMediaDispatcherOpenStatus::Failed &&
           stats.state == NativeMediaDispatcherState::Failed &&
           stats.failure == NativeMediaDispatcherFailure::SourceOpen;
  });
}

// D-02 (B326, B352, B356, B387): terminal failures latched with empty text, a
// port's own error out-parameter (or, for capacity(), its latched
// failureText()) was discarded, and with parallel configure a port configured
// while its peer failed could leak. Rule: whichever port refuses -- video or
// audio configure, a later trySample or capacity() -- with whatever refusal
// and text, and with or without a cancel landing inside configure,
// the dispatcher ends Failed with non-empty text that carries the port's text
// unchanged; and a terminal retire then retires each port exactly as many
// times as it was configured, at the configured generation.
void portRefusalTextSurvivesAndRetiresExactly() {
  forAll("D-02 a port's refusal text reaches the terminal line; retire is exact",
         0xD201, 600, [](Random& random, std::ostream& describe) {
    auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::vector<MediaSourceReadResult> events;
    // 0/1: video/audio configure, 2: both, 3: trySample, 4/5: video/audio
    // capacity (no out-parameter; the port's latched failureText()).
    const int port = static_cast<int>(random.range(0, 5));
    const bool videoSample = random.chance(1, 2);
    const auto generation =
        static_cast<MediaGeneration>(random.range(1, 1'000'000));
    if (port >= 3) {
      events.emplace_back(sample(videoSample ? MediaSampleKind::EncodedVideo
                                             : MediaSampleKind::EncodedAudio,
                                 videoSample ? 1 : 2, 7, destructions,
                                 generation));
    }
    TestRig rig = makeRig(std::move(events));
    constexpr NativeMediaConsumeResult kRefusals[] = {
        NativeMediaConsumeResult::Failed, NativeMediaConsumeResult::Unsupported,
        NativeMediaConsumeResult::StaleGeneration};
    const NativeMediaConsumeResult refusal = random.pick(kRefusals);
    const std::string text = random.chance(1, 5) ? "" : randomText(random, 1);
    describe << "port " << port << " refuses " << static_cast<int>(refusal)
             << " text \"" << text << "\" generation " << generation;
    FakeConsumerState& video = *rig.video;
    FakeConsumerState& audio = *rig.audio;
    if (port == 0 || port == 2) {
      video.configureResult = refusal;
      video.refusalText = text;
    }
    if (port == 1 || port == 2) {
      audio.configureResult = refusal;
      audio.refusalText = port == 2 ? text + "/audio" : text;
    }
    if (random.chance(1, 3)) {
      describe << " cancel-in-configure";
      NativeMediaDispatcher* dispatcher = rig.dispatcher.get();
      video.configureHook = [dispatcher, generation]() {
        std::thread canceller(
            [dispatcher, generation]() { dispatcher->requestCancel(generation); });
        canceller.join();
      };
    }
    const auto opened = rig.dispatcher->openLocalFile(
        "refused.mp4", requiredAvOptions(), generation);
    if (port >= 3) {
      if (opened.status != NativeMediaDispatcherOpenStatus::Ready) {
        describe << "; open not Ready";
        return opened.status == NativeMediaDispatcherOpenStatus::Cancelled;
      }
      if (port == 3) {
        FakeConsumerState& refusing = videoSample ? video : audio;
        refusing.sampleResults = {refusal};
        refusing.refusalText = text;
      } else {
        FakeConsumerState& refusing = port == 4 ? video : audio;
        refusing.capacityResult = refusal;
        refusing.latchedFailureText = text;
      }
      for (int step = 0; step < 8; ++step) {
        if (rig.dispatcher->step().wait == NativeMediaDispatcherWait::Terminal) {
          break;
        }
      }
    }
    const NativeMediaDispatcherStats stats = rig.dispatcher->stats();
    const std::string& message = rig.dispatcher->failureMessage();
    describe << " -> state " << static_cast<int>(stats.state) << " failure "
             << static_cast<int>(stats.failure) << " text \"" << message << "\"";
    const bool cancelled = stats.state == NativeMediaDispatcherState::Cancelled;
    if (!cancelled) {
      if (stats.state != NativeMediaDispatcherState::Failed ||
          stats.failure == NativeMediaDispatcherFailure::None ||
          message.empty()) {
        return false;
      }
      // With both ports refusing, video's verdict is decided first.
      if (!text.empty() && !contains(message, text)) {
        return false;
      }
    }
    const auto invalidation =
        generation + static_cast<MediaGeneration>(random.range(1, 100));
    video.retireResults = {random.chance(1, 2)
                               ? NativeMediaConsumerProgress::Progress
                               : NativeMediaConsumerProgress::Done};
    NativeMediaDispatcherLifecycleOutcome retired{};
    const MediaGeneration expected = stats.generation;
    for (int attempt = 0; attempt < 8; ++attempt) {
      retired = rig.dispatcher->retire(expected, invalidation);
      if (retired.status != NativeMediaDispatcherLifecycleStatus::Pending) {
        break;
      }
    }
    describe << "; retire " << static_cast<int>(retired.status) << " video "
             << video.configureCalls << "/" << video.retireCalls << " audio "
             << audio.configureCalls << "/" << audio.retireCalls;
    const auto retiredExactly = [&](const FakeConsumerState& state) {
      if (state.configureCalls == 0) {
        return state.retireCalls == 0;
      }
      return !state.retireGenerations.empty() &&
             state.retireGenerations.back() ==
                 std::pair<MediaGeneration, MediaGeneration>{
                     state.configuredGeneration, invalidation} &&
             std::all_of(state.retireGenerations.begin(),
                         state.retireGenerations.end(), [&](const auto& pair) {
                           return pair == state.retireGenerations.back();
                         });
    };
    return retired.status == NativeMediaDispatcherLifecycleStatus::Done &&
           retiredExactly(video) && retiredExactly(audio);
  });
}

// A payload that reports a generated logical size without allocating it and
// books its destruction against the bytes its lane has released.
class SizedPayload final : public MediaPayloadStorage {
 public:
  SizedPayload(std::uint8_t id, std::size_t size,
               std::shared_ptr<std::size_t> released)
      : id_{std::byte{id}}, size_(size), released_(std::move(released)) {}
  ~SizedPayload() override { *released_ += size_; }

  [[nodiscard]] std::size_t byteSize() const noexcept override { return size_; }
  // Only the identifying first byte is readable; the dispatcher never reads
  // payload bytes, it only sizes them.
  [[nodiscard]] std::span<const std::byte>
  contiguousBytes() const noexcept override {
    return {id_.data(), id_.size()};
  }
  [[nodiscard]] bool copyBytes(std::size_t,
                               std::span<std::byte>) const noexcept override {
    return false;
  }

 protected:
  [[nodiscard]] std::optional<NativePayloadKind>
  nativePayloadKind() const noexcept override {
    return std::nullopt;
  }
  [[nodiscard]] const void* borrowedNativePayload() const noexcept override {
    return nullptr;
  }

 private:
  std::array<std::byte, 1> id_;
  std::size_t size_;
  std::shared_ptr<std::size_t> released_;
};

// D-03 (B112, B390, B392): lane writers checked only the event count, so the
// retained video read-ahead was bounded only structurally (24 x 8 MiB), and a
// video consumer at capacity starved audio reads. Rule: for any interleaving
// of video and audio samples of any admitted size and any pattern of consumer
// backpressure, (a) the video bytes the dispatcher retains never exceed its
// stated lane bound plus the one head-of-line event, (b) while video is
// refused, every audio sample read is delivered and reads stop only once the
// video lane is out of room, and (c) each consumer finally receives exactly
// its own samples, once each, in source order.
void lanesStayBoundedAndNeverStarveEachOther() {
  forAll("D-03 video read-ahead is byte-bounded and never starves audio",
         0xD301, 300, [](Random& random, std::ostream& describe) {
    auto videoReleased = std::make_shared<std::size_t>(0);
    auto audioReleased = std::make_shared<std::size_t>(0);
    const int count = static_cast<int>(random.range(4, 120));
    const bool hugeVideo = random.chance(1, 2);
    std::vector<MediaSourceReadResult> events;
    std::vector<bool> isVideo;
    std::vector<std::size_t> sizes;
    std::vector<std::uint8_t> wantVideo;
    std::vector<std::uint8_t> wantAudio;
    for (int index = 0; index < count; ++index) {
      const bool video = random.chance(1, 2);
      const std::size_t size = static_cast<std::size_t>(
          video ? (hugeVideo && random.chance(1, 2)
                       ? random.range(1, MediaSourceLimits::kHardMaximumVideoSampleBytes)
                       : random.range(1, 64 * 1024))
                : random.range(1, MediaSourceLimits::kHardMaximumAudioSampleBytes));
      const auto id = static_cast<std::uint8_t>(index);
      MediaSample value;
      value.generation = 1;
      value.track = video ? 1 : 2;
      value.kind = video ? MediaSampleKind::EncodedVideo
                         : MediaSampleKind::EncodedAudio;
      value.presentationTime = {0, 1000};
      value.decodeTime = {0, 1000};
      value.duration = {40, 1000};
      value.keyFrame = video;
      value.sampleCount = 1;
      value.payload = MediaPayloadLease(std::make_shared<SizedPayload>(
          id, size, video ? videoReleased : audioReleased));
      events.emplace_back(std::move(value));
      isVideo.push_back(video);
      sizes.push_back(size);
      (video ? wantVideo : wantAudio).push_back(id);
    }
    const bool videoEndsFirst = random.chance(1, 2);
    events.emplace_back(MediaEndOfStream{1, videoEndsFirst ? 1U : 2U});
    events.emplace_back(MediaEndOfStream{1, videoEndsFirst ? 2U : 1U});
    describe << count << " samples" << (hugeVideo ? " (huge video)" : "");
    TestRig rig = makeRig(std::move(events));
    openRig(rig);
    const auto retainedVideo = [&]() {
      std::size_t read = 0;
      for (std::uint64_t index = 0; index < rig.source->readCalls &&
                                    index < sizes.size(); ++index) {
        read += isVideo[index] ? sizes[index] : 0;
      }
      return read - *videoReleased;
    };
    constexpr std::size_t kBound =
        NativeMediaDispatcher::kMaximumRetainedVideoReadAheadBytes +
        MediaSourceLimits::kHardMaximumVideoSampleBytes;
    std::size_t peak = 0;

    // Phase 1: the video consumer refuses everything.
    rig.video->capacityResult = NativeMediaConsumeResult::Backpressure;
    rig.video->sampleResults.assign(100'000, NativeMediaConsumeResult::Backpressure);
    NativeMediaDispatcherStep last{};
    for (int step = 0; step < 400; ++step) {
      last = rig.dispatcher->step();
      peak = std::max(peak, retainedVideo());
      if (last.wait == NativeMediaDispatcherWait::VideoConsumer ||
          last.wait == NativeMediaDispatcherWait::Terminal ||
          last.action == NativeMediaDispatcherAction::Exhausted ||
          last.action == NativeMediaDispatcherAction::SourceExhausted) {
        break;
      }
    }
    std::size_t audioRead = 0;
    std::size_t videoRead = 0;
    std::size_t videoReadBytes = 0;
    for (std::uint64_t index = 0; index < rig.source->readCalls &&
                                  index < sizes.size(); ++index) {
      if (isVideo[index]) {
        ++videoRead;
        videoReadBytes += sizes[index];
      } else {
        ++audioRead;
      }
    }
    describe << "; phase 1 stops after " << rig.source->readCalls
             << " reads (" << videoRead << " video, " << videoReadBytes
             << " bytes) with " << rig.audio->acceptedBytes.size() << "/"
             << audioRead << " audio delivered, action "
             << static_cast<int>(last.action) << " wait "
             << static_cast<int>(last.wait) << " failure "
             << static_cast<int>(last.failure) << " \""
             << rig.dispatcher->failureMessage() << "\"";
    const bool sourceDone = rig.source->readCalls > sizes.size() ||
                            rig.dispatcher->stats().sourceExhausted;
    if (rig.audio->acceptedBytes.size() != audioRead) {
      return false;
    }
    // Out of room: the lane's event count or its byte high-water is reached.
    if (!sourceDone &&
        videoRead < NativeMediaDispatcher::kLaneReadAheadEvents &&
        videoReadBytes < NativeMediaDispatcher::kVideoReadAheadPayloadBytes) {
      return false;
    }

    // Phase 2: both consumers accept, with sprinkled backpressure.
    rig.video->capacityResult = NativeMediaConsumeResult::Accepted;
    rig.video->sampleResults.clear();
    rig.video->sampleCursor = 0;
    for (int index = 0; index < 200; ++index) {
      rig.video->sampleResults.push_back(
          random.chance(1, 3) ? NativeMediaConsumeResult::Backpressure
                              : NativeMediaConsumeResult::Accepted);
      rig.audio->sampleResults.push_back(
          random.chance(1, 4) ? NativeMediaConsumeResult::Backpressure
                              : NativeMediaConsumeResult::Accepted);
    }
    for (int step = 0; step < 4000; ++step) {
      last = rig.dispatcher->step();
      peak = std::max(peak, retainedVideo());
      if (last.wait == NativeMediaDispatcherWait::Terminal ||
          last.action == NativeMediaDispatcherAction::Exhausted) {
        break;
      }
    }
    describe << "; ends action " << static_cast<int>(last.action) << " with "
             << rig.video->acceptedBytes.size() << "/" << wantVideo.size()
             << " video and " << rig.audio->acceptedBytes.size() << "/"
             << wantAudio.size() << " audio; peak retained video " << peak;
    return peak <= kBound && rig.video->acceptedBytes == wantVideo &&
           rig.audio->acceptedBytes == wantAudio;
  });
}

// D-04 (B058, dispatcher half): audio-track retry was decided by a
// dynamic_cast every wrapper satisfied, so sources that cannot retry took the
// serial retry path and failed. Rule: for a file with several audio tracks of
// which the first r are refused by the audio port, a source that reports
// retry support is asked to retry exactly the refused tracks and the open is
// Ready iff an alternate is accepted; a source that does not is never asked,
// both lanes are configured once, and the open fails iff the first track is
// refused.
void audioRetryFollowsTheSourcesCapability() {
  forAll("D-04 audio retry follows what the source reports", 0xD401, 600,
         [](Random& random, std::ostream& describe) {
    const int audioTracks = static_cast<int>(random.range(2, 5));
    const auto build = [&](MediaTrackId selected) {
      auto value = std::make_shared<MediaSourceDescriptor>(*descriptor());
      value->tracks.resize(1);
      for (int index = 0; index < audioTracks; ++index) {
        MediaTrackDescriptor track = audioTrack();
        track.id = static_cast<MediaTrackId>(2 + index);
        value->tracks.push_back(track);
      }
      value->inventory.audio = static_cast<std::uint8_t>(audioTracks);
      value->inventory.total = static_cast<std::uint8_t>(audioTracks + 1);
      value->selectedAudio = selected;
      return std::shared_ptr<const MediaSourceDescriptor>(std::move(value));
    };
    TestRig rig = makeRigWithDescriptor(build(2), {});
    const bool supported = random.chance(1, 2);
    const auto refused = static_cast<std::uint64_t>(random.range(0, audioTracks));
    rig.source->retrySupported = supported;
    for (int index = 1; index < audioTracks; ++index) {
      rig.source->retryDescriptors.push_back(
          build(static_cast<MediaTrackId>(2 + index)));
    }
    FakeConsumerState* audio = rig.audio.get();
    audio->allowOpenReset = true;
    audio->configureResult = refused == 0 ? NativeMediaConsumeResult::Accepted
                                          : NativeMediaConsumeResult::Unsupported;
    audio->configureHook = [audio, refused]() {
      audio->configureResult = audio->configureCalls <= refused
                                   ? NativeMediaConsumeResult::Unsupported
                                   : NativeMediaConsumeResult::Accepted;
    };
    describe << audioTracks << " audio tracks, first " << refused
             << " refused, retry " << (supported ? "supported" : "unsupported");
    const auto opened =
        rig.dispatcher->openLocalFile("tracks.mkv", requiredAvOptions(), 1);
    describe << " -> status " << static_cast<int>(opened.status) << ", "
             << rig.source->rejectedTracks.size() << " retries, audio configured "
             << audio->configureCalls << ", video " << rig.video->configureCalls;
    const bool ready = opened.status == NativeMediaDispatcherOpenStatus::Ready;
    if (supported) {
      const std::uint64_t retries = std::min<std::uint64_t>(
          refused, static_cast<std::uint64_t>(audioTracks));
      return rig.source->rejectedTracks.size() == retries &&
             ready == (refused < static_cast<std::uint64_t>(audioTracks)) &&
             rig.video->configureCalls == (ready ? 1U : 0U);
    }
    return rig.source->rejectedTracks.empty() && audio->configureCalls == 1 &&
           rig.video->configureCalls == 1 && ready == (refused == 0);
  });
}

// D-05 (B240): deriveTimeline's refusals were folded into one message. Rule:
// an open whose target, decode start and duration are out of order, or whose
// audio window is inconsistent in any of several ways, fails InvalidTimeline
// with a message that names which rule it broke. (An invalid seek mode is
// refused earlier, as an inadmissible open request.)
void timelineRefusalsNameTheirCause() {
  forAll("D-05 a timeline refusal names its cause", 0xD501, 1000,
         [](Random& random, std::ostream& describe) {
    TestRig rig = makeRig({});
    MediaSourceOpenOptions options = requiredAvOptions();
    const int kind = static_cast<int>(random.range(1, 6));
    MediaSourceInitialPosition position{
        {random.range(0, 9'000), 1000}, MediaSeekMode::Accurate};
    rig.source->openActualDecodeStart = {random.range(0, position.target.value),
                                         1000};
    // A well-formed Accurate window at 48 kHz, which kinds 4..6 then break.
    const std::int64_t frame = position.target.value * 48;
    MediaAudioGenerationWindow window;
    window.decodeStart = {frame, 48'000};
    window.presentationStart = {frame, 48'000};
    window.startsAtStreamOrigin = frame == 0;
    const char* cause = "ordering";
    switch (kind) {
      case 4:
        window.decodeStart = {frame + random.range(1, 4800), 48'000};
        cause = "precedes its decode start";
        break;
      case 5:
        window.presentationEnd = {frame + 48'000, 48'000};
        cause = "disagree on presence";
        break;
      case 6:
        window.decodeStart = {2 * frame + 1, 96'000};  // half a frame later
        window.startsAtStreamOrigin = false;
        cause = "not an exact audio frame boundary";
        break;
      case 1:  // decode start after the target
        rig.source->openActualDecodeStart = {
            position.target.value + random.range(1, 1000), 1000};
        break;
      case 2:  // target after the duration
        position.target = {10'000 + random.range(1, 100'000), 1000};
        break;
      case 3:  // decode start before the origin
        rig.source->openActualDecodeStart = {-random.range(1, 1000), 1000};
        break;
      default:
        break;
    }
    if (kind >= 4) {
      rig.source->openAudioWindow = window;
    }
    options.initialPosition = position;
    describe << "kind " << kind << " target " << position.target.value
             << " decode start " << rig.source->openActualDecodeStart.value;
    const auto opened = rig.dispatcher->openLocalFile("t.mp4", options, 1);
    const std::string& message = rig.dispatcher->failureMessage();
    describe << " -> \"" << message << "\"";
    return opened.status == NativeMediaDispatcherOpenStatus::Failed &&
           rig.dispatcher->stats().failure ==
               NativeMediaDispatcherFailure::InvalidTimeline &&
           contains(message, "derived: ") && contains(message, cause);
  });
}

// D-06 (B144, B211 in part): native seeks were not bounded by the last
// presentable audio frame, and the seek paths used different ceilings. Rule:
// for any A/V durations and audio rate, the seek ceiling is exactly the
// earliest of the file duration, the video track's end and the start of the
// last whole audio frame before the audio end -- so an Accurate seek to it,
// rounded up to an audio frame, still lies before the audio end.
void seekCeilingIsTheLastPresentableFrame() {
  forAll("D-06 the seek ceiling is the last presentable frame", 0xD601, 4000,
         [](Random& random, std::ostream& describe) {
    constexpr std::int32_t kRates[] = {8'000, 11'025, 22'050, 32'000,
                                       44'100, 48'000, 96'000};
    constexpr std::int32_t kScales[] = {1, 1000, 90'000, 48'000, 44'100, 600};
    const std::int32_t rate = random.pick(kRates);
    const auto time = [&](std::int64_t maximumSeconds) {
      const std::int32_t scale = random.pick(kScales);
      return MediaTime{random.range(1, maximumSeconds * scale), scale};
    };
    MediaSourceDescriptor value;
    value.duration = time(7200);
    const bool withVideo = random.chance(3, 4);
    const bool withAudio = random.chance(3, 4);
    if (withVideo) {
      MediaTrackDescriptor video = videoTrack();
      video.duration = time(7200);
      value.tracks.push_back(video);
      value.selectedVideo = video.id;
    }
    MediaTime audioEnd{};
    if (withAudio) {
      MediaTrackDescriptor audio = audioTrack(rate);
      audio.duration = random.chance(1, 4)
                           ? MediaTime{random.range(1, 4), rate}
                           : time(7200);
      audioEnd = audio.duration;
      value.tracks.push_back(audio);
      value.selectedAudio = audio.id;
    }
    // Model: the earliest of every bound, exactly.
    MediaTime want = value.duration;
    const auto earlier = [&](MediaTime candidate) {
      if (compareMediaTime(candidate, want) == MediaTimeOrder::Less) {
        want = candidate;
      }
    };
    if (withVideo) {
      earlier(value.tracks.front().duration);
    }
    if (withAudio && withVideo) {
      // Silence goes on after a shorter sound, to the end of the picture.
      if (compareMediaTime(audioEnd, want) == MediaTimeOrder::Less) audioEnd = want;
    }
    if (withAudio) {
      // Frames that start before the audio end: ceil(end * rate).
      const __int128 frames =
          (static_cast<__int128>(audioEnd.value) * rate + audioEnd.timescale - 1) /
          audioEnd.timescale;
      earlier(frames > 1 ? MediaTime{static_cast<std::int64_t>(frames - 1), rate}
                         : audioEnd);
    }
    const MediaTime got = presentableSeekCeiling(value);
    describe << "duration " << value.duration.value << "/"
             << value.duration.timescale;
    if (withVideo) {
      describe << " video " << value.tracks.front().duration.value << "/"
               << value.tracks.front().duration.timescale;
    }
    if (withAudio) {
      describe << " audio " << audioEnd.value << "/" << audioEnd.timescale
               << " at " << rate;
    }
    describe << " -> " << got.value << "/" << got.timescale << ", model "
             << want.value << "/" << want.timescale;
    if (compareMediaTime(got, want) != MediaTimeOrder::Equal) {
      return false;
    }
    if (withAudio && compareMediaTime(audioEnd, MediaTime{1, rate}) ==
                         MediaTimeOrder::Greater) {
      const auto landed = audioFrameAtOrAfter(got, static_cast<std::uint32_t>(rate));
      return landed && compareMediaTime(*landed, audioEnd) == MediaTimeOrder::Less;
    }
    return true;
  });
}

// D-07 (B169): the rig's scripted() returned the fallback only when the cursor
// equalled the script size, so a script cleared after the cursor advanced was
// read out of bounds. Rule: for any script and any cursor, scripted() returns
// the script's next entry while one remains and the fallback otherwise, and
// never moves a cursor that is past the end.
void scriptedNeverReadsPastItsScript() {
  forAll("D-07 a scripted fake never reads past its script", 0xD701, 2000,
         [](Random& random, std::ostream& describe) {
    std::vector<int> script(static_cast<std::size_t>(random.range(0, 8)));
    for (int& value : script) {
      value = static_cast<int>(random.range(1, 100));
    }
    std::size_t cursor = static_cast<std::size_t>(random.range(0, 16));
    describe << "script of " << script.size() << ", cursor " << cursor;
    const std::size_t before = cursor;
    const int got = scripted(script, cursor, -1);
    if (before < script.size()) {
      return got == script[before] && cursor == before + 1;
    }
    return got == -1 && cursor == before;
  });
}


// D-08 (B264, B306 in part): the neutral validator enumerated only mono and
// stereo layout tags, refusing multichannel from routes that publish a real
// layout tag, and audio-only descriptors were refused without a reason. Rule:
// for any channel count and layout tag, an audio track's format is valid
// exactly when mono and stereo carry their one canonical tag and a wider
// layout's tag states that channel count in its low half under a nonzero
// family (or no layout is stated at all); a descriptor with that audio and no
// video is valid; and every refused descriptor says why.
void audioLayoutsAndAudioOnlyDescriptors() {
  forAll("D-08 layout tags state their channel count; audio-only is valid",
         0xD801, 6000, [](Random& random, std::ostream& describe) {
    auto value = std::make_shared<MediaSourceDescriptor>(*descriptor());
    const bool audioOnly = random.chance(1, 2);
    MediaTrackDescriptor& audio = value->tracks[1];
    MediaAudioFormat& format = *audio.audio;
    format.channels = static_cast<std::uint32_t>(random.range(1, 8));
    format.channelLayoutPresent = random.chance(7, 8);
    const auto family = static_cast<std::uint32_t>(
        random.chance(1, 6) ? 0 : random.range(1, 0xB0));
    const auto count = static_cast<std::uint32_t>(
        random.chance(3, 4) ? format.channels : random.range(0, 9));
    std::uint32_t tag = (family << 16U) | count;
    if (format.channels <= 2 && random.chance(1, 2)) {
      tag = format.channels == 1 ? kCoreAudioMonoLayoutTag : kCoreAudioStereoLayoutTag;
    }
    format.channelLayoutTag = format.channelLayoutPresent ? tag : 0U;
    if (audioOnly) {
      value->tracks.erase(value->tracks.begin());
      value->inventory.video = 0;
      value->inventory.total = 1;
      value->selectedVideo.reset();
    }
    const std::uint32_t t = format.channelLayoutTag;
    const bool layoutOk =
        !format.channelLayoutPresent ||
        (format.channels == 1 ? t == kCoreAudioMonoLayoutTag
         : format.channels == 2
             ? t == kCoreAudioStereoLayoutTag
             : (t >> 16U) != 0U && (t & 0xFFFFU) == format.channels);
    std::string error;
    const bool valid =
        validateMediaSourceDescriptor(*value, MediaSourceLimits{}, &error);
    describe << format.channels << " ch, layout "
             << (format.channelLayoutPresent ? "0x" : "none ") << std::hex << t
             << std::dec << (audioOnly ? ", audio only" : "") << " -> "
             << valid << " \"" << error << "\", model " << layoutOk;
    return valid == layoutOk && (valid || !error.empty());
  });
}

// W-02 (B395, 9afa2fb): during seek settle the audio consumer's full PCM ring
// cannot retire a slab until video draws, and the audio backpressure closed
// the merged read gate, so the video access units the draw needed were never
// read: a commit-seek deadlock. Rule: whatever the interleaving of audio and
// video samples, while the audio consumer stays backpressured inside the
// seek-settle window, every video sample ahead of the kLaneReadAheadEvents-th
// audio sample (the bounded audio lane full) reaches the video consumer, in
// source order, and only once that lane is full does the dispatcher wait on
// the audio consumer. The same while the audio consumer writes a silence: the
// picture of an MP4 stood still for five of six seconds without sound.
void seekSettleReadsPastStuckAudio() {
  forAll("W-02 seek settle keeps feeding video past stuck audio", 0xB4801, 600,
         [](Random& random, std::ostream& describe) {
    constexpr std::size_t kLane = NativeMediaDispatcher::kLaneReadAheadEvents;
    auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
    std::vector<MediaSourceReadResult> events;
    std::vector<std::uint8_t> wantVideo;
    std::size_t audioSeen = 0;
    const auto count = random.range(10, 120);
    const auto audioShare = static_cast<std::uint32_t>(random.range(1, 9));
    describe << count << " samples, audio " << audioShare << "/10:";
    for (std::int64_t index = 0; index < count; ++index) {
      const bool video = !random.chance(audioShare, 10);
      const auto id = static_cast<std::uint8_t>(index);
      describe << (video ? 'v' : 'a');
      events.emplace_back(sample(video ? MediaSampleKind::EncodedVideo
                                       : MediaSampleKind::EncodedAudio,
                                 video ? 1U : 2U, id, destructions));
      if (!video) {
        ++audioSeen;
      } else if (audioSeen < kLane) {
        wantVideo.push_back(id);
      }
    }
    TestRig rig = makeRig(std::move(events));
    openRig(rig);
    rig.audio->writesSilence = random.chance(1, 2);
    describe << (rig.audio->writesSilence ? ", in a silence" : ", after a seek");
    rig.audio->capacityResult = NativeMediaConsumeResult::Backpressure;
    rig.audio->sampleResults.assign(1000,
                                    NativeMediaConsumeResult::Backpressure);
    NativeMediaDispatcherStep last{};
    for (int step = 0; step < 2000; ++step) {
      last = rig.dispatcher->step(!rig.audio->writesSilence);
      if (last.wait != NativeMediaDispatcherWait::CallAgain) {
        break;
      }
    }
    describe << "; video got " << rig.video->acceptedBytes.size() << " of "
             << wantVideo.size() << ", wait " << static_cast<int>(last.wait);
    const bool audioStuck = audioSeen >= kLane;
    return rig.video->acceptedBytes == wantVideo &&
           (audioStuck ? last.wait == NativeMediaDispatcherWait::AudioConsumer
                       : true);
  });
}

// F-12 (B189 dispatcher half, a6f9bbf): a backend configuration refusal was
// terminal, so a three-track file whose first two tracks were unplayable never
// played its third. Rule: for any pattern of backend verdicts over the tracks
// the source can describe, an automatic open retries in order and becomes
// Ready on the first track the backend accepts (having retried exactly the
// tracks before it), and declines the file -- never a dispatcher failure --
// when none is accepted; an explicit request opens that track or fails naming
// it, without asking the source to retry.
void backendRefusalsRetryTheNextTrack() {
  forAll("F-12 backend refusals retry the next describable track", 0xB3130,
         600, [](Random& random, std::ostream& describe) {
    const int tracks = static_cast<int>(random.range(2, 6));
    std::vector<MediaTrackId> ids;
    std::vector<bool> accepts(16, false);
    for (int index = 0; index < tracks; ++index) {
      const auto id = static_cast<MediaTrackId>(2 + index);
      ids.push_back(id);
      accepts[id] = random.chance(1, 3);
      describe << id << (accepts[id] ? "+ " : "- ");
    }
    const auto build = [&](MediaTrackId selected) {
      auto value = std::make_shared<MediaSourceDescriptor>(*descriptor());
      value->tracks.resize(1);
      for (const MediaTrackId id : ids) {
        MediaTrackDescriptor track = audioTrack();
        track.id = id;
        value->tracks.push_back(track);
      }
      value->inventory.audio = static_cast<std::uint8_t>(ids.size());
      value->inventory.total = static_cast<std::uint8_t>(ids.size() + 1);
      value->selectedAudio = selected;
      return std::shared_ptr<const MediaSourceDescriptor>(std::move(value));
    };
    TestRig rig = makeRigWithDescriptor(build(ids[0]), {});
    for (std::size_t index = 1; index < ids.size(); ++index) {
      rig.source->retryDescriptors.push_back(build(ids[index]));
    }
    FakeConsumerState* audio = rig.audio.get();
    audio->allowOpenReset = true;
    audio->configureHook = [audio, &accepts]() {
      audio->configureResult = accepts[audio->configuredTrack]
                                   ? NativeMediaConsumeResult::Accepted
                                   : NativeMediaConsumeResult::Unsupported;
    };
    auto options = requiredAvOptions();
    const bool explicitRequest = random.chance(1, 4);
    if (explicitRequest) options.selection.preferredAudio = ids[0];
    describe << (explicitRequest ? "explicit" : "automatic");
    const auto opened = rig.dispatcher->openLocalFile("tracks.mkv", options, 1);
    const bool ready = opened.status == NativeMediaDispatcherOpenStatus::Ready;
    describe << " -> status " << static_cast<int>(opened.status) << ", "
             << rig.source->rejectedTracks.size() << " retries";
    if (explicitRequest) {
      return rig.source->rejectedTracks.empty() && ready == accepts[ids[0]] &&
             (ready || contains(rig.dispatcher->failureMessage(),
                                "track " + std::to_string(ids[0])));
    }
    std::size_t first = 0;
    while (first < ids.size() && !accepts[ids[first]]) ++first;
    const std::vector<MediaTrackId> refused(ids.begin(), ids.begin() + first);
    if (first == ids.size()) {
      return !ready && rig.source->rejectedTracks == refused &&
             rig.dispatcher->stats().refusal ==
                 MediaRefusalClass::AudioTrackRetryExhausted &&
             rig.dispatcher->stats().failure ==
                 NativeMediaDispatcherFailure::None;
    }
    return ready && rig.source->rejectedTracks == refused &&
           rig.dispatcher->descriptor()->selectedAudio == ids[first];
  });
}

// SS-10 (B213, 622eb30): in Draining, a blocked audio drain was reported
// before the video drain ran -- a circular wait (paused audio waits on the
// covering frame, which only the video EOS drain releases) that hung every
// seek into a file's last reorder window until the watchdog. Rule: with both
// drains owed and the audio drain waiting for any number of steps, no step
// reports BlockedAudio while the video drain is still owed without having
// pumped it in that same step, the walk never fails, the video drain
// completes while audio still waits, and the audio drain's completion then
// exhausts the dispatcher.
void drainingPumpsVideoBeforeReportingBlockedAudio() {
  forAll("SS-10 Draining pumps the video drain before a blocked audio drain",
         0xB6000, 300, [](Random& random, std::ostream& describe) {
           std::vector<MediaSourceReadResult> events;
           events.emplace_back(MediaEndOfStream{1, 2});
           events.emplace_back(MediaEndOfStream{1, 1});
           events.emplace_back(MediaSourceExhausted{1});
           TestRig rig = makeRig(std::move(events));
           rig.audio->endResult = NativeMediaConsumeResult::Draining;
           rig.video->endResult = NativeMediaConsumeResult::Draining;
           rig.audio->drainResults.assign(64, NativeMediaConsumerProgress::Quiescing);
           rig.video->drainResults.assign(64, NativeMediaConsumerProgress::Quiescing);
           openRig(rig);
           bool exhaustedSource = false;
           for (unsigned pass = 0; pass != 8 && !exhaustedSource; ++pass) {
             exhaustedSource = rig.dispatcher->step().action ==
                               NativeMediaDispatcherAction::SourceExhausted;
           }
           if (!exhaustedSource) {
             describe << "never reached Draining";
             return false;
           }
           // The video drain: Quiescing/Progress steps, then Done. Past its
           // script each fake drain answers Done.
           rig.video->drainResults.clear();
           for (auto n = random.range(0, 6); n != 0; --n) {
             rig.video->drainResults.push_back(
                 random.chance(1, 2) ? NativeMediaConsumerProgress::Quiescing
                                     : NativeMediaConsumerProgress::Progress);
           }
           rig.video->drainResults.push_back(NativeMediaConsumerProgress::Done);
           rig.video->drainCursor = 0;
           const auto audioWaits = random.range(1, 12);
           rig.audio->drainResults.assign(
               static_cast<std::size_t>(audioWaits),
               NativeMediaConsumerProgress::Quiescing);
           rig.audio->drainCursor = 0;
           describe << "video script " << rig.video->drainResults.size()
                    << " audio waits " << audioWaits;
           for (int step = 0; step != 40; ++step) {
             const bool videoOwed = !rig.dispatcher->stats().videoDrained;
             const std::uint64_t videoDrains = rig.video->drainCalls;
             const NativeMediaDispatcherStep result = rig.dispatcher->step();
             describe << ' ' << static_cast<int>(result.action);
             if (result.action == NativeMediaDispatcherAction::Failed) {
               return false;
             }
             if (result.action == NativeMediaDispatcherAction::BlockedAudio &&
                 videoOwed && rig.video->drainCalls == videoDrains) {
               describe << " blocked audio reported over an unpumped video drain";
               return false;
             }
             if (result.action == NativeMediaDispatcherAction::Exhausted) {
               return rig.dispatcher->stats().videoDrained;
             }
           }
           describe << " never exhausted";
           return false;
         });
}

}  // namespace

// OW-03 (B177, 9d07ceb): a Stop that landed while the dispatcher was inside a
// source read was answered as an ordinary Cancel of that generation, so the
// consumers got an independent Cancel ahead of the owner's retirement and the
// close ended in a charged quarantine. Rule: for any number of samples ahead
// of it and any read the Stop interrupts, once retirement cancellation is
// published no step routes anything (Idle, waiting for a command) and no
// consumer is cancelled; retire() then retires both consumers exactly once
// with the owner's invalidation.
void stopDuringReadKeepsRetirementExact() {
  forAll("OW-03 a Stop during any read leaves retirement exact", 0xB9600, 300,
         [](Random& random, std::ostream& describe) {
    auto destructions = std::make_shared<std::atomic<std::uint64_t>>(0);
    const int samples = static_cast<int>(random.range(0, 6));
    std::vector<MediaSourceReadResult> events;
    for (int i = 0; i < samples; ++i) {
      const bool video = random.chance(1, 2);
      MediaSample next =
          sample(video ? MediaSampleKind::EncodedVideo
                       : MediaSampleKind::EncodedAudio,
                 video ? 1 : 2, static_cast<std::uint8_t>(i + 1), destructions);
      next.presentationTime = {40 * i, 1000};
      next.decodeTime = next.presentationTime;
      events.emplace_back(std::move(next));
    }
    events.emplace_back(MediaSourceCancelled{1});
    TestRig rig = makeRig(std::move(events));
    openRig(rig);
    const auto interrupted =
        static_cast<std::uint64_t>(random.range(1, samples + 1));
    const auto invalidation =
        static_cast<MediaGeneration>(random.range(2, 1'000'000));
    describe << samples << " samples, Stop during read " << interrupted
             << ", invalidation " << invalidation;
    const std::uint64_t readsBefore = rig.source->readCalls;
    bool stopped = false;
    rig.source->duringRead = [&] {
      if (rig.source->readCalls - readsBefore == interrupted) {
        rig.dispatcher->requestRetirementCancellation(1);
        stopped = true;
      }
    };
    for (int step = 0; step < 3 * (samples + 2); ++step) {
      const bool before = stopped;
      const auto next = rig.dispatcher->step();
      if ((stopped && before && (next.action != NativeMediaDispatcherAction::Idle ||
                                 next.wait != NativeMediaDispatcherWait::Command)) ||
          (stopped && (rig.video->cancelCalls != 0 || rig.audio->cancelCalls != 0))) {
        describe << " -> step " << step << " routed after the Stop (cancels "
                 << rig.video->cancelCalls << '/' << rig.audio->cancelCalls
                 << ')';
        return false;
      }
    }
    if (!stopped) {
      describe << " -> the interrupted read never happened";
      return false;
    }
    auto retired = rig.dispatcher->retire(1, invalidation);
    for (int i = 0; i < 8 &&
                    retired.status == NativeMediaDispatcherLifecycleStatus::Pending;
         ++i) {
      retired = rig.dispatcher->retire(1, invalidation);
    }
    const std::vector<std::pair<MediaGeneration, MediaGeneration>> exact{
        {1, invalidation}};
    describe << " -> retire " << static_cast<int>(retired.status);
    return retired.status == NativeMediaDispatcherLifecycleStatus::Done &&
           rig.video->retireGenerations == exact &&
           rig.audio->retireGenerations == exact &&
           rig.video->cancelCalls == 0 && rig.audio->cancelCalls == 0;
  });
}

int main() {
  drainingPumpsVideoBeforeReportingBlockedAudio();
  stopDuringReadKeepsRetirementExact();
  backendRefusalsRetryTheNextTrack();
  sourceVerdictSurvivesUnchanged();
  portRefusalTextSurvivesAndRetiresExactly();
  lanesStayBoundedAndNeverStarveEachOther();
  audioRetryFollowsTheSourcesCapability();
  timelineRefusalsNameTheirCause();
  seekCeilingIsTheLastPresentableFrame();
  scriptedNeverReadsPastItsScript();
  audioLayoutsAndAudioOnlyDescriptors();
  seekSettleReadsPastStuckAudio();
  if (failures != 0) {
    std::cerr << failures << " dispatcher bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "dispatcher bug properties hold\n";
  return EXIT_SUCCESS;
}
