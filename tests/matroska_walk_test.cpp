// The walk over Matroska Blocks: generated Clusters against the generator's own
// record of them, each rule of refusal by hand, every read failing or being
// cancelled once, and what the walk may cost.
#include "media/matroska_walk.hpp"

#include "support/ebml_builder.hpp"
#include "support/expect.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace wam::media;
using namespace wam::media::matroska;

constexpr std::uint64_t kNever{UINT64_MAX};

class Reader final : public SeekableByteReader {
 public:
  explicit Reader(const Bytes& bytes) : bytes_(bytes) {}
  [[nodiscard]] std::uint64_t size() const noexcept override { return bytes_.size(); }
  [[nodiscard]] bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    const std::uint64_t index = reads++;
    afterCancel |= raised;
    raised |= index == cancelAt;
    if (index == failAt) return false;
    if (offset > bytes_.size() || into.size() > bytes_.size() - offset) return false;
    if (badByte >= offset && badByte - offset < into.size()) {
      ++badReads;
      return false;
    }
    std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), into.size(), into.begin());
    bytesRead += into.size();
    return true;
  }
  [[nodiscard]] CancellationToken token() const noexcept {
    return {this, [](const void* self) noexcept { return static_cast<const Reader*>(self)->raised; }};
  }

  std::uint64_t failAt{kNever};
  std::uint64_t cancelAt{kNever};
  std::uint64_t badByte{kNever};
  bool raised{false};
  bool afterCancel{false};
  std::uint64_t reads{0};
  std::uint64_t bytesRead{0};
  std::uint64_t badReads{0};

 private:
  const Bytes& bytes_;
};

// What a walk said, one line for each event, and how it ended.
struct Said {
  std::vector<std::string> events;
  WalkStatus end{WalkEnd};
  bool operator==(const Said&) const = default;
};

std::string line(const WalkEvent& event, std::span<const FrameRange> frames) {
  std::string text = event.kind == WalkEvent::Kind::Cluster ? "cluster" : "block";
  const auto add = [&text](const char* name, auto value) {
    text += std::string(" ") + name + "=" + std::to_string(value);
  };
  add("at", event.offset);
  add("track", event.track);
  add("time", event.relativeTimestamp);
  add("stamp", event.timestamp);
  add("lacing", static_cast<int>(event.lacing));
  add("references", event.references);
  for (const auto& [name, flag] :
       {std::pair{"key", event.keyFrame}, {"simple", event.simpleBlock}, {"invisible", event.invisible},
        {"discardable", event.discardable}, {"state", event.codecState}, {"additions", event.blockAdditions},
        {"unknown", event.unknownSize}}) {
    if (flag) text += std::string(" ") + name;
  }
  if (event.duration) add("duration", *event.duration);
  if (event.discardPaddingNanoseconds) add("padding", *event.discardPaddingNanoseconds);
  for (std::size_t i = 0; i < event.frameCount; ++i) {
    text += " " + std::to_string(frames[i].bytes.offset) + "+" + std::to_string(frames[i].bytes.size);
  }
  return text;
}

struct Input {
  Bytes bytes;
  ByteRange range;
  bool segment{false};
  WalkLimits limits{};
  // Track 2 is not selected, 3 may not be laced, 200 has small frames.
  std::vector<TrackConstraint> tracks{{1}, {2, true, false}, {3, false}, {200, true, true, 300}};
};

// Repeats a call that was cancelled or failed once, as the callers do.
Said walk(const Input& input, Reader& reader) {
  static std::array<FrameRange, kMaximumLaceFrames> frames;
  BlockWalk walk(reader, input.limits, input.tracks);
  Said said;
  said.end = input.segment ? walk.enterSegment(input.range) : walk.enterCluster(input.range);
  bool retried = false;
  while (said.end == WalkOk) {
    WalkEvent event;
    const auto status = walk.next(event, frames, reader.token());
    if (status == WalkOk) {
      said.events.push_back(line(event, frames));
      expect(said.events.size() <= input.bytes.size(), "a walk ends");
      continue;
    }
    expect(event.kind == WalkEvent::Kind::None, "no event comes with a fault");
    if (status == WalkCancelled && std::exchange(reader.raised, false)) continue;
    if (status == WalkReadFailed && reader.failAt != kNever && !std::exchange(retried, true)) continue;
    said.end = status;
    expect(walk.next(event, frames, reader.token()) == status, "the last status is repeated");
  }
  return said;
}
Said walk(const Input& input) {
  Reader reader(input.bytes);
  return walk(input, reader);
}

