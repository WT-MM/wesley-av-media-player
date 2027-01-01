// Every packet of a fragmented MP4 as its tables give it, or of an FLV as its
// tags do, against libavformat's own reading of the whole file: times, sizes, flags, priming and bytes, from
// the start and after seeks.
//   <file> tables|whole     whether the tables may be enough for this file
//   <file> damaged <count>  the same for copies with changed headers
#include "media/libavformat_cursor.hpp"
#include "support/expect.hpp"
#include "support/property.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using namespace wam::media;
using Cursor = LibavformatCursor;
using wam::test::Random;

struct Seen {
  Cursor::Packet packet;
  std::vector<std::byte> bytes;
};
Cursor::Read next(Cursor& cursor, Seen& seen, std::string& error) {
  const auto read = cursor.read(seen.packet, error);
  seen.bytes.assign(seen.packet.bytes.begin(), seen.packet.bytes.end());
  seen.packet.bytes = {};
  return read;
}
std::vector<Seen> all(Cursor& cursor, unsigned stream) {
  std::vector<Seen> result;
  std::string error;
  for (Seen seen; next(cursor, seen, error) == Cursor::Read::Packet;)
    if (seen.packet.stream == stream) result.push_back(seen);
  return result;
}
// `fewerKeys`: what a damaged container no longer calls a key frame is one to
// libavformat still, which asks H.264 itself. Never the other way round.
bool same(const Cursor::Packet& a, const Cursor::Packet& b, bool fewerKeys) {
  const auto time = [](MediaTime x, MediaTime y) {
    return x.valid() == y.valid() && (!x.valid() || (x.value == y.value && x.timescale == y.timescale));
  };
  return a.stream == b.stream && time(a.pts, b.pts) && time(a.dts, b.dts) &&
         time(a.duration, b.duration) && a.size == b.size && (a.key == b.key || (fewerKeys && b.key)) &&
         a.corrupt == b.corrupt && a.skipStart == b.skipStart && a.skipEnd == b.skipEnd;
}
void describe(const char* what, std::size_t index, const Cursor::Packet& a, const Cursor::Packet& b) {
  for (const auto* p : {&a, &b})
    std::printf("%s %zu: stream %u pts %lld/%d dts %lld/%d for %lld/%d, %zu bytes, key %d, skip %u+%u\n",
                what, index, p->stream, static_cast<long long>(p->pts.value), p->pts.timescale,
                 static_cast<long long>(p->dts.value), p->dts.timescale,
                 static_cast<long long>(p->duration.value), p->duration.timescale, p->size, p->key,
                 p->skipStart, p->skipEnd);
}

enum class Verdict { Tables, LeftToLibavformat, Different, Unreadable };

Verdict compare(const std::filesystem::path& path, bool fewerKeys = false) {
  const auto different = [](const char* what) {
    std::printf("different: %s\n", what);
    return Verdict::Different;
  };
  std::string error;
  Cursor probe;
  std::optional<unsigned> video, audio;
  if (probe.open(path, CancellationToken{}, error)) {
    for (unsigned i = 0; i < probe.streamCount(); ++i) {
      if (probe.stream(i).video && !video) video = i;
      if (probe.stream(i).audio && !audio) audio = i;
    }
  }
  if (!video && !audio) return Verdict::Unreadable;
  const unsigned stream = video ? *video : *audio;

  Cursor scan;
  if (!scan.open(path, CancellationToken{}, error, nullptr, true))
    return different("libavformat opens it only with its index");
  scan.beginScan(stream, audio);
  std::vector<Seen> scanned;
  Seen seen;
  while (next(scan, seen, error) == Cursor::Read::Packet) scanned.push_back(seen);
  const auto fragments = scan.takeFragments();
  // Either the tables were never tried, or they say that the file has to be
  // read again.
  if (error.empty() || scan.needsLibavformat()) {
    if (!fragments) return Verdict::LeftToLibavformat;
  } else {
    Cursor whole;
    std::string same;
    if (!whole.open(path, CancellationToken{}, same)) return different("only libavformat cannot open it");
    whole.keepOnly(stream, audio);
    while (next(whole, seen, same) == Cursor::Read::Packet) {}
    return same == error ? Verdict::LeftToLibavformat : different(error.c_str());
  }

  for (const auto index : {std::optional(stream), audio}) {
    if (!index) continue;
    Cursor whole;
    if (!whole.open(path, CancellationToken{}, error)) return different("libavformat cannot open it again");
    whole.keepOnly(*index);
    const auto expected = all(whole, *index);
    std::vector<Seen> own;
    for (const auto& packet : scanned)
      if (packet.packet.stream == *index) own.push_back(packet);
    Cursor play;
    if (!play.open(path, CancellationToken{}, *fragments, *index, error)) return different("no cursor for it");
    const auto played = all(play, *index);
    if (own.size() != expected.size() || played.size() != expected.size()) {
      std::printf("stream %u: %zu packets scanned, %zu played, %zu expected\n", *index, own.size(),
                  played.size(), expected.size());
      return different("the number of packets");
    }
    for (std::size_t i = 0; i < expected.size(); ++i) {
      if (!same(own[i].packet, expected[i].packet, fewerKeys)) {
        describe("scan", i, own[i].packet, expected[i].packet);
        return different("a scanned packet");
      }
      if (!same(played[i].packet, expected[i].packet, fewerKeys) || played[i].bytes != expected[i].bytes) {
        describe("play", i, played[i].packet, expected[i].packet);
        return different("a played packet or its bytes");
      }
    }
    // A seek lands on the last key packet shown at or before the target, and
    // goes on from there as before.
    for (std::size_t i = 0; i <= expected.size(); i += 1 + expected.size() / 97) {
      const auto target = i == expected.size() ? MediaTime{1'000'000, 1} : expected[i].packet.pts;
      if (target.value < 0) continue;
      if (!play.seek(*index, target, error)) return different("a seek fails");
      std::size_t want = 0;
      for (std::size_t k = 0; k < expected.size(); ++k)
        if (own[k].packet.key &&
            compareMediaTime(expected[k].packet.pts, target) != MediaTimeOrder::Greater)
          want = k;
      for (std::size_t k = want; k < std::min(want + 3, expected.size()); ++k) {
        if (next(play, seen, error) != Cursor::Read::Packet || !same(seen.packet, expected[k].packet, fewerKeys) ||
            seen.bytes != expected[k].bytes) {
          describe("seek", k, seen.packet, expected[k].packet);
          return different("a packet after a seek");
        }
      }
    }
  }
  return Verdict::Tables;
}

