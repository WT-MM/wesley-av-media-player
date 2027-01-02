// The reader of fragment tables (fragmented_mp4.hpp) on files built here: that
// it gives every sample and finds any of them, what it reads and allocates to
// do so, and the reason it names for each file it leaves to libavformat.
#include "media/fragmented_mp4.hpp"

#include "support/expect.hpp"
#include "support/property.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
std::size_t allocations = 0;
}
void* operator new(std::size_t size) {
  ++allocations;
  if (void* memory = std::malloc(size == 0 ? 1 : size)) return memory;
  throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace wam::media;
using wam::test::Random;
using Bytes = std::vector<std::byte>;

Bytes operator+(Bytes left, const Bytes& right) {
  left.insert(left.end(), right.begin(), right.end());
  return left;
}
Bytes number(std::uint64_t value, int width = 4) {
  Bytes bytes;
  for (int shift = (width - 1) * 8; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::byte>(value >> shift));
  return bytes;
}
Bytes zeros(std::size_t count) { return Bytes(count); }
Bytes text(std::string_view letters) {
  Bytes bytes;
  for (const char letter : letters) bytes.push_back(static_cast<std::byte>(letter));
  return bytes;
}
Bytes box(std::string_view type, const Bytes& content) {
  return number(content.size() + 8) + text(type) + content;
}

// What a test may break, each in one place.
struct Shape {
  std::uint32_t entries{1};              // in stsd
  std::string_view sampleEntry{"avc1"};
  std::uint32_t movieSamples{0};
  bool syncTable{false}, extends{true}, movieProtected{false};
  std::uint32_t timescale{600};
  bool longTimes{false};                 // version 1 boxes
  Bytes extraInMoof, extraInTraf, extraInFile;
  std::size_t missingMedia{0};           // bytes that the first mdat lacks
  std::uint32_t noDecodeTimeFor{0};      // this track's fragments have none
  bool dataOffset{true}, baseIsMoof{true};
  bool compact{false};                   // state once what all samples share
  std::uint32_t description{0};          // tfhd's sample description, if any
  std::uint32_t renumbered{0};           // what the fragments call track 2 instead
};
struct Plan {
  std::int64_t decodeTime;
  std::uint32_t duration, size;
  std::int32_t composition;
  bool key;
};
struct Run {
  std::uint32_t track;
  std::vector<Plan> samples;
  template <typename Field>
  [[nodiscard]] bool shares(Field Plan::* field, std::size_t from = 0) const {
    return std::all_of(samples.begin() + static_cast<std::ptrdiff_t>(from), samples.end(),
                       [&](const Plan& plan) { return plan.*field == samples[from].*field; });
  }
};
// Either of its two bits says that a sample is not a key frame.
std::uint32_t sampleFlags(const Plan& plan) {
  return plan.key ? 0x02000000U : plan.size % 2 == 0 ? 0x00010000U : 0x01000000U;
}
using Fragment = std::vector<Run>;
struct Made {
  Bytes bytes;
  ByteRange moov;
  std::vector<fmp4::Sample> samples[2];  // of tracks 1 and 2, as they should be read
  std::size_t moofs{};
};

Bytes track(std::uint32_t id, const Shape& shape) {
  const Bytes stamp = shape.longTimes ? number(1, 1) + zeros(3 + 16) : zeros(4 + 8);
  const Bytes entry = box(shape.sampleEntry, zeros(78));
  Bytes table = box("stsd", zeros(4) + number(shape.entries) + entry) +
                box("stsz", zeros(8) + number(shape.movieSamples));
  if (shape.syncTable) table = table + box("stss", zeros(8));
  return box("trak", box("tkhd", stamp + number(id) + zeros(64)) +
                         box("mdia", box("mdhd", stamp + number(shape.timescale) + zeros(12)) +
                                         box("minf", box("stbl", table))));
}

Made make(const std::vector<Fragment>& fragments, const Shape& shape = {}) {
  Made made;
  Bytes moov = track(1, shape) + track(2, shape);
  if (shape.movieProtected) moov = moov + box("pssh", zeros(24));
  Bytes extends;
  for (const std::uint32_t id : {1U, 2U})
    extends = extends + box("trex", zeros(4) + number(id) + number(1) + number(7) + number(9) + number(0));
  if (shape.extends) moov = moov + box("mvex", extends);
  made.bytes = box("ftyp", text("iso5") + zeros(4));
  made.moov.offset = made.bytes.size();
  made.bytes = made.bytes + box("moov", moov);
  made.moov.size = made.bytes.size() - made.moov.offset;
  for (const Fragment& fragment : fragments) {
    ++made.moofs;
    const std::uint64_t moofAt = made.bytes.size();
    // Twice: the offsets need the size of the moof they are in.
    Bytes moof;
    std::size_t moofBytes = 0;
    for (int pass = 0; pass < 2; ++pass) {
      std::uint64_t data = moofBytes + 8;
      Bytes body = box("mfhd", zeros(8)) + shape.extraInMoof;
      for (const Run& run : fragment) {
        const Plan& head = run.samples.front();
        std::uint32_t flags = shape.baseIsMoof ? 0x20000 : 0;
        std::uint32_t runFlags = 0xF00U | (shape.dataOffset ? 1U : 0U);
        Bytes more, firstFlags;
        if (shape.description != 0) {
          flags |= 2;
          more = number(shape.description);
        }
        if (shape.compact && run.shares(&Plan::duration)) {
          runFlags &= ~0x100U;
          if (head.duration != 7) {  // the trex says 7, and 9 for the size
            flags |= 0x8;
            more = more + number(head.duration);
          }
        }
        if (shape.compact && run.shares(&Plan::size)) {
          runFlags &= ~0x200U;
          if (head.size != 9) {
            flags |= 0x10;
            more = more + number(head.size);
          }
        }
        if (shape.compact && run.samples.size() > 1 && run.shares(&Plan::key, 1) && run.shares(&Plan::size)) {
          runFlags = (runFlags & ~0x400U) | 0x4U;
          flags |= 0x20;
          more = more + number(sampleFlags(run.samples[1]));
          firstFlags = number(sampleFlags(head));
        }
        if (shape.compact && run.shares(&Plan::composition) && head.composition == 0) runFlags &= ~0x800U;
        Bytes traf = box("tfhd", number(flags) +
                                    number(run.track == 2 && shape.renumbered != 0 ? shape.renumbered : run.track) +
                                    more) + shape.extraInTraf;
        if (shape.noDecodeTimeFor != run.track) {
          const auto time = static_cast<std::uint64_t>(head.decodeTime);
          traf = traf + box("tfdt", shape.longTimes ? number(0x01000000) + number(time, 8)
                                                    : number(0) + number(time));
        }
        Bytes entries;
        std::uint64_t bytes = 0;
        for (const Plan& plan : run.samples) {
          for (const auto& [flag, value] : {std::pair{0x100U, plan.duration}, {0x200U, plan.size},
                                            {0x400U, sampleFlags(plan)},
                                            {0x800U, static_cast<std::uint32_t>(plan.composition)}})
            if ((runFlags & flag) != 0) entries = std::move(entries) + number(value);
          if (pass == 1)
            made.samples[run.track - 1].push_back(
                {moofAt + data + bytes, plan.decodeTime, plan.size, plan.duration, plan.composition, 0,
                 plan.key, &plan == &head});
          bytes += plan.size;
        }
        traf = traf + box("trun", number(runFlags) + number(run.samples.size()) +
                                      (shape.dataOffset ? number(data) : Bytes{}) + firstFlags + entries);
        data += bytes;
        body = body + box("traf", traf);
      }
      moof = box("moof", body);
      moofBytes = moof.size();
    }
    std::size_t media = 0;
    for (const Run& run : fragment)
      for (const Plan& plan : run.samples) media += plan.size;
    if (made.moofs == 1) media -= shape.missingMedia;
    made.bytes = std::move(made.bytes) + moof + box("mdat", zeros(media)) + shape.extraInFile;
  }
  return made;
}

// Fails or cancels at a chosen read, and counts what it is asked for.
class Reader final : public SeekableByteReader {
 public:
  explicit Reader(std::span<const std::byte> bytes) : bytes_(bytes) {}
  std::uint64_t size() const noexcept override { return bytes_.size(); }
  bool readAt(std::uint64_t offset, std::span<std::byte> out) noexcept override {
    if (++reads == failAt || offset > bytes_.size() || out.size() > bytes_.size() - offset) return false;
    bytesRead += out.size();
    std::memcpy(out.data(), bytes_.data() + offset, out.size());
    return true;
  }
  std::size_t reads{}, bytesRead{}, failAt{};

 private:
  std::span<const std::byte> bytes_;
};

bool equal(const fmp4::Sample& a, const fmp4::Sample& b) {
  return a.offset == b.offset && a.decodeTime == b.decodeTime && a.size == b.size &&
         a.duration == b.duration && a.compositionOffset == b.compositionOffset && a.key == b.key &&
         a.opensFragment == b.opensFragment;
}

struct Result {
  fmp4::Status movie{}, walk{};
  std::vector<fmp4::Sample> samples;
  std::vector<fmp4::FragmentStart> starts;
};
Result read(Reader& reader, const Made& made, std::vector<std::uint32_t> ids, std::size_t memoryBytes = 65536) {
  Result result;
  Bytes memory(memoryBytes);
  fmp4::Window window(reader, memory);
  fmp4::Movie movie;
  result.movie = fmp4::readMovie(window, made.moov, movie);
  if (result.movie != fmp4::Status::Ok) return result;
  std::vector<fmp4::Track> lanes;
  for (const auto id : ids) {
    const auto* found = movie.find(id);
    REQUIRE(found != nullptr);
    lanes.push_back(*found);
  }
  fmp4::Walk walk(window, made.moov.offset + made.moov.size, reader.size(), lanes, &movie);
  fmp4::Sample sample;
  while ((result.walk = walk.next(sample, {})) == fmp4::Status::Ok) {
    result.samples.push_back(sample);
    if (sample.opensFragment) result.starts.push_back(walk.fragment(sample));
  }
  return result;
}

std::vector<Fragment> film(Random& random, std::size_t fragments, std::size_t perRun, std::int64_t from = 0) {
  std::vector<Fragment> result;
  std::int64_t time[2]{from, from};
  for (std::size_t f = 0; f < fragments; ++f) {
    Fragment fragment;
    for (const std::uint32_t id : {1U, 2U}) {
      if (random.chance(1, 8)) continue;
      Run run{id, {}};
      // Some runs are all alike, as sound is, and then have less to state.
      const auto sharedDuration = random.chance(1, 3) ? (random.chance(1, 2) ? 7U : 30U) : 0U;
      const auto sharedSize = random.chance(1, 3) ? (random.chance(1, 2) ? 9U : 40U) : 0U;
      const bool shown = random.chance(1, 2), plain = random.chance(1, 2);
      for (auto count = random.range(1, static_cast<std::int64_t>(perRun)); count > 0; --count) {
        const auto duration = sharedDuration != 0 ? sharedDuration : static_cast<std::uint32_t>(random.range(1, 90));
        run.samples.push_back({time[id - 1], duration,
                               sharedSize != 0 ? sharedSize : static_cast<std::uint32_t>(random.range(1, 300)),
                               shown ? static_cast<std::int32_t>(random.range(0, 200)) : 0,
                               run.samples.empty() || (!plain && random.chance(1, 5))});
        time[id - 1] += duration + (random.chance(1, 30) ? 1000 : 0);
        if (time[id - 1] != run.samples.back().decodeTime + duration) break;  // a gap needs a new tfdt
      }
      fragment.push_back(std::move(run));
    }
    if (!fragment.empty()) result.push_back(std::move(fragment));
  }
  return result;
}

void everySampleAndEverySeek() {
  wam::test::forAll("the tables give every sample, and a seek the one that a full list gives", 0xF4A60, 400,
                    [](Random& random, std::ostream& describe) {
    Shape shape;
    shape.longTimes = random.chance(1, 2);
    shape.compact = random.chance(1, 2);
    const auto fragments = film(random, static_cast<std::size_t>(random.range(1, 12)),
                                static_cast<std::size_t>(random.range(1, 60)),
                                shape.longTimes ? random.range(0, 1LL << 40) : random.range(0, 1 << 20));
    if (fragments.empty()) return true;
    const Made made = make(fragments, shape);
    const auto memory = static_cast<std::size_t>(random.chance(1, 2) ? random.range(32, 400) : 65536);
    describe << made.bytes.size() << " bytes, window " << memory;
    Reader reader(made.bytes);
    const Result both = read(reader, made, {1, 2}, memory);
    if (both.movie != fmp4::Status::Ok || both.walk != fmp4::Status::End ||
        both.samples.size() != made.samples[0].size() + made.samples[1].size())
      return false;
    for (const std::uint32_t id : {1U, 2U}) {
      const auto& expected = made.samples[id - 1];
      const Result one = read(reader, made, {id}, memory);
      if (one.samples.size() != expected.size() ||
          !std::equal(expected.begin(), expected.end(), one.samples.begin(), equal))
        return false;
      if (expected.empty()) continue;
      Bytes bytes(memory);
      fmp4::Window window(reader, bytes);
      fmp4::Movie movie;
      if (fmp4::readMovie(window, made.moov, movie) != fmp4::Status::Ok) return false;
      fmp4::Walk walk(window, one.starts.front().offset, reader.size(), {movie.find(id), 1});
      for (int i = 0; i < 20; ++i) {
        const std::int64_t delay = random.chance(1, 2) ? 0 : random.range(0, 50);
        // Half of them at the very moment a sample is shown.
        const auto& some = expected[static_cast<std::size_t>(random.range(0, static_cast<std::int64_t>(expected.size()) - 1))];
        const std::int64_t time = random.chance(1, 2) ? some.decodeTime + some.compositionOffset + delay
            : random.range(expected.front().decodeTime - 50, expected.back().decodeTime + 400);
        std::size_t want = 0;
        for (std::size_t k = 0; k < expected.size(); ++k)
          if (expected[k].key && expected[k].decodeTime + expected[k].compositionOffset + delay <= time) want = k;
        fmp4::Sample sample;
        if (walk.seek(one.starts, time, delay, {}) != fmp4::Status::Ok) return false;
        for (std::size_t k = want; k < std::min(want + 3, expected.size()); ++k) {
          if (walk.next(sample, {}) != fmp4::Status::Ok || !equal(sample, expected[k])) {
            describe << "; seek to " << time << " wants " << want;
            return false;
          }
        }
      }
    }
    return true;
  });
}

void costs() {
  std::vector<Fragment> fragments;
  for (std::int64_t f = 0; f < 50; ++f) {
    Run picture{1, {}}, sound{2, {}};
    for (std::int64_t i = 0; i < 200; ++i) {
      picture.samples.push_back({(f * 200 + i) * 24, 24, 4000, 0, i == 0});
      sound.samples.push_back({(f * 200 + i) * 20, 20, 300, 0, true});
    }
    fragments.push_back({picture, sound});
  }
  const Made made = make(fragments);
  Reader reader(made.bytes);
  const Result result = read(reader, made, {1, 2});
  EXPECT(result.walk == fmp4::Status::End && result.samples.size() == 20'000);
  // One for the moov, and one a fragment once its size is known.
  EXPECT(reader.reads <= 1 + made.moofs + 2);
  EXPECT(reader.bytesRead < made.bytes.size() / 20);

  Bytes memory(65536);
  fmp4::Window window(reader, memory);
  fmp4::Movie movie;
  const std::size_t before = allocations;
  EXPECT(fmp4::readMovie(window, made.moov, movie) == fmp4::Status::Ok);
  fmp4::Walk walk(window, made.moov.offset + made.moov.size, reader.size(), {movie.tracks.data(), 2});
  fmp4::Sample sample;
  std::size_t count = 0;
  while (walk.next(sample, {}) == fmp4::Status::Ok) {
    ++count;
    static_cast<void>(walk.contiguousAfter(65536));
  }
  EXPECT(walk.seek({&result.starts.front(), 1}, 1000, 0, {}) == fmp4::Status::Ok);
  EXPECT(count == 20'000 && allocations == before);

  // A fragment of hours is read through the same small memory.
  Run hours{1, {}};
  for (std::int64_t i = 0; i < 100'000; ++i) hours.samples.push_back({i * 24, 24, 1, 0, i % 250 == 0});
  const Made large = make({{hours}});
  Reader largeReader(large.bytes);
  const Result all = read(largeReader, large, {1}, 4096);
  EXPECT(all.walk == fmp4::Status::End && all.samples.size() == 100'000);
}

void contiguousBytes() {
  const Made made = make({{{1, {{0, 1, 10, 0, true}, {1, 1, 20, 0, false}, {2, 1, 30, 0, false}}}}});
  Reader reader(made.bytes);
  Bytes memory(65536);
  fmp4::Window window(reader, memory);
  fmp4::Movie movie;
  EXPECT(fmp4::readMovie(window, made.moov, movie) == fmp4::Status::Ok);
  fmp4::Walk walk(window, made.moov.offset + made.moov.size, reader.size(), {movie.tracks.data(), 1});
  fmp4::Sample sample;
  for (const auto& [rest, some] : {std::pair{50U, 20U}, {30U, 30U}, {0U, 0U}}) {
    EXPECT(walk.next(sample, {}) == fmp4::Status::Ok);
    EXPECT(walk.contiguousAfter(1000) == rest && walk.contiguousAfter(5) == some);
  }
}

void everyReasonHasItsName() {
  const std::vector<Fragment> two{{{1, {{0, 10, 5, 0, true}}}, {2, {{0, 10, 5, 0, true}}}}};
  const auto reasonFor = [&](const Shape& shape, std::vector<std::uint32_t> ids = {1}) {
    const Made made = make(two, shape);
    Reader reader(made.bytes);
    const Result result = read(reader, made, std::move(ids));
    return result.movie != fmp4::Status::Ok ? result.movie : result.walk;
  };
  using S = fmp4::Status;
  Shape shape;
  EXPECT(reasonFor(shape) == S::End);
  const auto broken = [&](auto&& change) {
    Shape changed;
    change(changed);
    return reasonFor(changed);
  };
  EXPECT(broken([](Shape& s) { s.entries = 2; }) == S::SampleDescription);
  EXPECT(broken([](Shape& s) { s.description = 2; }) == S::SampleDescription);
  EXPECT(broken([](Shape& s) { s.description = 1; }) == S::End);
  EXPECT(broken([](Shape& s) { s.sampleEntry = "encv"; }) == S::Protected);
  EXPECT(broken([](Shape& s) { s.movieProtected = true; }) == S::Protected);
  EXPECT(broken([](Shape& s) { s.extraInMoof = box("pssh", zeros(24)); }) == S::Protected);
  EXPECT(broken([](Shape& s) { s.extraInTraf = box("senc", zeros(8)); }) == S::Protected);
  EXPECT(broken([](Shape& s) { s.movieSamples = 3; }) == S::MovieHasSamples);
  EXPECT(broken([](Shape& s) { s.syncTable = true; }) == S::SyncSampleTable);
  EXPECT(broken([](Shape& s) { s.extends = false; }) == S::IncompleteTrack);
  EXPECT(broken([](Shape& s) { s.timescale = 0; }) == S::IncompleteTrack);
  EXPECT(broken([](Shape& s) { s.noDecodeTimeFor = 1; }) == S::NoDecodeTime);
  EXPECT(broken([](Shape& s) { s.dataOffset = false; }) == S::NoDataOffset);
  EXPECT(broken([](Shape& s) { s.extraInTraf = box("uuid", zeros(32)); }) == S::UnknownBox);
  EXPECT(broken([](Shape& s) { s.extraInMoof = box("meta", zeros(8)); }) == S::UnknownBox);
  EXPECT(broken([](Shape& s) { s.extraInTraf = box("sdtp", zeros(8)); }) == S::End);
  EXPECT(broken([](Shape& s) { s.extraInFile = box("moov", zeros(8)); }) == S::UnknownBox);
  EXPECT(broken([](Shape& s) { s.extraInFile = box("emsg", zeros(8)); }) == S::End);
  // Without a base the first track fragment counts from the moof, any other
  // from where the one before it ends.
  EXPECT(broken([](Shape& s) { s.renumbered = 3; }) == S::UnknownTrack);
  EXPECT(broken([](Shape& s) { s.renumbered = 1; }) == S::DecodeOrder);
  // What one track fragment says does not hold for the next.
  Shape untimed;
  untimed.noDecodeTimeFor = 2;
  EXPECT(reasonFor(untimed, {1, 2}) == S::NoDecodeTime);
  shape.baseIsMoof = false;
  EXPECT(reasonFor(shape, {1}) == S::End && reasonFor(shape, {2}) == S::NoDataOffset);

  const auto samples = [](std::vector<Fragment> fragments, std::size_t missingMedia = 0) {
    Shape missing;
    missing.missingMedia = missingMedia;
    const Made made = make(fragments, missing);
    Reader reader(made.bytes);
    return read(reader, made, {1}).walk;
  };
  EXPECT(samples({{{1, {{0, 10, 0, 0, true}}}}}) == S::EmptySample);
  EXPECT(samples({{{1, {{0, 0, 5, 0, true}}}}}) == S::EmptySample);
  EXPECT(samples({{{1, {{50, 10, 5, 0, true}}}}, {{1, {{50, 10, 5, 0, true}}}}}) == S::DecodeOrder);
  const std::vector<Fragment> both{{{1, {{0, 10, 5, 0, true}}}}, {{1, {{10, 10, 5, 0, true}}}}};
  EXPECT(samples(both) == S::End && samples(both, 1) == S::OutsideMedia);
}

void damage() {
  const Made made = make({{{1, {{0, 10, 50, 0, true}, {10, 10, 50, 3, false}}}, {2, {{0, 10, 50, 0, true}}}},
                          {{1, {{20, 10, 50, 0, true}}}}});
  Reader whole(made.bytes);
  const Result expected = read(whole, made, {1, 2});
  EXPECT(expected.walk == fmp4::Status::End && expected.samples.size() == 4);
  // Cut anywhere, it gives the samples before the cut and says what ended them.
  for (std::size_t length = made.moov.offset + made.moov.size; length < made.bytes.size(); ++length) {
    Reader reader(std::span(made.bytes).first(length));
    const Result result = read(reader, made, {1, 2});
    EXPECT(result.walk != fmp4::Status::ReadFailed && result.samples.size() <= 4);
    EXPECT(std::equal(result.samples.begin(), result.samples.end(), expected.samples.begin(), equal));
    for (const auto& sample : result.samples) EXPECT(sample.offset + sample.size <= length);
  }
  for (std::size_t failing = 1; failing <= whole.reads; ++failing) {
    Reader reader(made.bytes);
    reader.failAt = failing;
    const Result result = read(reader, made, {1, 2});
    EXPECT((result.movie == fmp4::Status::ReadFailed) != (result.walk == fmp4::Status::ReadFailed));
  }
  const bool stop = true;
  Reader reader(made.bytes);
  Bytes memory(65536);
  fmp4::Window window(reader, memory);
  fmp4::Movie movie;
  EXPECT(fmp4::readMovie(window, made.moov, movie) == fmp4::Status::Ok);
  fmp4::Walk walk(window, made.moov.offset + made.moov.size, reader.size(), {movie.tracks.data(), 2});
  fmp4::Sample sample;
  EXPECT(walk.next(sample, {&stop, [](const void* flag) noexcept { return *static_cast<const bool*>(flag); }}) ==
         fmp4::Status::Cancelled);
}
// The sound track that another reader of the file did not mention.
void soundIsFound() {
  const auto tkhd = [](bool enabled) { return box("tkhd", number(enabled ? 3 : 2) + zeros(80)); };
  const auto hdlr = [](std::string_view type, std::string_view kind) {
    return box("hdlr", zeros(4) + text(type) + text(kind) + zeros(13));
  };
  const auto trak = [&](std::string_view kind, bool enabled, std::uint32_t samples, const char* sizes = "stsz") {
    return box("trak", tkhd(enabled) + box("edts", zeros(8)) +
                           box("mdia", hdlr("mhlr", kind) +
                                           box("minf", hdlr("dhlr", "alis") +
                                                           box("stbl", box("stsd", zeros(40)) + box(sizes, zeros(8) + number(samples))))));
  };
  const auto ask = [](const Bytes& bytes, std::size_t memoryBytes = 4096) {
    Reader reader(bytes);
    Bytes memory(memoryBytes);
    fmp4::Window window(reader, memory);
    return fmp4::hasSound(window, bytes.size());
  };
  const Bytes start = box("ftyp", text("isom") + zeros(4)), media = box("mdat", zeros(5000));
  const Bytes picture = trak("vide", true, 9);
  const auto movie = [&](const Bytes& more) { return start + media + box("moov", box("mvhd", zeros(100)) + picture + more); };
  EXPECT(ask(movie({})) == false);
  EXPECT(ask(movie(trak("soun", true, 9))) == true);
  EXPECT(ask(movie(trak("soun", true, 9, "stz2"))) == true);
  EXPECT(ask(movie(trak("soun", true, 9)), 16) == true);
  EXPECT(ask(movie(trak("soun", false, 9))) == false);
  EXPECT(ask(movie(trak("soun", true, 0))) == false);
  EXPECT(ask(movie(trak("soun", true, 0) + box("mvex", zeros(8)))) == true);
  EXPECT(ask(movie(trak("soun", false, 0) + box("mvex", zeros(8)))) == false);
  EXPECT(ask(movie(trak("sbtl", true, 9))) == false);
  EXPECT(ask(movie(trak("soun", false, 9) + trak("soun", true, 9))) == true);
  EXPECT(ask(movie({}) + zeros(3)) == false);
  // What cannot be told is not taken for silence.
  EXPECT(ask(start + media) == std::nullopt);
  EXPECT(ask(start + box("moov", box("cmov", zeros(20)))) == std::nullopt);
  const Bytes whole = movie({});
  EXPECT(ask(Bytes(whole.begin(), whole.end() - 3)) == std::nullopt);
}

// The run table of an ordinary MP4's track: what is in it, and what is not one.
void durationsAreRead() {
  const auto runs = [](std::initializer_list<std::pair<std::uint32_t, std::uint32_t>> list) {
    Bytes bytes = zeros(4) + number(list.size());
    for (const auto& [count, duration] : list) bytes = bytes + number(count) + number(duration);
    return box("stts", bytes);
  };
  const auto trak = [](std::uint32_t id, std::uint32_t scale, std::uint32_t samples, const Bytes& table) {
    return box("trak", box("tkhd", zeros(12) + number(id) + zeros(64)) +
                           box("mdia", box("mdhd", zeros(12) + number(scale) + zeros(8)) +
                                           box("minf", box("stbl", table + box("stsz", zeros(8) + number(samples))))));
  };
  const auto read = [](const Bytes& bytes, std::uint32_t id, std::vector<std::uint32_t>& out, std::size_t memoryBytes = 64) {
    Reader reader(bytes);
    Bytes memory(memoryBytes);
    fmp4::Window window(reader, memory);
    fmp4::SampleDurations table;
    auto status = fmp4::findSampleDurations(window, bytes.size(), id, table);
    if (status != fmp4::Status::Ok) return status;
    out = {table.timescale, table.samples};
    for (std::uint32_t count = 0, duration = 0; (status = table.next(window, count, duration)) == fmp4::Status::Ok;) {
      out.push_back(count);
      out.push_back(duration);
    }
    return status;
  };
  const Bytes start = box("ftyp", text("isom") + zeros(4)) + box("mdat", zeros(3000));
  const Bytes picture = trak(1, 600, 9, runs({{9, 20}}));
  const auto movie = [&](const Bytes& more) { return start + box("moov", box("mvhd", zeros(100)) + picture + more); };
  const Bytes sound = runs({{500'000, 1024}, {1, 1500}, {9, 1024}, {1, 77}});
  std::vector<std::uint32_t> out;
  using Words = std::vector<std::uint32_t>;
  const Words want{48'000, 500'011, 500'000, 1024, 1, 1500, 9, 1024, 1, 77};
  EXPECT(read(movie(trak(7, 48'000, 500'011, sound)), 7, out) == fmp4::Status::End && out == want);
  EXPECT(read(movie(trak(7, 48'000, 500'011, sound)), 7, out, 24) == fmp4::Status::End && out == want);
  EXPECT(read(movie(trak(7, 48'000, 500'011, sound)), 1, out) == fmp4::Status::End && out == (Words{600, 9, 9, 20}));
  EXPECT(read(movie(trak(7, 48'000, 500'011, sound)), 2, out) == fmp4::Status::UnknownTrack);
  EXPECT(read(movie(trak(7, 48'000, 9, sound + box("ctts", zeros(8)))), 7, out) == fmp4::Status::DecodeOrder);
  EXPECT(read(movie(trak(7, 48'000, 0, runs({})) + box("mvex", zeros(8))), 7, out) == fmp4::Status::UnknownBox);
  EXPECT(read(movie(trak(7, 0, 9, sound)), 7, out) == fmp4::Status::IncompleteTrack);
  EXPECT(read(movie(trak(7, 48'000, 9, {})), 7, out) == fmp4::Status::IncompleteTrack);
  EXPECT(read(movie(trak(7, 48'000, 9, sound + sound)), 7, out) == fmp4::Status::BadBox);
  // More runs than the box has room for.
  EXPECT(read(movie(trak(7, 48'000, 9, box("stts", zeros(4) + number(3) + zeros(16)))), 7, out) == fmp4::Status::BadBox);
  EXPECT(read(start, 7, out) == fmp4::Status::IncompleteTrack);
}

}  // namespace

int main() {
  soundIsFound();
  durationsAreRead();
  everySampleAndEverySeek();
  costs();
  contiguousBytes();
  everyReasonHasItsName();
  damage();
  if (failures != 0) return 1;
  std::puts("fragmented MP4 tables: all expectations passed");
  return 0;
}