// ---- generated Clusters ---------------------------------------------------

class Random {
 public:
  explicit Random(std::uint64_t seed) : state_(seed * 0x9E3779B97F4A7C15ULL + 1U) {}
  std::uint64_t below(std::uint64_t limit) {  // splitmix64
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return (z ^ (z >> 31U)) % limit;
  }
  bool oneIn(std::uint64_t n) { return below(n) == 0; }

 private:
  std::uint64_t state_;
};

Bytes octets(std::initializer_list<int> values) {
  Bytes bytes;
  for (const int value : values) bytes.push_back(static_cast<std::byte>(value));
  return bytes;
}

Bytes blockBody(std::uint64_t track, std::int16_t time, unsigned flags, const Bytes& rest) {
  Bytes body;
  appendVintOfWidth(body, track, track < 127 ? 1 : 2);
  append(body, signedBytes(time, 2));
  body.push_back(static_cast<std::byte>(flags));
  append(body, rest);
  return body;
}

// The sizes of a lace; the last one is never written.
Bytes laceTable(Lacing lacing, const std::vector<std::uint64_t>& sizes) {
  Bytes table;
  if (lacing == Lacing::None) return table;
  table.push_back(static_cast<std::byte>(sizes.size() - 1U));
  for (std::size_t i = 0; lacing != Lacing::Fixed && i + 1 < sizes.size(); ++i) {
    if (lacing == Lacing::Xiph) {
      table.insert(table.end(), sizes[i] / 255U, std::byte{255});
      table.push_back(static_cast<std::byte>(sizes[i] % 255U));
    } else if (i == 0) {
      appendSize(table, sizes[0]);
    } else {
      const auto delta = static_cast<std::int64_t>(sizes[i]) - static_cast<std::int64_t>(sizes[i - 1]);
      unsigned width = 1;
      std::int64_t bias = 63;
      while (delta < -bias || delta > bias) bias = (std::int64_t{1} << (7U * ++width - 1U)) - 1;
      appendVintOfWidth(table, static_cast<std::uint64_t>(delta + bias), width);
    }
  }
  return table;
}

