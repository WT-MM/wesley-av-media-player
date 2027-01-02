// Property tests for fixed MPEG-TS demuxer bugs. Ledger: docs/bug-properties.md.

#include "media/media_container_probe.hpp"
#include "media/media_container_routing.hpp"
#include "media/codec/ac3.hpp"
#include "media/mpegts_demuxer.hpp"
#include "media/software_audio_packet.hpp"

#include "support/property.hpp"
#include "support/ts_builder.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <variant>
#include <vector>

namespace {

using namespace wam::media;
using namespace wam::media::mpegts;
using wam::test::Random;
using wam::test::forAll;
namespace ts = wam::test::ts;
using ts::Bytes;

constexpr std::uint16_t kVideoPid = 0x100;
constexpr std::uint64_t kWrap = UINT64_C(1) << 33;
constexpr std::uint64_t kFrameTicks = 3'000;

struct AccessUnit {
  Bytes bytes;
  std::size_t startCodeBytes{4};
  bool key{false};
};

// Slice data and SEI bodies: nonzero bytes with the odd isolated zero, so no
// start code is ever emulated but the scanner's zero handling is exercised.
void putBody(Random& random, Bytes& out, std::size_t size) {
  for (std::size_t i = 0; i < size; ++i) {
    const bool zero = i + 1 < size && random.chance(1, 40);
    out.push_back(static_cast<std::byte>(zero ? 0 : random.range(2, 255)));
    if (zero) {
      out.push_back(static_cast<std::byte>(random.range(2, 255)));
      ++i;
    }
  }
}

// One H.264 access unit in Annex B. Every unit begins in one of the ways
// 7.4.1.2.3 allows: a delimiter, parameter sets, an SEI, or a bare first slice.
AccessUnit makeAccessUnit(Random& random, bool key, bool first) {
  AccessUnit unit;
  unit.key = key;
  unit.startCodeBytes = random.chance(1, 2) ? 4 : 3;
  bool opened = false;
  const auto startCode = [&] {
    const bool four = opened ? random.chance(1, 4) : unit.startCodeBytes == 4;
    ts::put(unit.bytes, four ? std::initializer_list<unsigned>{0, 0, 0, 1}
                             : std::initializer_list<unsigned>{0, 0, 1});
    opened = true;
  };
  if (first || random.chance(1, 2)) {
    startCode();
    ts::put(unit.bytes, {0x09, 0xF0});
  }
  if (key) {
    startCode();
    ts::put(unit.bytes, {0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9, 0x40, 0x50, 0x05,
                         0xBB, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00,
                         0x00, 0x03, 0x03, 0xC0, 0xF1, 0x83, 0x19, 0x60});
    startCode();
    ts::put(unit.bytes, {0x68, 0xEF, 0x8F, 0xCB});
  }
  if (random.chance(1, 3)) {
    startCode();
    ts::put(unit.bytes, {0x06, 0x05});
    // Mostly small; sometimes the multi-kilobyte prologue an HDR keyframe
    // carries ahead of its first slice (TS-02).
    const auto size = static_cast<std::size_t>(
        random.chance(1, 3) ? random.range(3000, 40'000) : random.range(4, 60));
    for (std::size_t rest = size;; rest -= 255) {
      ts::put(unit.bytes, {static_cast<unsigned>(std::min<std::size_t>(rest, 255))});
      if (rest < 255) break;
    }
    putBody(random, unit.bytes, size);
    ts::put(unit.bytes, {0x80});
  }
  const int slices = static_cast<int>(random.range(1, 3));
  for (int slice = 0; slice < slices; ++slice) {
    startCode();
    // first_mb_in_slice is ue(v): the first slice of a picture starts with a
    // 1 bit, every later slice of the same picture with a 0 bit.
    ts::put(unit.bytes,
            {key ? 0x65U : 0x41U,
             slice == 0 ? 0x80U | static_cast<unsigned>(random.range(0, 0x7F))
                        : 0x40U | static_cast<unsigned>(random.range(0, 0x3F))});
    putBody(random, unit.bytes,
            static_cast<std::size_t>(random.range(200, 1500)));
  }
  return unit;
}

struct Stream {
  // 33-bit timestamps: some streams start just short of the wrap (TS-03).
  std::uint64_t firstPts{153'000};
  // Units whose PES starts with a restarted continuity counter (TS-04).
  std::vector<int> counterRestart;
  std::vector<AccessUnit> units;
  std::vector<std::size_t> starts;  // of each unit in the elementary stream
  Bytes elementary;
};

Stream makeStream(Random& random) {
  Stream stream;
  if (random.chance(1, 3)) {
    stream.firstPts = kWrap - static_cast<std::uint64_t>(
                                  random.range(1, 30 * kFrameTicks));
  }
  const int count = static_cast<int>(random.range(12, 40));
  int untilKey = 0;
  for (int i = 0; i < count; ++i) {
    const bool key = untilKey == 0;
    untilKey = key ? static_cast<int>(random.range(3, 9)) : untilKey - 1;
    // -1: no restart; 16: repeat the previous packet's counter; else jump.
    stream.counterRestart.push_back(
        i == 0 || !random.chance(1, 6)
            ? -1
            : random.chance(1, 2) ? 16 : static_cast<int>(random.range(0, 15)));
    stream.units.push_back(makeAccessUnit(random, key, i == 0));
    stream.starts.push_back(stream.elementary.size());
    stream.elementary.insert(stream.elementary.end(),
                             stream.units.back().bytes.begin(),
                             stream.units.back().bytes.end());
  }
  return stream;
}

// Muxes the elementary stream with PES boundaries at `cuts` (cuts[k] is the
// first ES byte of PES k). PES k carries the timestamp of unit k, the one unit
// commencing in it (13818-1 2.4.3.7); a PES past the last unit carries none.
Bytes mux(const Stream& stream, const std::vector<std::size_t>& cuts) {
  ts::Mux out;
  out.tables(kVideoPid, {{0x1B, kVideoPid}});
  for (std::size_t k = 0; k < cuts.size(); ++k) {
    const std::size_t end =
        k + 1 < cuts.size() ? cuts[k + 1] : stream.elementary.size();
    const std::span<const std::byte> body(stream.elementary.data() + cuts[k],
                                          end - cuts[k]);
    if (k < stream.units.size()) {
      const std::uint64_t pts = stream.firstPts + k * kFrameTicks;
      if (stream.counterRestart[k] >= 0) {
        out.restartCounter(
            kVideoPid, static_cast<std::uint8_t>(
                           stream.counterRestart[k] == 16
                               ? out.nextCounter(kVideoPid) + 15
                               : stream.counterRestart[k]));
      }
      out.write(kVideoPid, ts::pes(0xE0, pts % kWrap, std::nullopt, body),
                (pts - 63'000) % kWrap, stream.units[k].key);
    } else {
      out.write(kVideoPid, ts::pes(0xE0, std::nullopt, std::nullopt, body));
    }
  }
  return out.take();
}

struct Unit {
  std::int64_t pts{-1};
  bool key{false};
  bool cold{false};
  Bytes bytes;
  friend bool operator==(const Unit&, const Unit&) = default;
};

struct Walk {
  bool prepared{false};
  bool planned{false};
  std::vector<Unit> units;
  std::string failure;
};

Walk walk(Bytes file, std::optional<MediaTime> target, std::size_t limit) {
  Walk result;
  const MpegTsPrepareOutcome prepared = prepareMpegTs(
      std::make_shared<ts::MemoryReader>(std::move(file)), "property.ts", {});
  if (prepared.asset == nullptr) {
    result.failure = "prepare: " + prepared.message;
    return result;
  }
  result.prepared = true;
  const MpegTsPlanOutcome plan = prepared.asset->planGeneration(
      target.value_or(MediaTime{0, 1}), MediaSeekMode::Accurate);
  if (!plan.plan) {
    result.failure = "plan: " + plan.message;
    return result;
  }
  result.planned = true;
  std::unique_ptr<MpegTsCursor> cursor =
      prepared.asset->makeVideoCursor(*plan.plan);
  while (cursor != nullptr && result.units.size() < limit) {
    MpegTsCursorReadResult read = cursor->readNext();
    if (const auto* failure = std::get_if<MpegTsCursorFailure>(&read)) {
      result.failure = "read: " + failure->message;
      break;
    }
    const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
    if (sample == nullptr) {
      break;
    }
    Unit unit;
    if (const auto ticks = mediaTimeToTicks(sample->presentationTime,
                                            kTimestampHz, 1,
                                            TickRounding::Exact)) {
      unit.pts = *ticks + prepared.asset->originTick();
    }
    unit.key = sample->keyFrame;
    unit.cold = sample->decodableFromCold;
    unit.bytes.assign(sample->bytes.begin(), sample->bytes.end());
    result.units.push_back(std::move(unit));
  }
  return result;
}

// One generated stream exercises four fixed bugs at once; each has its own
// mutation in the ledger.
//
// TS-01 (a52f95c, #46): the demuxer emitted one video sample per PES, so a
// mux whose PES packets end mid-picture handed the decoder half pictures.
// Rule: wherever the PES boundaries fall, the access units read back -- bytes,
// timestamps, keyframe verdicts -- are the ones that were muxed; from the
// origin and after any seek.
//
// TS-02 (f3a756c): the keyframe probe was sized for an SDR prologue, so SEI
// ahead of the first slice hid the IDR and every seek was refused. Rule: a
// unit's cold-decodable verdict does not depend on the size of the SEI ahead
// of its slice.
//
// TS-03 (f98734b): timestamps are 33 bits. Rule: a stream that crosses the
// wrap reads back one monotone timeline.
//
// TS-04 (a52f95c, #46): a repeated continuity counter was dropped as a
// duplicate even when the payload differed, merging two PES packets where
// concatenated segments restart their counters. Rule: no counter value makes
// the demuxer lose a packet whose payload is new.
void accessUnitsSurviveAnyPesCut() {
  forAll("TS-01..04 access units survive PES cuts, SEI, wrap, counter restarts",
         0x7501, 200,
         [](Random& random, std::ostream& describe) {
    const Stream stream = makeStream(random);
    const std::size_t count = stream.units.size();
    // PES k must contain the first byte of unit k and of no other unit. A cut
    // one byte into a four-byte start code is left out: 00|00 00 01 is equally
    // a unit that starts at the PES boundary after a trailing zero byte, and
    // the demuxer reads it that way by design.
    std::vector<std::size_t> cuts{0};
    for (std::size_t k = 0; k + 1 < count; ++k) {
      std::size_t cut = static_cast<std::size_t>(random.range(
          static_cast<std::int64_t>(stream.starts[k] + 1),
          static_cast<std::int64_t>(stream.starts[k + 1])));
      if (random.chance(1, 3)) {  // just inside the next unit's start code
        cut = stream.starts[k + 1];
      } else if (random.chance(1, 3)) {  // just inside this unit's start code
        cut = stream.starts[k] + (stream.units[k].startCodeBytes == 4 ? 2 : 1) +
              static_cast<std::size_t>(random.range(0, 1));
      }
      if (cut == stream.starts[k] + 1 && stream.units[k].startCodeBytes == 4) {
        ++cut;
      }
      cuts.push_back(cut);
    }
    if (random.chance(1, 2)) {  // a trailing PES in which no unit commences
      cuts.push_back(static_cast<std::size_t>(random.range(
          static_cast<std::int64_t>(stream.starts[count - 1] + 2),
          static_cast<std::int64_t>(stream.elementary.size() - 1))));
    }
    describe << count << " units, cuts at unit offsets";
    for (std::size_t k = 1; k < cuts.size(); ++k) {
      describe << ' '
               << static_cast<std::int64_t>(cuts[k]) -
                      static_cast<std::int64_t>(stream.starts[k - 1]);
    }

    const auto wanted = [&](std::size_t i) {
      return Unit{static_cast<std::int64_t>(stream.firstPts + i * kFrameTicks),
                  stream.units[i].key, stream.units[i].key,
                  stream.units[i].bytes};
    };
    std::optional<MediaTime> target;
    std::size_t limit = count + 1;
    std::size_t from = 0;
    std::size_t unit = 0;
    if (random.chance(1, 2)) {
      unit = static_cast<std::size_t>(
          random.range(0, static_cast<std::int64_t>(count) - 1));
      // Rebased time: the first timestamp is the origin.
      target = MediaTime{static_cast<std::int64_t>(unit * kFrameTicks) +
                             random.range(0, kFrameTicks - 1),
                         kTimestampHz};
      limit = 4;
      describe << "; seek into unit " << unit;
      std::size_t key = unit;
      while (!stream.units[key].key) {
        --key;
      }
      if (stream.firstPts + key * kFrameTicks >= kWrap) {
        // NEW-1: a cursor that starts past the wrap mis-stamps its units; see
        // seeksPastTheTimestampWrapKeepTheTimeline below.
        return true;
      }
    }
    const Walk got = walk(mux(stream, cuts), target, limit);
    if (target && !got.units.empty()) {
      // An accurate seek starts decoding at a keyframe at or before the
      // target: whichever one the plan chose, the units from it on must be
      // the muxed ones.
      const std::int64_t offset =
          got.units[0].pts - static_cast<std::int64_t>(stream.firstPts);
      from = static_cast<std::size_t>(offset / static_cast<std::int64_t>(kFrameTicks));
      if (offset < 0 || offset % static_cast<std::int64_t>(kFrameTicks) != 0 ||
          from > unit || !stream.units[from].key) {
        describe << "; the seek starts at PTS " << got.units[0].pts
                 << ", not a keyframe at or before the target";
        return false;
      }
    }
    std::vector<Unit> want;
    for (std::size_t i = from; i < count && want.size() < limit; ++i) {
      want.push_back(wanted(i));
    }
    if (got.units == want) {
      return true;
    }
    std::size_t same = 0;
    while (same < got.units.size() && same < want.size() &&
           got.units[same] == want[same]) {
      ++same;
    }
    describe << "; first pts " << stream.firstPts << "; read "
             << got.units.size() << " of " << want.size()
             << " units, first difference at " << same << ' ' << got.failure;
    if (same < got.units.size() && same < want.size()) {
      describe << " (pts " << got.units[same].pts << " for "
               << want[same].pts << ", key " << got.units[same].key << '/'
               << want[same].key << ", cold " << got.units[same].cold << '/'
               << want[same].cold << ", " << got.units[same].bytes.size()
               << " for " << want[same].bytes.size() << " bytes)";
    }
    return false;
  });
}

// NEW-1: KNOWN FAILURE on main at b2ec2d7, found by TS-03's generator. Not a
// regression test for a fixed bug: it documents an open one, and runs only as
// the WILL_FAIL ctest bug_properties_mpegts_known_failures. Branch
// fix/mpegts-seek-wrap seeds the cursors from the plan; once that merges this
// passes, and it becomes an ordinary property (delete the WILL_FAIL).
//
// Rule: a seek keeps the timeline. The unit a seek starts on carries the
// timestamp the walk from the origin gives that same unit.
//
// What happens: every cursor starts a fresh 33-bit unwrapper, so a generation
// whose first unit lies past the wrap reads its raw timestamps in epoch 0 and
// stamps them 2^33 ticks (26.5 hours) before where the origin walk put them --
// a negative presentation time. Counterexample (seed 36866): a plain
// one-unit-per-PES 30 fps H.264 stream of 29 units whose first PTS is
// 2^33 - 9502; an accurate seek to keyframe unit 24 reads that unit stamped
// 62498 where the origin walk stamps it 8589997090 (2^33 more).
//
// The unit is identified by its timestamp modulo 2^33, not assumed to be the
// keyframe aimed at: a plan may start from an earlier keyframe (it does when
// the target keyframe is the file's last access unit, which the refine scan
// never completes), and that is not what this property is about.
void seeksPastTheTimestampWrapKeepTheTimeline() {
  forAll("NEW-1 a seek past the 33-bit wrap keeps the timeline", 0x9001, 100,
         [](Random& random, std::ostream& describe) {
    Stream stream = makeStream(random);
    const std::size_t count = stream.units.size();
    std::size_t key = count - 1;
    while (!stream.units[key].key) {
      --key;
    }
    if (key == 0) {
      return true;
    }
    // The wrap falls somewhere before the last keyframe.
    stream.firstPts = kWrap - static_cast<std::uint64_t>(random.range(
                                  1, static_cast<std::int64_t>(key * kFrameTicks)));
    std::fill(stream.counterRestart.begin(), stream.counterRestart.end(), -1);
    const MediaTime target{static_cast<std::int64_t>(key * kFrameTicks),
                           kTimestampHz};
    describe << count << " units, first PTS 2^33 - "
             << kWrap - stream.firstPts << ", seek to keyframe unit " << key;
    const Walk got = walk(mux(stream, stream.starts), target, 1);
    if (got.units.size() != 1) {
      describe << "; no unit read " << got.failure;
      return false;
    }
    // Which unit this is, from its raw 33-bit timestamp.
    const std::uint64_t raw =
        static_cast<std::uint64_t>(got.units[0].pts) % kWrap;
    const std::uint64_t offset = (raw + kWrap - stream.firstPts % kWrap) % kWrap;
    const std::size_t unit = static_cast<std::size_t>(offset / kFrameTicks);
    if (offset % kFrameTicks != 0 || unit > key || !stream.units[unit].key) {
      describe << "; the seek starts on no keyframe at or before the target";
      return false;
    }
    const auto want =
        static_cast<std::int64_t>(stream.firstPts + unit * kFrameTicks);
    describe << "; starts on unit " << unit << " stamped " << got.units[0].pts
             << ", origin walk gives " << want;
    return got.units[0].pts == want;
  });
}

// TS-06: a seek to a keyframe starts exactly on it. For one that is the LAST
// access unit of the file the plan once started a keyframe early, because its
// scan never finished the open unit; that is accepted here and pinned in
// mpegts_demuxer_test.cpp (testSeekLandsOnFinalAccessUnit).
void seeksStartOnTheTargetKeyframeUnlessItIsTheLastUnit() {
  forAll("TS-06 a seek to a keyframe starts on it (last unit excepted)", 0x7506,
         200, [](Random& random, std::ostream& describe) {
    Stream stream = makeStream(random);
    std::fill(stream.counterRestart.begin(), stream.counterRestart.end(), -1);
    stream.firstPts = 900'000;
    const std::size_t count = stream.units.size();
    std::vector<std::size_t> keys;
    for (std::size_t i = 0; i < count; ++i) {
      if (stream.units[i].key) keys.push_back(i);
    }
    const std::size_t key = keys[static_cast<std::size_t>(
        random.range(0, static_cast<std::int64_t>(keys.size()) - 1))];
    const MediaTime target{static_cast<std::int64_t>(key * kFrameTicks) +
                               random.range(0, kFrameTicks - 1),
                           kTimestampHz};
    const Walk got = walk(mux(stream, stream.starts), target, 1);
    if (got.units.size() != 1) {
      return false;
    }
    const std::size_t unit = static_cast<std::size_t>(
        (static_cast<std::uint64_t>(got.units[0].pts) - stream.firstPts) /
        kFrameTicks);
    describe << count << " units, seek to keyframe unit " << key
             << " starts on unit " << unit;
    if (key != count - 1) {
      return unit == key;
    }
    // The last unit: today the keyframe before it, when there is one. Starting
    // on the unit itself would be the better answer and is accepted too.
    return unit == key ||
           (keys.size() > 1 && unit == keys[keys.size() - 2]);
  });
}

constexpr std::uint16_t kAudioPid = 0x101;
constexpr std::uint64_t kAudioFrameTicks = 1'920;  // 1024 frames at 48 kHz

// One ADTS AAC-LC 48 kHz stereo frame of `size` bytes.
Bytes adtsFrame(Random& random, std::size_t size) {
  Bytes frame;
  ts::put(frame, {0xFF, 0xF1, 0x4C,
                  0x80U | static_cast<unsigned>((size >> 11) & 3U),
                  static_cast<unsigned>((size >> 3) & 0xFFU),
                  static_cast<unsigned>(((size & 7U) << 5) | 0x1FU), 0xFC});
  while (frame.size() < size) {
    frame.push_back(static_cast<std::byte>(random.range(1, 0xFE)));
  }
  return frame;
}

struct AudioWalk {
  std::vector<std::int64_t> pts;
  std::string failure;
};

// Video and one-frame-per-PES ADTS audio, interleaved in time order.
Bytes muxWithAudio(Random& random, const Stream& stream) {
  ts::Mux out;
  out.tables(kVideoPid, {{0x1B, kVideoPid}, {0x0F, kAudioPid}});
  const std::uint64_t end =
      stream.firstPts + stream.units.size() * kFrameTicks;
  std::uint64_t audio = stream.firstPts;
  for (std::size_t k = 0; k < stream.units.size(); ++k) {
    const std::uint64_t pts = stream.firstPts + k * kFrameTicks;
    out.write(kVideoPid,
              ts::pes(0xE0, pts % kWrap, std::nullopt, stream.units[k].bytes),
              (pts - 63'000) % kWrap, stream.units[k].key);
    for (; audio < pts + kFrameTicks && audio < end; audio += kAudioFrameTicks) {
      const Bytes frame =
          adtsFrame(random, static_cast<std::size_t>(random.range(60, 400)));
      out.write(kAudioPid, ts::pes(0xC0, audio % kWrap, std::nullopt, frame));
    }
  }
  return out.take();
}

AudioWalk walkAudio(const Bytes& file, MediaTime target, std::size_t limit) {
  AudioWalk result;
  const MpegTsPrepareOutcome prepared = prepareMpegTs(
      std::make_shared<ts::MemoryReader>(file), "property.ts", {});
  if (prepared.asset == nullptr) {
    result.failure = "prepare: " + prepared.message;
    return result;
  }
  const MpegTsPlanOutcome plan =
      prepared.asset->planGeneration(target, MediaSeekMode::Accurate);
  std::unique_ptr<MpegTsCursor> cursor =
      plan.plan ? prepared.asset->makeAudioCursor(*plan.plan) : nullptr;
  if (cursor == nullptr) {
    result.failure = "plan: " + plan.message;
    return result;
  }
  while (result.pts.size() < limit) {
    MpegTsCursorReadResult read = cursor->readNext();
    const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
    if (sample == nullptr) {
      break;
    }
    const auto ticks = mediaTimeToTicks(sample->presentationTime, kTimestampHz,
                                        1, TickRounding::Exact);
    result.pts.push_back(ticks ? *ticks + prepared.asset->originTick() : -1);
  }
  return result;
}

// TS-05 (control for NEW-2): on a stream that does not wrap, the audio units a
// seek reads are units of the origin walk, stamped identically. This is the
// rule NEW-2 breaks; it holding here shows the generator and oracle are sound.
// NEW-2: KNOWN FAILURE, the audio half of NEW-1. makeAudioCursor also starts a
// fresh unwrapper, so audio read after a seek past the wrap is stamped 2^33
// ticks early too.
bool audioSeekKeepsTheTimeline(Random& random, std::ostream& describe,
                               bool wrap) {
  Stream stream = makeStream(random);
  const std::size_t count = stream.units.size();
  std::size_t key = count - 1;
  while (!stream.units[key].key) {
    --key;
  }
  if (key == 0) {
    return true;
  }
  stream.firstPts =
      wrap ? kWrap - static_cast<std::uint64_t>(random.range(
                         1, static_cast<std::int64_t>(key * kFrameTicks)))
           : static_cast<std::uint64_t>(random.range(100'000, 1 << 30));
  const Bytes file = muxWithAudio(random, stream);
  const MediaTime target{static_cast<std::int64_t>(key * kFrameTicks),
                         kTimestampHz};
  describe << count << " video units, first PTS " << stream.firstPts
           << ", seek to keyframe unit " << key;
  const AudioWalk all = walkAudio(file, MediaTime{0, 1}, 100'000);
  const AudioWalk got = walkAudio(file, target, 3);
  if (all.pts.empty() || got.pts.empty()) {
    describe << "; no audio read " << all.failure << ' ' << got.failure;
    return false;
  }
  for (std::size_t i = 0; i < got.pts.size(); ++i) {
    const auto found = std::find(all.pts.begin(), all.pts.end(), got.pts[i]);
    if (found == all.pts.end()) {
      describe << "; audio unit after the seek is stamped " << got.pts[i]
               << ", which no unit of the origin walk carries (those run "
               << all.pts.front() << ".." << all.pts.back() << ")";
      return false;
    }
  }
  // The audio generation starts where the video one does in the file, so its
  // first unit is near the target on either side, never a second away.
  const std::int64_t absolute =
      static_cast<std::int64_t>(stream.firstPts + key * kFrameTicks);
  describe << "; first audio unit " << got.pts[0];
  return got.pts[0] < absolute + kTimestampHz &&
         got.pts[0] > absolute - kTimestampHz;
}


// TS-11 (B202 7b301e3, B235 92d35b7): a program whose only audio was
// unsupported (DTS, registered Opus) or refused by its configuration opened as
// video-only and played silently, with nothing named. Rule: for any PMT of
// one H.264 stream and up to three others -- ADTS AAC with an admitted or a
// refused configuration, DTS, registered Opus, unidentified private data --
// the first AAC stream is the selection; an admitted one opens with exactly
// that stream selected, a refused one refuses as CodecConfiguration naming
// 0x0F; with no AAC, any audio-kind stream refuses as UnsupportedStreamType
// naming the first one's type. Private data that no descriptor names, or names as
// something unknown, may be sound too: ffmpeg writes AAC into an .m2ts like that,
// and it played without sound and without a word. It refuses as well, and only a
// program without any of these opens as video-only, whatever teletext, subtitles
// and metadata it has.
void everyDroppedSoundtrackIsNamed() {
  forAll("TS-11 no admissible soundtrack refuses by name; no soundtrack opens",
         0xB2700, 400, [](Random& random, std::ostream& describe) {
    enum Kind { GoodAac, BadAac, Dts, Opus, Unnamed, Language, Pcm, Teletext, Subtitles, Klv };
    constexpr const char* kNames[] = {"AAC", "refused AAC", "DTS", "Opus", "unnamed", "a language", "PCM", "teletext", "subtitles", "KLV"};
    std::vector<Kind> kinds(static_cast<std::size_t>(random.range(0, 3)));
    std::vector<ts::Mux::PmtStream> streams{{0x1B, kVideoPid, {}}};
    const bool quiet = random.chance(1, 2);
    describe << "streams:";
    for (std::size_t i = 0; i < kinds.size(); ++i) {
      // Half of the programs have no sound that is known as such.
      kinds[i] = static_cast<Kind>(random.range(quiet ? Unnamed : GoodAac, Klv));
      describe << ' ' << kNames[kinds[i]];
      const unsigned pid = kAudioPid + static_cast<unsigned>(i);
      Bytes descriptors;
      if (kinds[i] == Opus) ts::put(descriptors, {0x05, 4, 'O', 'p', 'u', 's'});
      if (kinds[i] == Language) ts::put(descriptors, {0x0A, 4, 'd', 'e', 'u', 0});
      if (kinds[i] == Pcm) ts::put(descriptors, {0x05, 4, 'B', 'S', 'S', 'D'});
      if (kinds[i] == Teletext) ts::put(descriptors, {0x0A, 4, 'd', 'e', 'u', 0, 0x56, 5, 'd', 'e', 'u', 0x09, 0});
      if (kinds[i] == Subtitles) ts::put(descriptors, {0x59, 8, 'd', 'e', 'u', 0x10, 0, 1, 0, 1});
      if (kinds[i] == Klv) ts::put(descriptors, {0x05, 4, 'K', 'L', 'V', 'A'});
      streams.push_back({kinds[i] == GoodAac || kinds[i] == BadAac ? 0x0FU
                         : kinds[i] == Dts                        ? 0x82U
                                                                  : 0x06U,
                         pid, descriptors});
    }
    ts::Mux out;
    out.tables(kVideoPid, streams);
    const AccessUnit key = makeAccessUnit(random, true, true);
    for (std::uint64_t k = 0; k < 20; ++k) {
      const std::uint64_t pts = 153'000 + k * kFrameTicks;
      out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, key.bytes), pts - 63'000, true);
      for (std::size_t i = 0; i < kinds.size(); ++i) {
        Bytes frame = adtsFrame(random, 200);
        if (kinds[i] == BadAac) frame[2] = std::byte{0x0C};  // AAC Main, 48 kHz
        if (kinds[i] == Dts) ts::put(frame, {0x7F, 0xFE, 0x80, 0x01});
        out.write(static_cast<std::uint16_t>(kAudioPid + i),
                  ts::pes(0xC0, pts, std::nullopt, frame));
      }
    }
    const MpegTsPrepareOutcome got = prepareMpegTs(
        std::make_shared<ts::MemoryReader>(out.take()), "soundtrack.ts", {});
    describe << " -> " << static_cast<int>(got.status) << '/'
             << static_cast<int>(got.error) << " \"" << got.message << '"';
    const auto aac = std::find_if(kinds.begin(), kinds.end(), [](Kind kind) {
      return kind == GoodAac || kind == BadAac;
    });
    const auto audio = std::find_if(kinds.begin(), kinds.end(),
                                    [](Kind kind) { return kind <= Opus; });
    if (aac != kinds.end() && *aac == GoodAac) {
      return got.asset != nullptr &&
             got.asset->descriptor()->selectedAudio ==
                 kAudioPid + static_cast<unsigned>(aac - kinds.begin());
    }
    const auto refused = [&](MediaRefusalClass error, const char* type) {
      return got.asset == nullptr && got.status == MediaSourceOpenStatus::Unsupported &&
             got.error == error && got.message.find(type) != std::string::npos;
    };
    if (aac != kinds.end()) return refused(MediaRefusalClass::CodecConfiguration, "0x0F");
    if (audio != kinds.end()) {
      return refused(MediaRefusalClass::UnsupportedStreamType, *audio == Dts ? "0x82" : "0x06");
    }
    if (std::ranges::any_of(kinds, [](Kind kind) { return kind <= Pcm; })) {
      return refused(MediaRefusalClass::UnsupportedStreamType, "0x06");
    }
    return got.asset != nullptr && !got.asset->descriptor()->selectedAudio;
  });
}

// One MPEG-2 picture: a sequence header (and GOP) only when `sequence`, an I
// or P picture_header, and slice data.
Bytes mpeg2Picture(Random& random, bool sequence, bool intra) {
  Bytes unit;
  if (sequence) {
    ts::put(unit, {0, 0, 1, 0xB3, 0x2D, 0x02, 0x40, 0x33, 0xFF, 0xFF, 0xE0, 0x18,
                   0, 0, 1, 0xB8, 0x00, 0x08, 0x00, 0x00});
  }
  ts::put(unit, {0, 0, 1, 0x00, 0x00, intra ? 0x0FU : 0x17U, 0xFF, 0xF8, 0, 0, 1, 0x01});
  putBody(random, unit, static_cast<std::size_t>(random.range(100, 900)));
  return unit;
}

// TS-12 (B312 4ebfd7a, f98734b): broadcast muxes set random_access_indicator
// on pictures a cold decoder cannot start from (and leave it off ones it can);
// MPEG-2's cold-start predicate must be the in-band sequence header. Rule: for
// any MPEG-2 stream of I pictures with and without a sequence header and P
// pictures, with the RAI flag set or clear on each independently, an accurate
// seek to any target starts on the last picture at or before it that carries
// a sequence header and is intra -- and that first sample says it decodes
// from cold.
void mpeg2SeeksStartOnASequenceHeader() {
  forAll("TS-12 an MPEG-2 seek starts on a sequence header whatever the RAI says",
         0xB2800, 200, [](Random& random, std::ostream& describe) {
    const std::size_t count = static_cast<std::size_t>(random.range(12, 40));
    std::vector<bool> cold(count);
    ts::Mux out;
    out.tables(kVideoPid, {{0x02, kVideoPid}});
    describe << count << " pictures (C cold, I intra only, P; * RAI):";
    for (std::size_t k = 0; k < count; ++k) {
      const bool intra = k == 0 || random.chance(1, 3);
      const bool sequence = k == 0 || (intra && random.chance(1, 2));
      const bool rai = random.chance(1, 2);
      cold[k] = sequence && intra;
      describe << ' ' << (cold[k] ? 'C' : intra ? 'I' : 'P') << (rai ? "*" : "");
      const std::uint64_t pts = 153'000 + k * 3'600;
      out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, mpeg2Picture(random, sequence, intra)),
                pts - 63'000, rai);
    }
    const std::size_t unit = static_cast<std::size_t>(
        random.range(0, static_cast<std::int64_t>(count) - 2));
    std::size_t want = unit;
    while (!cold[want]) --want;
    describe << "; seek into picture " << unit;
    const Walk got = walk(out.take(),
                          MediaTime{static_cast<std::int64_t>(unit * 3'600) + random.range(0, 3'599),
                                    kTimestampHz},
                          1);
    if (got.units.size() != 1) {
      describe << ", nothing read " << got.failure;
      return false;
    }
    const auto first = static_cast<std::size_t>((got.units[0].pts - 153'000) / 3'600);
    describe << ", starts on " << first << " cold " << got.units[0].cold;
    return first == want && got.units[0].cold;
  });
}

// TS-13 (B310 4ebfd7a): the duration came from the last PCR, which a mux
// sends 0.7-0.9 s ahead of the media it clocks, so every file was stated short
// and its real tail truncated. Rule: for any stream of video and ADTS audio
// -- audio ending with the video or up to a second after it, timestamps
// possibly crossing the 33-bit wrap -- the stated duration covers the last
// sample of each track read from the origin (its PTS plus its duration), and
// overshoots the later of them by at most one video frame.
void durationCoversEverySample() {
  forAll("TS-13 the stated duration covers the last sample of every track",
         0xB2900, 150, [](Random& random, std::ostream& describe) {
    Stream stream = makeStream(random);
    std::fill(stream.counterRestart.begin(), stream.counterRestart.end(), -1);
    const std::size_t count = stream.units.size();
    const std::uint64_t videoEnd = stream.firstPts + count * kFrameTicks;
    const std::uint64_t audioEnd =
        videoEnd + static_cast<std::uint64_t>(random.range(0, 25)) * kAudioFrameTicks;
    ts::Mux out;
    out.tables(kVideoPid, {{0x1B, kVideoPid}, {0x0F, kAudioPid}});
    std::uint64_t audio = stream.firstPts;
    for (std::size_t k = 0; k <= count; ++k) {
      const std::uint64_t pts = stream.firstPts + k * kFrameTicks;
      if (k < count) {
        out.write(kVideoPid, ts::pes(0xE0, pts % kWrap, std::nullopt, stream.units[k].bytes),
                  (pts - 63'000) % kWrap, stream.units[k].key);
      }
      for (; audio < audioEnd && (audio < pts + kFrameTicks || k == count);
           audio += kAudioFrameTicks) {
        out.write(kAudioPid, ts::pes(0xC0, audio % kWrap, std::nullopt,
                                     adtsFrame(random, static_cast<std::size_t>(random.range(60, 400)))));
      }
    }
    const Bytes file = out.take();
    const MpegTsPrepareOutcome prepared =
        prepareMpegTs(std::make_shared<ts::MemoryReader>(file), "duration.ts", {});
    describe << count << " video units from " << stream.firstPts << ", audio "
             << (audioEnd - videoEnd) << " ticks longer";
    if (prepared.asset == nullptr) {
      describe << "; refused: " << prepared.message;
      return false;
    }
    const auto stated = mediaTimeToTicks(prepared.asset->descriptor()->duration,
                                         kTimestampHz, 1, TickRounding::Floor);
    const Walk video = walk(file, std::nullopt, count + 1);
    const AudioWalk sound = walkAudio(file, MediaTime{0, 1}, 100'000);
    if (!stated || video.units.size() != count || sound.pts.empty()) {
      describe << "; read " << video.units.size() << " video, " << sound.pts.size()
               << " audio units " << video.failure << sound.failure;
      return false;
    }
    const std::int64_t origin = prepared.asset->originTick();
    const std::int64_t videoLast = video.units.back().pts + kFrameTicks - origin;
    const std::int64_t audioLast = sound.pts.back() + kAudioFrameTicks - origin;
    describe << "; duration " << *stated << " ticks, video ends " << videoLast
             << ", audio ends " << audioLast;
    return *stated >= videoLast && *stated >= audioLast &&
           *stated <= std::max(videoLast, audioLast) + static_cast<std::int64_t>(kFrameTicks);
  });
}

// A plain H.264 stream: a keyframe every `gop` units, each unit `bytes` long,
// one unit per PES with a PCR. Filler is a constant that emulates no start
// code, so a multi-megabyte stream costs nothing to generate.
Bytes sizedStream(std::size_t count, std::size_t gop, std::size_t bytes) {
  ts::Mux out;
  out.tables(kVideoPid, {{0x1B, kVideoPid}});
  for (std::size_t k = 0; k < count; ++k) {
    const bool key = k % gop == 0;
    Bytes unit;
    if (key) {
      ts::put(unit, {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x1F, 0xAC, 0xD9, 0x40, 0x50, 0x05,
                     0xBB, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03,
                     0x03, 0xC0, 0xF1, 0x83, 0x19, 0x60, 0, 0, 0, 1, 0x68, 0xEF, 0x8F,
                     0xCB, 0, 0, 0, 1, 0x65, 0x88});
    } else {
      ts::put(unit, {0, 0, 0, 1, 0x41, 0x9A});
    }
    unit.resize(std::max(unit.size(), bytes), std::byte{0xAA});
    const std::uint64_t pts = 153'000 + k * kFrameTicks;
    out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, unit), pts - 63'000, key);
  }
  return out.take();
}

// TS-14 (B254 f3a756c): the seek's backoff, which steps back from the PCR
// index point it lands on until it finds a keyframe at or before the target,
// stepped a fixed sixteen index entries. Entries are spaced by bytes, so how
// far back that reached depended on the bitrate: the same clip at a higher
// bitrate fell short of its keyframe and started AFTER its own accurate
// target. Rule: for any GOP length and any bitrate from ~1 KiB to ~300 KiB per
// picture (files from a few KiB to ~20 MiB, so from one index entry to dozens
// between keyframes), an accurate seek to any target plans its decode start
// on the last keyframe at or before the target -- the same one the lowest
// bitrate muxing of that clip plans.
void seekBackoffIsMeasuredInTime() {
  forAll("TS-14 the seek backoff reaches the keyframe at any bitrate", 0xB2A00,
         16, [](Random& random, std::ostream& describe) {
    // Half the cases are the long reach: a high bitrate and a GOP long
    // enough to put 16-40 index entries between the target and its keyframe.
    const bool reach = random.chance(1, 2);
    const auto count = static_cast<std::size_t>(random.range(reach ? 60 : 30, reach ? 80 : 70));
    const auto gop = static_cast<std::size_t>(reach ? random.range(50, 80) : random.range(8, 80));
    const auto bytes = static_cast<std::size_t>(
        reach ? random.range(200 * 1024, 300 * 1024)
              : 1024.0 * std::exp(random.unit() * std::log(300.0)));
    const auto unit = static_cast<std::size_t>(
        random.range(reach ? 45 : 1, static_cast<std::int64_t>(count) - 2));
    const std::size_t key = unit - unit % gop;
    const MediaTime target{static_cast<std::int64_t>(unit * kFrameTicks) +
                               random.range(0, kFrameTicks - 1),
                           kTimestampHz};
    describe << count << " units, GOP " << gop << ", " << bytes
             << " bytes per unit, target in unit " << unit << " (keyframe " << key << ")";
    std::int64_t starts[2]{-1, -1};
    const std::size_t sizes[2] = {bytes, 64};
    for (int i = 0; i < 2; ++i) {
      const MpegTsPrepareOutcome prepared = prepareMpegTs(
          std::make_shared<ts::MemoryReader>(sizedStream(count, gop, sizes[i])),
          "bitrate.ts", {});
      if (prepared.asset == nullptr) {
        describe << "; refused: " << prepared.message;
        return false;
      }
      const MpegTsPlanOutcome plan =
          prepared.asset->planGeneration(target, MediaSeekMode::Accurate);
      if (!plan.plan) {
        describe << "; plan refused: " << plan.message;
        return false;
      }
      const auto ticks = mediaTimeToTicks(plan.plan->actualDecodeStart,
                                          kTimestampHz, 1, TickRounding::Exact);
      starts[i] = ticks ? *ticks : -1;
    }
    describe << "; decode starts at " << starts[0] << " (lowest bitrate " << starts[1]
             << "), keyframe at " << key * kFrameTicks;
    return starts[0] == static_cast<std::int64_t>(key * kFrameTicks) &&
           starts[1] == starts[0];
  });
}

// One E-AC-3 syncframe of `bytes` (even) bytes: 48 kHz, six blocks, stereo,
// bsid 16, with the given strmtyp and substreamid.
Bytes eac3Frame(Random& random, unsigned strmtyp, unsigned substream, std::size_t bytes) {
  const unsigned frmsiz = static_cast<unsigned>(bytes / 2 - 1);
  Bytes frame;
  ts::put(frame, {0x0B, 0x77, (strmtyp << 6) | (substream << 3) | (frmsiz >> 8),
                  frmsiz & 0xFF, (0U << 6) | (3U << 4) | (2U << 1), 16U << 3});
  while (frame.size() < bytes) frame.push_back(static_cast<std::byte>(random.range(1, 0xFE)));
  return frame;
}

// TS-17: a recording that was cut off, or that was still being written, could
// stand still at its end: it "played", its last pictures never came due, and
// Stop, Play Next and Loop never happened. The sound packet that the cut goes
// through is not given to anyone, but the sound was said to last as long as the
// file. Rule: wherever a file is cut, its sound track ends where the sound ends
// that the cursor gives, to one access unit.
void aCutRecordingSaysWhereItsSoundEnds() {
  forAll("TS-17 a cut file says where its sound ends", 0xB2D00, 400, [](Random& random, std::ostream& describe) {
    constexpr std::uint64_t kSoundFrame = 1920;  // 1,024 samples at 48 kHz in ticks
    const Stream stream = makeStream(random);
    const std::uint64_t first = 153'000;
    const std::uint64_t ticks = stream.units.size() * kFrameTicks;
    // The sound, and where each of its access units begins.
    Bytes sound;
    std::vector<std::size_t> begins;
    for (std::uint64_t at = 0; at < ticks; at += kSoundFrame) {
      begins.push_back(sound.size());
      const Bytes frame = adtsFrame(random, static_cast<std::size_t>(random.range(40, 700)));
      sound.insert(sound.end(), frame.begin(), frame.end());
    }
    const bool aligned = random.chance(1, 2);
    ts::Mux out;
    out.tables(kVideoPid, {{0x1B, kVideoPid}, {0x0F, kAudioPid}});
    std::size_t sent = 0;
    for (std::size_t k = 0; k < stream.units.size(); ++k) {
      const std::uint64_t pts = first + k * kFrameTicks;
      out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, stream.units[k].bytes), pts - 63'000, stream.units[k].key);
      // Sound up to this picture, a few access units to a PES.
      while (sent < sound.size()) {
        const auto unit = static_cast<std::size_t>(std::ranges::lower_bound(begins, sent) - begins.begin());
        const auto last = std::min(begins.size(), unit + static_cast<std::size_t>(random.range(1, 6)));
        if (unit >= begins.size() || first + last * kSoundFrame > pts + kFrameTicks) break;
        std::size_t end = last < begins.size() ? begins[last] : sound.size();
        if (!aligned && end < sound.size()) end += static_cast<std::size_t>(random.range(0, 30));
        const Bytes part(sound.begin() + static_cast<std::ptrdiff_t>(sent), sound.begin() + static_cast<std::ptrdiff_t>(end));
        out.write(kAudioPid, ts::pes(0xC0, first + unit * kSoundFrame, std::nullopt, part));
        sent = end;
      }
    }
    Bytes file = out.take();
    file.resize(static_cast<std::size_t>(random.range(static_cast<std::int64_t>(file.size() / 3), static_cast<std::int64_t>(file.size()))));
    if (random.chance(1, 2)) file.resize(file.size() / 188 * 188);
    describe << stream.units.size() << " pictures, cut at " << file.size() << (file.size() % 188 == 0 ? ", a whole packet" : "");
    const MpegTsPrepareOutcome got = prepareMpegTs(std::make_shared<ts::MemoryReader>(std::move(file)), "cut.ts", {});
    if (!got.asset || !got.asset->descriptor()->selectedAudio) return true;  // cut before there was anything
    const auto plan = got.asset->planGeneration({0, kTimestampHz}, MediaSeekMode::Accurate);
    const auto cursor = plan.plan ? got.asset->makeAudioCursor(*plan.plan) : nullptr;
    if (!cursor) return false;
    Bytes given;
    std::int64_t begin = -1;
    while (true) {
      const auto read = cursor->readNext();
      const auto* sample = std::get_if<MpegTsCompressedSample>(&read);
      if (!sample) break;
      if (begin < 0) begin = mediaTimeToTicks(sample->presentationTime, kTimestampHz, 1, TickRounding::Exact).value_or(0);
      given.insert(given.end(), sample->bytes.begin(), sample->bytes.end());
    }
    const auto whole = std::ranges::upper_bound(begins, given.size()) - begins.begin() - 1;
    if (whole <= 0) return true;
    const std::int64_t end = begin + static_cast<std::int64_t>(static_cast<std::uint64_t>(given.size() == sound.size() ? begins.size() : static_cast<std::size_t>(whole)) * kSoundFrame);
    const auto* track = findMediaTrack(*got.asset->descriptor(), *got.asset->descriptor()->selectedAudio);
    const double stated = static_cast<double>(track->duration.value) * kTimestampHz / track->duration.timescale;
    describe << ": the sound is said to end at " << stated << ", and ends at " << end;
    return stated >= static_cast<double>(end) && stated <= static_cast<double>(end + static_cast<std::int64_t>(kSoundFrame));
  });
}

// TS-15 (B123 7cd954f, in part): E-AC-3 dependent-substream and
// extra-programme frames were counted as access units of their own, which
// corrupted the timeline whenever their channel count matched. Rule: the one
// syncframe reader admits an E-AC-3 header exactly when it is independent
// substream 0 (strmtyp 0, substreamid 0) and refuses every other combination
// as UnsupportedSubstream; and a transport stream of stream type 0x87 opens
// with E-AC-3 audio exactly when its first syncframe is that, and otherwise
// refuses as CodecConfiguration. (The per-frame walk the TS media source runs
// over later frames is Objective-C++ and not driven here.)
void eac3AccessUnitsAreIndependentSubstreamZero() {
  forAll("TS-15 only independent E-AC-3 substream 0 is an access unit", 0xB2B00,
         300, [](Random& random, std::ostream& describe) {
    const auto strmtyp = static_cast<unsigned>(random.chance(1, 2) ? 0 : random.range(1, 3));
    const auto substream = static_cast<unsigned>(random.chance(1, 2) ? 0 : random.range(1, 7));
    const bool independent = strmtyp == 0 && substream == 0;
    const std::size_t size = 2 * static_cast<std::size_t>(random.range(64, 900));
    const Bytes header = eac3Frame(random, strmtyp, substream, size);
    wam::media::codec::Ac3SyncFrame frame{};
    const auto read = wam::media::codec::readAc3SyncframeHeader(header, frame);
    describe << "strmtyp " << strmtyp << " substreamid " << substream << ", "
             << size << " bytes -> reader " << static_cast<int>(read);
    if (independent ? (read != wam::media::codec::Ac3AdmissionError::None ||
                       frame.frameBytes != size || frame.samplesPerFrame != 1536)
                    : read != wam::media::codec::Ac3AdmissionError::UnsupportedSubstream) {
      return false;
    }
    ts::Mux out;
    out.tables(kVideoPid, {{0x1B, kVideoPid}, {0x87, kAudioPid}});
    const AccessUnit key = makeAccessUnit(random, true, true);
    for (std::uint64_t k = 0; k < 20; ++k) {
      const std::uint64_t pts = 153'000 + k * kFrameTicks;
      out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, key.bytes), pts - 63'000, true);
      out.write(kAudioPid, ts::pes(0xBD, pts, std::nullopt, eac3Frame(random, strmtyp, substream, size)));
    }
    const MpegTsPrepareOutcome got = prepareMpegTs(
        std::make_shared<ts::MemoryReader>(out.take()), "eac3.ts", {});
    describe << "; prepare " << static_cast<int>(got.error) << ' ' << got.message;
    if (independent) {
      return got.asset != nullptr && got.asset->descriptor()->selectedAudio == kAudioPid;
    }
    return got.asset == nullptr && got.error == MediaRefusalClass::CodecConfiguration;
  });
}

// TS-16 (B181 46f97cc): a DTS core-plus-extension (DTS-HD) packet would have
// been decoded as its core alone. Rule: for any DTS core header and any packet
// length, the software packet gate admits the packet exactly when it is the
// supported core shape (512 samples, the admitted rate, the fixed header
// bits) AND exactly the core's stated byte count; a packet longer than its
// core -- one carrying an extension -- or shorter is never admitted.
void dtsExtensionIsNeverDecodedAsCore() {
  forAll("TS-16 a DTS packet with bytes beyond its core is refused", 0xB2C00, 6000,
         [](Random& random, std::ostream& describe) {
    const unsigned blocks = random.chance(3, 4) ? 15U : static_cast<unsigned>(random.range(0, 127));
    const unsigned fsize = static_cast<unsigned>(random.range(95, 16383));
    const unsigned rate = random.chance(3, 4) ? 13U : static_cast<unsigned>(random.range(0, 15));
    const unsigned flags = random.chance(7, 8) ? 0x7CU : static_cast<unsigned>(random.range(0, 31)) << 2;
    Bytes header;
    ts::put(header, {0x7F, 0xFE, 0x80, 0x01, 0x80U | flags | (blocks >> 6),
                     ((blocks & 0x3FU) << 2) | (fsize >> 12), (fsize >> 4) & 0xFFU,
                     (fsize & 0xFU) << 4, rate << 2, 0});
    const std::uint64_t core = fsize + 1U;
    const int shape = static_cast<int>(random.range(0, 2));
    const std::uint64_t packet = shape == 0   ? core
                                 : shape == 1 ? core + static_cast<std::uint64_t>(random.range(1, 8192))
                                              : core - static_cast<std::uint64_t>(random.range(1, 85));
    const auto facts = inspectSoftwareAudioPacket(MediaCodec::Dts, header, packet);
    const bool want = packet == core && blocks == 15 && rate == 13 && flags == 0x7C;
    describe << "blocks code " << blocks << " core " << core << " bytes, packet " << packet
             << ", rate code " << rate << ", flags " << flags << " -> " << facts.has_value()
             << ", model " << want;
    return facts.has_value() == want && (!want || (facts->frames == 512 && facts->majorSync));
  });
}

// TS-08 (B131): the routing probe used its own three-sync check, so a file
// whose first bytes repeated 0x47 at three strides routed to the TS demuxer
// that then disagreed, and sync runs at a non-zero start were missed. Rule:
// for any probe window holding a run of sync bytes at any stride (188, 192,
// 204) from any first offset within one stride, possibly broken, among bytes
// that are never 0x47, framing is detected exactly when the window holds at
// least two whole packets and every packet boundary in view among the first
// ten carries its sync -- at that offset and stride; and container routing
// picks the TS demuxer exactly then.
void tsFramingIsOneRuleForRoutingAndDemux() {
  forAll("TS-08 TS framing is one rule for routing and the demuxer", 0x7808,
         4000, [](Random& random, std::ostream& describe) {
    constexpr std::uint32_t kStrides[] = {188, 192, 204};
    const std::uint32_t stride = random.pick(kStrides);
    const auto start = static_cast<std::size_t>(
        random.chance(1, 3) ? 0 : random.range(0, stride - 1));
    const auto length = static_cast<std::size_t>(
        random.range(static_cast<std::int64_t>(start) + 1, start + 14 * stride));
    Bytes probe(length);
    for (std::byte& value : probe) {
      value = static_cast<std::byte>(random.range(0, 0x45));  // never 0x47
    }
    const std::size_t packets = (length - start) / stride + ((length - start) % stride != 0);
    const auto broken = random.chance(1, 3)
                            ? static_cast<std::size_t>(random.range(1, 12))
                            : std::size_t{1000};
    std::size_t run = 0;  // syncs from the start until the first gap
    for (std::size_t k = 0; k < packets; ++k) {
      if (k == broken) {
        continue;
      }
      probe[start + k * stride] = std::byte{0x47};
      if (run == k) {
        ++run;
      }
    }
    const std::size_t holds = (length - start) / stride;
    const std::size_t required = std::min<std::size_t>(10, holds);
    // Every packet boundary in view (a partial last packet included) among
    // the first ten must carry its sync.
    const bool want = required >= 2 && run >= std::min<std::size_t>(10, packets);
    MpegTsFraming framing;
    const bool found = detectMpegTsFraming(probe, probe.size(), framing);
    const auto routed = containerBackendForBytes(probe, "probe.bin");
    describe << "stride " << stride << " from " << start << ", " << length
             << " bytes, gap at " << broken << " -> " << found << " (at "
             << framing.firstSyncOffset << "/" << framing.packetStride
             << "), routed " << static_cast<int>(routed) << ", model " << want;
    if (found != want ||
        (routed == MediaSourceBackendKind::MpegTs) != want) {
      return false;
    }
    return !want || (framing.firstSyncOffset == start && framing.packetStride == stride);
  });
}

// TS-09 (B218, B133 in part): .m2t and .mpegts did not reach the MPEG-TS
// backend because several routing tables disagreed. Rule: every transport
// stream suffix (.ts .m2ts .mts .m2t .mpegts), in any letter case and after
// any stem, routes to the MPEG-TS demuxer; every other row of the one
// extension table routes to its own backend the same way; and a suffix not in
// the table routes nowhere.
void everyTransportSuffixRoutesToTheDemuxer() {
  forAll("TS-09 every transport-stream suffix routes to the TS demuxer", 0x7809,
         4000, [](Random& random, std::ostream& describe) {
    std::string stem;
    const auto stemLength = random.range(1, 12);
    for (std::int64_t index = 0; index < stemLength; ++index) {
      stem.push_back(static_cast<char>(random.chance(1, 8) ? '.' : random.range('a', 'z')));
    }
    if (stem.back() == '.') {
      stem.back() = 'x';
    }
    constexpr std::string_view kTransport[] = {".ts", ".m2ts", ".mts", ".m2t", ".mpegts"};
    const bool transport = random.chance(1, 2);
    const bool unknown = !transport && random.chance(1, 6);
    std::string extension;
    std::optional<MediaSourceBackendKind> want;
    if (transport) {
      extension = std::string(random.pick(kTransport));
      want = MediaSourceBackendKind::MpegTs;
    } else if (unknown) {
      extension = ".zz" + std::to_string(random.range(0, 99));
    } else {
      const auto& row = kMediaFileExtensions[random.range(
          0, static_cast<std::int64_t>(std::size(kMediaFileExtensions)) - 1)];
      extension = std::string(row.extension);
      want = row.backend;
    }
    for (char& character : extension) {
      if (random.chance(1, 2) && character >= 'a' && character <= 'z') {
        character = static_cast<char>(character - 'a' + 'A');
      }
    }
    const std::string name = stem + extension;
    const auto got = containerBackendForExtension(name);
    describe << name << " -> " << (got ? static_cast<int>(*got) : -1)
             << ", want " << (want ? static_cast<int>(*want) : -1);
    return got == want;
  });
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--known-failures") {
    seeksPastTheTimestampWrapKeepTheTimeline();
    return failures != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  if (argc == 2 && std::string(argv[1]) == "--known-failure-audio") {
    forAll("NEW-2 an audio seek past the 33-bit wrap keeps the timeline",
           0x9101, 100, [](Random& random, std::ostream& describe) {
             return audioSeekKeepsTheTimeline(random, describe, true);
           });
    return failures != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  forAll("TS-05 an audio seek reads units of the origin walk", 0x7505, 100,
         [](Random& random, std::ostream& describe) {
           return audioSeekKeepsTheTimeline(random, describe, false);
         });
  accessUnitsSurviveAnyPesCut();
  seeksStartOnTheTargetKeyframeUnlessItIsTheLastUnit();
  tsFramingIsOneRuleForRoutingAndDemux();
  everyTransportSuffixRoutesToTheDemuxer();
  everyDroppedSoundtrackIsNamed();
  mpeg2SeeksStartOnASequenceHeader();
  durationCoversEverySample();
  aCutRecordingSaysWhereItsSoundEnds();
  seekBackoffIsMeasuredInTime();
  eac3AccessUnitsAreIndependentSubstreamZero();
  dtsExtensionIsNeverDecodedAsCore();
  if (failures != 0) {
    std::cerr << failures << " MPEG-TS bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "MPEG-TS bug properties hold\n";
  return EXIT_SUCCESS;
}
