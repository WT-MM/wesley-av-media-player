// check <implementation>...      every implementation against the oracle
//
// Exit status 0: no difference, and the oracle itself was proven: it gives back
// what the generator put in, and each of its rules is missed when it is broken.
#include "../harness/harness.hpp"
#include "damage.hpp"
#include "reference.hpp"
#include "seam.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>

namespace {

using namespace tsr;
using trial::Stream;

std::uint64_t digest(std::span<const std::byte> bytes) {
  std::uint64_t hash = bytes.size() * 0x9E3779B97F4A7C15ULL;
  for (; bytes.size() >= 8; bytes = bytes.subspan(8)) {
    std::uint64_t word = 0;
    std::memcpy(&word, bytes.data(), 8);
    hash = (hash ^ word) * 0xFF51AFD7ED558CCDULL;
    hash ^= hash >> 32U;
  }
  for (const std::byte byte : bytes) hash = (hash ^ std::to_integer<std::uint64_t>(byte)) * 0x100000001B3ULL;
  return hash;
}

constexpr std::uint64_t kNoTime{0x7FFF'FFFF'FFFF'FFFFULL};

std::uint64_t ticks(MediaTime time) {
  if (!time.valid()) return kNoTime;
  const auto value = mediaTimeToTicks(time, ts::kTimestampHz, 1, TickRounding::Exact);
  return value ? static_cast<std::uint64_t>(*value) : kNoTime - 1;
}

void say(Stream& stream, std::uint64_t pts, std::uint64_t dts, bool key, bool cold, bool missing, std::span<const std::byte> bytes) {
  for (const std::uint64_t word : {pts, dts, std::uint64_t{missing} << 2U | std::uint64_t{key} << 1U | std::uint64_t{cold}, std::uint64_t{bytes.size()}, digest(bytes)}) stream.word(word);
  stream.close();
}

// The bytes under test as the app reads them, with the harness' faults.
class Bytesource final : public SeekableByteReader {
 public:
  explicit Bytesource(std::span<const std::byte> bytes, trial::Faults faults = {}) : memory_(bytes), reader(memory_, faults) {}
  std::uint64_t size() const noexcept override { return memory_.size(); }
  bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    return reader.read(offset, into.data(), into.size()) == static_cast<std::int64_t>(into.size());
  }
  CancellationToken token() const {
    return {&reader, [](const void* self) noexcept { return static_cast<const trial::Reader*>(self)->cancelRaised; }};
  }

 private:
  trial::MemorySource memory_;

 public:
  trial::Reader reader;
};

struct Case {
  std::string name;
  Recipe recipe;
  Bytes file;
  std::vector<MediaTime> targets;
};

struct Lists {
  std::vector<RefUnit> video;
  std::vector<RefUnit> audio;
  std::int64_t origin{0};  // the first time stamp of either
  MediaCodec codec{};
  int broken{0};
};

Lists listsOf(const Case& test, int broken = 0) {
  const Reference reference(test.file, broken);
  Lists lists;
  const MediaCodec codec = test.recipe.codec;
  lists.video = codec == MediaCodec::Mpeg2Video ? reference.pesUnits(Film::kVideoPid, true) : reference.pictures(Film::kVideoPid, codec);
  lists.audio = reference.pesUnits(Film::kAudioPid, false);
  lists.origin = INT64_MAX;
  lists.codec = codec;
  lists.broken = broken;
  for (const std::uint16_t pid : {Film::kVideoPid, Film::kAudioPid}) {
    for (const auto& pes : reference.pesOf(pid)) {
      if (!pes.good || !pes.pts) continue;
      lists.origin = std::min(lists.origin, *pes.pts);
      break;
    }
  }
  return lists;
}

struct Opened {
  std::shared_ptr<Bytesource> bytes;
  std::unique_ptr<Asset> asset;
};

Opened openCase(Implementation& who, std::span<const std::byte> file, trial::Faults faults = {}) {
  Opened opened;
  opened.bytes = std::make_shared<Bytesource>(file, faults);
  MediaRefusalClass error{};
  std::string message;
  opened.asset = who.open(opened.bytes, opened.bytes->token(), error, message);
  return opened;
}

// What both lanes say, pulled in the order in which the app pulls them.
struct Said {
  Stream lanes[2];
  std::string broken;
};

Said play(Lanes& lanes, CancellationToken token, trial::Reader& reader, std::size_t limit) {
  Said said;
  std::uint64_t order[2]{};
  bool ended[2]{};
  std::size_t taken = 0;
  int tries = 0;
  while (!(ended[0] && ended[1]) && taken < limit) {
    const bool video = ended[0] || (!ended[1] && static_cast<std::int64_t>(order[1]) <= static_cast<std::int64_t>(order[0]));
    Unit unit;
    switch (lanes.next(video, unit, token)) {
      case Got::Unit: {
        say(said.lanes[video ? 1 : 0], ticks(unit.presentation), video ? ticks(unit.decode) : 0, unit.keyFrame, unit.cold, unit.referenceMissing, unit.bytes);
        if (const auto at = ticks(unit.decode); at < kNoTime - 1) order[video ? 1 : 0] = at;
        ++taken;
        tries = 0;
        break;
      }
      case Got::End: ended[video ? 1 : 0] = true; break;
      case Got::Cancelled:
      case Got::Failed:
        // Every call may be made again, and goes on as if nothing had been.
        if (++tries > 3) {
          said.broken = "fails again and again: " + lanes.message;
          return said;
        }
        reader.cancelRaised = false;
        reader.settle();
    }
  }
  return said;
}

// The units from which a seek may play: one, unless the clock steps back. Cold,
// not after the target, and the next cold one is. Else the first after it.
std::vector<std::size_t> landings(const std::vector<RefUnit>& video, std::int64_t target, MediaSeekMode mode) {
  std::vector<std::size_t> cold;
  for (std::size_t i = 0; i < video.size(); ++i) if (video[i].cold && video[i].pts) cold.push_back(i);
  const auto time = [&](std::size_t n) { return *video[cold[n]].pts; };
  std::vector<std::size_t> all;
  for (std::size_t n = 0; n < cold.size(); ++n) {
    const bool last = n + 1 == cold.size();
    if (time(n) > target || (!last && time(n + 1) <= target && time(n + 1) > time(n))) continue;
    const bool nearer = mode == MediaSeekMode::KeyFrame && !last && time(n + 1) > target && time(n + 1) - target < target - time(n);
    all.push_back(cold[nearer ? n + 1 : n]);
  }
  if (all.empty() && !cold.empty()) all.push_back(cold[0]);
  return all;
}

Said expected(const Lists& lists, std::size_t from) {
  const std::int64_t origin = lists.origin;
  Said said;
  for (const RefUnit& unit : Reference::given(std::span(lists.video).subspan(from), lists.codec, lists.broken)) {
    say(said.lanes[1], unit.pts ? static_cast<std::uint64_t>(*unit.pts - origin) : kNoTime, static_cast<std::uint64_t>(unit.dts - origin), unit.key, unit.cold, unit.referenceMissing, unit.bytes);
  }
  for (const RefUnit& unit : lists.audio) {
    if (unit.pes >= lists.video[from].pes) say(said.lanes[0], unit.pts ? static_cast<std::uint64_t>(*unit.pts - origin) : kNoTime, 0, true, true, false, unit.bytes);
  }
  return said;
}

std::string compare(const Said& want, const Said& got) {
  if (!got.broken.empty()) return got.broken;
  for (const int lane : {1, 0}) {
    if (auto found = trial::difference(want.lanes[lane], got.lanes[lane], trial::Match::Exact, 1); !found.empty()) return (lane == 1 ? "video: " : "sound: ") + found;
  }
  return {};
}

struct Result {
  std::size_t runs{0};
  std::size_t refused{0};
  std::map<std::string, std::pair<std::size_t, std::string>> differences;  // by damage
};

void check(Implementation& who, const Case& test, const std::string& damage, const Lists& lists, Result& result) {
  auto opened = openCase(who, test.file);
  if (!opened.asset) {
    ++result.refused;
    return;
  }
  const auto note = [&](const std::string& what, const std::string& text) {
    auto& [count, first] = result.differences[damage];
    if (count++ == 0) first = test.name + ", " + what + ": " + text;
  };
  for (const MediaTime target : test.targets) {
    for (const auto mode : {MediaSeekMode::Accurate, MediaSeekMode::KeyFrame}) {
      ++result.runs;
      const std::string what = "seek to " + std::to_string(ticks(target)) + (mode == MediaSeekMode::KeyFrame ? "k" : "");
      const auto starts = landings(lists.video, static_cast<std::int64_t>(ticks(target)) + lists.origin, mode);
      auto lanes = opened.asset->seek(target, mode, {});
      if (!lanes) {
        if (!starts.empty()) note(what, "refused: " + opened.asset->message);
        continue;
      }
      const Said got = play(*lanes, {}, opened.bytes->reader, SIZE_MAX);
      std::string found = starts.empty() ? "not refused" : "";
      for (const std::size_t start : starts) {
        found = compare(expected(lists, start), got);
        if (found.empty()) break;
      }
      if (!found.empty()) note(what, found);
    }
  }
}

// One read fails, or the caller stops during it: for every read there is.
void checkFaults(Implementation& who, const Case& test, Result& result) {
  const auto whole = [&](trial::Faults faults, std::uint64_t& reads) -> std::pair<Said, bool> {
    auto opened = openCase(who, test.file, faults);
    if (!opened.asset) return {Said{}, false};
    std::unique_ptr<Lanes> lanes;
    for (int i = 0; i < 3 && !lanes; ++i) {
      if (i > 0) opened.bytes->reader.cancelRaised = false;
      lanes = opened.asset->seek(test.targets[1], MediaSeekMode::Accurate, opened.bytes->token());
    }
    if (!lanes) return {Said{}, false};
    auto said = play(*lanes, opened.bytes->token(), opened.bytes->reader, SIZE_MAX);
    reads = opened.bytes->reader.reads;
    if (said.broken.empty()) said.broken = opened.bytes->reader.broken;
    return {said, true};
  };
  std::uint64_t reads = 0;
  std::uint64_t ignored = 0;
  const Said want = whole({}, reads).first;
  for (std::uint64_t at = 0; at < reads; ++at) {
    for (const bool cancel : {false, true}) {
      trial::Faults faults;
      (cancel ? faults.cancelAt : faults.failOnce) = at;
      const auto [got, opened] = whole(faults, ignored);
      ++result.runs;
      if (!opened) continue;  // the open or the seek said so, which is an answer
      if (const auto found = compare(want, got); !found.empty()) {
        auto& [count, first] = result.differences[cancel ? "stopped during a read" : "a read that fails once"];
        if (count++ == 0) first = test.name + ", read " + std::to_string(at) + ": " + found;
      }
    }
  }
}

// A recording that is still being written, one that is cut short, and one that
// something else writes to.
void checkFile(Implementation& who, const Case& test, const std::string& scratch, Result& result) {
  enum { Grows, Shrinks, Changes };
  for (const int kind : {Grows, Shrinks, Changes}) {
    std::ofstream(scratch, std::ios::binary).write(reinterpret_cast<const char*>(test.file.data()), static_cast<std::streamsize>(test.file.size()));
    MediaRefusalClass error{};
    std::string message;
    auto asset = who.open(scratch, error, message);
    auto lanes = asset ? asset->seek(test.targets[1], MediaSeekMode::Accurate, {}) : nullptr;
    std::string found = lanes ? "" : "does not open: " + message;
    ::usleep(2000);
    if (kind == Grows) {
      std::ofstream(scratch, std::ios::binary | std::ios::app).write(reinterpret_cast<const char*>(test.file.data()), 50'000);
    } else if (kind == Shrinks) {
      if (::truncate(scratch.c_str(), static_cast<off_t>(test.file.size() / 2)) != 0) found = "truncate";
    } else {
      std::fstream(scratch, std::ios::binary | std::ios::in | std::ios::out).write("x", 1);
    }
    ++result.runs;
    Unit unit;
    if (found.empty() && kind != Grows && (lanes->next(true, unit, {}) != Got::Failed || lanes->error != MediaRefusalClass::FileChanged)) found = "not noticed by the next unit";
    if (found.empty() && kind == Grows) {
      const auto opened = openCase(who, test.file);
      const auto whole = opened.asset->seek(test.targets[1], MediaSeekMode::Accurate, {});
      found = compare(play(*whole, {}, opened.bytes->reader, SIZE_MAX), play(*lanes, {}, opened.bytes->reader, SIZE_MAX));
    }
    if (!found.empty()) result.differences[std::array{"a file that grows", "a file that shrinks", "a file that changes"}[static_cast<std::size_t>(kind)]] = {1, test.name + ": " + found};
  }
  ::unlink(scratch.c_str());
}

std::vector<Case> cases(const Damage& damage, std::uint64_t seed) {
  std::vector<Case> all;
  const MediaCodec codecs[]{MediaCodec::H264, MediaCodec::Hevc, MediaCodec::Mpeg2Video};
  for (unsigned i = 0; i < 18; ++i) {
    Random random(seed * 1000 + i);
    Case test;
    Recipe& recipe = test.recipe;
    recipe.seed = seed * 100 + i;
    recipe.seconds = 3;
    recipe.megabits = 0.3 + static_cast<double>(random.below(8)) / 10;
    recipe.gop = 13;
    recipe.codec = codecs[i % 3];
    recipe.stride = std::array{188U, 192U, 204U}[i / 3 % 3];
    recipe.slices = 1 + static_cast<unsigned>(random.below(4));
    recipe.programs = random.chance(1, 3) ? 3 : 1;
    recipe.audioAligned = random.chance(1, 2);
    recipe.pesPerUnit = recipe.codec == MediaCodec::Mpeg2Video || i >= 9;
    recipe.delimiters = random.chance(1, 2);
    recipe.splitHeaders = damage.splitHeaders;
    recipe.openGops = recipe.codec == MediaCodec::H264 && random.chance(1, 2);
    recipe.setsOnce = random.chance(1, 3);
    recipe.audioLate = random.chance(1, 3) ? static_cast<double>(random.below(28)) / 10 : 0;
    if (random.chance(1, 4)) recipe.firstPts = kWrap - random.below(2 * kClock);
    Film film(recipe);
    if (damage.jump != 0) jump(film, damage.jump);
    test.file = std::move(film.file);
    Random chance(seed * 77 + i);
    damage.apply(test.file, recipe.stride, chance);
    test.name = std::string(std::array{"H.264", "HEVC", "MPEG-2"}[i % 3]) + "/" + std::to_string(recipe.stride) + " #" + std::to_string(seed) + "." + std::to_string(i);
    test.targets = {MediaTime{0, 1}, MediaTime{static_cast<std::int64_t>(random.below(2 * kClock)), 90'000},
                    MediaTime{static_cast<std::int64_t>(random.below(3 * kClock)), 90'000}};
    all.push_back(std::move(test));
  }
  return all;
}

int report(const std::string& name, const Result& result) {
  std::size_t wrong = 0;
  for (const auto& [damage, what] : result.differences) wrong += what.first;
  std::printf("%-10s %zu runs, %zu files refused, %zu differences\n", name.c_str(), result.runs, result.refused, wrong);
  for (const auto& [damage, what] : result.differences) std::printf("    %-28s %5zu  %s\n", damage.c_str(), what.first, what.second.substr(0, 230).c_str());
  return wrong == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::uint64_t seeds = std::getenv("SEEDS") != nullptr ? std::strtoull(std::getenv("SEEDS"), nullptr, 10) : 4;
  int failed = 0;
  {
    // The oracle gives back what was put in ...
    std::size_t units = 0;
    for (std::uint64_t seed = 1; seed <= 3; ++seed) {
      for (const Case& test : cases(damages()[0], seed)) {
        const Film film(test.recipe);
        const Lists lists = listsOf(test);
        const auto same = [&](const std::vector<RefUnit>& got, const std::vector<Made>& want, bool prefixed) {
          bool good = got.size() == want.size();
          std::size_t i = 0;
          for (; good && i < got.size(); ++i) {
            const auto bytes = std::span(film.units).subspan(want[i].at, want[i].size);
            good = got[i].pts && static_cast<std::uint64_t>(*got[i].pts) == want[i].pts && static_cast<std::uint64_t>(got[i].dts) == want[i].dts && got[i].key == want[i].key;
            if (prefixed) {
              Bytes repacked(ts::annexBToAvccSize(bytes, test.recipe.codec));
              good = good && ts::annexBToAvcc(bytes, repacked, test.recipe.codec) == got[i].bytes.size() && repacked == got[i].bytes;
            } else {
              good = good && std::ranges::equal(bytes, got[i].bytes);
            }
          }
          units += want.size();
          if (!good) std::printf("  the oracle does not give back %s: %zu units for %zu, number %zu\n", test.name.c_str(), got.size(), want.size(), i);
          return good;
        };
        if (!same(lists.video, film.video, test.recipe.codec != MediaCodec::Mpeg2Video)) failed = 1;
        if (!same(lists.audio, film.audio, false)) failed = 1;
      }
    }
    std::printf("oracle     %zu units as they were made\n", units);
    // ... and a broken rule shows.
    const int missed = trial::missedBreaks(kBreaks, [&](int broken) -> std::string {
      for (std::uint64_t seed = 1; seed <= 3; ++seed) {
        for (const Damage& damage : damages()) {
          for (const Case& test : cases(damage, seed)) {
            const Lists right = listsOf(test);
            const Lists wrong = listsOf(test, broken);
            const auto target = static_cast<std::int64_t>(ticks(test.targets[1]));
            const auto from = landings(right.video, target + right.origin, MediaSeekMode::Accurate);
            const auto to = landings(wrong.video, target + wrong.origin, MediaSeekMode::Accurate);
            if (from.empty() != to.empty()) return "no landing";
            if (from.empty()) continue;
            if (auto found = compare(expected(right, from[0]), expected(wrong, to[0])); !found.empty()) return found;
          }
        }
      }
      return {};
    });
    if (missed != 0) failed = 1;
  }
  for (int i = 1; i < argc; ++i) {
    const trial::Library library(argv[i]);
    auto* const make = reinterpret_cast<Implementation* (*)()>(library.symbol("implementation"));
    Result result;
    for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
      for (const Damage& damage : damages()) {
        for (const Case& test : cases(damage, seed)) check(*make(), test, damage.name, listsOf(test), result);
      }
    }
    const auto some = cases(damages()[0], 1);
    for (std::size_t test = 0; test < some.size(); test += 4) {
      checkFaults(*make(), some[test], result);
      checkFile(*make(), some[test], std::string(argv[i]) + ".scratch", result);
    }
    std::string name = argv[i];
    name = name.substr(name.rfind('/') + 1);
    if (report(name.substr(0, name.find('.')), result) != 0) failed = 1;
  }
  return failed;
}