// Writes one child of a Cluster at the end of `bytes`, and what a walk has to
// say about it into `said`.
void writeChild(Random& random, const std::vector<TrackConstraint>& tracks, Bytes& bytes, Said& said) {
  if (random.oneIn(4)) return append(bytes, element(random.oneIn(2) ? 0xEC : 0x5854, Bytes(random.below(40))));
  const TrackConstraint& track = tracks[random.below(tracks.size())];
  WalkEvent event;
  event.kind = WalkEvent::Kind::Block;
  event.offset = bytes.size();
  event.track = track.number;
  event.relativeTimestamp = static_cast<std::int16_t>(random.below(65536));
  if (track.lacingAllowed && random.oneIn(2)) event.lacing = static_cast<Lacing>(1 + random.below(3));
  const std::uint64_t largest = track.maximumBlockBytes != 0 ? track.maximumBlockBytes : random.oneIn(4) ? 900 : 12;
  std::vector<std::uint64_t> sizes(event.lacing == Lacing::None ? 1 : 2 + random.below(random.oneIn(9) ? 255 : 7));
  for (auto& size : sizes) {
    size = event.lacing == Lacing::Fixed && &size != sizes.data() ? sizes[0] : 1 + random.below(largest);
    if (event.lacing == Lacing::Xiph && largest > 255 && random.oneIn(3)) size = 255;
  }
  event.frameCount = static_cast<std::uint16_t>(sizes.size());
  event.invisible = random.oneIn(4);
  unsigned flags = static_cast<unsigned>(event.lacing) << 1U | (event.invisible ? 0x08U : 0U);
  Bytes payload = laceTable(event.lacing, sizes);
  for (const auto size : sizes) payload.insert(payload.end(), size, static_cast<std::byte>(random.below(256)));

  // Sizes may be written wider than they need to be.
  const auto open = [&random](Bytes& out, std::uint32_t id, const Bytes& data) {
    appendId(out, id);
    if (random.oneIn(3)) {
      appendVintOfWidth(out, data.size(), 4 + static_cast<unsigned>(random.below(5)));
    } else {
      appendSize(out, data.size());
    }
    append(out, data);
  };
  std::uint64_t behind = 0;  // bytes after the last frame
  event.simpleBlock = random.oneIn(2);
  if (event.simpleBlock) {
    event.keyFrame = random.oneIn(2);
    event.discardable = random.oneIn(4);
    flags |= (event.keyFrame ? 0x80U : 0U) | (event.discardable ? 0x01U : 0U);
    open(bytes, 0xA3, blockBody(track.number, event.relativeTimestamp, flags, payload));
  } else {
    Bytes before, after;
    const auto side = [&]() -> Bytes& { return random.oneIn(2) ? before : after; };
    event.references = static_cast<std::uint16_t>(random.oneIn(2) ? 0 : 1 + random.below(random.oneIn(5) ? 16 : 3));
    event.keyFrame = event.references == 0;
    for (std::int64_t n = 0; n < event.references; ++n) append(side(), element(0xFB, signedBytes(-1 - n, 2)));
    if (random.oneIn(2)) {
      event.duration = random.oneIn(6) ? 0 : random.below(1ULL << (1U + random.below(60)));
      append(side(), element(0x9B, *event.duration == 0 ? Bytes{} : unsignedBytes(*event.duration)));
    }
    if (random.oneIn(3)) {
      const unsigned width = 1 + static_cast<unsigned>(random.below(8));
      event.discardPaddingNanoseconds =
          static_cast<std::int64_t>(random.below(1ULL << (8U * width - 2U))) * (random.oneIn(2) ? -1 : 1);
      append(side(), element(0x75A2, signedBytes(*event.discardPaddingNanoseconds, width)));
    }
    if ((event.codecState = random.oneIn(6))) append(side(), element(0xA4, Bytes(random.below(6))));
    if ((event.blockAdditions = random.oneIn(6))) append(side(), element(0x75A1, Bytes(random.below(6))));
    behind = after.size();
    open(before, 0xA1, blockBody(track.number, event.relativeTimestamp, flags, payload));
    append(before, after);
    open(bytes, 0xA0, before);
  }
  if (!track.selected) return;
  std::vector<FrameRange> frames;
  std::uint64_t at = bytes.size() - behind;
  for (const auto size : sizes) at -= size;
  for (const auto size : sizes) {
    frames.push_back({{at, size}});
    at += size;
  }
  said.events.push_back(line(event, frames));
}

Input generated(std::uint64_t seed, Said& said) {
  Random random(seed);
  Input input;
  input.segment = random.oneIn(2);
  Bytes& bytes = input.bytes;
  bytes.resize(random.below(9));  // so that offsets do not start at 0
  input.range.offset = bytes.size();
  if (!input.segment) {
    for (std::uint64_t n = random.below(12); n > 0; --n) writeChild(random, input.tracks, bytes, said);
  } else {
    for (std::uint64_t n = 1 + random.below(4); n > 0; --n) {
      if (random.oneIn(3)) append(bytes, element(random.oneIn(2) ? 0x1C53BB6B : 0xEC, Bytes(random.below(9))));
      WalkEvent cluster;
      cluster.kind = WalkEvent::Kind::Cluster;
      cluster.offset = bytes.size();
      cluster.timestamp = random.oneIn(5) ? 0 : random.below(1ULL << 40U);
      cluster.unknownSize = random.oneIn(3);
      said.events.push_back(line(cluster, {}));
      appendId(bytes, 0x1F43B675);
      const std::size_t sizeAt = bytes.size();
      appendVintOfWidth(bytes, 0xFFFFFFFFFFFFFFULL, 8);
      const std::uint64_t children = random.below(6);
      const std::uint64_t stampAt = random.oneIn(4) ? random.below(children + 1) : 0;
      for (std::uint64_t i = 0; i <= children; ++i) {
        if (i == stampAt) append(bytes, element(0xE7, unsignedBytes(cluster.timestamp)));
        if (i < children) writeChild(random, input.tracks, bytes, said);
      }
      if (!cluster.unknownSize) {
        Bytes size;
        appendVintOfWidth(size, bytes.size() - sizeAt - 8, 8);
        std::copy(size.begin(), size.end(), bytes.begin() + static_cast<std::ptrdiff_t>(sizeAt));
      }
    }
  }
  input.range.size = bytes.size() - input.range.offset;
  return input;
}

