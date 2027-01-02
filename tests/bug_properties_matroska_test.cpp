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

#include "media/audio_codec_timing.hpp"
#include "media/matroska_file.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/media_iso_color.hpp"
#include "media/native_media_dispatcher.hpp"
#include "support/vorbis_builder.hpp"
#include "support/property.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <unistd.h>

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

const wam::media::MediaTrackDescriptor* trackOf(const PreparedFixture& prepared,
                                                wam::media::MediaTrackId id) {
  return prepared.outcome.asset == nullptr
             ? nullptr
             : wam::media::findMediaTrack(*prepared.asset().descriptor(), id);
}

// M-06 (6a6c893): a Projection that only states a quarter-turn roll (what
// ffmpeg writes from an MP4 display matrix) was refused. Rule: with no yaw,
// pitch or private data, a roll of 0, +-90 or 180 degrees is admitted as that
// rotation (roll is counter-clockwise, rotation clockwise) with the display
// rectangle transposed on odd turns; any roll that is not a multiple of 90,
// any yaw or pitch, and any non-rectangular type are refused.
void projectionRollIsAQuarterTurnOrRefused() {
  forAll("M-06 a Projection roll is a quarter turn or a refusal", 0xB601, 300,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    FixtureSpec::Projection projection;
    constexpr float kTurns[] = {0.0F, 90.0F, -90.0F, 180.0F};
    const bool quarter = random.chance(1, 2);
    projection.roll = quarter
                          ? random.pick(kTurns)
                          : static_cast<float>(random.range(-3599, 3599)) / 10.0F;
    const bool multiple =
        std::fmod(projection.roll, 90.0F) == 0.0F;
    const int spoil = static_cast<int>(random.range(0, 7));
    if (spoil == 0) projection.yaw = static_cast<float>(random.range(1, 180));
    if (spoil == 1) projection.pitch = static_cast<float>(random.range(1, 90));
    if (spoil == 2) projection.type = static_cast<std::uint64_t>(random.range(1, 3));
    if (spoil == 3) projection.privateData = true;
    spec.videoProjection = projection;
    describe << "roll " << projection.roll << ", spoil " << spoil;
    const PreparedFixture prepared = prepareFixture(spec);
    const auto* track = trackOf(prepared, 1);
    if (spoil <= 3 || !multiple) {
      return track == nullptr;
    }
    if (!quarter) {
      return true;  // other multiples of 90: either answer, checked below
    }
    if (track == nullptr || !track->video) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    const int rotation = ((360 - static_cast<int>(projection.roll)) % 360 + 360) % 360;
    const auto size = wam::media::mediaVideoDisplaySize(*track->video);
    const bool odd = rotation == 90 || rotation == 270;
    describe << " -> rotation " << track->video->rotationDegrees;
    return track->video->rotationDegrees == rotation &&
           track->video->identityTransform == (rotation == 0) &&
           size.width == wam::media::MediaRational{
                             odd ? kSampleAvcHeight : kSampleAvcWidth, 1} &&
           size.height == wam::media::MediaRational{
                              odd ? kSampleAvcWidth : kSampleAvcHeight, 1};
  });
}

// M-07 (43e605d, 55b2c3d): DisplayUnit 4 ("unspecified") with no display
// dimensions -- every OBS recording -- was refused, and Matroska video stated
// no natural size at all. Rule: unit 4 without dimensions reads exactly like
// no DisplayUnit; physical units (1, 2) are refused; and every admitted track
// states a non-empty display size.
void displayUnitsStateASizeOrRefuse() {
  forAll("M-07 DisplayUnit states a display size or refuses", 0xB701, 300,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    const auto unit = random.range(-1, 5);
    if (unit >= 0) spec.videoDisplayUnit = static_cast<std::uint64_t>(unit);
    const bool dimensions = random.chance(1, 2);
    if (dimensions) {
      spec.videoDisplayWidth = static_cast<std::uint64_t>(random.range(1, 4096));
      spec.videoDisplayHeight = static_cast<std::uint64_t>(random.range(1, 2304));
    }
    describe << "unit " << unit << (dimensions ? " with" : " without")
             << " display dimensions";
    const PreparedFixture prepared = prepareFixture(spec);
    const auto* track = trackOf(prepared, 1);
    if (unit == 1 || unit == 2 || unit == 5) {
      return track == nullptr;
    }
    if (track != nullptr && track->video &&
        wam::media::mediaVideoDisplaySize(*track->video).empty()) {
      describe << "; admitted with an empty display size";
      return false;
    }
    if (unit == 4 && !dimensions) {
      const PreparedFixture plain = prepareFixture(FixtureSpec{});
      const auto* reference = trackOf(plain, 1);
      return track != nullptr && reference != nullptr && track->video &&
             *track->video == *reference->video;
    }
    return true;
  });
}

// M-08 (6a6c893, f98734b): AAC with a CodecDelay was refused -- first any
// delay at all, then anything but one access unit (Apple's encoder primes
// 2112 frames). Rule: a CodecDelay of any whole number of frames up to eight
// access units, written as a muxer writes it (nanoseconds), is admitted; one
// that is not a whole frame count is refused.
void aacCodecDelayIsAnyWholeFrameCount() {
  forAll("M-08 AAC CodecDelay of any whole frame count is admitted", 0xB801,
         300, [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    const std::int64_t frames = random.range(0, 8 * 1024);
    const bool whole = random.chance(3, 4);
    // 48 kHz: a frame is 20833.33 ns, so half a frame is 10416 ns away from
    // every whole count.
    spec.audioCodecDelayNanoseconds = static_cast<std::uint64_t>(
        (frames * 1'000'000'000LL + 24'000) / 48'000 + (whole ? 0 : 10'416));
    describe << frames << " frames" << (whole ? "" : " and a half") << " = "
             << *spec.audioCodecDelayNanoseconds << " ns";
    const PreparedFixture prepared = prepareFixture(spec);
    describe << " -> " << prepared.outcome.message;
    return (prepared.outcome.asset != nullptr) == whole;
  });
}

// M-09 (638f91b): an AAC track that states BitDepth (FFmpeg writes 32) was
// refused. Rule: BitDepth says nothing about compressed audio; any value
// yields the same audio format as none.
void bitDepthDoesNotGateCompressedAudio() {
  forAll("M-09 BitDepth does not change AAC admission", 0xB901, 100,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.audioBitDepth =
        static_cast<std::uint64_t>(random.pick((const int[]){8, 16, 24, 32, 64}));
    describe << "BitDepth " << *spec.audioBitDepth;
    const PreparedFixture stated = prepareFixture(spec);
    const PreparedFixture plain = prepareFixture(FixtureSpec{});
    const auto* a = trackOf(stated, 2);
    const auto* b = trackOf(plain, 2);
    return a != nullptr && b != nullptr && a->audio && b->audio &&
           *a->audio == *b->audio;
  });
}


// ---------------------------------------------------------------------------
// Pass 4: M-10 onward.
// ---------------------------------------------------------------------------

bool refused(const PreparedFixture& prepared) {
  return prepared.outcome.asset == nullptr;
}

// Byte length of the EBML header buildFixture writes in front of the Segment.
std::size_t headerBytes(const FixtureSpec& spec) {
  return ebmlHeader(1, 1, 8, 4, 2, spec.docType).size();
}

PreparedFixture prepareBytes(Bytes bytes) {
  PreparedFixture prepared;
  prepared.reader = std::make_shared<ProbeReader>(std::move(bytes));
  prepared.outcome = prepareMatroska(prepared.reader, kFixturePath, {});
  return prepared;
}

// M-10 (7cd954f, B127): a file holding more than one Segment was refused as
// an unsupported container, so the router's libavformat fallback, which keys
// on SegmentLayout, never ran. Rule: a document followed by any number of
// further EBML documents (each a header and a Segment, of any layout) is
// refused SegmentLayout, and the same document alone is admitted. (A bare
// second Segment with no EBML header of its own is malformed EBML and is an
// InvalidContainer, which is not this rule.)
void secondSegmentIsASegmentLayoutRefusal() {
  forAll("M-10 a second Segment is refused SegmentLayout", 0xB1000, 150,
         [](Random& random, std::ostream& describe) {
    const Fixture first = buildFixture(videoOnly(random, describe));
    Bytes bytes = first.bytes;
    const int extra = static_cast<int>(random.range(1, 3));
    for (int i = 0; i < extra; ++i) {
      describe << "; then ";
      append(bytes, buildFixture(videoOnly(random, describe)).bytes);
    }
    const PreparedFixture alone = prepareBytes(first.bytes);
    const PreparedFixture all = prepareBytes(std::move(bytes));
    describe << " -> " << mediaRefusalClassName(all.outcome.error) << ": "
             << all.outcome.message;
    return !refused(alone) && refused(all) &&
           all.outcome.error == MediaRefusalClass::SegmentLayout;
  });
}

// M-11 (5f94b39, B331): the EBML DocType gate accepted only the literal
// "matroska", so every WebM fell back. Rule: DocType "matroska" or "webm" is
// admitted; any other name -- a near miss, a prefix, an extension, another
// case -- is refused.
void docTypeIsMatroskaOrWebm() {
  forAll("M-11 DocType admits matroska and webm only", 0xB1100, 200,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    // No AAC in WebM's codec set; Opus is not needed for the gate.
    spec.includeAudioTrack = false;
    constexpr const char* kNames[] = {"matroska", "webm"};
    std::string name = random.pick(kNames);
    const bool admitted = random.chance(1, 2);
    if (!admitted) {
      switch (random.range(0, 4)) {
        case 0: name.pop_back(); break;
        case 1: name.push_back(static_cast<char>('a' + random.range(0, 25))); break;
        case 2: name[static_cast<std::size_t>(random.range(0, static_cast<std::int64_t>(name.size()) - 1))] ^= 0x20; break;
        case 3: name = name == "webm" ? "webm2" : "matroskaX"; break;
        default: name = "mkv"; break;
      }
    }
    spec.docType = name;
    describe << "DocType \"" << name << "\"";
    const PreparedFixture prepared = prepareFixture(spec);
    describe << " -> " << prepared.outcome.message;
    return refused(prepared) != admitted;
  });
}

// The audio TrackEntry shapes a selection can meet that this player refuses,
// each with the reason preparation names for it. `specific` reasons name a
// precise cause; `header` ones are decided from the header alone.
struct RefusedAudio {
  const char* name;
  const char* reason;
  bool specific;
  bool header;
};
constexpr RefusedAudio kRefusedAudio[] = {
    {"HE-AAC", "HeAac", true, true},
    {"Opus at 44.1 kHz output", "OpusOutputSampleRateUnsupported", true, true},
    {"front-wide 7.1 AAC", "selected AAC-LC or Opus track was not admitted",
     false, true},
    {"Opus whose CodecDelay is not its pre-skip",
     "AudioPacketTimelineUnqualified", false, false},
};