// The same with a few bytes of the headers changed, the media left alone: what
// the tables accept must still be what libavformat reads.
int damaged(const std::filesystem::path& path, int count) {
  std::ifstream file(path, std::ios::binary);
  const std::vector<char> good{std::istreambuf_iterator<char>(file), {}};
  std::vector<std::size_t> places;
  const auto number = [&](std::size_t at, int bytes) {
    std::size_t value = 0;
    for (; bytes > 0; --bytes) value = value << 8U | static_cast<unsigned char>(good[at++]);
    return value;
  };
  const bool flv = std::memcmp(good.data(), "FLV", 3) == 0;
  // An FLV's tags: the header, what says which packet it is, and the size after.
  for (std::size_t at = 13; flv && at + 15 <= good.size(); at += number(at + 1, 3) + 15)
    for (std::size_t i = at - 4; i < std::min(at + 16, good.size()); ++i) places.push_back(i);
  for (std::size_t at = 0; !flv && at + 8 <= good.size();) {
    const std::size_t size = number(at, 4);
    const bool media = std::memcmp(good.data() + at + 4, "mdat", 4) == 0;
    for (std::size_t i = at; i < at + (media ? 8 : size); ++i) places.push_back(i);
    at += size;
  }
  const auto copy = path.parent_path() / ("damaged-" + std::to_string(getpid()) + path.extension().string());
  int seen[4]{};
  for (int n = 0; n < count; ++n) {
    Random random(static_cast<std::uint64_t>(n));
    auto bytes = good;
    for (auto changes = random.range(1, 3); changes > 0; --changes) {
      auto& byte = bytes[places[static_cast<std::size_t>(random.range(0, static_cast<std::int64_t>(places.size()) - 1))]];
      byte = random.chance(1, 2) ? static_cast<char>(byte ^ (1 << random.range(0, 7)))
                                 : static_cast<char>(random.range(0, 255));
    }
    std::ofstream(copy, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const auto verdict = compare(copy, true);
    ++seen[static_cast<int>(verdict)];
    if (verdict == Verdict::Different) std::printf("  with seed %d\n", n);
  }
  std::filesystem::remove(copy);
  std::printf("%d read from the tables, %d left to libavformat, %d unreadable, %d different\n", seen[0],
              seen[1], seen[3], seen[2]);
  return seen[2] == 0 && seen[0] != 0 ? 0 : 1;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 4) {
    static_cast<void>(std::freopen("/dev/null", "w", stderr));  // FFmpeg comments on each
    return damaged(argv[1], std::atoi(argv[3]));
  }
  REQUIRE(argc == 3);
  const auto verdict = compare(argv[1]);
  EXPECT(verdict == (std::strcmp(argv[2], "tables") == 0 ? Verdict::Tables : Verdict::LeftToLibavformat));
  return failures == 0 ? 0 : 1;
}