void testGenerated() {
  for (std::uint64_t seed = 0; seed < 4000; ++seed) {
    Said expected;
    const Input input = generated(seed, expected);
    Reader reader(input.bytes);
    expect(walk(input, reader) == expected, "a generated Cluster is read as it was written");
    if (input.bytes.size() > 300 || seed >= 1500) continue;
    for (std::uint64_t at = 0; at < reader.reads; ++at) {
      Reader failing(input.bytes), cancelled(input.bytes);
      failing.failAt = at;
      cancelled.cancelAt = at;
      expect(walk(input, failing) == expected, "a read that fails once costs no event");
      expect(walk(input, cancelled) == expected && !cancelled.afterCancel,
             "a cancelled walk reads no more, and goes on without losing an event");
    }
    // Nothing is read in one piece any more, so this also splits every value.
    for (std::uint64_t at = 0; at < input.bytes.size(); ++at) {
      Reader damaged(input.bytes);
      damaged.badByte = at;
      const Said said = walk(input, damaged);
      expect(said == expected || (said.end == WalkReadFailed && said.events.size() <= expected.events.size() &&
                                  std::equal(said.events.begin(), said.events.end(), expected.events.begin())),
             "an unreadable byte ends the walk at the earliest where it is needed");
    }
  }
}

// ---- one rule at a time ---------------------------------------------------

Bytes simple(unsigned flags, const Bytes& rest, std::uint64_t track = 1) {
  return element(0xA3, blockBody(track, 5, flags, rest));
}
Bytes joined(std::initializer_list<Bytes> parts) {
  Bytes all;
  for (const Bytes& part : parts) append(all, part);
  return all;
}
Bytes group(std::initializer_list<Bytes> fields) { return element(0xA0, joined(fields)); }

