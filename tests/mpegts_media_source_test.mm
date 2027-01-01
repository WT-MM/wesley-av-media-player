// MPEG-TS media source contract.
//
// The neutral MediaSource surface -- openLocalFile, seek, readNext,
// requestCancel, close, stats -- driven directly against the transport stream
// backend over real container bytes. Three rules are proved here that no other
// suite reaches, and every one of them is a place where this backend
// deliberately differs from its Matroska twin:
//
//   1. The merge keys on a real decode timestamp. A PES header carries an
//      explicit DTS, so the A/V frontier is ordered by the times the decoders
//      consume the data and there is no synthetic ordering lead. The emitted
//      interleave is compared against an independent replay of the same two
//      lanes, and against the interleave a Matroska-style lead would have
//      produced, so the absence of that lead is a tested fact.
//   2. The audio timeline is an exact frame ordinal, not the container stamp.
//      A 90 kHz PES timestamp cannot express a 44.1 kHz frame boundary, so the
//      source anchors once and counts frames; the published times are proved
//      to lie off the 90 kHz grid they were read from.
//   3. The anchor is shifted by the decoder lead-in for the codecs whose
//      decoders swallow frames, because a PES header has no CodecDelay field.
#include "platform/macos/mpegts_media_source.hpp"

#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/mpegts_demuxer.hpp"
#include "media/native_media_source.hpp"
#include "platform/macos/mpegts_asset_context.hpp"

#import <CoreMedia/CoreMedia.h>

#include <iterator>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "support/expect.hpp"

