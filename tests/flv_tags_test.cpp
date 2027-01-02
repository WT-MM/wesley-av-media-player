// The reader of FLV tags (flv_tags.hpp) on files built here: that it gives
// every sample, finds any of them and the file's end, and what it reads to do
// so, and the reason it names for each file it leaves to libavformat.
#include "media/flv_tags.hpp"

#include "support/expect.hpp"
#include "support/property.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace {
using namespace wam::media;
using flv::Kind;
using flv::Status;
using wam::test::Random;
using Bytes = std::vector<std::byte>;

void put(Bytes& out, std::uint64_t value, int width) {
  for (int shift = (width - 1) * 8; shift >= 0; shift -= 8) out.push_back(static_cast<std::byte>(value >> shift));
}

struct Made {
  Bytes bytes;
  std::vector<flv::Sample> samples;  // lane 0 pictures, lane 1 sound

  Made() {
    for (const char letter : {'F', 'L', 'V'}) bytes.push_back(static_cast<std::byte>(letter));
    put(bytes, 0x0105, 2);
    put(bytes, 9, 4);
    put(bytes, 0, 4);
  }
  // `head` is what the tag's data begins with; `rest` zeros follow.
  std::uint64_t tag(std::uint32_t type, std::int64_t time, const Bytes& head, std::size_t rest) {
    const std::uint64_t at = bytes.size();
    const std::size_t size = head.size() + rest;
    put(bytes, type, 1);
    put(bytes, size, 3);
    put(bytes, static_cast<std::uint64_t>(time) & 0xFFFFFFU, 3);
    put(bytes, static_cast<std::uint64_t>(time) >> 24U, 1);
    put(bytes, 0, 3);
    bytes.insert(bytes.end(), head.begin(), head.end());
    bytes.resize(bytes.size() + rest);
    put(bytes, size + 11, 4);
    return at;
  }
  void picture(std::int64_t time, bool key, std::int32_t offset, std::size_t size, std::uint32_t packet = 1,
               std::uint32_t codec = 7) {
    Bytes head;
    put(head, (key ? 0x10U : 0x20U) | codec, 1);
    put(head, packet, 1);
    put(head, static_cast<std::uint32_t>(offset) & 0xFFFFFFU, 3);
    const auto at = tag(9, time, head, size);
    if (packet == 1 && size != 0)
      samples.push_back({at + 16, time, static_cast<std::uint32_t>(size), 0, offset, 0, key, key});
  }
  void sound(std::int64_t time, std::size_t size, std::uint32_t packet = 1, std::uint32_t format = 0xAF) {
    Bytes head;
    put(head, format, 1);
    put(head, packet, 1);
    const auto at = tag(8, time, head, size);
    if (packet == 1 && size != 0)
      samples.push_back({at + 13, time, static_cast<std::uint32_t>(size), 0, 0, 1, true, false});
  }
  void configurations() {
    picture(0, true, 0, 30, 0);
    sound(0, 5, 0);
  }
};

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

constexpr Kind kBoth[]{Kind::Avc, Kind::Aac};

struct Result {
  Status status{};
  std::vector<flv::Sample> samples;
  std::vector<flv::FragmentStart> starts;
};
Result read(Reader& reader, std::span<const Kind> lanes, std::size_t memoryBytes = 65536, std::uint64_t ahead = 0) {
  Result result;
  Bytes memory(memoryBytes);
  flv::Window window(reader, memory);
  const auto begin = flv::firstTag(window);
  flv::Walk walk(window, begin, reader.size(), lanes, ahead);
  flv::Sample sample;
  while ((result.status = walk.next(sample, {})) == Status::Ok) {
    result.samples.push_back(sample);
    if (sample.opensFragment) result.starts.push_back(walk.fragment(sample));
  }
  return result;
}
bool equal(const flv::Sample& a, const flv::Sample& b) {
  return a.offset == b.offset && a.decodeTime == b.decodeTime && a.size == b.size && a.key == b.key &&
         a.compositionOffset == b.compositionOffset;
}

Made film(Random& random) {
  Made made;
  Bytes script(20);
  made.tag(18, 0, script, static_cast<std::size_t>(random.range(0, 200)));
  made.configurations();
  std::int64_t picture = random.chance(1, 4) ? (1 << 24) - 500 : random.range(0, 40), sound = picture;
  for (auto count = random.range(1, 200); count > 0; --count) {
    if (random.chance(1, 2)) {
      made.picture(picture, random.chance(1, 8), static_cast<std::int32_t>(random.range(0, 3) * 33),
                   static_cast<std::size_t>(random.range(random.chance(1, 20) ? 0 : 1, 900)));
      picture += random.range(1, 80);
    } else {
      made.sound(sound, static_cast<std::size_t>(random.range(1, 300)));
      sound += random.range(1, 60);
    }
    if (random.chance(1, 30)) made.tag(18, sound, script, 3);
  }
  return made;
}