void shapeRefusedAudio(FixtureSpec& spec, std::size_t kind) {
  spec.audioCodecId = "A_AAC";
  spec.audioCodecPrivate = fromOctets(kAacStereo48Asc);
  spec.audioChannels = 2;
  spec.audioOutputSamplingFrequency.reset();
  spec.audioCodecDelayNanoseconds.reset();
  switch (kind) {
    case 0:  // audioObjectType 5 (SBR)
      spec.audioCodecPrivate = fromOctets(std::array<std::uint8_t, 2>{0x29, 0x90});
      break;
    case 1:
      spec.audioCodecId = "A_OPUS";
      spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
      spec.audioCodecDelayNanoseconds = 6'500'000;
      spec.audioOutputSamplingFrequency = 44'100.0;
      break;
    case 2:
      spec.audioCodecPrivate = fromOctets(kAac71FrontWide_48Asc);
      spec.audioChannels = 8;
      break;
    default:
      spec.audioCodecId = "A_OPUS";
      spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
      spec.audioCodecDelayNanoseconds = 1'000'000;
      break;
  }
}

// M-12 (bce41ae, B353): a file whose enabled audio track was inadmissible
// played its video natively with no sound. Rule: if an enabled audio track
// exists and none is admitted, the whole file is refused; the same file with
// no audio track at all is admitted as silent video.
void inadmissibleAudioRefusesTheWholeFile() {
  forAll("M-12 inadmissible audio refuses the whole file", 0xB1200, 200,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    const PreparedFixture silent = prepareFixture(spec);
    spec.includeAudioTrack = true;
    const auto kind = static_cast<std::size_t>(random.range(0, 3));
    shapeRefusedAudio(spec, kind);
    describe << "; audio " << kRefusedAudio[kind].name;
    const PreparedFixture prepared = prepareFixture(spec);
    if (refused(silent)) {
      describe << "; silent video refused: " << silent.outcome.message;
      return false;
    }
    describe << " -> " << (refused(prepared) ? prepared.outcome.message
                                              : std::string("admitted"));
    return refused(prepared) &&
           prepared.outcome.status == MediaSourceOpenStatus::Unsupported;
  });
}

// M-13 (7cd954f, B134): audio refusals were ranked by comparing their
// message strings, so which reason a multi-track file reported depended on
// the text and the track order. Rule: when every audio candidate is refused,
// the reason reported is a specific one if any candidate has one; failing
// that a header reason if any candidate has one; otherwise the generic one.
void mostSpecificAudioRefusalIsReported() {
  forAll("M-13 the most specific audio refusal is reported", 0xB1300, 300,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    spec.includeAudioTrack = true;
    const int count = static_cast<int>(random.range(2, 4));
    std::vector<std::size_t> kinds;
    describe << "; audio";
    for (int i = 0; i < count; ++i) {
      kinds.push_back(static_cast<std::size_t>(random.range(0, 3)));
      describe << " [" << kRefusedAudio[kinds.back()].name << "]";
    }
    shapeRefusedAudio(spec, kinds[0]);
    for (std::size_t i = 1; i < kinds.size(); ++i) {
      FixtureSpec extra;
      shapeRefusedAudio(extra, kinds[i]);
      extra.audioTrackNumber = 3 + i;
      extra.audioTrackUid = 0xAC00 + i;
      spec.extraTrackEntries = [&] {
        Bytes bytes = spec.extraTrackEntries;
        append(bytes, audioTrackEntry(extra));
        return bytes;
      }();
    }
    const PreparedFixture prepared = prepareFixture(spec);
    const std::string& message = prepared.outcome.message;
    const std::string reported = message.substr(0, message.find("; candidates"));
    describe << " -> \"" << reported << "\"";
    bool anySpecific = false;
    bool anyHeader = false;
    for (const std::size_t kind : kinds) {
      anySpecific = anySpecific || kRefusedAudio[kind].specific;
      anyHeader = anyHeader || kRefusedAudio[kind].header;
    }
    if (!refused(prepared)) return false;
    for (const std::size_t kind : kinds) {
      const RefusedAudio& row = kRefusedAudio[kind];
      if (reported.find(row.reason) == std::string::npos) continue;
      if (row.specific == anySpecific &&
          (anySpecific || row.header == anyHeader)) {
        return true;
      }
    }
    return false;
  });
}

// M-14 (1d6b0f5, B285): an inadmissible Matroska ran the whole-file Cluster
// scan before its Tracks were judged. Rule: a refusal decidable from the
// track headers is issued without reading any byte inside a Cluster, for any
// Cluster layout; and it is the verdict the authoritative pass reaches on the
// same file (forced by a second, identical audio track): same status, class
// and reason.
void headerRefusalReadsNoCluster() {
  forAll("M-14 a header refusal reads no Cluster and agrees with the full pass",
         0xB1400, 200, [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    spec.includeAudioTrack = true;
    spec.includeSubtitleTrack = random.chance(1, 2);
    const auto kind = static_cast<std::size_t>(random.range(0, 2));
    shapeRefusedAudio(spec, kind);
    describe << "; audio " << kRefusedAudio[kind].name;
    const PreparedFixture cheap = prepareFixture(spec);
    FixtureSpec twice = spec;
    FixtureSpec extra = spec;
    extra.audioTrackNumber = 4;
    extra.audioTrackUid = 0xAC00;
    twice.extraTrackEntries = audioTrackEntry(extra);
    const PreparedFixture full = prepareFixture(twice);
    std::uint64_t furthest = 0;
    for (const std::uint64_t offset : cheap.reader->readOffsets) {
      furthest = std::max(furthest, offset);
    }
    const std::uint64_t firstClusterData =
        cheap.fixture.clusterDataOffsets.front();
    const auto reason = [](const std::string& message) {
      return message.substr(0, message.find("; candidates"));
    };
    describe << "; furthest read " << furthest << ", first Cluster data at "
             << firstClusterData << "; cheap \"" << cheap.outcome.message
             << "\", full \"" << full.outcome.message << "\"";
    return refused(cheap) && refused(full) && furthest < firstClusterData &&
           cheap.outcome.status == full.outcome.status &&
           cheap.outcome.error == full.outcome.error &&
           reason(cheap.outcome.message) == reason(full.outcome.message);
  });
}

// M-15 (cc698f0, B149 display half): DisplayWidth/DisplayHeight were not
// applied. Rule: with pixel-unit display dimensions stated, the track's
// sample aspect ratio is exactly (DW * H) : (DH * W) in lowest terms and its
// display rectangle has exactly the aspect DW : DH.
void displayFieldsSetTheAspectExactly() {
  forAll("M-15 DisplayWidth/Height set the display aspect exactly", 0xB1500,
         300, [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    const auto dw = static_cast<std::uint64_t>(random.range(64, 3840));
    const auto dh = static_cast<std::uint64_t>(random.range(64, 2160));
    spec.videoDisplayWidth = dw;
    spec.videoDisplayHeight = dh;
    if (random.chance(1, 3)) spec.videoDisplayUnit = 0;
    describe << "display " << dw << "x" << dh;
    const PreparedFixture prepared = prepareFixture(spec);
    const auto* track = trackOf(prepared, 1);
    if (track == nullptr || !track->video) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    const std::uint64_t w = kSampleAvcWidth;
    const std::uint64_t h = kSampleAvcHeight;
    const std::uint64_t g = std::gcd(dw * h, dh * w);
    const auto size = wam::media::mediaVideoDisplaySize(*track->video);
    describe << "; SAR " << track->video->pixelAspectNumerator << ":"
             << track->video->pixelAspectDenominator;
    return track->video->pixelAspectNumerator == dw * h / g &&
           track->video->pixelAspectDenominator == dh * w / g &&
           !size.empty() &&
           static_cast<__int128>(size.width.numerator) *
                   static_cast<__int128>(size.height.denominator) *
                   static_cast<__int128>(dh) ==
               static_cast<__int128>(size.height.numerator) *
                   static_cast<__int128>(size.width.denominator) *
                   static_cast<__int128>(dw);
  });
}

// M-16 (e56a6f5 B361, 638f91b B365, 6097fda B194, cc698f0 B149 seek half):
// the Cue lookup became a binary search; a file needed a Cue at tick zero;
// a keyframe more than the 12 s preroll bound before a target refused the
// seek. Rule: for any ordered Cue index -- first keyframe at zero or later,
// keyframes any distance apart -- the file is admitted and every seek, in
// either mode, decodes from the last keyframe at or before the target
// (brute-force reference over the Cues), or from the first keyframe when the
// target precedes it.
void seekStartsAtTheLastKeyframeAtOrBefore() {
  forAll("M-16 a seek decodes from the last keyframe at or before it", 0xB1600,
         300, [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    spec.includeSubtitleTrack = false;
    const bool sparse = random.chance(1, 3);
    std::uint64_t at = random.chance(1, 2)
                           ? 0
                           : static_cast<std::uint64_t>(random.range(1, 200));
    spec.clusterTimestamps.clear();
    const int count = static_cast<int>(random.range(1, 12));
    for (int i = 0; i < count; ++i) {
      spec.clusterTimestamps.push_back(at);
      at += static_cast<std::uint64_t>(
          sparse ? random.range(201, 40'000) : random.range(201, 1'500));
    }
    spec.durationTicks = static_cast<double>(spec.clusterTimestamps.back() +
                                             random.range(201, 700));
    describe << "keyframes at";
    for (const std::uint64_t tick : spec.clusterTimestamps) describe << ' ' << tick;
    const PreparedFixture prepared = prepareFixture(spec);
    if (refused(prepared)) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    for (int i = 0; i < 8; ++i) {
      const std::int64_t target =
          random.chance(1, 3)
              ? static_cast<std::int64_t>(
                    spec.clusterTimestamps[static_cast<std::size_t>(
                        random.range(0, count - 1))])
              : random.range(0, static_cast<std::int64_t>(spec.durationTicks) - 1);
      std::size_t expected = 0;
      for (std::size_t k = 0; k < spec.clusterTimestamps.size(); ++k) {
        if (static_cast<std::int64_t>(spec.clusterTimestamps[k]) <= target) {
          expected = k;
        }
      }
      const MediaSeekMode mode = random.chance(1, 2) ? MediaSeekMode::Accurate
                                                     : MediaSeekMode::KeyFrame;
      const auto planned =
          prepared.asset().planGeneration(MediaTime{target, 1000}, mode);
      if (!planned.plan ||
          planned.plan->actualDecodeStart !=
              tickTime(static_cast<std::int64_t>(
                  spec.clusterTimestamps[expected])) ||
          planned.plan->videoClusterIndex != expected) {
        describe << "; target " << target << " ms: "
                 << (planned.plan ? "decodes from cluster " +
                                        std::to_string(planned.plan->videoClusterIndex)
                                  : "refused " + planned.message)
                 << ", want cluster " << expected;
        return false;
      }
    }
    return true;
  });
}