void testRules() {
  const Bytes block = element(0xA1, octets({0x81, 0, 5, 0, 7, 7}));
  const Bytes reference = element(0xFB, signedBytes(-1));
  const Bytes padding = element(0x75A2, signedBytes(1));
  const Bytes duration = element(0x9B, octets({1}));
  Bytes references;
  for (int i = 0; i < 16; ++i) append(references, reference);
  Bytes lace{octets({2, 255, 255, 255, 0x23, 255, 0xF5})};  // Xiph: 800, 500, 1000
  lace.resize(lace.size() + 2300);
  Bytes full = octets({255});
  full.resize(257);

  struct Rule {
    const char* name;
    Bytes child;
    WalkStatus status;  // Ok: the walk goes on behind it
    std::size_t blocks{0};
  };
  const Rule rules[]{
      {"Xiph sizes over 255", simple(0x02, lace), WalkOk, 1},
      {"256 frames of one size", simple(0x04, full), WalkOk, 1},
      {"fixed sizes that do not divide", simple(0x04, octets({2, 1, 2, 3, 4})), WalkInvalid},
      {"a lace of one frame", simple(0x02, octets({0, 1})), WalkLimit},
      {"Xiph sizes cut short", simple(0x02, octets({1, 255, 255})), WalkInvalid},
      {"an empty frame", simple(0x02, octets({1, 0, 1, 2})), WalkInvalid},
      {"no byte left for the last frame", simple(0x02, octets({1, 2, 1, 2})), WalkInvalid},
      {"an EBML size of zero", simple(0x06, octets({1, 0x80, 1, 2})), WalkInvalid},
      {"an EBML difference to zero", simple(0x06, octets({2, 0x81, 0x80 + 62, 1, 2})), WalkInvalid},
      {"a frame at its cap", simple(0, Bytes(300), 200), WalkOk, 1},
      {"a frame over its cap", simple(0, Bytes(301), 200), WalkLimit},
      {"a Block without a frame", element(0xA3, octets({0x81, 0, 0, 0})), WalkInvalid},
      {"track zero", element(0xA3, octets({0x80, 0, 0, 0, 1})), WalkInvalid},
      {"a track nobody declared", simple(0, octets({1}), 9), WalkInvalid},
      {"a lace where the track has none", simple(0x04, octets({1, 1, 1}), 3), WalkInvalid},
      {"a broken lace of another track", simple(0x02, octets({0}), 2), WalkOk, 0},
      {"a reserved flag", simple(0x10, octets({1})), WalkInvalid},
      {"a group without a Block", group({reference}), WalkInvalid},
      {"a group with two Blocks", group({block, block}), WalkInvalid},
      {"a key flag in a group", group({element(0xA1, octets({0x81, 0, 5, 0x80, 7}))}), WalkInvalid},
      {"two durations", group({block, duration, duration}), WalkInvalid},
      {"two paddings", group({block, padding, padding}), WalkInvalid},
      {"a duration of nine bytes", group({block, element(0x9B, Bytes(9))}), WalkInvalid},
      {"16 references", group({block, references}), WalkOk, 1},
      {"17 references", group({block, references, reference}), WalkLimit},
      {"one reference to itself", group({block, element(0xFB, {})}), WalkOk, 1},
      {"a reference to itself among others", group({block, reference, element(0xFB, {})}), WalkInvalid},
      {"a huge codec state", group({block, element(0xA4, Bytes(300U << 10U))}), WalkLimit},
      {"a field of unknown size", group({octets({0xA1, 0xFF})}), WalkInvalid},
      {"a field that ends behind its group", group({octets({0xA1, 0x87, 0x81, 0, 0, 0, 1})}), WalkInvalid},
      {"Cues inside a Cluster", element(0x1C53BB6B, {}), WalkInvalid},
      {"a child of unknown size", octets({0xA3, 0xFF, 1, 2}), WalkInvalid},
      {"the one-byte ID 0x80", octets({0x80, 0x80}), WalkOk, 0},
      {"an ID of zero", octets({0x00, 0x80}), WalkInvalid},
      {"an ID of all ones", octets({0xFF, 0x80}), WalkInvalid},
      {"an ID longer than it needs", octets({0x40, 0x01, 0x80}), WalkInvalid},
      {"a size behind the end", octets({0xEC, 0x85, 1}), WalkInvalid}};
  const Bytes good = simple(0x80, octets({1, 2}));
  for (const Rule& rule : rules) {
    for (const bool segment : {false, true}) {
      Input input;
      input.segment = segment;
      input.bytes = joined({segment ? element(0xE7, octets({3})) : Bytes{}, good, rule.child});
      // Behind the last child nothing may hide that it runs past its parent.
      if (rule.status == WalkOk) append(input.bytes, good);
      if (segment) input.bytes = element(0x1F43B675, input.bytes);
      input.range.size = input.bytes.size();
      const Said said = walk(input);
      const std::size_t before = 1U + (segment ? 1U : 0U);
      const bool right = rule.status == WalkOk
                             ? said.end == WalkEnd && said.events.size() == before + rule.blocks + 1U
                             : said.end == rule.status && said.events.size() == before;
      expect(right, rule.name);
    }
  }
}

