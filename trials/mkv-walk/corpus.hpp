// Inputs for the walk: Clusters written by a generator that also writes down
// what they contain, damaged copies of them, and whole files.
#pragma once

#include "walk.hpp"

#include "../../tests/support/ebml_builder.hpp"

#include "media/matroska_ebml.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>

namespace mkw {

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

inline std::vector<mkw_track> usualTracks() {
  return {{1, 8U << 20U, 1, 1}, {2, 256U << 10U, 0, 1}, {3, 8U << 20U, 1, 0}, {200, 300, 1, 1}};
}

inline void appendBlockHead(Bytes& body, std::uint64_t track, std::int32_t time,
                            std::uint32_t flags) {
  appendVintOfWidth(body, track, track < 128 ? 1 : 2);
  const std::uint32_t bits = static_cast<std::uint16_t>(time);
  for (const std::uint32_t octet : {bits >> 8U, bits & 0xFFU, flags}) {
    body.push_back(static_cast<std::byte>(octet));
  }
}

// The lace table for `sizes`; the last size is never written.
inline void appendLace(Bytes& body, std::uint32_t lacing,
                       const std::vector<std::uint64_t>& sizes) {
  body.push_back(static_cast<std::byte>(sizes.size() - 1U));
  for (std::size_t i = 0; lacing != MKW_LACE_FIXED && i + 1 < sizes.size(); ++i) {
    if (lacing == MKW_LACE_XIPH) {
      body.insert(body.end(), sizes[i] / 255U, std::byte{255});
      body.push_back(static_cast<std::byte>(sizes[i] % 255U));
    } else if (i == 0) {
      appendSize(body, sizes[0]);
    } else {
      const std::int64_t delta =
          static_cast<std::int64_t>(sizes[i]) - static_cast<std::int64_t>(sizes[i - 1]);
      unsigned width = 1;
      std::int64_t bias = 63;
      while (delta < -bias || delta > bias) bias = (std::int64_t{1} << (7U * ++width - 1U)) - 1;
      appendVintOfWidth(body, static_cast<std::uint64_t>(delta + bias), width);
    }
  }
}

// Writes Cluster children and, for the tracks that are selected, the events a
// correct walk must report for them.
class ClusterWriter {
 public:
  ClusterWriter(Random& random, const std::vector<mkw_track>& tracks)
      : random_(random), tracks_(tracks) {}

  void child() {
    switch (random_.below(8)) {
      case 0: append(payload, element(0xEC, Bytes(random_.below(40)))); return;  // Void
      case 1: append(payload, element(random_.oneIn(2) ? 0xABU : 0x5854U, Bytes(random_.below(5)))); return;
      case 2: case 3: group(); return;
      default: simple();
    }
  }

  Bytes payload;
  struct Event {
    mkw_event event{};  // offset and frame offsets count from the payload
    std::vector<mkw_frame> frames;
  };
  std::vector<Event> events;