// M-17 (f3a756c, B250): a plain SDR VP9 WebM was refused on its matrix tag.
// Rule: any Colour element whose fields are each SDR BT.709-family or
// unspecified (primaries 1/2, transfer 1/2/6, matrix 1/2/5/6) is admitted on
// AVC or VP9, with the matrix it names.
void sdrColourIsAdmitted() {
  forAll("M-17 an SDR Colour element is admitted", 0xB1700, 200,
         [](Random& random, std::ostream& describe) {
    const bool vp9 = random.chance(1, 2);
    FixtureSpec spec = vp9 ? vp9FixtureSpec() : FixtureSpec{};
    spec.includeAudioTrack = false;
    if (vp9) spec.docType = "webm";
    const auto matrix = static_cast<std::uint64_t>(random.pick((const int[]){1, 2, 5, 6}));
    const auto transfer = static_cast<std::uint64_t>(random.pick((const int[]){1, 2, 6}));
    const auto primaries = static_cast<std::uint64_t>(random.pick((const int[]){1, 2}));
    spec.videoColour = std::array<std::uint64_t, 3>{matrix, transfer, primaries};
    describe << (vp9 ? "VP9" : "AVC") << " colour matrix " << matrix
             << " transfer " << transfer << " primaries " << primaries;
    const PreparedFixture prepared = prepareFixture(spec);
    const auto* track = trackOf(prepared, 1);
    if (track == nullptr || !track->video) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    return track->video->matrixCoefficients ==
           wam::media::mediaMatrixCoefficientsFromIso(matrix);
  });
}

// M-18 (6a6c893, B205): a Dolby Vision BlockAdditionMapping refused every
// profile-8 file. Rule: a single mapping is admitted iff it is a dvcC/dvvC
// record of exactly 24 bytes, version 1, profile 8, base layer present, no
// enhancement layer, compatibility id 1, 2 or 4, with no BlockAddIDValue;
// every other mapping is refused.
void dolbyVisionMappingAdmitsOnlyAStandaloneBaseLayer() {
  forAll("M-18 a DV mapping is admitted iff its base layer stands alone",
         0xB1800, 400, [](Random& random, std::ostream& describe) {
    constexpr std::uint64_t kDvvC{0x64767643};
    constexpr std::uint64_t kDvcC{0x64766343};
    FixtureSpec spec;
    spec.includeAudioTrack = false;
    FixtureSpec::BlockAdditionMapping mapping;
    const int typeChoice = static_cast<int>(random.range(0, 5));
    mapping.type = typeChoice < 3 ? kDvvC : typeChoice < 5 ? kDvcC
                                  : static_cast<std::uint64_t>(random.range(0, 4));
    const auto version = static_cast<std::uint8_t>(random.chance(7, 8) ? 1 : random.range(0, 3));
    const auto profile = static_cast<std::uint8_t>(random.chance(1, 2) ? 8 : random.range(0, 10));
    const auto level = static_cast<std::uint8_t>(random.range(1, 13));
    const bool rpu = random.chance(1, 2);
    const bool el = random.chance(1, 4);
    const bool bl = random.chance(5, 6);
    const auto compat = static_cast<std::uint8_t>(
        random.chance(1, 2) ? random.pick((const int[]){1, 2, 4}) : random.range(0, 7));
    std::size_t size = random.chance(9, 10) ? 24 : static_cast<std::size_t>(random.range(5, 30));
    Bytes record(size, std::byte{0});
    record[0] = std::byte{version};
    record[2] = static_cast<std::byte>((profile << 1U) | (level >> 5U));
    record[3] = static_cast<std::byte>(((level & 0x1FU) << 3U) | (rpu ? 4U : 0U) |
                                       (el ? 2U : 0U) | (bl ? 1U : 0U));
    record[4] = static_cast<std::byte>(compat << 4U);
    mapping.extraData = record;
    if (random.chance(1, 10)) mapping.value = static_cast<std::uint64_t>(random.range(1, 4));
    spec.videoBlockAdditionMapping = mapping;
    const bool want = (mapping.type == kDvvC || mapping.type == kDvcC) &&
                      !mapping.value && size == 24 && version == 1 &&
                      profile == 8 && bl && !el &&
                      (compat == 1 || compat == 2 || compat == 4);
    describe << "type " << mapping.type << ", " << size << " bytes, v" << int{version}
             << " profile " << int{profile} << " bl " << bl << " el " << el
             << " compat " << int{compat} << (mapping.value ? " with value" : "");
    const PreparedFixture prepared = prepareFixture(spec);
    describe << " -> " << (refused(prepared) ? prepared.outcome.message : "admitted");
    return refused(prepared) != want;
  });
}

// M-19 (c20d26d, B137; B138 in part): an AAC track whose first Block is not
// access unit zero planned its seeks from ordinal 0, which the file does not
// contain, so the scan for it walked toward the file's end (the 10 s startup
// stall). Ordinals now count from the first present access unit k. Rule: for
// any k and any target, the plan's decode start is no earlier than
// unit k and no later than the target (or unit k, for a target before it),
// and planning issues a bounded number of reads however many Clusters
// follow.
void aacSeeksPlanFromTheFirstPresentUnit() {
  forAll("M-19 AAC seeks plan from the first present access unit", 0xB1900,
         200, [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeSubtitleTrack = false;
    spec.audioFirstOrdinal = static_cast<std::uint64_t>(random.range(1, 40));
    spec.clusterTimestamps.clear();
    const int count = static_cast<int>(random.range(2, 80));
    for (int i = 0; i < count; ++i) spec.clusterTimestamps.push_back(500ULL * i);
    spec.durationTicks = 500.0 * count;
    describe << "first AU " << spec.audioFirstOrdinal << ", " << count
             << " Clusters";
    // A missing interior Block: plans that need it must fail fast rather
    // than walk on to the end of the file.
    if (random.chance(1, 2)) {
      constexpr std::uint64_t kSteps[] = {4, 4, 3, 1};  // audioLacingCycle
      std::uint64_t ordinal = spec.audioFirstOrdinal;
      const auto blocks = static_cast<std::size_t>(random.range(1, 60));
      for (std::size_t j = 0; j < blocks; ++j) ordinal += kSteps[j % 4];
      spec.audioOmitOrdinal = ordinal;
      describe << ", Block at AU " << ordinal << " missing";
    }
    const PreparedFixture prepared = prepareFixture(spec);
    if (refused(prepared)) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    // The first Block's own stamp: a residual against the 1024-frame grid is
    // kept, not snapped away.
    const MediaTime first = tickTime(prepared.fixture.audioBlocks.front().tick);
    for (int i = 0; i < 6; ++i) {
      // Half the targets of a file with a hole land just past it, where the
      // plan needs the missing Block.
      const std::int64_t hole =
          spec.audioOmitOrdinal
              ? static_cast<std::int64_t>(*spec.audioOmitOrdinal * 1024 / 48)
              : -1;  // ms
      const MediaTime target{
          hole >= 0 && random.chance(1, 2)
              ? std::min<std::int64_t>(hole + random.range(0, 150),
                                       500LL * count - 1)
              : random.range(0, 500LL * count - 1),
          1000};
      const std::size_t before = prepared.reader->reads;
      const auto planned =
          prepared.asset().planGeneration(target, MediaSeekMode::Accurate);
      const std::size_t reads = prepared.reader->reads - before;
      if (!planned.plan && hole >= 0 && target.value >= hole - 150 &&
          target.value <= hole + 250 && reads <= 400) {
        continue;  // failing fast on the hole is the rule
      }
      if (!planned.plan) {
        describe << "; target " << target.value << " ms refused: " << planned.message;
        return false;
      }
      const MediaTime start = planned.plan->audioWindow.decodeStart;
      const MediaTime ceiling =
          compareMediaTime(target, first) == wam::media::MediaTimeOrder::Less
              ? first : target;
      if (compareMediaTime(start, first) == wam::media::MediaTimeOrder::Less ||
          compareMediaTime(start, ceiling) == wam::media::MediaTimeOrder::Greater ||
          reads > 400) {
        describe << "; target " << target.value << " ms: ordinal "
                 << planned.plan->audioAccessUnitOrdinal << ", decode start "
                 << start.value << '/' << start.timescale << ", " << reads
                 << " reads";
        return false;
      }
    }
    return true;
  });
}


// The same document with its Segment's size rewritten as "unknown" (the
// eight-byte all-ones VINT), which is the one change that sends preparation
// down the whole-document parseDocument() path instead of the Segment
// directory. Cues name Clusters relative to the Segment, so nothing else in
// the file moves except the bytes after the size field.
Bytes withUnknownSegmentSize(const Bytes& bytes, std::size_t segmentAt) {
  const std::size_t sizeAt = segmentAt + 4;
  const auto first = std::to_integer<unsigned>(bytes[sizeAt]);
  const auto width = static_cast<std::size_t>(std::countl_zero(first) - 23);
  Bytes result(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(sizeAt));
  result.push_back(std::byte{0x01});
  result.insert(result.end(), 7, std::byte{0xFF});
  result.insert(result.end(), bytes.begin() + static_cast<std::ptrdiff_t>(sizeAt + width),
                bytes.end());
  return result;
}

// M-20 (a3ac390, B271): open parsed to EOF proving every Cue, including the
// thousands that name subtitle Blocks no cursor reads. The fast path now
// prepares a document straight from its Segment directory, only when the
// file is exactly [EBML header][one known-size Segment ending at EOF]. Rule:
// for any layout, (a) the fast verdict equals the whole-document verdict on
// the same document (same descriptor, Cluster directory and seek index);
// (b) any trailing byte is refused; (c) each unselected-track Cue costs a
// bounded number of reads however deep in its Cluster its Block sits.
void segmentDirectoryMatchesTheWholeDocumentParse() {
  forAll("M-20 the Segment-directory open equals the whole-document open",
         0xB2000, 150, [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.clusterTimestamps = randomClusters(random, describe);
    spec.durationTicks = static_cast<double>(spec.clusterTimestamps.back() +
                                             random.range(201, 700));
    spec.includeAudioTrack = random.chance(1, 2);
    spec.subtitleBlocksPerCluster = static_cast<std::size_t>(random.range(1, 8));
    spec.subtitleCues = true;
    describe << ", " << spec.subtitleBlocksPerCluster
             << " cued subtitle Blocks per Cluster"
             << (spec.includeAudioTrack ? ", with audio" : "");
    const PreparedFixture fast = prepareFixture(spec);
    FixtureSpec uncued = spec;
    uncued.subtitleCues = false;
    const PreparedFixture plain = prepareFixture(uncued);
    const PreparedFixture slow = prepareBytes(
        withUnknownSegmentSize(fast.fixture.bytes, headerBytes(spec)));
    if (refused(fast) || refused(slow) || refused(plain)) {
      describe << "; refused: fast \"" << fast.outcome.message << "\", slow \""
               << slow.outcome.message << "\"";
      return false;
    }
    const auto& a = fast.asset();
    const auto& b = slow.asset();
    bool same = *a.descriptor() == *b.descriptor() &&
                a.cues().size() == b.cues().size() &&
                std::equal(a.cues().begin(), a.cues().end(), b.cues().begin()) &&
                a.clusters().size() == b.clusters().size();
    for (std::size_t i = 0; same && i < a.clusters().size(); ++i) {
      same = a.clusters()[i].timestampTick == b.clusters()[i].timestampTick;
    }
    if (!same) {
      describe << "; the two opens disagree";
      return false;
    }
    const std::size_t cues = spec.subtitleBlocksPerCluster *
                             spec.clusterTimestamps.size();
    const std::size_t extra = fast.reader->reads - plain.reader->reads;
    describe << "; " << extra << " extra reads for " << cues
             << " subtitle Cues (" << fast.reader->reads << " fast, "
             << slow.reader->reads << " whole-document)";
    // Parsing one CuePoint is 32 reads here; proving it walks its Cluster.
    if (extra > 36 * cues) return false;
    Bytes trailing = fast.fixture.bytes;
    for (std::int64_t i = random.range(1, 3); i > 0; --i) {
      trailing.push_back(static_cast<std::byte>(random.range(0, 255)));
    }
    return refused(prepareBytes(std::move(trailing)));
  });
}