void testSegment() {
  const Bytes stamp = element(0xE7, octets({3}));
  const Bytes block = simple(0, octets({1}));
  const Bytes cues = element(0x1C53BB6B, Bytes(4));
  const Bytes open = octets({0x1F, 0x43, 0xB6, 0x75, 0xFF});  // a Cluster of unknown size
  const auto cluster = [](const Bytes& data) { return element(0x1F43B675, data); };
  struct Shape {
    const char* name;
    Bytes bytes;
    std::size_t events;
    WalkStatus end;
  };
  const Shape shapes[]{
      {"nothing", {}, 0, WalkEnd},
      {"a Cluster without a Timestamp", cluster(block), 0, WalkInvalid},
      {"a Timestamp behind the Blocks", cluster(joined({block, stamp})), 2, WalkEnd},
      {"two Timestamps", cluster(joined({stamp, block, stamp})), 2, WalkInvalid},
      {"unknown size ends at Cues", joined({open, stamp, block, cues}), 2, WalkEnd},
      {"unknown size ends at a Cluster", joined({open, stamp, open, stamp, block}), 3, WalkEnd},
      {"unknown size ends before its Timestamp", joined({open, cues}), 0, WalkInvalid},
      {"Cues of unknown size", octets({0x1C, 0x53, 0xBB, 0x6B, 0xFF}), 0, WalkInvalid},
      {"a Block outside a Cluster", block, 0, WalkInvalid},
      {"Void and CRC-32 outside a Cluster",
       joined({element(0xBF, Bytes(4)), element(0xEC, Bytes(4)), cluster(stamp)}), 1, WalkEnd}};
  for (const Shape& shape : shapes) {
    Input input;
    input.segment = true;
    input.bytes = shape.bytes;
    input.range.size = shape.bytes.size();
    const Said said = walk(input);
    expect(said.end == shape.end && said.events.size() == shape.events, shape.name);
  }
}

void testLimits() {
  Input input;
  input.bytes = joined({simple(0, octets({1})), group({element(0xA1, octets({0x81, 0, 5, 0, 7})), element(0x9B, {})}),
                        simple(0, octets({1}))});
  input.range.size = input.bytes.size();
  // Elements: 1 for each Block and 2 in the group.
  const std::size_t events[]{0, 1, 1, 1, 2, 3};
  for (std::uint32_t budget = 0; budget < std::size(events); ++budget) {
    input.limits.maximumElements = budget;
    const Said said = walk(input);
    expect(said.events.size() == events[budget] && said.end == (budget < 5 ? WalkLimit : WalkEnd),
           "every element is charged once, at any depth");
  }
  {  // The budget is exactly enough, and the first Block fails behind its header.
    Reader reader(input.bytes);
    reader.badByte = 3;
    BlockWalk walk(reader, input.limits, input.tracks);
    std::array<FrameRange, kMaximumLaceFrames> frames;
    WalkEvent event;
    expect(walk.enterCluster(input.range) == WalkOk, "a Cluster is entered");
    for (int n = 0; n < 9; ++n) {
      expect(walk.next(event, frames) == WalkReadFailed, "a lasting fault is reported again");
    }
    reader.badByte = kNever;
    int blocks = 0;
    while (walk.next(event, frames) == WalkOk) ++blocks;
    expect(blocks == 3, "a call that did not finish its child is not charged for it");
  }
  input.limits = {.maximumEncodedBlockBytes = 7};
  expect(walk(input).end == WalkLimit, "the cap on an encoded Block holds for a group");
  input.limits = {.maximumElementSizeWidth = 1};
  input.bytes = joined({octets({0xA3, 0x40, 5}), blockBody(1, 5, 0, octets({1}))});
  input.range.size = input.bytes.size();
  expect(walk(input).end == WalkInvalid, "a size may not be wider than the document says");
  input.limits = {};
  expect(walk(input).end == WalkEnd, "a size may be wider than it needs to be");
  input.range = {input.bytes.size(), 1};
  expect(walk(input).end == WalkInvalid, "a range behind the file is refused");
  input.range = {UINT64_MAX, 2};
  expect(walk(input).end == WalkInvalid, "a range that wraps is refused");
  input.range = {0, input.bytes.size()};
  input.tracks.resize(65, {7});
  expect(walk(input).end == WalkLimit, "more tracks than the walk holds are refused");
}

// ---- what it may cost -----------------------------------------------------

// Clusters of ten Blocks with frames of `frameBytes`, no two bytes alike nearby.
Bytes film(std::size_t clusters, std::size_t frameBytes, std::vector<ByteRange>& data) {
  Bytes bytes;
  for (std::size_t i = 0; i < clusters; ++i) {
    Bytes payload = element(0xE7, unsignedBytes(i));
    Bytes frame(frameBytes);
    for (std::size_t n = 0; n < frameBytes; ++n) frame[n] = static_cast<std::byte>(n * 7 + n / 256);
    for (int n = 0; n < 10; ++n) append(payload, simple(0x80, frame));
    append(bytes, element(0x1F43B675, payload));
    data.push_back({bytes.size() - payload.size(), payload.size()});
  }
  return bytes;
}