 private:
  // Payload of a Block. `frames` gets offsets that count from its start.
  Bytes block(const mkw_track& track, bool simpleBlock, Event& out) {
    const std::uint32_t lacing =
        track.lacing_allowed != 0 && random_.oneIn(2) ? 1U + static_cast<std::uint32_t>(random_.below(3)) : 0U;
    const std::uint64_t largest = track.number == 200 ? 300 : (random_.oneIn(4) ? 900 : 12);
    std::vector<std::uint64_t> sizes(lacing == 0 ? 1 : 2 + random_.below(random_.oneIn(9) ? 255 : 7));
    for (auto& size : sizes) {
      size = lacing == MKW_LACE_FIXED && &size != sizes.data() ? sizes[0] : 1 + random_.below(largest);
      if (lacing == MKW_LACE_XIPH && largest > 255 && random_.oneIn(3)) size = 255;
    }
    out.event.relative_time = static_cast<std::int32_t>(random_.below(65536)) - 32768;
    out.event.lacing = lacing;
    out.event.track = track.number;
    out.event.frame_count = static_cast<std::uint32_t>(sizes.size());
    std::uint32_t flags = lacing << 1U;
    if (random_.oneIn(4)) { flags |= 0x08; out.event.flags |= MKW_INVISIBLE; }
    if (simpleBlock) {
      out.event.flags |= MKW_SIMPLE;
      if (random_.oneIn(2)) { flags |= 0x80; out.event.flags |= MKW_KEY; }
      if (random_.oneIn(4)) { flags |= 0x01; out.event.flags |= MKW_DISCARDABLE; }
    }
    Bytes body;
    appendBlockHead(body, track.number, out.event.relative_time, flags);
    if (lacing != 0) appendLace(body, lacing, sizes);
    for (const std::uint64_t size : sizes) {
      out.frames.push_back({body.size(), size});
      body.insert(body.end(), size, static_cast<std::byte>(random_.below(256)));
    }
    return body;
  }
  void keep(Event&& event, std::uint64_t at, std::uint64_t blockData, const mkw_track& track) {
    event.event.kind = MKW_BLOCK;
    event.event.offset = at;
    for (auto& frame : event.frames) frame.offset += blockData;
    if (track.selected != 0) events.push_back(std::move(event));
  }
  // Sizes may be written wider than they need to be.
  std::uint64_t open(Bytes& out, std::uint32_t id, std::uint64_t size) {
    appendId(out, id);
    if (random_.oneIn(3)) {
      appendVintOfWidth(out, size, 4 + static_cast<unsigned>(random_.below(5)));
    } else {
      appendSize(out, size);
    }
    return out.size();
  }
  void simple() {
    const mkw_track& track = tracks_[random_.below(tracks_.size())];
    Event event;
    const Bytes body = block(track, true, event);
    const std::uint64_t at = payload.size();
    const std::uint64_t data = open(payload, 0xA3, body.size());
    append(payload, body);
    keep(std::move(event), at, data, track);
  }
  void group() {
    const mkw_track& track = tracks_[random_.below(tracks_.size())];
    Event event;
    const Bytes body = block(track, false, event);
    Bytes fields;
    std::uint64_t data = 0;
    const std::uint64_t blockAt = random_.below(5);
    const std::uint64_t references = random_.oneIn(2) ? 0 : 1 + random_.below(random_.oneIn(5) ? 16 : 3);
    for (std::uint64_t i = 0; i < 5; ++i) {
      if (i == blockAt) {
        data = open(fields, 0xA1, body.size());
        append(fields, body);
      }
      if (i == 0 && random_.oneIn(2)) {
        event.event.duration = random_.oneIn(6) ? 0 : random_.below(1ULL << (1U + random_.below(60)));
        event.event.flags |= MKW_HAS_DURATION;
        append(fields, event.event.duration == 0 && random_.oneIn(2)
                           ? element(0x9B, {}) : uintElement(0x9B, event.event.duration));
      }
      if (i == 1 && random_.oneIn(3)) {
        const unsigned width = 1 + static_cast<unsigned>(random_.below(8));
        const std::int64_t most = static_cast<std::int64_t>(1ULL << (8U * width - 2U));
        event.event.discard_padding =
            static_cast<std::int64_t>(random_.below(static_cast<std::uint64_t>(most))) * (random_.oneIn(2) ? -1 : 1);
        event.event.flags |= MKW_HAS_PADDING;
        append(fields, signedElement(0x75A2, event.event.discard_padding, width));
      }
      if (i == 2) {
        for (std::uint64_t n = 0; n < references; ++n) append(fields, signedElement(0xFB, -1 - static_cast<std::int64_t>(n), 2));
      }
      if (i == 3 && random_.oneIn(6)) {
        event.event.flags |= MKW_CODEC_STATE;
        append(fields, element(0xA4, Bytes(random_.below(6))));
      }
      if (i == 4 && random_.oneIn(6)) {
        event.event.flags |= MKW_ADDITIONS;
        append(fields, element(0x75A1, Bytes(random_.below(6))));
      }
    }
    event.event.references = static_cast<std::uint32_t>(references);
    if (references == 0) event.event.flags |= MKW_KEY;
    const std::uint64_t at = payload.size();
    data += open(payload, 0xA0, fields.size());
    append(payload, fields);
    keep(std::move(event), at, data, track);
  }