// M-21 (b912289, B273 and B272): open walked every Block of every Cluster to
// collect one Timestamp each -- 2,152,353 reads on a 2.2 GB file -- and
// charged each Block against the element budget, so a Matroska of more than
// about a million Blocks was refused for being long. Rule: an open's verdict
// and its read count do not depend on how many Blocks a Cluster holds: the
// same Cluster layout with any number of extra (unselected) Blocks per
// Cluster, past a million in all, prepares with reads bounded by the Cluster
// count alone. Since #54 preparation reads header fields through 16 KiB page
// windows, so a read is a page: extra Blocks move each Cluster's head, the
// in-Cluster offsets its Cue proof reads, and the tail after the last Cluster
// onto pages of their own. Measured: at most 2 pages per Cluster with up to
// 400 Blocks each and 4-6 with 166,667 to 1,000,002, flat in the Block
// count; the bound is 6 per Cluster plus 2. Walking the Blocks instead
// touches every page of the Clusters, over a hundred per Cluster in the
// million-Block cases. Clusters of unknown size, as a live recording has them,
// can only be walked; there the rule is the verdict alone.
void openCostDoesNotGrowWithBlocks() {
  forAll("M-21 open reads do not grow with the Blocks in a Cluster", 0xB2100,
         40, [](Random& random, std::ostream& describe) {
    FixtureSpec spec = videoOnly(random, describe);
    spec.includeSubtitleTrack = true;
    const PreparedFixture bare = prepareFixture(spec);
    // One case in ten carries more than a million Blocks in all.
    const bool huge = random.chance(1, 10);
    spec.subtitleBlocksPerCluster =
        huge ? 1'000'001 / spec.clusterTimestamps.size() + 1
             : static_cast<std::size_t>(random.range(1, 400));
    describe << "; " << spec.subtitleBlocksPerCluster
             << " extra Blocks per Cluster";
    const PreparedFixture full = prepareFixture(spec);
    describe << " -> " << full.outcome.message << ", " << full.reader->reads
             << " reads against " << bare.reader->reads;
    const std::size_t bound =
        bare.reader->reads + 6 * spec.clusterTimestamps.size() + 2;
    if (refused(bare) || refused(full) || full.reader->reads > bound) {
      return false;
    }
    if (!huge) return true;
    Bytes live = full.fixture.bytes;
    for (const std::uint64_t cluster : full.fixture.clusterEncodedOffsets) {
      std::byte* size = live.data() + cluster + 4;
      const int width = std::countl_zero(std::to_integer<std::uint8_t>(*size)) + 1;
      *size = static_cast<std::byte>((1U << (9 - width)) - 1U);
      std::fill_n(size + 1, width - 1, std::byte{0xFF});
    }
    const PreparedFixture walked = prepareBytes(std::move(live));
    describe << "; with Clusters of unknown size -> " << walked.outcome.message;
    return !refused(walked);
  });
}


// M-22 (a6f9bbf, B192 -- a test-instrument defect): the EBML fixture writer
// did not widen a size VINT at the boundary of each width, so a size of
// 2^(7w) - 1 came out as the reserved all-ones "unknown size". Rule: for every
// size, the writer's encoding is the shortest width that holds it as a known
// size, and the parser's own VINT decoder reads back exactly that size.
void fixtureSizesRoundTripAtTheirShortestWidth() {
  forAll("M-22 fixture size VINTs are shortest and round-trip", 0xB2200, 3000,
         [](Random& random, std::ostream& describe) {
    const auto width = static_cast<unsigned>(random.range(1, 8));
    const std::uint64_t top = (std::uint64_t{1} << (7U * width)) - 2U;
    // Bias towards each width's edges, where the defect lived.
    std::uint64_t value =
        random.chance(1, 2) ? top - static_cast<std::uint64_t>(random.range(0, 2))
                            : static_cast<std::uint64_t>(random.next() % (top + 1));
    if (random.chance(1, 4) && width < 8) value = top + 1;  // first of next width
    describe << "size " << value;
    Bytes bytes;
    appendSize(bytes, value);
    unsigned shortest = 1;
    while (value > (std::uint64_t{1} << (7U * shortest)) - 2U) ++shortest;
    const VintOutcome decoded = decodeVint(bytes, VintKind::ElementSize);
    describe << " -> " << bytes.size() << " bytes, decoded "
             << decoded.vint.value << (decoded.vint.unknown ? " (unknown)" : "");
    return bytes.size() == shortest && decoded.status == VintStatus::Ready &&
           decoded.vint.width == shortest && !decoded.vint.unknown &&
           decoded.vint.value == value;
  });
}

// M-23 (638f91b, B363): Duration was converted to seconds in floating point
// and rounded again into the timeline, so a real 72.021 s file's Duration had
// no exact rational and the container was refused. Rule: a whole-tick
// Duration becomes exactly that many TimestampScale units, in lowest terms.
// The property covers every tick count whose nanosecond count fits int64
// (up to 2^43 one-millisecond ticks, 278 years); past that (NEW-6) the
// Duration must still be exact or refused, never the double's binary value.
bool wholeTickDurationIsExact(Random& random, std::ostream& describe,
                              bool pastNanoseconds) {
  FixtureSpec spec;
  spec.includeAudioTrack = false;
  // Ticks a binary64 holds exactly; 9,223,372,036,854 ticks is INT64_MAX ns.
  constexpr std::int64_t kNanosecondTicks{9'223'372'036'854};
  const auto bits = static_cast<unsigned>(
      pastNanoseconds ? random.range(44, 50) : random.range(11, 43));
  const std::int64_t ticks =
      pastNanoseconds
          ? kNanosecondTicks + 1 +
                static_cast<std::int64_t>(random.next() >> (64U - bits))
          : std::max<std::int64_t>(
                1500, static_cast<std::int64_t>(random.next() >> (64U - bits)));
  spec.durationTicks = static_cast<double>(ticks);
  describe << ticks << " ticks of 1 ms";
  const PreparedFixture prepared = prepareFixture(spec);
  if (refused(prepared)) {
    describe << "; refused: " << prepared.outcome.message;
    return pastNanoseconds;  // failing closed is allowed out there
  }
  const MediaTime duration = prepared.asset().descriptor()->duration;
  describe << " -> " << duration.value << '/' << duration.timescale;
  return duration == reducedTime(static_cast<std::uint64_t>(ticks), 1000);
}

void wholeTickDurationsAreExact() {
  forAll("M-23 a whole-tick Duration is exact", 0xB2300, 200,
         [](Random& random, std::ostream& describe) {
           return wholeTickDurationIsExact(random, describe, false);
         });
  forAll("M-23 a whole-tick Duration past 2^63 ns is exact or refused",
         0xB2380, 100, [](Random& random, std::ostream& describe) {
           return wholeTickDurationIsExact(random, describe, true);
         });
}


// Nearest one-millisecond tick of a 48 kHz frame index, as a muxer stamps it.
std::int64_t msTick(std::int64_t frame) {
  return *nearestMatroskaTick({MediaTime{0, 1}, static_cast<std::uint64_t>(frame),
                               kAudioSampleRate, 1U},
                              kTimestampScaleNanoseconds);
}

