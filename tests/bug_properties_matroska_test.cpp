// Property tests for fixed Matroska demuxer bugs. Ledger:
// docs/bug-properties.md.
//
// The Matroska fixture builder (FixtureSpec, buildFixture, ProbeReader) lives
// in matroska_demuxer_test.cpp. It is reused by including that file with its
// main() renamed, rather than copying a thousand lines of EBML writing; none
// of its example tests run here.
#define main wamMatroskaDemuxerExamplesMain
#include "matroska_demuxer_test.cpp"  // NOLINT(bugprone-suspicious-include)
#undef main

#include "support/property.hpp"

namespace {

using wam::test::Random;
using wam::test::forAll;

// Cluster start ticks (milliseconds) at irregular spacing. Each Cluster's
// video Blocks reach 200 ticks past its start.
std::vector<std::uint64_t> randomClusters(Random& random, std::ostream& describe) {
  std::vector<std::uint64_t> clusters{0};
  const int count = static_cast<int>(random.range(1, 7));
  for (int i = 1; i < count; ++i) {
    clusters.push_back(clusters.back() +
                       static_cast<std::uint64_t>(random.range(201, 1500)));
  }
  describe << "clusters at";
  for (const std::uint64_t tick : clusters) {
    describe << ' ' << tick;
  }
  return clusters;
}

FixtureSpec videoOnly(Random& random, std::ostream& describe) {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  spec.includeSubtitleTrack = false;
  spec.clusterTimestamps = randomClusters(random, describe);
  spec.durationTicks = static_cast<double>(spec.clusterTimestamps.back() +
                                           random.range(201, 700));
  spec.voidPaddingBytes =
      random.chance(1, 3) ? static_cast<std::size_t>(random.range(2, 300)) : 0;
  return spec;
}

// M-01 (f3a756c): frames of a variable-frame-rate capture, which states
// neither BlockDuration nor DefaultDuration, came out with no duration.
// M-02 (03cfadb, #43): a read that was cancelled while the cursor looked one
// Block ahead dropped the frame it was holding, so resuming skipped a frame.
// Rule: for any Cluster layout and any pattern of cancelled reads, the cursor
// delivers every Block exactly once, in order, each lasting until its
// successor starts (the last one as long as its predecessor).
void durationlessFramesTileAndSurviveCancellation() {
  forAll("M-01/02 VFR frames tile; cancelled reads lose nothing", 0xB101, 300,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    spec.videoVariableFrameRate = true;
    spec.videoDefaultDuration = false;
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      describe << "; prepare: " << prepared.outcome.message;
      return false;
    }
    std::vector<std::int64_t> ticks;
    for (const std::uint64_t cluster : spec.clusterTimestamps) {
      for (const std::int64_t relative : {0, 33, 100, 133, 200}) {
        ticks.push_back(static_cast<std::int64_t>(cluster) + relative);
      }
    }
    const MatroskaPlanOutcome plan = prepared.asset().planGeneration(
        MediaTime{0, 1}, MediaSeekMode::KeyFrame);
    auto cursor = plan.plan ? prepared.asset().makeVideoCursor(*plan.plan)
                            : nullptr;
    if (cursor == nullptr) {
      describe << "; no cursor";
      return false;
    }
    std::atomic<bool> cancelled{false};
    const CancellationToken token{&cancelled, atomicCancellation};
    prepared.reader->cancellation = &cancelled;
    // Cancellation strikes a few reads into some calls; the call after a
    // cancelled one runs undisturbed, as a resumed generation does.
    const bool interrupt = random.chance(3, 4);
    const auto arm = [&](bool allow) {
      cancelled.store(false);
      prepared.reader->cancelAtRead =
          allow && interrupt && random.chance(2, 3)
              ? prepared.reader->reads +
                    static_cast<std::size_t>(random.range(1, 5))
              : 0;
    };
    arm(true);
    std::size_t index = 0;
    int cancellations = 0;
    for (int guard = 0; guard < 2000; ++guard) {
      const MatroskaCursorReadResult result = cursor->readNext(token);
      if (std::holds_alternative<MatroskaCursorCancelled>(result)) {
        ++cancellations;
        arm(false);
        continue;
      }
      arm(true);
      const MatroskaCompressedSample* sample = sampleOf(result);
      if (sample == nullptr) {
        break;
      }
      const std::int64_t duration =
          index + 1 < ticks.size() ? ticks[index + 1] - ticks[index] : 67;
      if (index >= ticks.size() ||
          sample->presentationTime != tickTime(ticks[index]) ||
          sample->duration != tickTime(duration)) {
        describe << "; after " << cancellations << " cancellations, frame "
                 << index << " is " << sample->presentationTime.value << '/'
                 << sample->presentationTime.timescale << " lasting "
                 << sample->duration.value << '/' << sample->duration.timescale
                 << ", wanted tick "
                 << (index < ticks.size() ? ticks[index] : -1) << " lasting "
                 << duration;
        return false;
      }
      ++index;
    }
    describe << "; " << cancellations << " cancellations, " << index << " of "
             << ticks.size() << " frames";
    return index == ticks.size();
  });
}