  Random& random_;
  const std::vector<mkw_track>& tracks_;
};

inline void expectEvents(trial::Stream& stream, const ClusterWriter& writer, std::uint64_t base) {
  for (auto item : writer.events) {
    item.event.offset += base;
    for (auto& frame : item.frames) frame.offset += base;
    record(stream, item.event, item.frames.data());
  }
}

// A valid input and the stream a correct walk gives for it.
inline Case generated(std::uint64_t seed, trial::Stream& expected) {
  Random random(seed);
  Case result;
  result.tracks = usualTracks();
  result.scope = random.oneIn(2) ? MKW_SEGMENT_DATA : MKW_CLUSTER_DATA;
  result.name = "generated " + std::to_string(seed);
  result.bytes = Bytes(random.below(9));  // so that offsets do not start at 0
  result.offset = result.bytes.size();
  expected.status = MKW_END;
  if (result.scope == MKW_CLUSTER_DATA) {
    ClusterWriter writer(random, result.tracks);
    for (std::uint64_t n = random.below(12); n > 0; --n) writer.child();
    expectEvents(expected, writer, result.bytes.size());
    append(result.bytes, writer.payload);
  } else {
    for (std::uint64_t n = 1 + random.below(4); n > 0; --n) {
      if (random.oneIn(3)) append(result.bytes, element(random.oneIn(2) ? 0x1C53BB6BU : 0xECU, Bytes(random.below(9))));
      ClusterWriter writer(random, result.tracks);
      const std::uint64_t timestamp = random.oneIn(5) ? 0 : random.below(1ULL << 40U);
      const Bytes stamp = timestamp == 0 && random.oneIn(2) ? element(0xE7, {}) : uintElement(0xE7, timestamp);
      const std::uint64_t children = random.below(6);
      const std::uint64_t stampAt = random.oneIn(4) ? random.below(children + 1) : 0;
      for (std::uint64_t i = 0; i <= children; ++i) {
        if (i == stampAt) append(writer.payload, stamp);
        if (i < children) writer.child();
      }
      const bool unknown = random.oneIn(3);
      mkw_event cluster{};
      cluster.kind = MKW_CLUSTER;
      cluster.flags = unknown ? MKW_UNKNOWN_SIZE : 0U;
      cluster.offset = result.bytes.size();
      cluster.timestamp = timestamp;
      record(expected, cluster, nullptr);
      appendId(result.bytes, 0x1F43B675);
      if (unknown) {
        appendVintOfWidth(result.bytes, 0xFFFFFFFFFFFFFFULL, 8);
      } else {
        appendSize(result.bytes, writer.payload.size());
      }
      expectEvents(expected, writer, result.bytes.size());
      append(result.bytes, writer.payload);
    }
  }
  result.size = result.bytes.size() - result.offset;
  return result;
}

// Shapes the generator does not write: each is one rule of CONTRACT.md.
inline std::vector<Case> handWritten() {
  const auto octets = [](std::initializer_list<int> values) {
    Bytes bytes;
    for (const int value : values) bytes.push_back(static_cast<std::byte>(value));
    return bytes;
  };
  const auto simple = [&](int flags, Bytes rest, std::uint64_t track = 1) {
    Bytes body;
    appendBlockHead(body, track, 5, static_cast<std::uint32_t>(flags));
    append(body, rest);
    return element(0xA3, body);
  };
  const auto group = [&](std::initializer_list<Bytes> fields) {
    Bytes body;
    for (const Bytes& field : fields) append(body, field);
    return element(0xA0, body);
  };
  const Bytes inner = octets({0x81, 0, 5, 0, 7, 7});
  const Bytes block = element(0xA1, inner);
  const Bytes reference = signedElement(0xFB, -1);
  Bytes manyReferences;
  for (int i = 0; i < 17; ++i) append(manyReferences, reference);
  Bytes wide;  // a track number in eight bytes
  appendVintOfWidth(wide, 1, 8);
  append(wide, octets({0, 5, 0x80, 9}));
  Bytes lace255{std::byte{1}, std::byte{255}, std::byte{0}};
  lace255.resize(lace255.size() + 300);
  Bytes xiph{std::byte{2}, std::byte{255}, std::byte{255}, std::byte{255}, std::byte{0x23}, std::byte{255}, std::byte{0xF5}};
  xiph.resize(xiph.size() + 2300);
  Bytes ebml{std::byte{2}, std::byte{0x43}, std::byte{0x20}, std::byte{0x5E}, std::byte{0xD3}};
  ebml.resize(ebml.size() + 2300);
  Bytes full{std::byte{255}};
  full.resize(257);
  const std::vector<std::pair<const char*, Bytes>> children{
      {"xiph 800 500 1000", simple(0x02, xiph)},
      {"ebml 800 500 1000", simple(0x06, ebml)},
      {"xiph size 255", simple(0x02, lace255)},
      {"256 fixed frames", simple(0x04, full)},
      {"fixed does not divide", simple(0x04, octets({2, 1, 2, 3, 4}))},
      {"lace of one frame", simple(0x02, octets({0, 1}))},
      {"lace without a count", simple(0x02, {})},
      {"xiph runs out", simple(0x02, octets({1, 255, 255}))},
      {"xiph zero frame", simple(0x02, octets({1, 0, 1, 2}))},
      {"xiph leaves no last frame", simple(0x02, octets({1, 2, 1, 2}))},
      {"ebml zero first", simple(0x06, octets({1, 0x80, 1, 2}))},
      {"ebml delta to zero", simple(0x06, octets({2, 0x81, 0x80, 1, 2}))},
      {"ebml all-ones size", simple(0x06, octets({1, 0xFF, 1, 2}))},
      {"frame over its cap", simple(0, Bytes(301), 200)},
      {"frame at its cap", simple(0, Bytes(300), 200)},
      {"empty Block", element(0xA3, {})},
      {"Block of a track number only", element(0xA3, octets({0x81}))},
      {"Block without payload", element(0xA3, octets({0x81, 0, 0, 0}))},
      {"track zero", element(0xA3, octets({0x80, 0, 0, 0, 1}))},
      {"track not declared", simple(0, octets({1}), 9)},
      {"lacing where it is not allowed", simple(0x04, octets({0, 1, 1}), 3)},
      {"unselected with a broken lace", simple(0x02, octets({0}), 2)},
      {"reserved flag", simple(0x10, octets({1}))},
      {"wide track number", element(0xA3, wide)},
      {"group without a Block", group({reference})},
      {"group with two Blocks", group({block, block})},
      {"group key flag", group({element(0xA1, octets({0x81, 0, 5, 0x80, 7}))})},
      {"group ends in a plain field", group({block, element(0xEC, Bytes(3))})},
      {"two durations", group({block, uintElement(0x9B, 1), uintElement(0x9B, 1)})},
      {"two paddings", group({block, signedElement(0x75A2, 1), signedElement(0x75A2, 1)})},
      {"two codec states", group({block, element(0xA4, {}), element(0xA4, {})})},
      {"two additions", group({block, element(0x75A1, {}), element(0x75A1, {})})},
      {"nine-byte duration", group({block, element(0x9B, Bytes(9))})},
      {"nine-byte reference", group({block, element(0xFB, Bytes(9))})},
      {"16 references", group({block, Bytes(manyReferences.begin(), manyReferences.end() - 3)})},
      {"17 references", group({block, manyReferences})},
      {"one zero reference", group({block, element(0xFB, {})})},
      {"a zero among references", group({block, reference, element(0xFB, octets({0}))})},
      {"huge codec state", group({block, element(0xA4, Bytes(300U << 10U))})},
      {"unknown size inside a group", group({octets({0xA1, 0xFF})})},
      {"group child past its end", group({octets({0xA1, 0x87, 0x81, 0, 0, 0, 1})})},
      {"Cues inside a group", group({block, element(0x1C53BB6B, {})})},
      {"Segment inside", element(0x18538067, {})},
      {"EBML header inside", element(0x1A45DFA3, {})},
      {"Cues inside", element(0x1C53BB6B, {})},
      {"Timestamp again", uintElement(0xE7, 4)},
      {"nine-byte Timestamp", element(0xE7, Bytes(9))},
      {"child of unknown size", octets({0xA3, 0xFF, 1, 2})},
      {"id 0x80", octets({0x80, 0x80})},
      {"id zero", octets({0x00, 0x80})},
      {"id all ones", octets({0xFF, 0x80})},
      {"id longer than needed", octets({0x40, 0x01, 0x80})},
      {"id five wide", octets({0x08, 1, 1, 1, 1, 0x80})},
      {"size zero first byte", octets({0xEC, 0x00})},
      {"size past the end", octets({0xEC, 0x85, 1})},
      {"size cut off", octets({0xEC, 0x40})},
      {"id cut off", octets({0x42})},
      {"size near 2^56", octets({0xEC, 0x01, 0xFE, 0xFE, 0xFE, 0xFE, 0xFE, 0xFE, 0xFE})}};
  std::vector<Case> cases;
  for (const auto& [name, child] : children) {
    for (const std::uint32_t scope : {MKW_CLUSTER_DATA, MKW_SEGMENT_DATA}) {
      for (const bool last : {false, true}) {
        Bytes payload = scope == MKW_SEGMENT_DATA ? uintElement(0xE7, 3) : Bytes{};
        append(payload, simple(0x80, octets({1, 2})));
        append(payload, child);
        if (!last) append(payload, simple(0x80, octets({3, 4, 5})));
        Case item;
        item.name = std::string(name) + (last ? ", last" : "") + (scope == MKW_SEGMENT_DATA ? ", segment" : "");
        item.scope = scope;
        item.tracks = usualTracks();
        item.bytes = scope == MKW_SEGMENT_DATA ? element(0x1F43B675, payload) : payload;
        item.size = item.bytes.size();
        cases.push_back(std::move(item));
      }
    }
  }
  const Bytes stamp = uintElement(0xE7, 3);
  Bytes open;  // a Cluster of unknown size
  appendId(open, 0x1F43B675);
  open.push_back(std::byte{0xFF});
  const auto joined = [](std::initializer_list<Bytes> parts) {
    Bytes all;
    for (const Bytes& part : parts) append(all, part);
    return all;
  };
  const std::vector<std::pair<const char*, Bytes>> segments{
      {"empty segment", {}},
      {"no Timestamp", element(0x1F43B675, simple(0, octets({1})))},
      {"empty Cluster", element(0x1F43B675, {})},
      {"Timestamp last", element(0x1F43B675, joined({simple(0, octets({1})), stamp}))},
      {"fault before a late Timestamp", element(0x1F43B675, joined({octets({0xA3, 0xFF}), stamp}))},
      {"bad Block before a late Timestamp", element(0x1F43B675, joined({simple(0x10, octets({1})), stamp}))},
      {"unknown size ends at Cues", joined({open, stamp, simple(0, octets({1})), element(0x1C53BB6B, Bytes(4))})},
      {"unknown size ends at Tags", joined({open, stamp, element(0x1254C367, Bytes(4))})},
      {"unknown size ends at a Cluster", joined({open, stamp, open, stamp, simple(0, octets({1}))})},
      {"unknown size without a Timestamp", joined({open, element(0x1C53BB6B, Bytes(4))})},
      {"unknown size then an EBML header", joined({open, stamp, element(0x1A45DFA3, {})})},
      {"unknown size ends at a broken Cues", joined({open, stamp, simple(0, octets({1})), octets({0x1C, 0x53, 0xBB, 0x6B, 0x88, 1})})},
      {"Cues of unknown size", octets({0x1C, 0x53, 0xBB, 0x6B, 0xFF})},
      {"short id at segment level", element(0xA3, Bytes(3))},
      {"CRC-32 and Void at segment level", joined({element(0xBF, Bytes(4)), element(0xEC, Bytes(4))})}};
  for (const auto& [name, bytes] : segments) {
    Case item;
    item.name = name;
    item.scope = MKW_SEGMENT_DATA;
    item.tracks = usualTracks();
    item.bytes = bytes;
    item.size = bytes.size();
    cases.push_back(std::move(item));
  }
  // Limits, each at and one past its edge.
  const Bytes three = joined({simple(0, octets({1})), group({block, reference}), simple(0, octets({1}))});
  const auto limited = [&](const char* name, auto change) {
    Case item;
    item.name = name;
    item.tracks = usualTracks();
    item.bytes = three;
    item.size = three.size();
    change(item);
    cases.push_back(std::move(item));
  };
  for (std::uint32_t n = 1; n <= 6; ++n) limited("element budget", [n](Case& item) { item.limits.max_elements = n; });
  for (std::uint32_t n = 6; n <= 13; ++n) limited("encoded Block cap", [n](Case& item) { item.limits.max_block_bytes = n; });
  limited("no references", [](Case& item) { item.limits.max_references = 0; });
  limited("size width 1", [](Case& item) { item.limits.max_size_width = 1; item.bytes[1] = std::byte{0x40}; });
  limited("range past the file", [](Case& item) { item.size += 1; });
  limited("range that wraps", [](Case& item) { item.offset = UINT64_MAX; item.size = 2; });
  limited("no tracks", [](Case& item) { item.tracks.clear(); });
  limited("65 tracks", [](Case& item) { item.tracks.resize(65, {1, 1, 1, 1}); });
  return cases;
}

inline void damage(Random& random, Case& input) {
  if (input.bytes.empty()) return;
  for (std::uint64_t n = 1 + random.below(3); n > 0; --n) {
    const auto at = static_cast<std::ptrdiff_t>(random.below(input.bytes.size()));
    switch (random.below(6)) {
      case 0: input.bytes[static_cast<std::size_t>(at)] ^= static_cast<std::byte>(1U << random.below(8)); break;
      case 1: input.bytes[static_cast<std::size_t>(at)] = static_cast<std::byte>(random.below(256)); break;
      case 2: input.bytes[static_cast<std::size_t>(at)] = random.oneIn(2) ? std::byte{0xFF} : std::byte{0}; break;
      case 3: input.bytes.insert(input.bytes.begin() + at, static_cast<std::byte>(random.below(256))); break;
      case 4: if (input.bytes.size() > 1) input.bytes.erase(input.bytes.begin() + at); break;
      default: input.bytes.resize(static_cast<std::size_t>(at) + 1U);
    }
  }
  input.offset = std::min<std::uint64_t>(input.offset, input.bytes.size());
  input.size = input.bytes.size() - input.offset;
  input.name += ", damaged";
  // Tight limits too, so that two refusals meet and their order shows. The
  // budget of a Segment walk is left alone: CONTRACT.md does not fix it.
  if (random.oneIn(4)) input.limits.max_size_width = 1 + static_cast<std::uint32_t>(random.below(3));
  if (random.oneIn(4)) input.limits.max_block_bytes = 5 + random.below(60);
  if (random.oneIn(4)) input.limits.max_frames = 1 + static_cast<std::uint32_t>(random.below(5));
  if (random.oneIn(4)) input.limits.max_references = static_cast<std::uint32_t>(random.below(3));
  if (random.oneIn(4)) input.limits.max_codec_state_bytes = random.below(4);
  if (random.oneIn(4) && !input.tracks.empty()) input.tracks[0].max_frame_bytes = 1 + random.below(20);
  if (random.oneIn(4) && input.scope == MKW_CLUSTER_DATA) input.limits.max_elements = 1 + static_cast<std::uint32_t>(random.below(12));
}

// A whole file: its Segment with every track and with each one alone, every
// Cluster, and its bytes taken as if they were a Cluster.
inline std::vector<Case> fromFile(const std::filesystem::path& path) {
  using namespace wam::media::matroska;
  std::ifstream stream(path, std::ios::binary);
  Bytes bytes;
  for (std::istreambuf_iterator<char> at(stream), end; at != end; ++at) bytes.push_back(static_cast<std::byte>(*at));
  struct Reader final : wam::media::SeekableByteReader {
    explicit Reader(const Bytes& value) : bytes(value) {}
    std::uint64_t size() const noexcept override { return bytes.size(); }
    bool readAt(std::uint64_t offset, std::span<std::byte> destination) noexcept override {
      if (offset > bytes.size() || destination.size() > bytes.size() - offset) return false;
      std::memcpy(destination.data(), bytes.data() + offset, destination.size());
      return true;
    }
    const Bytes& bytes;
  } reader(bytes);
  struct Shape final : Visitor {
    VisitorAction onSegment(const SegmentInfo& value) noexcept override { segment = value.data; return VisitorAction::Continue; }
    VisitorAction onTrackEntry(const TrackEntry& entry) noexcept override {
      tracks.push_back({entry.number, 8U << 20U, 1, entry.lacingAllowed ? 1U : 0U});
      return VisitorAction::Continue;
    }
    VisitorAction onCluster(const Cluster&) noexcept override { return VisitorAction::Stop; }
    wam::media::ByteRange segment;
    std::vector<mkw_track> tracks;
  } shape;
  static_cast<void>(parseDocument(reader, shape));
  Case base;
  base.name = path.filename().string();
  base.bytes = bytes;
  base.size = bytes.size();
  base.tracks = usualTracks();
  std::vector<Case> cases{base};
  base.scope = MKW_SEGMENT_DATA;
  cases.push_back(base);
  if (shape.tracks.empty() || shape.tracks.size() > MKW_MAX_TRACKS || shape.segment.size == 0) return cases;
  base.tracks = shape.tracks;
  base.offset = shape.segment.offset;
  base.size = shape.segment.size;
  cases.push_back(base);
  for (std::size_t only = 0; only < shape.tracks.size() && only < 4; ++only) {
    for (std::size_t i = 0; i < base.tracks.size(); ++i) base.tracks[i].selected = i == only ? 1 : 0;
    cases.push_back(base);
  }
  base.tracks = shape.tracks;
  base.scope = MKW_CLUSTER_DATA;
  ParseOptions options;
  if (auto cursor = beginSegmentChildCursor(reader, shape.segment, options)) {
    for (int n = 0; n < 200 && !cursor->done(); ++n) {
      const auto child = readNextSegmentChild(reader, *cursor, options);
      if (!child.child) break;
      if (child.child->kind() != MasterKind::Cluster) continue;
      base.offset = child.child->data().offset;
      base.size = child.child->data().size;
      cases.push_back(base);
    }
  }
  return cases;
}

}  // namespace mkw
