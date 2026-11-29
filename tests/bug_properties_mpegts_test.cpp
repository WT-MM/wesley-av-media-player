// Property tests for fixed MPEG-TS demuxer bugs. Ledger: docs/bug-properties.md.

#include "media/mpegts_demuxer.hpp"

#include "support/property.hpp"
#include "support/ts_builder.hpp"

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
constexpr std::uint64_t kFirstPts = 153'000;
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
    putBody(random, unit.bytes, static_cast<std::size_t>(random.range(4, 60)));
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
  std::vector<AccessUnit> units;
  std::vector<std::size_t> starts;  // of each unit in the elementary stream
  Bytes elementary;
};

Stream makeStream(Random& random) {
  Stream stream;
  const int count = static_cast<int>(random.range(12, 40));
  int untilKey = 0;
  for (int i = 0; i < count; ++i) {
    const bool key = untilKey == 0;
    untilKey = key ? static_cast<int>(random.range(3, 9)) : untilKey - 1;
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
      const std::uint64_t pts = kFirstPts + k * kFrameTicks;
      out.write(kVideoPid, ts::pes(0xE0, pts, std::nullopt, body),
                pts - 63'000, stream.units[k].key);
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
    unit.bytes.resize(sample->payloadBytes);
    if (!prepared.asset->copyAccessUnit(*sample, unit.bytes)) {
      result.failure = "copyAccessUnit failed";
      break;
    }
    result.units.push_back(std::move(unit));
  }
  return result;
}

// TS-01 (a52f95c, #46): the demuxer emitted one video sample per PES, so a
// mux whose PES packets end mid-picture handed the decoder half pictures.
// Rule: wherever the PES boundaries fall, the access units read back -- bytes,
// timestamps, keyframe verdicts -- are the ones that were muxed; from the
// origin and after any seek.
void accessUnitsSurviveAnyPesCut() {
  forAll("TS-01 access units are independent of PES boundaries", 0x7501, 150,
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

    std::optional<MediaTime> target;
    std::size_t limit = count + 1;
    std::vector<Unit> want;
    if (random.chance(1, 2)) {
      const auto unit = static_cast<std::size_t>(
          random.range(0, static_cast<std::int64_t>(count) - 1));
      // Rebased time: the first timestamp is the origin.
      target = MediaTime{static_cast<std::int64_t>(unit * kFrameTicks) +
                             random.range(0, kFrameTicks - 1),
                         kTimestampHz};
      limit = 4;
      describe << "; seek into unit " << unit;
      // An accurate seek starts decoding at the last keyframe at or before it.
      std::size_t key = unit;
      while (!stream.units[key].key) {
        --key;
      }
      for (std::size_t i = key; i < count && want.size() < limit; ++i) {
        want.push_back({static_cast<std::int64_t>(kFirstPts + i * kFrameTicks),
                        stream.units[i].key, stream.units[i].key,
                        stream.units[i].bytes});
      }
    } else {
      for (std::size_t i = 0; i < count; ++i) {
        want.push_back({static_cast<std::int64_t>(kFirstPts + i * kFrameTicks),
                        stream.units[i].key, stream.units[i].key,
                        stream.units[i].bytes});
      }
    }
    const Walk got = walk(mux(stream, cuts), target, limit);
    if (got.units == want) {
      return true;
    }
    std::size_t same = 0;
    while (same < got.units.size() && same < want.size() &&
           got.units[same] == want[same]) {
      ++same;
    }
    describe << "; read " << got.units.size() << " of " << want.size()
             << " units, first difference at " << same << ' ' << got.failure;
    return false;
  });
}

}  // namespace

int main() {
  accessUnitsSurviveAnyPesCut();
  if (failures != 0) {
    std::cerr << failures << " MPEG-TS bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "MPEG-TS bug properties hold\n";
  return EXIT_SUCCESS;
}