void testCost() {
  for (const auto& [frameBytes, mostReads, mostBytes] :
       {std::tuple{std::size_t{300}, std::uint64_t{24}, std::uint64_t{13 * 28672}},
        std::tuple{std::size_t{200'000}, std::uint64_t{130}, std::uint64_t{110 * 4096 + 2 * 28672 + 20 * 200'000}}}) {
    std::vector<ByteRange> clusters;
    const Bytes bytes = film(10 * (frameBytes == 300 ? 10 : 1), frameBytes, clusters);
    Reader reader(bytes);
    BlockWalk walk(reader, {}, std::array{TrackConstraint{1}});
    std::array<FrameRange, kMaximumLaceFrames> frames;
    WalkEvent event;
    std::size_t blocks = 0;
    for (const ByteRange cluster : clusters) {
      expect(walk.enterCluster(cluster) == WalkOk, "a Cluster is entered");
      while (walk.next(event, frames) == WalkOk) {
        ++blocks;
        std::array<std::byte, 8> start;
        const auto before = reader.reads;
        const ByteRange frame = frames[0].bytes;
        expect(walk.copy(frame.offset, start) && reader.reads == before,
               "the start of a frame is there already");
        Bytes whole(frame.size);
        const auto from = bytes.begin() + static_cast<std::ptrdiff_t>(frame.offset);
        Reader direct(bytes);
        BlockWalk other(direct, {}, {});
        if (blocks % 5 != 0) continue;
        expect(walk.copy(frame.offset, whole) && std::equal(whole.begin(), whole.end(), from) &&
                   other.copy(frame.offset, whole) && std::equal(whole.begin(), whole.end(), from),
               "a frame is copied whole, wherever its bytes are");
      }
    }
    expect(blocks == clusters.size() * 10 && reader.reads <= mostReads && reader.bytesRead <= mostBytes,
           "small frames are read past in windows that outlast a Cluster, large ones are skipped");
  }

  {  // Blocks of another track, each of which takes a read to get past.
    std::vector<ByteRange> clusters;
    const Bytes bytes = film(1, 200'000, clusters);
    for (std::uint64_t at = 0; at < 12; ++at) {
      Reader reader(bytes);
      reader.cancelAt = at;
      BlockWalk walk(reader, {}, std::array{TrackConstraint{1, true, false}});
      WalkEvent event;
      expect(walk.enterCluster(clusters[0]) == WalkOk, "a Cluster is entered");
      const auto status = walk.next(event, {}, reader.token());
      expect(status == (at < 10 ? WalkCancelled : WalkEnd) && !reader.afterCancel, "a cancelled call stops reading");
      const auto before = reader.reads;
      expect(walk.next(event, {}, reader.token()) == status && reader.reads == before, "and the next one does not read");
    }
  }

  std::vector<ByteRange> clusters;
  const Bytes bytes = film(1, 300, clusters);
  Reader reader(bytes);
  reader.badByte = clusters[0].offset + 200;  // in the first frame
  BlockWalk walk(reader, {}, std::array{TrackConstraint{1}});
  std::array<FrameRange, kMaximumLaceFrames> frames;
  WalkEvent event;
  expect(walk.enterCluster(clusters[0]) == WalkOk, "a Cluster is entered");
  std::size_t blocks = 0;
  while (walk.next(event, frames) == WalkOk) ++blocks;
  expect(blocks == 10 && reader.badReads == 1, "a bad sector in a frame is met once and costs no Block");
  std::array<std::byte, 300> frame;
  expect(!walk.copy(clusters[0].offset + 100, frame), "a frame that cannot be read is not made up");
}

}  // namespace

int main() {
  testGenerated();
  testRules();
  testSegment();
  testLimits();
  testCost();
  return failures == 0 ? 0 : 1;
}