// M-03 (77be31b): files whose Cues were missing, partial, unsorted, for the
// wrong track or without CueRelativePosition were refused or unseekable.
// Rule: seeking does not depend on the Cues a muxer wrote. For every Cue
// shape and any Cluster layout the file prepares with a well-formed index,
// and a seek to any target plans a decode that starts on a keyframe at or
// before it.
void anyCueShapeSeeks() {
  forAll("M-03 every Cue shape prepares and seeks to a keyframe", 0xB301, 300,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    constexpr CueVariant kVariants[] = {
        CueVariant::Canonical, CueVariant::Absent,
        CueVariant::NoRelativePosition, CueVariant::AudioTrackOnly,
        CueVariant::Unsorted, CueVariant::DuplicateTime,
        CueVariant::BlockNumberTwo};
    spec.cues = random.pick(kVariants);
    // AudioTrackOnly needs an audio track for its Cues to name.
    spec.includeAudioTrack = spec.cues == CueVariant::AudioTrackOnly;
    describe << ", Cue variant " << static_cast<int>(spec.cues);
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      describe << "; prepare: " << prepared.outcome.message;
      return false;
    }
    if (!indexIsWellFormed(prepared.asset(), prepared.fixture)) {
      describe << "; the index is not well formed";
      return false;
    }
    for (int i = 0; i < 6; ++i) {
      const MediaTime target{
          random.range(0, static_cast<std::int64_t>(spec.durationTicks) - 1),
          1000};
      const auto planned =
          prepared.asset().planGeneration(target, MediaSeekMode::Accurate);
      if (!planned.plan) {
        describe << "; target " << target.value
                 << " ms is refused: " << planned.message;
        return false;
      }
      const MediaTime start = planned.plan->actualDecodeStart;
      bool keyFrame = spec.includeAudioTrack;  // audio priming may start it
      for (const std::uint64_t cluster : spec.clusterTimestamps) {
        keyFrame = keyFrame ||
                   start == tickTime(static_cast<std::int64_t>(cluster));
      }
      if (!keyFrame || compareMediaTime(start, target) ==
                           wam::media::MediaTimeOrder::Greater) {
        describe << "; target " << target.value << " ms decodes from "
                 << start.value << '/' << start.timescale;
        return false;
      }
    }
    return true;
  });
}

// M-04 (980d46f): GStreamer writes each string's NUL terminator into the
// element ("webm\0", "V_VP8\0"), and such files were refused in the EBML
// header. Rule: trailing NUL bytes on DocType or a CodecID change nothing; a NUL inside the value is still refused.
void trailingNulsAreNotPartOfAString() {
  forAll("M-04 trailing NULs on EBML strings change nothing", 0xB401, 200,
         [](Random& random, std::ostream& describe) {
    FixtureSpec plain;
    plain.includeSubtitleTrack = random.chance(1, 2);
    FixtureSpec padded = plain;
    // DocType has a stated ten-byte bound ("matroska" and two NULs).
    padded.docType.append(static_cast<std::size_t>(random.range(0, 2)), '\0');
    padded.videoCodecId.append(static_cast<std::size_t>(random.range(0, 3)),
                               '\0');
    padded.audioCodecId.append(static_cast<std::size_t>(random.range(0, 3)),
                               '\0');
    describe << "DocType +" << padded.docType.size() - plain.docType.size()
             << " NUL, video CodecID +"
             << padded.videoCodecId.size() - plain.videoCodecId.size()
             << ", audio CodecID +"
             << padded.audioCodecId.size() - plain.audioCodecId.size();
    const PreparedFixture a = prepareFixture(plain);
    const PreparedFixture b = prepareFixture(padded);
    if (a.outcome.asset == nullptr || b.outcome.asset == nullptr) {
      describe << "; prepare: " << b.outcome.message;
      return false;
    }
    const auto& da = *a.asset().descriptor();
    const auto& db = *b.asset().descriptor();
    if (da.tracks.size() != db.tracks.size() || da.duration != db.duration) {
      return false;
    }
    for (std::size_t i = 0; i < da.tracks.size(); ++i) {
      if (da.tracks[i].codec != db.tracks[i].codec ||
          da.tracks[i].kind != db.tracks[i].kind) {
        return false;
      }
    }
    FixtureSpec interior = plain;
    interior.videoCodecId.insert(
        static_cast<std::size_t>(
            random.range(1, static_cast<std::int64_t>(
                                interior.videoCodecId.size()) - 1)),
        1, '\0');
    return prepareFixture(interior).outcome.asset == nullptr;
  });
}

// M-05 (980d46f): a fractional Segment Duration (491295.376732 ticks in the
// wild) fell off the exact path. Rule: any Duration of whole ticks plus whole
// nanoseconds becomes exactly that many nanoseconds, in lowest terms.
void fractionalDurationsAreExactNanoseconds() {
  forAll("M-05 a fractional Duration is an exact nanosecond count", 0xB501, 300,
         [](Random& random, std::ostream& describe) {
    const std::int64_t whole = random.range(1500, 9000);
    const std::int64_t nanoseconds =
        random.chance(1, 4) ? 0 : random.range(0, 999'999);
    FixtureSpec spec;
    spec.durationTicks = static_cast<double>(whole) +
                         static_cast<double>(nanoseconds) / 1e6;
    describe << whole << " ticks + " << nanoseconds << " ns";
    const PreparedFixture prepared = prepareFixture(spec);
    if (prepared.outcome.asset == nullptr) {
      describe << "; prepare: " << prepared.outcome.message;
      return false;
    }
    const MediaTime duration = prepared.asset().descriptor()->duration;
    describe << " -> " << duration.value << '/' << duration.timescale;
    return duration == *wam::media::mediaTimeFromTicks(whole * 1'000'000 + nanoseconds,
                                           1'000'000'000U);
  });
}

}  // namespace

int main() {
  durationlessFramesTileAndSurviveCancellation();
  anyCueShapeSeeks();
  trailingNulsAreNotPartOfAString();
  fractionalDurationsAreExactNanoseconds();
  if (failures != 0) {
    std::cerr << failures << " Matroska bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Matroska bug properties hold\n";
  return EXIT_SUCCESS;
}