void everySampleEverySeekAndTheEnd() {
  wam::test::forAll("the tags give every sample, any seek and the end", 0xF1A60, 400,
                    [](Random& random, std::ostream& describe) {
    const Made made = film(random);
    const auto memory = static_cast<std::size_t>(random.chance(1, 2) ? random.range(20, 400) : 65536);
    const auto ahead = static_cast<std::uint64_t>(random.chance(1, 2) ? 0 : random.range(1, 70'000));
    describe << made.bytes.size() << " bytes, window " << memory << ", ahead " << ahead;
    Reader reader(made.bytes);
    const Result both = read(reader, kBoth, memory, ahead);
    if (both.status != Status::End || both.samples.size() != made.samples.size() ||
        !std::equal(both.samples.begin(), both.samples.end(), made.samples.begin(), equal))
      return false;
    flv::Ends expectedEnds;
    for (const Kind kind : kBoth) {
      std::vector<flv::Sample> expected;
      for (const auto& sample : made.samples)
        if (sample.lane == (kind == Kind::Avc ? 0 : 1)) expected.push_back(sample);
      const Result one = read(reader, {&kind, 1}, memory, ahead);
      if (one.samples.size() != expected.size() ||
          !std::equal(expected.begin(), expected.end(), one.samples.begin(), equal))
        return false;
      if (expected.empty()) continue;
      for (const auto& sample : expected) {
        auto& end = kind == Kind::Avc ? expectedEnds.picture : expectedEnds.sound;
        end = std::max(end, sample.decodeTime + sample.compositionOffset);
      }
      if (one.starts.empty()) continue;  // pictures without a key among them
      Bytes bytes(memory);
      flv::Window window(reader, bytes);
      flv::Walk walk(window, one.starts.front().offset, reader.size(), {&kind, 1}, ahead);
      const auto firstKey = static_cast<std::size_t>(
          std::find_if(expected.begin(), expected.end(), [](const auto& s) { return s.key; }) - expected.begin());
      for (int i = 0; i < 20; ++i) {
        const auto& some = expected[static_cast<std::size_t>(random.range(0, static_cast<std::int64_t>(expected.size()) - 1))];
        const std::int64_t time = some.decodeTime + random.range(-50, 200);
        std::size_t want = firstKey;
        for (std::size_t k = 0; k < expected.size(); ++k)
          if (expected[k].key && expected[k].decodeTime + expected[k].compositionOffset <= time) want = k;
        if (walk.seek(one.starts, time, 0, {}) != Status::Ok) return false;
        flv::Sample sample;
        for (std::size_t k = want; k < std::min(want + 3, expected.size()); ++k)
          if (walk.next(sample, {}) != Status::Ok || !equal(sample, expected[k])) {
            describe << "; seek to " << time << " wants " << want;
            return false;
          }
      }
    }
    Bytes bytes(memory);
    flv::Window window(reader, bytes);
    flv::Ends ends;
    return flv::readEnds(window, flv::firstTag(window), reader.size(), kBoth, ends) == Status::Ok &&
           ends.picture == expectedEnds.picture && ends.sound == expectedEnds.sound;
  });
}

void costs() {
  Made made;
  made.configurations();
  for (std::int64_t i = 0; i < 3000; ++i) {
    made.picture(i * 33, i % 60 == 0, 0, 40'000);
    made.sound(i * 33, 300);
  }
  Reader reader(made.bytes);
  const Result result = read(reader, kBoth);
  EXPECT(result.status == Status::End);
  // Long tags are stepped over, short ones are read many at a time.
  EXPECT(reader.bytesRead < made.bytes.size() / 2);
  // 50 key pictures, and sound once a second. A seek begins at the one before.
  EXPECT(result.starts.size() < 50 + 100);
  for (const Kind kind : kBoth) {
    Reader seeking(made.bytes);
    const Result one = read(seeking, {&kind, 1});
    Bytes bytes(65536);
    flv::Window seekWindow(seeking, bytes);
    flv::Walk walk(seekWindow, one.starts.front().offset, seeking.size(), {&kind, 1}, 0);
    seeking.reads = 0;
    EXPECT(walk.seek(one.starts, 60'000, 0, {}) == Status::Ok);
    EXPECT(seeking.reads <= (kind == Kind::Avc ? 1U : 70U));
  }
  Reader ends(made.bytes);
  Bytes memory(65536);
  flv::Window window(ends, memory);
  flv::Ends found;
  EXPECT(flv::readEnds(window, 9, ends.size(), kBoth, found) == Status::Ok && found.picture == 2999 * 33);
  EXPECT(ends.reads < 80 && ends.bytesRead < 4096);
  // Only what was asked for.
  EXPECT(flv::readEnds(window, 9, ends.size(), std::span(kBoth).first(1), found) == Status::Ok &&
         found.picture == 2999 * 33 && found.sound == INT64_MIN);
  Made small;
  small.configurations();
  for (std::int64_t i = 0; i < 3000; ++i) small.sound(i * 21, 200);
  Reader smallReader(small.bytes);
  EXPECT(read(smallReader, kBoth).samples.size() == 3000 && smallReader.reads < 20);
}

void everyReasonHasItsName() {
  const auto reason = [](auto&& change, std::span<const Kind> lanes = kBoth) {
    Made made;
    made.configurations();
    made.picture(0, true, 0, 50);
    made.sound(0, 50);
    change(made);
    Reader reader(made.bytes);
    return read(reader, lanes).status;
  };
  EXPECT(reason([](Made&) {}) == Status::End);
  EXPECT(reason([](Made& m) { m.picture(40, false, 0, 0, 2); }) == Status::End);
  EXPECT(reason([](Made& m) { m.picture(40, false, 0, 9, 2); }) == Status::UnknownBox);
  EXPECT(reason([](Made& m) { m.picture(40, true, 0, 30, 0); }) == Status::SampleDescription);
  EXPECT(reason([](Made& m) { m.sound(40, 5, 0); }) == Status::SampleDescription);
  EXPECT(reason([](Made& m) { m.sound(40, 50, 1, 0xAD); }) == Status::SampleDescription);
  EXPECT(reason([](Made& m) { m.sound(40, 50, 1, 0x2F); }) == Status::SampleDescription);
  EXPECT(reason([](Made& m) { m.picture(40, false, 0, 50, 1, 2); }) == Status::SampleDescription);
  EXPECT(reason([](Made& m) { m.picture(40, false, 0, 50, 1, 0x87); }) == Status::UnknownBox);
  EXPECT(reason([](Made& m) { m.picture(40, false, 16 * 60 * 1000, 50); }) == Status::DecodeOrder);
  EXPECT(reason([](Made& m) { m.picture(40, false, -20, 50); }) == Status::End);
  EXPECT(reason([](Made& m) { m.picture(0, false, 0, 50); }) == Status::DecodeOrder);
  EXPECT(reason([](Made& m) { m.sound(0, 50); }) == Status::DecodeOrder);
  // As a recorder goes on after a break: configurations first, all from zero.
  EXPECT(reason([](Made& m) { m.picture(4000, true, 0, 50); m.picture(0, true, 0, 30, 0); }) == Status::TimesStartOver);
  EXPECT(reason([](Made& m) { m.sound(4000, 50); m.sound(0, 5, 0); }) == Status::TimesStartOver);
  EXPECT(reason([](Made& m) { m.sound(4000, 50); m.sound(0, 50); }) == Status::TimesStartOver);
  EXPECT(reason([](Made& m) { m.tag(0x29, 40, Bytes(8), 0); }) == Status::Protected);
  EXPECT(reason([](Made& m) { m.tag(4, 40, Bytes(8), 0); }) == Status::UnknownBox);
  EXPECT(reason([](Made& m) { m.tag(18, 40, Bytes(8), 0); }) == Status::End);
  EXPECT(reason([](Made& m) { m.bytes.back() ^= std::byte{1}; }) == Status::BadBox);
}

void damage() {
  Made made;
  made.configurations();
  for (std::int64_t i = 0; i < 4; ++i) {
    made.picture(i * 40, i == 0, 0, 60);
    made.sound(i * 21, 30);
  }
  // Cut anywhere, it gives the whole samples before the cut and then says so.
  for (std::size_t length = 14; length < made.bytes.size(); ++length) {
    Reader reader(std::span(made.bytes).first(length));
    const Result result = read(reader, kBoth);
    EXPECT(result.status != Status::Ok && result.status != Status::ReadFailed);
    // Whatever an earlier read left in the window must not count.
    EXPECT(read(reader, kBoth, 20, 1).status == result.status);
    EXPECT(result.samples.size() <= made.samples.size() &&
           std::equal(result.samples.begin(), result.samples.end(), made.samples.begin(), equal));
    for (const auto& sample : result.samples) EXPECT(sample.offset + sample.size <= length);
    Bytes memory(4096);
    flv::Window window(reader, memory);
    flv::Ends ends;
    if (result.status != Status::End) EXPECT(flv::readEnds(window, 9, length, kBoth, ends) != Status::Ok);
  }
  Bytes shorter = made.bytes;
  shorter[shorter.size() - 4 - 43 + 3] ^= std::byte{1};  // the last tag's own size
  Reader disagreeing(shorter);
  Bytes tail(4096);
  flv::Window tailWindow(disagreeing, tail);
  flv::Ends ends;
  EXPECT(flv::readEnds(tailWindow, 9, shorter.size(), kBoth, ends) == Status::BadBox);
  Reader reader(made.bytes);
  reader.failAt = 2;
  EXPECT(read(reader, kBoth, 64).status == Status::ReadFailed);
  Bytes memory(64);
  Reader none(std::span(made.bytes).subspan(3));
  flv::Window window(none, memory);
  EXPECT(flv::firstTag(window) == 0);
}
}  // namespace

int main() {
  everySampleEverySeekAndTheEnd();
  costs();
  everyReasonHasItsName();
  damage();
  if (failures != 0) return 1;
  std::puts("FLV tags: all expectations passed");
  return 0;
}