std::uint64_t framesToNanoseconds(std::int64_t frames) {
  return static_cast<std::uint64_t>((frames * 1'000'000'000LL + 24'000) / 48'000);
}

MediaSourceOpenOptions audioOnly() {
  MediaSourceOpenOptions options;
  options.selection.requireVideo = false;
  return options;
}

// Reads every sample an origin generation's audio cursor emits.
std::vector<MatroskaCompressedSample> audioFromOrigin(
    const PreparedFixture& prepared) {
  std::vector<MatroskaCompressedSample> samples;
  const auto plan = prepared.asset().planGeneration(MediaTime{0, 1},
                                                    MediaSeekMode::Accurate);
  auto cursor = plan.plan ? prepared.asset().makeAudioCursor(*plan.plan) : nullptr;
  while (cursor != nullptr && samples.size() < 4096) {
    const MatroskaCursorReadResult result = cursor->readNext();
    const MatroskaCompressedSample* sample = sampleOf(result);
    if (sample == nullptr) break;
    samples.push_back(*sample);
  }
  return samples;
}

// Sound that begins after the picture was refused unless its first Block fell
// on the grid that begins at zero, and a seek to the first packets of any AAC
// or Vorbis track stated a window that the dispatcher refuses, which sent the
// film to mpv. Rule: for any first stamp, CodecDelay and target, packets follow
// each other from that stamp less the delay, what comes before the stamp is
// declared silence, and a window is the track's origin exactly if it does not
// begin after its sound does.
void soundBeginsWhereItsFirstBlockSays() {
  forAll("sound begins where its first Block says", 0xB3000, 300,
         [](Random& random, std::ostream& describe) {
    const bool opus = random.chance(1, 2);
    const std::int64_t frames = opus ? 960 : 1024;
    constexpr std::int64_t kDelays[] = {0, 1024, 2112};
    // FFmpeg states its encoder's 312 frames, and Chrome none.
    const std::int64_t delay = opus ? (random.chance(1, 2) ? 312 : 0) : kDelays[random.range(0, 2)];
    const std::int64_t tick = random.chance(1, 3) ? random.range(0, 3) : random.range(0, 900);
    const int packets = static_cast<int>(random.range(4, 60));
    // A muxer's rounding of an Opus track's start is not a late start.
    const std::int64_t heard = opus && tick <= 2 ? 0 : tick * 48;
    describe << (opus ? "Opus" : "AAC") << " from tick " << tick << ", delay " << delay << ", "
             << packets << " packets";
    FixtureSpec spec;
    spec.includeSubtitleTrack = false;
    spec.durationTicks = 3000;
    if (opus) {
      spec.audioCodecId = "A_OPUS";
      spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
      spec.audioCodecPrivate[10] = static_cast<std::byte>(delay & 0xFF);
      spec.audioCodecPrivate[11] = static_cast<std::byte>(delay >> 8);
    }
    if (delay != 0) spec.audioCodecDelayNanoseconds = (delay * 1'000'000'000 + 24'000) / 48'000;
    for (int k = 0; k < packets; ++k) {
      spec.audioBlocks.emplace_back(tick + (k * frames + 24) / 48,
                                    fromOctets(std::array<std::uint8_t, 4>{0xFC, 0xFF, 0xFE, 0x00}));
    }
    const PreparedFixture prepared = prepareFixture(spec);
    if (refused(prepared)) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    const std::int64_t first = heard - delay, end = first + packets * frames;
    // Apple's Opus decoder keeps its first 120 frames to itself.
    const std::int64_t sounds = std::max(heard, opus ? first + 120 : first);
    const auto at = [](MediaTime time, std::int64_t frame) {
      return compareMediaTime(time, MediaTime{frame, 48'000}) == wam::media::MediaTimeOrder::Equal;
    };
    const auto samples = audioFromOrigin(prepared);
    bool follow = samples.size() == static_cast<std::size_t>(packets) &&
                  at(prepared.asset().descriptor()->tracks.back().duration, end);
    for (std::size_t k = 0; follow && k < samples.size(); ++k) {
      follow = at(samples[k].presentationTime, first + static_cast<std::int64_t>(k) * frames);
    }
    if (!follow) {
      describe << "; the packets do not follow";
      return false;
    }
    for (int i = 0; i < 8; ++i) {
      // Mostly near the start, in milliseconds.
      const std::int64_t last = (end - 1) / 48;
      const MediaTime target{random.range(0, random.chance(2, 3) ? std::min<std::int64_t>(last, tick + 120) : last), 1000};
      const auto planned = prepared.asset().planGeneration(target, MediaSeekMode::Accurate);
      if (!planned.plan) {
        describe << "; " << target.value << " ms refused: " << planned.message;
        return false;
      }
      const auto& window = planned.plan->audioWindow;
      const auto decode = wam::media::exactAudioFrameIndex(window.decodeStart, 48'000);
      const std::int64_t wanted = std::max(target.value * 48, sounds);
      const bool primed = decode && wanted - *decode >= wam::media::audioPrimingFrames(
          opus ? MediaCodec::Opus : MediaCodec::Aac, frames);
      if (!decode || (*decode - first) % frames != 0 || !at(window.mediaStart, sounds) ||
          !at(window.presentationStart, wanted) ||
          window.startsAtStreamOrigin != (*decode <= sounds) ||
          window.startsAtStreamOrigin != (*decode == first) ||
          !(primed || window.startsAtStreamOrigin)) {
        describe << "; " << target.value << " ms: decodes from " << decode.value_or(-1)
                 << ", heard from " << window.presentationStart.value << '/'
                 << window.presentationStart.timescale << ", sound from "
                 << window.mediaStart.value << '/' << window.mediaStart.timescale
                 << (window.startsAtStreamOrigin ? ", origin" : ", not origin");
        return false;
      }
    }
    return true;
  });
}

// A film that is cut without encoding keeps pictures from before its time zero:
// the first B pictures of an open GOP, or all from a key picture on that a later
// one needs. It was refused at the first of them. Rule: they are read, at their
// times; playback from any time up to the next key picture begins with the last
// key picture before zero, unless one lies at zero.
void picturesBeforeZeroAreRead() {
  const auto times = [](const PreparedFixture& prepared, MediaTime target) {
    std::vector<double> seconds;
    const auto plan = prepared.asset().planGeneration(target, MediaSeekMode::Accurate);
    EXPECT(plan.plan && plan.plan->actualDecodeStart.value >= 0);
    const auto cursor = plan.plan ? prepared.asset().makeVideoCursor(*plan.plan) : nullptr;
    while (cursor != nullptr && seconds.size() < 4) {
      const MatroskaCursorReadResult read = cursor->readNext();
      const MatroskaCompressedSample* sample = sampleOf(read);
      if (sample == nullptr) break;
      EXPECT(!seconds.empty() || sample->keyFrame);
      seconds.push_back(wam::media::mediaTimeSeconds(sample->presentationTime).value_or(99));
    }
    return seconds;
  };
  const auto begins = [&](const PreparedFixture& prepared, MediaTime target, std::vector<double> want) {
    const auto got = times(prepared, target);
    if (got.size() < want.size() || !std::equal(want.begin(), want.end(), got.begin())) {
      std::cerr << "  got";
      for (const double time : got) std::cerr << ' ' << time;
      std::cerr << '\n';
      return false;
    }
    return true;
  };
  for (const CueVariant cues : {CueVariant::Canonical, CueVariant::Absent}) {
    FixtureSpec leading;
    leading.cues = cues;
    leading.earlyPictures = {{-67, false}, {-33, false}};
    const PreparedFixture openGop = prepareFixture(leading);
    EXPECT(!refused(openGop));
    if (!refused(openGop)) EXPECT(begins(openGop, {0, 1}, {0.0, -0.067, -0.033}));

    FixtureSpec kept;
    kept.cues = cues;
    kept.clusterTimestamps = {400, 900};
    kept.earlyPictures = {{-1000, true}, {-900, false}, {-300, true}, {-200, false}, {100, false}};
    const PreparedFixture whole = prepareFixture(kept);
    EXPECT(!refused(whole));
    if (refused(whole)) continue;
    EXPECT(begins(whole, {0, 1}, {-0.3, -0.2, 0.1}));
    EXPECT(begins(whole, {300, 1000}, {-0.3, -0.2, 0.1}));
    EXPECT(begins(whole, {400, 1000}, {0.4}));
  }
}

// A file whose end is missing, because its recorder crashed, is still at it, or
// the download stopped, was refused for its last element. Rule: cut anywhere
// behind its first key picture it opens, gives exactly the samples whose Blocks
// are whole, lasts until the last of them ends, and any seek in it lands. Zeros
// behind the cut, as a power cut leaves them, may cost one sample more. What was
// stated about the whole file, its sizes, its length and its index, is not
// believed. A whole file is left alone.
void aCutFileIsTheSameUpToItsLastWholeBlock() {
  forAll("a cut file is the same file up to its last whole Block", 0xB3200, 400,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeAudioTrack = random.chance(3, 4);
    spec.includeSubtitleTrack = random.chance(1, 2);
    spec.subtitleBlocksPerCluster = static_cast<std::size_t>(random.range(0, 2));
    spec.voidPaddingBytes = random.chance(1, 3) ? static_cast<std::size_t>(random.range(2, 40)) : 0;
    spec.clusterTimestamps.clear();
    for (std::int64_t count = random.range(1, 8), at = 0; count > 0; --count, at += 500)
      spec.clusterTimestamps.push_back(static_cast<std::uint64_t>(at));
    spec.durationTicks = static_cast<double>(spec.clusterTimestamps.back() + 500);
    const PreparedFixture whole = prepareFixture(spec);
    if (refused(whole)) return true;
    Bytes bytes = whole.fixture.bytes;
    const bool live = random.chance(1, 2);
    if (live) {
      // In place, so that every Block stays where it is in the whole file.
      const std::size_t at = headerBytes(spec) + 4;
      const auto width = static_cast<std::size_t>(std::countl_zero(std::to_integer<unsigned>(bytes[at])) - 23);
      bytes[at] = static_cast<std::byte>(0xFFU >> (width - 1U));
      std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(at + 1), width - 1, std::byte{0xFF});
    }
    const auto size = bytes.size();
    const auto cut = static_cast<std::size_t>(random.range(
        static_cast<std::int64_t>(whole.fixture.clusterEncodedOffsets.front()), static_cast<std::int64_t>(size) - 1));
    bytes.resize(cut);
    // A file as long as it says it is does not count as cut.
    const std::int64_t room = live ? 3000 : static_cast<std::int64_t>(size - cut) - 1;
    const bool zeros = room >= 12 && random.chance(1, 4);
    if (zeros) bytes.resize(cut + static_cast<std::size_t>(random.range(12, room)));
    describe << size << " bytes cut at " << cut << (live ? ", no Segment size" : "") << (zeros ? ", then zeros" : "");

    // Both tracks' samples, by where their last byte is.
    const auto samplesOf = [](const PreparedFixture& prepared, bool audio) {
      std::vector<MatroskaCompressedSample> samples;
      const auto plan = prepared.asset().planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
      if (!plan.plan) return samples;
      const auto cursor = audio ? prepared.asset().makeAudioCursor(*plan.plan)
                                : prepared.asset().makeVideoCursor(*plan.plan);
      while (cursor != nullptr) {
        const MatroskaCursorReadResult read = cursor->readNext();
        const MatroskaCompressedSample* sample = sampleOf(read);
        if (sample == nullptr) break;
        samples.push_back(*sample);
      }
      return samples;
    };
    const auto ends = [](const MatroskaCompressedSample& sample) {
      const ByteRange last = sample.frames[sample.frameCount - 1U].bytes;
      return last.offset + last.size;
    };
    PreparedFixture part;
    part.reader = std::make_shared<ProbeReader>(bytes);
    const auto found = wholePart(part.reader, {});
    if (!found.unfinished) {
      // Only if nothing of a Cluster is left.
      describe << "; not taken for cut";
      return samplesOf(whole, false).empty() || ends(samplesOf(whole, false).front()) > cut;
    }
    part.outcome = prepareMatroska(found.reader, kFixturePath, {});
    std::size_t lost = 0;
    MediaTime last{0, 1};
    for (const bool audio : {false, true}) {
      if (audio && !spec.includeAudioTrack) continue;
      const auto all = samplesOf(whole, audio);
      std::size_t want = 0;
      while (want < all.size() && ends(all[want]) <= cut) ++want;
      if (refused(part)) {
        // Without a picture, or a sound where there is a track of it.
        if (want <= (zeros ? 1U : 0U)) return true;
        continue;
      }
      const auto got = samplesOf(part, audio);
      // The Block may be whole and the group around it not.
      if (got.size() > want || got.size() + 1 + (zeros ? 1 : 0) < want) {
        describe << "; " << got.size() << (audio ? " sounds" : " pictures") << ", want " << want;
        return false;
      }
      lost += want - got.size();
      for (std::size_t i = 0; i < got.size(); ++i) {
        if (!(got[i].presentationTime == all[i].presentationTime) ||
            got[i].frames[0].bytes.offset != all[i].frames[0].bytes.offset ||
            got[i].frameCount != all[i].frameCount) {
          describe << "; sample " << i << " differs";
          return false;
        }
        const auto end = got[i].duration.valid()
            ? wam::media::addMediaTime(got[i].presentationTime, got[i].duration)
            : std::optional(got[i].presentationTime);
        if (end && compareMediaTime(*end, last) == wam::media::MediaTimeOrder::Greater) last = *end;
      }
    }
    if (refused(part)) {
      describe << "; refused: " << part.outcome.message;
      return false;
    }
    if (lost > (zeros ? 2U : 1U)) {
      describe << "; " << lost << " whole samples lost";
      return false;
    }
    const MediaTime duration = part.asset().descriptor()->duration;
    if (compareMediaTime(duration, last) != wam::media::MediaTimeOrder::Equal) {
      describe << "; lasts " << duration.value << '/' << duration.timescale << ", its samples "
               << last.value << '/' << last.timescale;
      return false;
    }
    // As far as the app goes: not past the end of a sound that is shorter.
    const MediaTime ceiling = wam::media::presentableSeekCeiling(*part.asset().descriptor());
    const auto milliseconds = static_cast<std::int64_t>(mediaTimeSeconds(ceiling).value_or(0) * 1000);
    for (int i = 0; i < 4 && milliseconds > 1; ++i) {
      const MediaTime target{random.range(0, milliseconds - 1), 1000};
      if (const auto planned = part.asset().planGeneration(target, MediaSeekMode::Accurate); !planned.plan) {
        describe << "; a seek to " << target.value << " ms is refused: " << planned.message;
        return false;
      }
    }
    return true;
  });

  // Indexes in front name Clusters that are not there any more. Their sizes may
  // be as wide as they get.
  for (const std::size_t width : {1U, 4U, 8U}) {
    const PreparedFixture finished = prepareFixture({});
    const auto front = static_cast<std::ptrdiff_t>(finished.fixture.clusterEncodedOffsets.front());
    const auto sized = [&](std::uint64_t id, std::size_t idWidth, const Bytes& payload) {
      Bytes element;
      for (std::size_t i = idWidth; i-- > 0;) element.push_back(static_cast<std::byte>(id >> (8 * i)));
      for (std::size_t i = width; i-- > 0;)
        element.push_back(static_cast<std::byte>((payload.size() >> (8 * i)) | (i + 1 == width ? 0x80U >> i : 0U)));
      element.insert(element.end(), payload.begin(), payload.end());
      return element;
    };
    // CuePoint: CueTime 0; CueTrackPositions: CueTrack 1, CueClusterPosition far away.
    const Bytes cue{std::byte{0xBB}, std::byte{0x8D}, std::byte{0xB3}, std::byte{0x81}, std::byte{0x00},
                    std::byte{0xB7}, std::byte{0x88}, std::byte{0xF7}, std::byte{0x81}, std::byte{0x01},
                    std::byte{0xF1}, std::byte{0x83}, std::byte{0x0F}, std::byte{0x42}, std::byte{0x40}};
    const Bytes index = sized(0x1C53BB6B, 4, cue);
    Bytes bytes = finished.fixture.bytes;
    bytes.insert(bytes.begin() + front, index.begin(), index.end());
    bytes.resize(static_cast<std::size_t>(front) + index.size() +
                 (finished.fixture.bytes.size() - static_cast<std::size_t>(front)) / 2);
    const auto part = wholePart(std::make_shared<ProbeReader>(bytes), {});
    const auto opened = prepareMatroska(part.reader, kFixturePath, {});
    EXPECT(part.unfinished && opened.status == MediaSourceOpenStatus::Ready);
    if (opened.status != MediaSourceOpenStatus::Ready) std::cerr << "  size width " << width << ": " << opened.message << '\n';
  }

  // Who wants the head of a file that is cut, or has no sizes, does not pay for
  // its Blocks.
  FixtureSpec many;
  many.subtitleBlocksPerCluster = 300;
  many.includeSubtitleTrack = true;
  Bytes live = withUnknownSegmentSize(prepareFixture(many).fixture.bytes, headerBytes(many));
  live.resize(live.size() * 2 / 3);
  const auto headOf = std::make_shared<ProbeReader>(live);
  const auto headPart = wholePart(headOf, {}, Extent::Head);
  EXPECT(headPart.unfinished && headOf->reads <= 12);
  EXPECT(inspectMatroskaSubtitleTracks(*headPart.reader, {}).tracks.size() == 1);

  // Finished files cost three reads and come back as they are.
  const PreparedFixture whole = prepareFixture({});
  const auto reader = std::make_shared<ProbeReader>(whole.fixture.bytes);
  const auto same = wholePart(reader, {});
  EXPECT(!same.unfinished && same.reader == reader && reader->reads <= 3);
  const auto noise = std::make_shared<ProbeReader>(Bytes(5000, std::byte{0x42}));
  EXPECT(wholePart(noise, {}).reader == noise);
  // A read that fails is not an end.
  FixtureSpec large;
  large.largeVideoFrameBytes = 50'000;
  const Bytes unsized = withUnknownSegmentSize(prepareFixture(large).fixture.bytes, headerBytes(large));
  const auto failing = std::make_shared<ProbeReader>(unsized);
  failing->failAtRead = 2;
  EXPECT(!wholePart(failing, {}).unfinished && failing->reads >= 2);
  EXPECT(wholePart(std::make_shared<ProbeReader>(unsized), {}).unfinished);
}

// A recorder adds to the file while it plays. Rule: a file that was unfinished
// when it was opened plays on, to the end that it had then, however much is
// added and even if the recorder comes back to write its header; a finished one
// that changes is refused as before.
void aGrowingFilePlaysToTheEndItHad() {
  const PreparedFixture whole = prepareFixture({});
  const Bytes live = withUnknownSegmentSize(whole.fixture.bytes, headerBytes({}));
  const auto path = std::filesystem::temp_directory_path() /
                    ("wam-growing-" + std::to_string(static_cast<unsigned long>(::getpid())) + ".mkv");
  const auto write = [&](std::span<const std::byte> bytes, std::ios::openmode mode) {
    std::ofstream(path, std::ios::binary | mode).write(reinterpret_cast<const char*>(bytes.data()),
                                                       static_cast<std::streamsize>(bytes.size()));
  };
  const std::size_t cut = live.size() * 2 / 3;
  for (const bool unfinished : {true, false}) {
    const Bytes& bytes = unfinished ? live : whole.fixture.bytes;
    write(std::span(bytes).first(unfinished ? cut : bytes.size()), std::ios::trunc);
    const auto opened = prepareMatroskaLocalFile(path, {});
    EXPECT(opened.status == MediaSourceOpenStatus::Ready);
    if (!opened.asset) continue;
    const auto read = [&] {
      std::pair<std::size_t, bool> result{0, true};
      const auto plan = opened.asset->planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
      const auto cursor = plan.plan ? opened.asset->makeVideoCursor(*plan.plan) : nullptr;
      result.second = cursor != nullptr;
      while (cursor != nullptr) {
        const MatroskaCursorReadResult next = cursor->readNext();
        const MatroskaCompressedSample* sample = sampleOf(next);
        if (sample == nullptr) break;
        Bytes frame(sample->aggregateBytes);
        result.second = result.second && opened.asset->copyRanges(
            std::span(sample->frames).first(sample->frameCount), frame);
        ++result.first;
      }
      return result;
    };
    const auto before = read();
    EXPECT(before.second && before.first > 0);
    write(unfinished ? std::span(live).subspan(cut) : std::span(live).first(10), std::ios::app);
    if (unfinished) write(std::span(live).first(headerBytes({}) + 40), std::ios::in);  // over the old one
    const auto after = read();
    EXPECT(after.second == unfinished && (!unfinished || after.first == before.first));
  }
  std::filesystem::remove(path);
}

// A recording that is written as it is made, such as a browser's, states no
// length and was refused. Rule: whatever its tracks and the spacing of its
// pictures, it lasts exactly until the last sample that its cursors give ends,
// and it plays and seeks as the same file with a length does.
void aFileWithoutALengthLastsUntilItsLastBlock() {
  forAll("a file without a length lasts until its last Block", 0xB3100, 200,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeSubtitleTrack = random.chance(1, 2);
    spec.includeAudioTrack = random.chance(3, 4);
    spec.videoDefaultDuration = random.chance(1, 2);
    spec.videoVariableFrameRate = !spec.videoDefaultDuration;
    spec.clusterTimestamps.clear();
    std::uint64_t at = 0;
    for (auto count = random.range(1, 12); count > 0; --count) {
      spec.clusterTimestamps.push_back(at);
      at += static_cast<std::uint64_t>(random.range(500, 900));
    }
    spec.durationTicks = static_cast<double>(at + 5000);
    const PreparedFixture stated = prepareFixture(spec);
    spec.includeDuration = false;
    const PreparedFixture none = prepareFixture(spec);
    describe << spec.clusterTimestamps.size() << " Clusters, " << (spec.includeAudioTrack ? "with" : "no")
             << " sound" << (spec.videoDefaultDuration ? "" : ", uneven pictures");
    if (refused(stated)) return true;  // not for its length
    if (refused(none)) {
      describe << "; refused: " << none.outcome.message;
      return false;
    }
    const auto origin = none.asset().planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate);
    if (!origin.plan) return false;
    MediaTime end{0, 1};
    const auto follow = [&](auto cursor) {
      while (cursor != nullptr) {
        const MatroskaCursorReadResult read = cursor->readNext();
        const MatroskaCompressedSample* sample = sampleOf(read);
        if (sample == nullptr) return;
        const auto ends = sample->duration.valid()
            ? wam::media::addMediaTime(sample->presentationTime, sample->duration)
            : std::optional(sample->presentationTime);
        if (ends && compareMediaTime(*ends, end) == wam::media::MediaTimeOrder::Greater) end = *ends;
      }
    };
    follow(none.asset().makeVideoCursor(*origin.plan));
    if (spec.includeAudioTrack) follow(none.asset().makeAudioCursor(*origin.plan));
    const MediaTime duration = none.asset().descriptor()->duration;
    if (compareMediaTime(duration, end) != wam::media::MediaTimeOrder::Equal) {
      describe << "; lasts " << duration.value << '/' << duration.timescale << ", its samples "
               << end.value << '/' << end.timescale;
      return false;
    }
    for (int i = 0; i < 6; ++i) {
      const MediaTime target{random.range(0, 
          std::min(static_cast<std::int64_t>(mediaTimeSeconds(end).value_or(0) * 1000),
                   static_cast<std::int64_t>(spec.durationTicks)) - 1), 1000};
      const auto a = stated.asset().planGeneration(target, MediaSeekMode::Accurate);
      const auto b = none.asset().planGeneration(target, MediaSeekMode::Accurate);
      if (a.plan.has_value() != b.plan.has_value() ||
          (a.plan && !(a.plan->audioWindow == b.plan->audioWindow &&
                       a.plan->actualDecodeStart == b.plan->actualDecodeStart))) {
        describe << "; a seek to " << target.value << " ms differs: " << b.message;
        return false;
      }
    }
    return true;
  });
}