namespace {

using wam::macos::MpegTsMediaSource;
using wam::media::MediaEndOfStream;
using wam::media::MediaGeneration;
using wam::media::MediaSample;
using wam::media::MediaSampleKind;
using wam::media::MediaSeekMode;
using wam::media::MediaSourceCancelled;
using wam::media::MediaSourceExhausted;
using wam::media::MediaSourceInitialPosition;
using wam::media::MediaSourceOpenOptions;
using wam::media::MediaSourceOpenOutcome;
using wam::media::MediaSourceOpenStatus;
using wam::media::MediaSourceReadResult;
using wam::media::MediaSourceSeekRequest;
using wam::media::MediaSourceStats;
using wam::media::MediaTime;
using wam::media::MediaTimeOrder;


[[nodiscard]] bool sameTime(MediaTime lhs, MediaTime rhs) noexcept {
  const auto order = wam::media::compareMediaTime(lhs, rhs);
  return order.has_value() && *order == MediaTimeOrder::Equal;
}

[[nodiscard]] bool timeAtMost(MediaTime lhs, MediaTime rhs) noexcept {
  const auto order = wam::media::compareMediaTime(lhs, rhs);
  return order.has_value() && *order != MediaTimeOrder::Greater;
}

[[nodiscard]] bool onExactGrid(MediaTime time, std::int64_t grid) noexcept {
  if (!time.valid() || grid <= 0) {
    return false;
  }
  const __int128 scaled = static_cast<__int128>(time.value) * grid;
  return scaled % static_cast<__int128>(time.timescale) == 0;
}

[[nodiscard]] std::int64_t gridOrdinal(MediaTime time,
                                       std::int64_t grid) noexcept {
  return static_cast<std::int64_t>(static_cast<__int128>(time.value) * grid /
                                   static_cast<__int128>(time.timescale));
}

[[nodiscard]] bool intervalClosesAtOrBefore(MediaTime start, MediaTime duration,
                                            MediaTime target) noexcept {
  if (!start.valid() || !duration.valid() || !target.valid()) {
    return false;
  }
  const __int128 end =
      static_cast<__int128>(start.value) * duration.timescale +
      static_cast<__int128>(duration.value) * start.timescale;
  return end * static_cast<__int128>(target.timescale) <=
         static_cast<__int128>(target.value) *
             static_cast<__int128>(start.timescale) * duration.timescale;
}

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

// The container's own audio time base. It divides neither codec frame grid the
// fixtures use, which is the whole reason the source keeps its own ordinal.
constexpr std::int64_t kTransportStreamAudioTimeBase{90'000};
constexpr std::int64_t kFullRateAudio{48'000};
constexpr std::int64_t kOddRateAudio{44'100};

struct Fixtures {
  std::filesystem::path audioVideo;
  std::filesystem::path oddRate;
  std::filesystem::path leadIn;
  std::filesystem::path unroutableAudio;
  std::filesystem::path rejectedAudio;
  std::filesystem::path audioOnly;
  std::filesystem::path opus;
  std::filesystem::path recutOriginal;
  std::filesystem::path recut;
  std::filesystem::path recutJump;
  std::filesystem::path recutBack;
  // Its first audio PES ends three bytes into an ADTS header.
  std::filesystem::path recutHeader;
  std::filesystem::path unitPerPes;
};

// ---------------------------------------------------------------------------
// Driving helpers
// ---------------------------------------------------------------------------

struct Drained {
  struct Unit {
    bool video{false};
    MediaTime presentation{};
    MediaTime decode{};
    MediaTime duration{};
    bool keyFrame{false};
    bool decodeOnly{false};
    bool discontinuity{false};
    std::uint32_t sampleCount{0};
    bool payloadPresent{false};
  };
  std::vector<Unit> units;
  std::vector<wam::media::MediaTrackId> endOfStream;
  bool exhausted{false};
  std::string failure;
};

Drained drain(MpegTsMediaSource& source, MediaGeneration generation) {
  Drained result;
  for (int step = 0; step < 4096; ++step) {
    MediaSourceReadResult read = source.readNext(generation);
    if (const auto* sample = std::get_if<MediaSample>(&read)) {
      Drained::Unit unit;
      unit.video = sample->kind == MediaSampleKind::EncodedVideo;
      unit.presentation = sample->presentationTime;
      unit.decode = sample->decodeTime;
      unit.duration = sample->duration;
      unit.keyFrame = sample->keyFrame;
      unit.decodeOnly = sample->decodeOnly;
      unit.discontinuity = sample->discontinuity;
      unit.sampleCount = sample->sampleCount;
      unit.payloadPresent = static_cast<bool>(sample->payload);
      result.units.push_back(unit);
      continue;
    }
    if (const auto* end = std::get_if<MediaEndOfStream>(&read)) {
      result.endOfStream.push_back(end->track);
      continue;
    }
    if (std::holds_alternative<MediaSourceExhausted>(read)) {
      result.exhausted = true;
      return result;
    }
    if (std::holds_alternative<MediaSourceCancelled>(read)) {
      result.failure = "generation was cancelled";
      return result;
    }
    if (const auto* failed =
            std::get_if<wam::media::MediaSourceFailure>(&read)) {
      result.failure = failed->error;
      return result;
    }
    result.failure = "unexpected read variant";
    return result;
  }
  result.failure = "read did not terminate";
  return result;
}

MediaSourceOpenOptions videoOptions() {
  MediaSourceOpenOptions options;
  options.selection.requireVideo = true;
  return options;
}

[[nodiscard]] MediaSourceOpenOutcome openAt(
    MpegTsMediaSource& source, const std::filesystem::path& path,
    MediaGeneration generation, std::optional<MediaTime> target,
    MediaSourceOpenOptions options) {
  if (target) {
    options.initialPosition =
        MediaSourceInitialPosition{*target, MediaSeekMode::Accurate};
  }
  if (!source.armOperation(generation)) {
    MediaSourceOpenOutcome refused;
    refused.error = "test could not arm the open generation";
    return refused;
  }
  return source.openLocalFile(path, options, generation);
}

// ---------------------------------------------------------------------------
// The merge key. Restated here rather than reached through a seam: this is the
// rule under test.
// ---------------------------------------------------------------------------

[[nodiscard]] MediaTime leadBy(MediaTime time, std::int64_t leadNanoseconds) {
  if (leadNanoseconds == 0 || !time.valid()) {
    return time;
  }
  const __int128 ticks =
      (static_cast<__int128>(leadNanoseconds) *
           static_cast<__int128>(time.timescale) +
       999'999'999) /
      1'000'000'000;
  return MediaTime{time.value - static_cast<std::int64_t>(ticks),
                   time.timescale};
}

// Replays the two lanes the source emitted, in the order it emitted them, and
// re-merges them under a stated video lead. Both lanes keep their emission
// order, so this is the same greedy choice over the same frontier.
[[nodiscard]] std::vector<bool> replayMerge(const Drained& drained,
                                            std::int64_t leadNanoseconds) {
  std::vector<MediaTime> video;
  std::vector<MediaTime> audio;
  for (const Drained::Unit& unit : drained.units) {
    if (unit.video) {
      // dts.valid() ? dts : pts, exactly as the source states it.
      video.push_back(unit.decode.valid() ? unit.decode : unit.presentation);
    } else {
      audio.push_back(unit.presentation);
    }
  }
  std::vector<bool> order;
  order.reserve(drained.units.size());
  std::size_t videoIndex = 0;
  std::size_t audioIndex = 0;
  while (videoIndex < video.size() || audioIndex < audio.size()) {
    if (audioIndex == audio.size()) {
      order.push_back(true);
      ++videoIndex;
      continue;
    }
    if (videoIndex == video.size()) {
      order.push_back(false);
      ++audioIndex;
      continue;
    }
    const auto comparison = wam::media::compareMediaTime(
        leadBy(video[videoIndex], leadNanoseconds), audio[audioIndex]);
    const bool chooseVideo =
        comparison.has_value() && *comparison != MediaTimeOrder::Greater;
    order.push_back(chooseVideo);
    ++(chooseVideo ? videoIndex : audioIndex);
  }
  return order;
}

[[nodiscard]] std::vector<bool> observedOrder(const Drained& drained) {
  std::vector<bool> order;
  order.reserve(drained.units.size());
  for (const Drained::Unit& unit : drained.units) {
    order.push_back(unit.video);
  }
  return order;
}

// ---------------------------------------------------------------------------
// Contracts
// ---------------------------------------------------------------------------

void testColdOpenClampsToTheTimelineOrigin(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  const MediaSourceOpenOutcome opened =
      openAt(source, fixtures.audioVideo, 1, std::nullopt, videoOptions());
  expect(opened.status == MediaSourceOpenStatus::Ready && opened.error.empty(),
         "a muxed transport stream is admitted by a cold open");
  if (opened.status != MediaSourceOpenStatus::Ready) {
    std::cerr << "  open error: " << opened.error << '\n';
    return;
  }
  expect(opened.generation == 1 && opened.descriptor != nullptr &&
             opened.descriptor->selectedVideo.has_value() &&
             opened.descriptor->selectedAudio.has_value(),
         "both elementary streams are selected");
  expect(source.assetContext() != nullptr &&
             opened.preparedContext.get() == source.assetContext().get() &&
             source.assetContext()->backendKind() ==
                 wam::media::MediaSourceBackendKind::MpegTs,
         "the outcome and the source publish one MPEG-TS context instance");

  // The muxer emits audio ahead of video and the exported timeline is rebased
  // on the earlier of the two, so the first video access unit is not at zero.
  MediaSourceReadResult first = source.readNext(1);
  const auto* firstSample = std::get_if<MediaSample>(&first);
  MediaTime videoOrigin{};
  for (int step = 0; step < 8 && firstSample != nullptr; ++step) {
    if (firstSample->kind == MediaSampleKind::EncodedVideo) {
      videoOrigin = firstSample->presentationTime;
      break;
    }
    first = source.readNext(1);
    firstSample = std::get_if<MediaSample>(&first);
  }
  expect(videoOrigin.valid() && videoOrigin.value > 0,
         "the fixture's first video access unit is after the timeline origin");
  expect(sameTime(opened.actualDecodeStart, MediaTime{0, 1}),
         "an open with no requested position publishes the timeline origin "
         "rather than the late video start");

  const MediaSourceStats stats = source.stats();
  expect(stats.open && stats.operationGeneration == 1 && stats.generation == 1 &&
             !stats.cancelled && stats.seeksAccepted == 0,
         "an admitted generation publishes its own open stats");
}

void testEntryRefusalsAndPublication(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  MediaSourceOpenOptions options = videoOptions();
  expect(source.openLocalFile(fixtures.audioVideo, options, 1).status ==
             MediaSourceOpenStatus::Failed,
         "an unarmed open is refused");
  expect(!source.armOperation(0), "generation zero cannot be armed");
  expect(source.armOperation(5), "a fresh generation arms");
  expect(!source.armOperation(6),
         "a second arm before the operation is consumed is refused");
  expect(source.openLocalFile("", options, 5).status ==
             MediaSourceOpenStatus::Failed,
         "an empty path is refused");

  expect(openAt(source, fixtures.audioVideo, 6, std::nullopt, options).status ==
             MediaSourceOpenStatus::Ready,
         "the source opens after a refused entry");
  expect(openAt(source, fixtures.audioVideo, 7, std::nullopt, options).status ==
             MediaSourceOpenStatus::Failed,
         "a second open on an already open source is refused");
  const MediaSourceStats afterRefusal = source.stats();
  expect(afterRefusal.open && afterRefusal.operationGeneration == 6,
         "a refused operation restores the live publication");
  expect(!source.armOperation(4),
         "a generation at or below the high-water mark cannot be armed");
  expect(std::holds_alternative<MediaSourceCancelled>(source.readNext(5)),
         "a read for a generation that is not live is refused");

  MediaSourceSeekRequest unarmed{8, MediaTime{1, 1}, MediaSeekMode::Accurate};
  expect(!source.seek(unarmed).accepted, "an unarmed seek is refused");
  expect(source.armOperation(8), "a seek generation arms");
  MediaSourceSeekRequest beyond{8, MediaTime{600, 1}, MediaSeekMode::Accurate};
  expect(!source.seek(beyond).accepted,
         "a seek beyond the exact timeline is refused");
  expect(source.stats().open && source.stats().operationGeneration == 6,
         "a refused seek leaves the live generation published");

  source.close();
  const MediaSourceStats closed = source.stats();
  expect(!closed.open && closed.operationGeneration == 0 &&
             closed.generation == 8 && source.assetContext() == nullptr,
         "close retires the generation while the high-water mark survives");
  expect(std::holds_alternative<MediaSourceCancelled>(source.readNext(6)),
         "a closed source refuses every read");
}

void testMergeKeysOnRealDecodeTimestamps(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  if (openAt(source, fixtures.audioVideo, 1, std::nullopt, videoOptions())
          .status != MediaSourceOpenStatus::Ready) {
    expect(false, "merge fixture opens");
    return;
  }
  const Drained drained = drain(source, 1);
  expect(drained.failure.empty() && drained.exhausted &&
             drained.endOfStream.size() == 2,
         "a whole generation drains to one end of stream per selected output");
  if (!drained.failure.empty()) {
    std::cerr << "  drain error: " << drained.failure << '\n';
    return;
  }

  bool videoStamped = !drained.units.empty();
  bool audioUnstamped = true;
  bool selfFramed = false;
  bool payloads = true;
  bool reordered = false;
  for (const Drained::Unit& unit : drained.units) {
    payloads = payloads && unit.payloadPresent;
    if (unit.video) {
      videoStamped = videoStamped && unit.decode.valid() &&
                     timeAtMost(unit.decode, unit.presentation) &&
                     unit.sampleCount == 1;
      reordered = reordered || !sameTime(unit.decode, unit.presentation);
      continue;
    }
    audioUnstamped = audioUnstamped && !unit.decode.valid();
    // The elementary stream is self framing, so one PES carries whole frames
    // this source counts rather than a container-stated lace.
    selfFramed = selfFramed || unit.sampleCount > 1;
  }
  expect(videoStamped,
         "every video sample publishes the container's own decode timestamp at "
         "or before its presentation time");
  expect(audioUnstamped, "audio publishes no decode timestamp");
  expect(selfFramed,
         "a self-framed audio PES publishes every access unit it carried");
  expect(payloads, "every emitted sample carries its payload lease");
  // Without reordered video the two keys would coincide and the rule below
  // would prove nothing.
  expect(reordered,
         "the fixture carries video whose decode order differs from its "
         "presentation order");

  const std::vector<bool> observed = observedOrder(drained);
  expect(observed == replayMerge(drained, 0),
         "the emitted interleave is the two lanes merged on real decode order "
         "with no synthetic lead");
  expect(observed != replayMerge(drained, 250'000'000),
         "a Matroska-style ordering lead would change the interleave, so its "
         "absence here is load bearing");
}

// A 90 kHz stamp cannot name a 44.1 kHz frame boundary. The source recovers
// the ordinal the muxer rounded and never rounds again.
void testAudioTimelineIsAnExactFrameOrdinal(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  if (openAt(source, fixtures.oddRate, 1, std::nullopt, videoOptions())
          .status != MediaSourceOpenStatus::Ready) {
    expect(false, "frame ordinal fixture opens");
    return;
  }
  const Drained drained = drain(source, 1);
  if (!drained.failure.empty()) {
    expect(false, "frame ordinal fixture drains");
    std::cerr << "  drain error: " << drained.failure << '\n';
    return;
  }
  bool exact = true;
  bool offContainerGrid = false;
  std::size_t audioUnits = 0;
  std::optional<std::int64_t> nextFrame;
  for (const Drained::Unit& unit : drained.units) {
    if (unit.video) {
      continue;
    }
    ++audioUnits;
    const bool onGrid = onExactGrid(unit.presentation, kOddRateAudio) &&
                        onExactGrid(unit.duration, kOddRateAudio);
    exact = exact && onGrid;
    offContainerGrid =
        offContainerGrid ||
        !onExactGrid(unit.presentation, kTransportStreamAudioTimeBase);
    if (!onGrid) {
      continue;
    }
    const std::int64_t frame = gridOrdinal(unit.presentation, kOddRateAudio);
    if (nextFrame) {
      exact = exact && frame == *nextFrame;
    }
    nextFrame = frame + gridOrdinal(unit.duration, kOddRateAudio);
  }
  expect(audioUnits > 4, "the fixture carries enough audio to advance");
  expect(exact,
         "audio access units are exactly contiguous on the codec frame grid");
  expect(offContainerGrid,
         "the published audio timeline leaves the container's own time base, "
         "so it is the source's ordinal rather than the muxer's stamp");
}

// A PES header states no delay, and for AC-3 it stamps the decoder's very
// first output (where ffmpeg and mpv present it). The anchor therefore stays on
// the stamp, and the frames Apple's decoder swallows are declared silence: the
// stream-origin window's media start sits exactly the lead-in after it.
void testPresentedLeadInIsDeclaredSilence(const Fixtures& fixtures) {
  struct FirstAudio {
    MediaTime time;
    wam::media::MediaAudioGenerationWindow window;
  };
  const auto firstAudio =
      [](const std::filesystem::path& path) -> std::optional<FirstAudio> {
    MpegTsMediaSource source;
    const auto opened = openAt(source, path, 1, std::nullopt, videoOptions());
    if (opened.status != MediaSourceOpenStatus::Ready) {
      return std::nullopt;
    }
    for (int step = 0; step < 16; ++step) {
      MediaSourceReadResult read = source.readNext(1);
      const auto* sample = std::get_if<MediaSample>(&read);
      if (sample == nullptr) {
        return std::nullopt;
      }
      if (sample->kind == MediaSampleKind::EncodedAudio) {
        return FirstAudio{sample->presentationTime, opened.audioWindow};
      }
    }
    return std::nullopt;
  };

  const auto withoutLeadIn = firstAudio(fixtures.audioVideo);
  const auto withLeadIn = firstAudio(fixtures.leadIn);
  expect(withoutLeadIn.has_value() && withLeadIn.has_value(),
         "both lead-in fixtures stage a first audio access unit");
  if (!withoutLeadIn || !withLeadIn) {
    return;
  }
  expect(sameTime(withoutLeadIn->time, MediaTime{0, 1}) &&
             sameTime(withoutLeadIn->window.mediaStart, MediaTime{0, 1}),
         "a codec with no decoder lead-in anchors on the container stamp and "
         "declares no silence");
  const std::int64_t leadIn =
      static_cast<std::int64_t>(wam::media::codec::kAc3DecoderDelayFrames);
  expect(leadIn > 0, "the shared lead-in constant is not vacuous");
  const MediaTime decodable{leadIn, static_cast<std::int32_t>(kFullRateAudio)};
  expect(sameTime(withLeadIn->time, MediaTime{0, 1}),
         "an AC-3 access unit anchors on its container stamp, not before it");
  expect(sameTime(withLeadIn->window.mediaStart, decodable) &&
             sameTime(withLeadIn->window.presentationStart, decodable) &&
             withLeadIn->window.startsAtStreamOrigin,
         "the frames the decoder swallows are declared silence, so the first "
         "published frame lands exactly the lead-in after the stamp");
}

// The audio-refusal rule this backend does not share with Matroska.
void testUnroutableAudioRefuses(const Fixtures& fixtures) {
  for (const auto& entry : {std::pair{fixtures.unroutableAudio, "0x82"},
                            std::pair{fixtures.rejectedAudio, "0x0F"},
                            std::pair{fixtures.opus, "0x06"}}) {
    MpegTsMediaSource source;
    const auto opened = openAt(source, entry.first, 1, std::nullopt, videoOptions());
    expect(opened.status == MediaSourceOpenStatus::Unsupported && !opened.descriptor &&
               opened.error.find(entry.second) != std::string::npos,
           "audio refusal crosses the source boundary with its named reason");
    expect(!source.stats().open && source.assetContext() == nullptr &&
               source.stats().stagedVideoHeads == 0 && source.stats().stagedAudioHeads == 0,
           "refused soundtrack publishes no context or staged media");
  }
}

// The mirror of the audio-only route Matroska admits.
void testAudioOnlyStreamIsRefused(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  MediaSourceOpenOptions options;
  options.selection.requireVideo = false;
  const MediaSourceOpenOutcome opened =
      openAt(source, fixtures.audioOnly, 1, std::nullopt, options);
  expect(opened.status == MediaSourceOpenStatus::Unsupported &&
             !opened.error.empty(),
         "a transport stream with no video elementary stream is refused even "
         "when video is not required");
  expect(!source.stats().open && source.assetContext() == nullptr,
         "a refused admission publishes no context");
}

void testAccurateSeekBothDirections(const Fixtures& fixtures) {
  MpegTsMediaSource source;
  if (openAt(source, fixtures.audioVideo, 1, std::nullopt, videoOptions())
          .status != MediaSourceOpenStatus::Ready) {
    expect(false, "seek fixture opens");
    return;
  }
  const auto context = source.assetContext();

  expect(source.armOperation(2), "the forward seek generation arms");
  MediaSourceSeekRequest forward{2, MediaTime{2, 1}, MediaSeekMode::Accurate};
  const auto forwardOutcome = source.seek(forward);
  expect(forwardOutcome.accepted && forwardOutcome.generation == 2,
         "a forward seek inside the timeline is accepted");
  expect(forwardOutcome.actualDecodeStart.valid() &&
             forwardOutcome.actualDecodeStart.value > 0 &&
             timeAtMost(forwardOutcome.actualDecodeStart, forward.target),
         "a forward seek lands on a random access point at or before its "
         "target, not at the timeline origin");
  expect(forwardOutcome.preparedContext.get() == context.get() &&
             source.assetContext().get() == context.get(),
         "a seek reuses the exact prepared context the open admitted");
  expect(sameTime(forwardOutcome.audioWindow.presentationStart, forward.target),
         "the audio window's presentation floor is the requested target");
  expect(timeAtMost(forwardOutcome.audioWindow.decodeStart, forward.target) &&
             !forwardOutcome.audioWindow.startsAtStreamOrigin,
         "a generation away from the origin decodes audio ahead of its floor");

  const Drained afterForward = drain(source, 2);
  expect(afterForward.failure.empty(), "the seeked generation drains");
  bool sawWindowUnit = false;
  bool firstVideoIsSync = false;
  for (const Drained::Unit& unit : afterForward.units) {
    if (unit.video && !firstVideoIsSync) {
      firstVideoIsSync =
          unit.keyFrame &&
          sameTime(unit.presentation, forwardOutcome.actualDecodeStart);
    }
    if (!unit.video && !sawWindowUnit) {
      sawWindowUnit =
          sameTime(unit.presentation, forwardOutcome.audioWindow.decodeStart);
    }
  }
  expect(firstVideoIsSync,
         "the first video sample of a seeked generation is the sync access "
         "unit the outcome named");
  expect(sawWindowUnit,
         "the derived audio window names the first staged access unit");

  bool decodeOnlyBoundary = !afterForward.units.empty();
  bool sawCovering = false;
  for (const Drained::Unit& unit : afterForward.units) {
    if (!unit.video) {
      continue;
    }
    if (intervalClosesAtOrBefore(unit.presentation, unit.duration,
                                 forward.target)) {
      decodeOnlyBoundary = decodeOnlyBoundary && unit.decodeOnly;
    } else if (!sawCovering) {
      sawCovering = true;
      decodeOnlyBoundary = decodeOnlyBoundary && !unit.decodeOnly;
    }
  }
  expect(decodeOnlyBoundary && sawCovering,
         "in Accurate mode every video interval closing at or before the "
         "target is decodeOnly and the covering one is not");

  expect(source.armOperation(3), "the backward seek generation arms");
  MediaSourceSeekRequest backward{3, MediaTime{1, 2}, MediaSeekMode::Accurate};
  const auto backwardOutcome = source.seek(backward);
  expect(backwardOutcome.accepted &&
             timeAtMost(backwardOutcome.actualDecodeStart, backward.target),
         "a backward seek is accepted and lands at or before its target");
  expect(source.stats().seeksAccepted == 2,
         "stats count exactly the accepted seeks");
}

void testCancellation(const Fixtures& fixtures) {
  {
    MpegTsMediaSource source;
    expect(source.armOperation(3), "the cancelled generation arms");
    source.requestCancel(3);
    const MediaSourceOpenOutcome opened =
        source.openLocalFile(fixtures.audioVideo, videoOptions(), 3);
    expect(opened.status == MediaSourceOpenStatus::Cancelled,
           "a cancel published before entry is answered by the open");
    const MediaSourceStats stats = source.stats();
    expect(!stats.open && stats.operationGeneration == 0 &&
               stats.generation == 3,
           "a cancelled open withdraws its publication");
  }
  MpegTsMediaSource source;
  if (openAt(source, fixtures.audioVideo, 4, std::nullopt, videoOptions())
          .status != MediaSourceOpenStatus::Ready) {
    expect(false, "cancellation fixture opens");
    return;
  }
  source.requestCancel(9);
  expect(source.stats().open && !source.stats().cancelled,
         "a cancel for a foreign generation is inert");
  MediaSourceReadResult live = source.readNext(4);
  expect(std::get_if<MediaSample>(&live) != nullptr,
         "the live generation reads before cancellation");

  // requestCancel is the only cross-thread entry point on this surface.
  std::thread canceller([&source] { source.requestCancel(4); });
  canceller.join();
  expect(source.stats().open && source.stats().cancelled,
         "a cancel for the live generation is published before the next read");
  expect(std::holds_alternative<MediaSourceCancelled>(source.readNext(4)),
         "a cancelled generation answers its next read with Cancelled");
  const MediaSourceStats withdrawn = source.stats();
  expect(!withdrawn.open && withdrawn.operationGeneration == 0 &&
             withdrawn.stagedVideoHeads == 0 &&
             withdrawn.stagedAudioHeads == 0,
         "the cancelled read retires the cursors and stages nothing");
  expect(std::holds_alternative<MediaSourceCancelled>(source.readNext(4)),
         "a retired generation stays cancelled");
  expect(openAt(source, fixtures.audioVideo, 10, std::nullopt, videoOptions())
                 .status == MediaSourceOpenStatus::Ready,
         "a newer generation opens after a cancellation");
}

// A recording that is still being written is opened wherever the recorder is at
// that moment, in the middle of a picture and of a frame of sound. It plays as
// far as it went, without an error, also if it grows meanwhile.
void testRecordingPlaysToWhereItWasOpened(const Fixtures& fixtures) {
  const std::filesystem::path file = fixtures.audioVideo.parent_path() / "recording-working.ts";
  for (const auto& original : {fixtures.audioVideo, fixtures.recutOriginal, fixtures.recut}) {
    std::size_t before = 0;
    for (int part = 20; part <= 40; ++part) {
      std::filesystem::copy_file(original, file, std::filesystem::copy_options::overwrite_existing);
      const std::uintmax_t whole = std::filesystem::file_size(original);
      std::filesystem::resize_file(file, whole * static_cast<std::uintmax_t>(part) / 40);
      MpegTsMediaSource source;
      if (openAt(source, file, 1, std::nullopt, videoOptions()).status != MediaSourceOpenStatus::Ready) {
        expect(false, "an unfinished recording opens");
        break;
      }
      std::ofstream(file, std::ios::binary | std::ios::app) << std::ifstream(original, std::ios::binary).rdbuf();
      const Drained drained = drain(source, 1);
      if (!drained.failure.empty() || !drained.exhausted) {
        std::cerr << "  " << original.filename() << " at " << part << "/40: " << drained.failure << '\n';
      }
      expect(drained.failure.empty() && drained.exhausted, "an unfinished recording plays to its end");
      expect(drained.units.size() >= before, "and as much as there is of it");
      before = drained.units.size();
      source.close();
    }
  }
  std::filesystem::remove(file);
}

}  // namespace

bool play(const std::filesystem::path& path, Drained& drained) {
  MpegTsMediaSource source;
  const MediaSourceOpenOutcome opened =
      openAt(source, path, 1, std::nullopt, videoOptions());
  if (opened.status != MediaSourceOpenStatus::Ready) {
    drained.failure = opened.error;
    return false;
  }
  drained = drain(source, 1);
  return true;
}

// A mux whose ADTS frames and video access units straddle PES packets, and
// whose first audio PES opens mid-frame, plays exactly as the
// one-unit-per-PES mux it was cut from: same pictures at the same times, and
// an audio timeline that is that mux's minus the one frame whose head was cut
// off.
void testUnitsSplitAcrossPesPlayExactly(const Fixtures& fixtures) {
  Drained original;
  expect(play(fixtures.recutOriginal, original) && original.failure.empty(),
         "the one-unit-per-PES mux plays to its end");
  // The second recut's opening PES ends inside the header of the frame that
  // commences in it, which must still be the anchor.
  for (const std::filesystem::path& cut : {fixtures.recut, fixtures.recutHeader}) {
    Drained recut;
    const bool opened = play(cut, recut);
    expect(opened && recut.failure.empty() && recut.exhausted,
           "a mux with units split across PES packets plays to its end");
    if (!recut.failure.empty()) {
      std::cerr << "  " << recut.failure << '\n';
    }
    const auto split = [](const Drained& drained, bool video) {
      std::vector<Drained::Unit> units;
      for (const Drained::Unit& unit : drained.units) {
        if (unit.video == video) units.push_back(unit);
      }
      return units;
    };
    // x - y == u - v, exactly.
    const auto sameOffset = [](MediaTime x, MediaTime y, MediaTime u,
                               MediaTime v) {
      const auto left = wam::media::addMediaTime(x, v);
      const auto right = wam::media::addMediaTime(u, y);
      return left && right && sameTime(*left, *right);
    };
    const std::vector<Drained::Unit> wantVideo = split(original, true);
    const std::vector<Drained::Unit> gotVideo = split(recut, true);
    bool videoSame = !wantVideo.empty() && wantVideo.size() == gotVideo.size();
    for (std::size_t i = 0; videoSame && i < wantVideo.size(); ++i) {
      videoSame = gotVideo[i].keyFrame == wantVideo[i].keyFrame &&
                  sameOffset(gotVideo[i].presentation, gotVideo[0].presentation,
                             wantVideo[i].presentation,
                             wantVideo[0].presentation);
    }
    expect(videoSame, "every picture is staged once, at its own time");

    const std::vector<Drained::Unit> wantAudio = split(original, false);
    const std::vector<Drained::Unit> gotAudio = split(recut, false);
    bool contiguous = !gotAudio.empty();
    for (std::size_t i = 1; contiguous && i < gotAudio.size(); ++i) {
      const auto end = wam::media::addMediaTime(gotAudio[i - 1].presentation,
                                                gotAudio[i - 1].duration);
      contiguous = end && sameTime(*end, gotAudio[i].presentation);
    }
    expect(contiguous, "joined ADTS frames stay contiguous on the frame grid");
    std::uint64_t wantFrames = 0;
    std::uint64_t gotFrames = 0;
    for (const auto& unit : wantAudio) wantFrames += unit.sampleCount;
    for (const auto& unit : gotAudio) gotFrames += unit.sampleCount;
    const MediaTime oneFrame{1024, static_cast<std::int32_t>(kFullRateAudio)};
    const auto secondFrame =
        wantAudio.empty()
            ? std::nullopt
            : wam::media::addMediaTime(wantAudio[0].presentation, oneFrame);
    expect(!gotAudio.empty() && !gotVideo.empty() && !wantVideo.empty() &&
               gotFrames + 1 == wantFrames && secondFrame &&
               sameOffset(gotAudio[0].presentation, gotVideo[0].presentation,
                          *secondFrame, wantVideo[0].presentation),
           "the split audio is the original's from its second access unit on, "
           "at the same times");
    if (gotFrames + 1 != wantFrames) {
      std::cerr << "  " << cut.filename() << ": " << gotFrames << " of "
                << wantFrames << " audio frames\n";
    }
  }

  // A tenth of a second of sound is missing. Only the unit behind it says so,
  // and the distance is whole access units.
  Drained jumped;
  const bool jumpedOn = play(fixtures.recutJump, jumped);
  unsigned gaps = 0, unstated = 0;
  double missing = 0;
  const Drained::Unit* before = nullptr;
  for (const auto& unit : jumped.units) {
    if (unit.video) continue;
    if (before != nullptr) {
      const auto seconds = [](MediaTime time) { return static_cast<double>(time.value) / time.timescale; };
      const double distance = seconds(unit.presentation) - seconds(before->presentation) - seconds(before->duration);
      gaps += unit.discontinuity;
      missing += unit.discontinuity ? distance * kFullRateAudio / 1024 : 0;
      unstated += !unit.discontinuity && std::abs(distance) > 1e-9;
    }
    before = &unit;
  }
  expect(jumpedOn && jumped.failure.empty() && jumped.exhausted && gaps == 1 && unstated == 0 &&
             missing > 4.5 && missing < 6.5 && std::abs(missing - std::round(missing)) < 1e-6,
         "missing sound is stated once, in whole access units: " + jumped.failure + " " + std::to_string(missing));
  Drained back;
  expect(play(fixtures.recutBack, back) &&
             back.failure.find("not contiguous") != std::string::npos,
         "a clock that was set back is refused");
}

// One packet of sound that was lost, wherever it was, ended the native player.
// All that it can cost now is the access units of the two PES packets that it
// touched, and what is left keeps its time.
void testLostSoundPackets(const Fixtures& fixtures) {
  constexpr std::size_t kPacket = 188;
  std::ifstream file(fixtures.recutOriginal, std::ios::binary);
  const std::string whole((std::istreambuf_iterator<char>(file)), {});
  std::vector<std::size_t> sound;
  for (std::size_t at = 0; at + kPacket <= whole.size(); at += kPacket) {
    if (((whole[at + 1] & 0x1F) << 8 | static_cast<std::uint8_t>(whole[at + 2])) == 257) sound.push_back(at);
  }
  const auto frame = [](MediaTime time) { return std::llround(static_cast<double>(time.value) * kFullRateAudio / time.timescale); };
  const auto frames = [&](const Drained& drained, bool& sane) {
    std::int64_t total = 0, next = -1;
    for (const auto& unit : drained.units) {
      if (unit.video) continue;
      const std::int64_t start = frame(unit.presentation);
      if (next >= 0 && (start - next) % 1024 != 0) sane = false;
      if (next >= 0 && (start > next) != unit.discontinuity) sane = false;
      if (next > start) sane = false;
      total += unit.sampleCount;
      next = start + frame(unit.duration);
    }
    return total;
  };
  Drained complete;
  bool sane = play(fixtures.recutOriginal, complete);
  const std::int64_t all = frames(complete, sane);
  expect(sane && all > 100 && sound.size() > 200, "the whole file has no gap");
  const std::filesystem::path lossy = fixtures.recutOriginal.parent_path() / "lossy.ts";
  std::int64_t worst = 0;
  for (std::size_t i = sound.size() / 4; i < sound.size(); i += 7) {
    std::string rest = whole;
    rest.erase(sound[i], kPacket);
    std::ofstream(lossy, std::ios::binary) << rest;
    Drained drained;
    sane = play(lossy, drained) && drained.failure.empty() && drained.exhausted;
    worst = std::max(worst, all - frames(drained, sane));
    if (!sane) std::cerr << "  packet " << i << " of " << sound.size() << ": " << drained.failure << '\n';
    expect(sane, "sound goes on behind a lost packet, at its own time");
  }
  std::filesystem::remove(lossy);
  expect(worst >= 1 && worst <= 16, "a lost packet costs a few access units: " + std::to_string(worst));
}

// SBR that rides implicitly in the access units is known after a few of them.
// A seek before that must not let such a stream through; a seek after it has
// nothing left to ask, which loads a decoder each time.
void testSeekAsksForSbrUntilItIsKnown(const Fixtures& fixtures) {
  using namespace wam::media::codec;
  static std::size_t mostUnits;
  static bool present;
  const auto play = [&](bool withSbr) {
    auto source = std::make_unique<MpegTsMediaSource>();
    mostUnits = 0;
    present = withSbr;
    installAacSbrDetector([](std::span<const std::byte>,
                             std::span<const std::span<const std::byte>> units) {
      mostUnits = std::max(mostUnits, units.size());
      return present && units.size() == kAacSbrScanAccessUnits
                 ? AacSbrDetection::Present
                 : AacSbrDetection::Absent;
    });
    expect(openAt(*source, fixtures.unitPerPes, 1, std::nullopt, videoOptions())
                   .status == MediaSourceOpenStatus::Ready,
           "the stream opens");
    expect(mostUnits > 0 && mostUnits < kAacSbrScanAccessUnits,
           "the open has read too few access units to know");
    return source;
  };
  const auto seek = [](MpegTsMediaSource& source, MediaGeneration generation) {
    mostUnits = 0;
    const auto sought =
        source.armOperation(generation)
            ? source.seek({generation, MediaTime{1, 1}, MediaSeekMode::Accurate})
            : wam::media::MediaSourceSeekOutcome{};
    return sought.accepted ? drain(source, generation).failure : sought.error;
  };
  auto source = play(true);
  for (const MediaGeneration generation : {2, 3}) {
    expect(seek(*source, generation).find(kHeAacDecoderDelayRefusal) !=
               std::string::npos,
           "implicit SBR is refused after a seek that comes at once, and after "
           "a refusal");
  }
  source = play(false);
  expect(seek(*source, 2).empty() && mostUnits == kAacSbrScanAccessUnits,
         "a seek takes up a check that the open did not finish");
  expect(seek(*source, 3).empty() && mostUnits == 0,
         "a seek does not ask again what is known");
  installAacSbrDetector(nullptr);
}

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "FAIL: required fixture directory was not supplied\n";
    return 1;
  }
  const std::filesystem::path root(argv[1]);
  Fixtures fixtures{root / "av.ts", root / "odd.ts", root / "leadin.ts",
                    root / "dts-only.ts", root / "rejected-aac.ts", root / "audio.ts", root / "opus.ts",
                    root / "h264-aac.ts", root / "split.ts", root / "split-jump.ts", root / "split-back.ts",
                    root / "split-header.ts", root / "unit-per-pes.ts"};
  for (const auto& path : {fixtures.audioVideo, fixtures.oddRate, fixtures.leadIn,
                           fixtures.unroutableAudio, fixtures.rejectedAudio, fixtures.audioOnly, fixtures.opus,
                           fixtures.recutOriginal, fixtures.recut, fixtures.recutJump, fixtures.recutBack,
                           fixtures.recutHeader, fixtures.unitPerPes}) {
    if (!std::filesystem::is_regular_file(path)) {
      std::cerr << "FAIL: missing required fixture " << path << '\n';
      return 1;
    }
  }

  testColdOpenClampsToTheTimelineOrigin(fixtures);
  testEntryRefusalsAndPublication(fixtures);
  testMergeKeysOnRealDecodeTimestamps(fixtures);
  testAudioTimelineIsAnExactFrameOrdinal(fixtures);
  testLostSoundPackets(fixtures);
  testPresentedLeadInIsDeclaredSilence(fixtures);
  testUnroutableAudioRefuses(fixtures);
  testAudioOnlyStreamIsRefused(fixtures);
  testAccurateSeekBothDirections(fixtures);
  testCancellation(fixtures);
  testUnitsSplitAcrossPesPlayExactly(fixtures);
  testRecordingPlaysToWhereItWasOpened(fixtures);
  testSeekAsksForSbrUntilItIsKnown(fixtures);

  if (failures == 0) {
    std::cout << "mpeg-ts media source contracts passed\n";
  }
  return failures == 0 ? 0 : 1;
}