// After a sound that ends first, silence goes on to the end of the picture. A
// file with a longer track that does not play ended in silence on a still
// picture. An end that is stated too early would cut off the last pictures.
void thePictureAfterAShortSoundEndsWithItsLastOne() {
  struct Picture { std::int64_t tick; bool key; };
  // Pictures of 40 ms in a file of 30 seconds, with sound for 21 ms. Each
  // Cluster begins with its first picture.
  const auto pictureEnd = [](const std::vector<std::vector<Picture>>& clusters,
                             std::size_t soundIn = 0) -> std::int64_t {
    FixtureSpec spec;
    Bytes info = uintElement(kTimestampScaleId, kTimestampScaleNanoseconds);
    append(info, doubleElement(kDurationId, 30'000.0));
    Bytes segment = element(kInfoId, info);
    append(segment, element(kTracksId, [&] {
      Bytes tracks = videoTrackEntry(spec);
      append(tracks, audioTrackEntry(spec));
      return tracks;
    }()));
    std::uint8_t fill = 1;
    std::int64_t begins = 0;
    const std::array<std::size_t, 1> size{6};
    for (const auto& pictures : clusters) {
      if (!pictures.empty()) begins = pictures.front().tick;
      Bytes cluster = uintElement(kClusterTimestampId, static_cast<std::uint64_t>(begins));
      const auto block = [&](std::uint64_t track, std::int64_t tick, bool key) {
        append(cluster, buildSimpleBlock(track, tick, static_cast<std::int16_t>(tick - begins), key,
                                         false, false, Lacing::None, size, fill).bytes);
      };
      if (&pictures == &clusters[soundIn]) block(spec.audioTrackNumber, begins, true);
      for (const Picture& picture : pictures) block(spec.videoTrackNumber, picture.tick, picture.key);
      append(segment, element(kClusterId, cluster));
    }
    Bytes file = ebmlHeader();
    append(file, element(kSegmentId, segment));
    const PreparedFixture prepared = prepareBytes(std::move(file));
    if (refused(prepared)) {
      std::cerr << "  refused: " << prepared.outcome.message << '\n';
      return -1;
    }
    const auto& descriptor = *prepared.asset().descriptor();
    const MediaTime end = wam::media::findMediaTrack(descriptor, *descriptor.selectedVideo)->duration;
    return end.value * 1000 / end.timescale;
  };
  std::vector<std::vector<Picture>> clusters{{{0, true}, {120, false}}, {{40, false}, {80, false}}};
  expect(pictureEnd(clusters) == 160, "the last picture shown may be in an earlier Cluster than the last one");
  clusters.resize(7);
  expect(pictureEnd(clusters) == 160, "a track that goes on alone does not make the picture longer");
  expect(pictureEnd({{{0, true}, {40, false}}, {{80, true}, {160, false}, {120, false}}}) == 200,
         "the picture ends after its last key frame");
  clusters.resize(200);
  expect(pictureEnd(clusters, 199) == 30'000, "a picture that ended long ago is not looked for through the whole file");
}

// M-24 (2c2854c, B017): an AC-3/E-AC-3 track that states no CodecDelay
// (mkvmerge) was refused because CodecDelay had to equal the decoder's
// 256-frame delay. Rule: any CodecDelay of d <= 256 frames, or none, is
// admitted, and an origin generation publishes from exactly (256 - d) frames
// after media zero -- the frames no decode returns are declared silence --
// while a CodecDelay above 256 frames is refused.
void ac3CodecDelayUpToTheDecoderDelayIsAdmitted() {
  forAll("M-24 AC-3 CodecDelay up to the decoder delay is admitted", 0xB2400,
         200, [](Random& random, std::ostream& describe) {
    constexpr std::array<std::uint8_t, 8> kAc3Header{0x0B, 0x77, 0xF0, 0x08,
                                                     0x14, 0x40, 0x43, 0xE1};
    FixtureSpec spec;
    spec.includeSubtitleTrack = false;
    spec.audioCodecId = "A_AC3";
    spec.audioCodecPrivate.clear();
    Bytes frame(768, std::byte{0});
    std::copy(kAc3Header.begin(), kAc3Header.end(),
              reinterpret_cast<std::uint8_t*>(frame.data()));
    for (std::int64_t k = 0; k * 32 < 1500; ++k) {
      spec.audioBlocks.emplace_back(k * 32, frame);  // 1536 frames = 32 ms
    }
    const bool stated = random.chance(3, 4);
    const std::int64_t delay =
        !stated ? 0 : random.chance(1, 4) ? 256 : random.range(0, 600);
    if (stated) spec.audioCodecDelayNanoseconds = framesToNanoseconds(delay);
    describe << (stated ? "CodecDelay " + std::to_string(delay) + " frames"
                        : std::string("no CodecDelay"));
    const PreparedFixture prepared = prepareFixture(spec);
    if (delay > 256) return refused(prepared);
    if (refused(prepared)) {
      describe << "; refused " << mediaRefusalClassName(prepared.outcome.error)
               << ": " << prepared.outcome.message;
      return false;
    }
    const auto plan = prepared.asset().planGeneration(MediaTime{0, 1},
                                                      MediaSeekMode::Accurate);
    if (!plan.plan) return false;
    const MediaTime start = plan.plan->audioWindow.presentationStart;
    describe << "; publishes from " << start.value << '/' << start.timescale;
    return compareMediaTime(start, MediaTime{256 - delay, 48'000}) ==
           wam::media::MediaTimeOrder::Equal;
  });
}

// M-25 (6100f18, B321): the presentation-origin match rejected every real Opus
// file with a several-tick residual, because Block timestamps are codec time
// and CodecDelay is separate. Rule: for any pre-skip p, with CodecDelay = p
// and Blocks stamped on the codec grid, the track is admitted and packet k is
// presented at exactly (960 k - p) / 48000 s, each lasting 960 frames.
void opusPresentationIsCodecTimeMinusCodecDelay() {
  forAll("M-25 Opus presentation is codec time minus CodecDelay", 0xB2500, 200,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeSubtitleTrack = false;
    spec.audioCodecId = "A_OPUS";
    const auto preSkip = static_cast<std::uint16_t>(random.range(200, 2000));
    spec.audioCodecPrivate = fromOctets(kOpusHeadStereo312);
    spec.audioCodecPrivate[10] = static_cast<std::byte>(preSkip & 0xFFU);
    spec.audioCodecPrivate[11] = static_cast<std::byte>(preSkip >> 8U);
    spec.audioCodecDelayNanoseconds = framesToNanoseconds(preSkip);
    // TOC 0xFC: CELT fullband 20 ms, stereo, one frame.
    const Bytes packet{std::byte{0xFC}, std::byte{0x11}, std::byte{0x22}};
    const std::int64_t packets = random.range(10, 74);
    for (std::int64_t k = 0; k < packets; ++k) {
      spec.audioBlocks.emplace_back(k * 20, packet);
    }
    describe << "pre-skip " << preSkip << ", " << packets << " packets";
    const PreparedFixture prepared = prepareFixture(spec);
    if (refused(prepared)) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    const auto samples = audioFromOrigin(prepared);
    if (samples.size() != static_cast<std::size_t>(packets)) {
      describe << "; " << samples.size() << " packets read";
      return false;
    }
    for (std::size_t k = 0; k < samples.size(); ++k) {
      const MediaTime want{static_cast<std::int64_t>(960 * k) - preSkip, 48'000};
      if (compareMediaTime(samples[k].presentationTime, want) !=
              wam::media::MediaTimeOrder::Equal ||
          compareMediaTime(samples[k].duration, MediaTime{960, 48'000}) !=
              wam::media::MediaTimeOrder::Equal) {
        describe << "; packet " << k << " at " << samples[k].presentationTime.value
                 << '/' << samples[k].presentationTime.timescale;
        return false;
      }
    }
    return true;
  });
}

// A Vorbis CodecPrivate at 48 kHz stereo whose setup header ends in a two-mode
// table: mode 0 uses the short block, mode 1 the long one. An audio packet's
// first byte is then (mode << 1).
Bytes twoModeVorbisPrivate(unsigned shortLog, unsigned longLog) {
  std::vector<bool> bits;
  const auto push = [&bits](std::uint64_t value, unsigned width) {
    for (unsigned index = 0; index < width; ++index) {
      bits.push_back(((value >> index) & 1U) != 0U);
    }
  };
  push(1U, 6U);  // two modes
  for (unsigned mode = 0; mode < 2; ++mode) {
    push(mode, 1U);   // blockflag
    push(0U, 32U);    // windowtype, transformtype
    push(0U, 8U);     // mapping
  }
  push(1U, 1U);  // framing
  std::vector<std::byte> setup = namedHeader(5U, 7U);
  std::vector<std::byte> tail((bits.size() + 7U) / 8U, std::byte{0});
  for (std::size_t index = 0; index < bits.size(); ++index) {
    if (bits[index]) tail[index / 8U] |= static_cast<std::byte>(1U << (index % 8U));
  }
  setup.insert(setup.end(), tail.begin(), tail.end());
  return codecPrivate(
      identificationHeader(2U, 48'000U,
                           static_cast<std::uint8_t>((longLog << 4U) | shortLog)),
      namedHeader(3U, 16U), setup);
}

// M-26 (26d8432, B005 timeline half; C-08 covers the mode table): a Vorbis
// track with unequal block sizes was refused for want of a constant
// frames-per-packet grid. Rule: for any block-size pair and any sequence of
// short and long packets, stamped either at each packet's first frame plus a
// CodecDelay of packet 0's half block (current ffmpeg) or at its last frame
// (the Ogg granule, ffmpeg 4.x), the track is admitted; packet 0 presents
// blocksize/2 frames before zero, packet i > 0 lasts (prev + cur) / 4 frames,
// every packet the cursor emits starts at the running sum of those, and the
// track lasts exactly the sum; a seek starts at the packet holding the frame
// the priming span ahead of its target, or at packet 0 if that one is the first
// to be heard: a window that begins where the sound does is the track's origin.
void variableVorbisPacketsFollowTheOverlapRule() {
  forAll("M-26 variable Vorbis packets follow (prev + cur) / 4", 0xB2600, 200,
         [](Random& random, std::ostream& describe) {
    // A long block at least four times the short one keeps the two stamping
    // conventions more than a tick apart, so a file states which it uses.
    const auto shortLog = static_cast<unsigned>(random.range(7, 10));
    const auto longLog = static_cast<unsigned>(random.range(shortLog + 2, 12));
    const std::int64_t sizes[2] = {std::int64_t{1} << shortLog,
                                   std::int64_t{1} << longLog};
    const int count = static_cast<int>(random.range(8, 80));
    std::vector<int> modes{0};  // packet 0 is short
    for (int i = 1; i < count; ++i) modes.push_back(random.chance(1, 2) ? 1 : 0);
    modes[static_cast<std::size_t>(random.range(1, count - 1))] = 1;
    std::vector<std::int64_t> frames;   // per packet
    std::vector<std::int64_t> starts;   // per packet, plus the end
    for (int i = 0; i < count; ++i) {
      frames.push_back(i == 0 ? sizes[0] / 2
                              : (sizes[modes[i - 1]] + sizes[modes[i]]) / 4);
      starts.push_back(i == 0 ? -frames[0] : starts.back() + frames[i - 1]);
    }
    starts.push_back(starts.back() + frames.back());
    const bool granule = random.chance(1, 2);
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    spec.includeSubtitleTrack = false;
    spec.audioCodecId = "A_VORBIS";
    spec.audioCodecPrivate = twoModeVorbisPrivate(shortLog, longLog);
    if (!granule) spec.audioCodecDelayNanoseconds = framesToNanoseconds(frames[0]);
    for (int i = 0; i < count; ++i) {
      const std::int64_t stamp =
          granule ? starts[static_cast<std::size_t>(i) + 1] : starts[i] + frames[0];
      spec.audioBlocks.emplace_back(
          msTick(stamp),
          Bytes{static_cast<std::byte>(modes[i] << 1), std::byte{0x5A}});
    }
    const std::int64_t lastTick = spec.audioBlocks.back().first;
    spec.clusterTimestamps = {0};
    if (lastTick > 2) {
      spec.clusterTimestamps.push_back(
          static_cast<std::uint64_t>(random.range(1, lastTick - 1)));
    }
    spec.durationTicks = static_cast<double>(lastTick + 50);
    describe << "blocks " << sizes[0] << "/" << sizes[1] << ", " << count
             << " packets, " << (granule ? "granule" : "start") << "-stamped";
    const PreparedFixture prepared = prepareFixture(spec, audioOnly());
    if (refused(prepared)) {
      describe << "; refused: " << prepared.outcome.message;
      return false;
    }
    const MediaTime duration = prepared.asset().descriptor()->tracks.front().duration;
    if (compareMediaTime(duration, MediaTime{starts.back(), 48'000}) !=
        wam::media::MediaTimeOrder::Equal) {
      describe << "; lasts " << duration.value << '/' << duration.timescale
               << ", want " << starts.back() << "/48000";
      return false;
    }
    const auto samples = audioFromOrigin(prepared);
    if (samples.size() != static_cast<std::size_t>(count)) {
      describe << "; " << samples.size() << " packets read";
      return false;
    }
    for (std::size_t i = 0; i < samples.size(); ++i) {
      if (compareMediaTime(samples[i].presentationTime, MediaTime{starts[i], 48'000}) !=
              wam::media::MediaTimeOrder::Equal ||
          samples[i].audioPacketFrames[0] != frames[i] ||
          compareMediaTime(samples[i].duration, MediaTime{frames[i], 48'000}) !=
              wam::media::MediaTimeOrder::Equal) {
        describe << "; packet " << i << " at " << samples[i].presentationTime.value
                 << '/' << samples[i].presentationTime.timescale << " for "
                 << samples[i].audioPacketFrames[0] << " frames, want "
                 << starts[i] << " for " << frames[i];
        return false;
      }
    }
    // Seeks prime on the same timeline: decoding starts at the packet that
    // holds the frame the priming span ahead of the target.
    const std::int64_t priming = wam::media::audioPrimingFrames(
        MediaCodec::Vorbis, sizes[1] / 2);
    for (int seek = 0; seek < 4; ++seek) {
      const std::int64_t target = random.range(0, starts.back() - 1);
      std::size_t want = 0;
      for (std::size_t j = 0; j + 1 < starts.size(); ++j) {
        if (starts[j] <= target - priming) want = j;
      }
      if (starts[want] <= std::max<std::int64_t>(starts[1], 0)) want = 0;
      const auto plan = prepared.asset().planGeneration(
          MediaTime{target, 48'000}, MediaSeekMode::Accurate);
      if (!plan.plan || plan.plan->audioAccessUnitOrdinal != want ||
          compareMediaTime(plan.plan->audioWindow.decodeStart,
                           MediaTime{starts[want], 48'000}) !=
              wam::media::MediaTimeOrder::Equal) {
        describe << "; seek to frame " << target << " decodes from packet "
                 << (plan.plan ? std::to_string(plan.plan->audioAccessUnitOrdinal)
                               : "none: " + plan.message)
                 << ", want " << want;
        return false;
      }
    }
    return true;
  });
}

// M-27 (828c097, B318 equal-block half; its variable half was superseded by
// B005): a constant-block Vorbis track's one-block decoder offset must agree
// with the container's CodecDelay. Rule: with equal block sizes B, the track
// is admitted iff CodecDelay is exactly B/2 frames (in the nanoseconds a muxer
// writes); none, or any other frame count, is refused.
void constantVorbisCodecDelayIsOneBlock() {
  forAll("M-27 constant Vorbis admits iff CodecDelay is one block", 0xB2700,
         200, [](Random& random, std::ostream& describe) {
    const auto log = static_cast<unsigned>(random.range(7, 11));
    const std::int64_t block = (std::int64_t{1} << log) / 2;  // frames/packet
    FixtureSpec spec;
    spec.includeVideoTrack = false;
    spec.includeSubtitleTrack = false;
    spec.audioCodecId = "A_VORBIS";
    spec.audioCodecPrivate = twoModeVorbisPrivate(log, log);
    const int choice = static_cast<int>(random.range(0, 3));
    const std::int64_t delay =
        choice <= 1 ? block : choice == 2 ? 0 : random.range(1, 2 * block);
    if (choice != 2) spec.audioCodecDelayNanoseconds = framesToNanoseconds(delay);
    const std::int64_t count = random.range(8, 60);
    for (std::int64_t k = 0; k < count; ++k) {
      spec.audioBlocks.emplace_back(msTick(k * block),
                                    Bytes{std::byte{0x00}, std::byte{0x5A}});
    }
    spec.clusterTimestamps = {0};
    spec.durationTicks = static_cast<double>(spec.audioBlocks.back().first + 50);
    describe << "block " << 2 * block << ", " << count << " packets, "
             << (choice == 2 ? std::string("no CodecDelay")
                             : "CodecDelay " + std::to_string(delay) + " frames");
    const PreparedFixture prepared = prepareFixture(spec, audioOnly());
    describe << " -> " << (refused(prepared) ? prepared.outcome.message : "admitted");
    return refused(prepared) == (delay != block);
  });
}

// F-13 (B369, 638f91b): a Matroska whose requested tracks were unavailable
// (a VP9 or subtitle-only file) surfaced as Failed, which the session reports
// as a hard protocol fault, instead of a clean fallback. Rule: for any track
// set (video, audio, subtitle, each present or absent, of a codec the demuxer
// selects or not) and any request (video/audio required or not, explicit
// video, audio or subtitle ids), the open is Ready or declined, and a request
// that cannot be met is declined as Unsupported with TrackSelection -- never
// Failed.
void unavailableTracksAreAFallbackNotAFailure() {
  forAll("F-13 unavailable tracks are Unsupported, never Failed", 0xB3160, 400,
         [](Random& random, std::ostream& describe) {
    FixtureSpec spec;
    spec.includeVideoTrack = random.chance(3, 4);
    spec.includeAudioTrack = !spec.includeVideoTrack || random.chance(3, 4);
    spec.includeSubtitleTrack = random.chance(1, 2);
    const bool knownVideo = random.chance(2, 3);
    const bool knownAudio = random.chance(2, 3);
    if (!knownVideo) spec.videoCodecId = "V_WAM_UNKNOWN";
    if (!knownAudio) spec.audioCodecId = "A_WAM_UNKNOWN";
    MediaSourceOpenOptions options;
    options.selection.requireVideo = random.chance(1, 2);
    options.selection.requireAudio = random.chance(1, 3);
    if (random.chance(1, 5)) options.selection.preferredVideo = random.range(1, 3);
    if (random.chance(1, 5)) options.selection.preferredAudio = random.range(1, 3);
    if (random.chance(1, 8)) options.selection.preferredSubtitle = 3;
    const bool video = spec.includeVideoTrack && knownVideo;
    const bool audio = spec.includeAudioTrack && knownAudio;
    const bool met =
        (video || audio) && (!options.selection.requireVideo || video) &&
        (!options.selection.requireAudio || audio) &&
        (!options.selection.preferredVideo ||
         (video && *options.selection.preferredVideo == 1)) &&
        (!options.selection.preferredAudio ||
         (audio && *options.selection.preferredAudio == 2)) &&
        !options.selection.preferredSubtitle;
    describe << "video " << spec.includeVideoTrack << '/' << knownVideo
             << " audio " << spec.includeAudioTrack << '/' << knownAudio
             << " subtitle " << spec.includeSubtitleTrack << " require "
             << options.selection.requireVideo << options.selection.requireAudio
             << " preferred " << options.selection.preferredVideo.value_or(0)
             << options.selection.preferredAudio.value_or(0)
             << options.selection.preferredSubtitle.value_or(0);
    const PreparedFixture prepared = prepareFixture(spec, options);
    describe << " -> status " << static_cast<int>(prepared.outcome.status)
             << " error " << static_cast<int>(prepared.outcome.error) << ' '
             << prepared.outcome.message;
    const bool declined =
        prepared.outcome.status == MediaSourceOpenStatus::Unsupported &&
        prepared.outcome.error == MediaRefusalClass::TrackSelection;
    // A request that can be met may still be declined as a whole (an audio
    // track the demuxer cannot select sends the file to the fallback, which
    // can play it); it is never Failed either way.
    return met ? prepared.outcome.status == MediaSourceOpenStatus::Ready || declined
               : declined;
  });
}

}  // namespace

int main(int argc, char** argv) {
  unavailableTracksAreAFallbackNotAFailure();
  projectionRollIsAQuarterTurnOrRefused();
  displayUnitsStateASizeOrRefuse();
  aacCodecDelayIsAnyWholeFrameCount();
  bitDepthDoesNotGateCompressedAudio();
  durationlessFramesTileAndSurviveCancellation();
  anyCueShapeSeeks();
  trailingNulsAreNotPartOfAString();
  fractionalDurationsAreExactNanoseconds();
  secondSegmentIsASegmentLayoutRefusal();
  docTypeIsMatroskaOrWebm();
  inadmissibleAudioRefusesTheWholeFile();
  mostSpecificAudioRefusalIsReported();
  headerRefusalReadsNoCluster();
  displayFieldsSetTheAspectExactly();
  seekStartsAtTheLastKeyframeAtOrBefore();
  sdrColourIsAdmitted();
  dolbyVisionMappingAdmitsOnlyAStandaloneBaseLayer();
  aacSeeksPlanFromTheFirstPresentUnit();
  soundBeginsWhereItsFirstBlockSays();
  aFileWithoutALengthLastsUntilItsLastBlock();
  picturesBeforeZeroAreRead();
  aCutFileIsTheSameUpToItsLastWholeBlock();
  aGrowingFilePlaysToTheEndItHad();
  thePictureAfterAShortSoundEndsWithItsLastOne();
  segmentDirectoryMatchesTheWholeDocumentParse();
  openCostDoesNotGrowWithBlocks();
  fixtureSizesRoundTripAtTheirShortestWidth();
  wholeTickDurationsAreExact();
  ac3CodecDelayUpToTheDecoderDelayIsAdmitted();
  opusPresentationIsCodecTimeMinusCodecDelay();
  variableVorbisPacketsFollowTheOverlapRule();
  constantVorbisCodecDelayIsOneBlock();
  if (failures != 0) {
    std::cerr << failures << " Matroska bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Matroska bug properties hold\n";
  return EXIT_SUCCESS;
}
