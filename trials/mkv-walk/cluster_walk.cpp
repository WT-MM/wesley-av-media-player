#include "cluster_walk.hpp"

#include <algorithm>
#include <bit>
#include <limits>

namespace wam::media::matroska {
namespace {

constexpr std::uint32_t kSimpleBlock{0xA3};
constexpr std::uint32_t kBlockGroup{0xA0};
constexpr std::uint32_t kTimestamp{0xE7};
constexpr std::uint32_t kCluster{0x1F43B675};
constexpr std::uint32_t kSegment{0x18538067};
constexpr std::uint32_t kEbmlHeader{0x1A45DFA3};

// The IDs that end a Cluster of unknown size. Besides the named ones: SeekHead,
// Info, Tracks, Cues, Chapters, Attachments, Tags.
[[nodiscard]] bool outsideCluster(std::uint32_t id) noexcept {
  constexpr std::array<std::uint32_t, 10> kIds{
      kCluster,   kSegment,   kEbmlHeader, 0x114D9B74, 0x1549A966,
      0x1654AE6B, 0x1C53BB6B, 0x1043A770,  0x1941A469, 0x1254C367};
  return id >> 28U != 0 && std::ranges::find(kIds, id) != kIds.end();
}

struct Range {
  std::uint64_t at;
  std::uint64_t end;
};

// A range of the file as a decoder sees it: the first `have` bytes are there,
// and eight can be loaded at any of them.
struct Piece {
  const std::byte* bytes;
  std::uint64_t have;
  Range range;
};

// decode() is pure, and returns how many bytes of the piece the value takes. If
// that is more than it has, the value means nothing yet. What is refused takes
// more than any piece has.
constexpr std::uint64_t kRefused{std::numeric_limits<std::uint64_t>::max()};

[[nodiscard]] std::uint64_t load(const std::byte* bytes) noexcept {
  std::uint64_t word = 0;
  for (int i = 0; i < 8; ++i) {
    word = word << 8U | std::to_integer<std::uint64_t>(bytes[i]);
  }
  return word;
}

[[nodiscard]] std::uint64_t decode(const Piece& piece,
                                   std::uint8_t& byte) noexcept {
  byte = std::to_integer<std::uint8_t>(*piece.bytes);
  return 1;
}

// All of the piece as one big-endian number; an empty one is 0.
struct Number {
  std::uint64_t value;
  std::int64_t signedValue;
};

[[nodiscard]] std::uint64_t decode(const Piece& piece,
                                   Number& number) noexcept {
  const std::uint64_t width = piece.range.end - piece.range.at;
  number = {0, 0};
  if (width == 0) return 0;
  if (width > 8) return kRefused;
  const std::uint64_t word = load(piece.bytes);
  const std::uint64_t unused = 64 - 8 * width;
  number = {word >> unused, static_cast<std::int64_t>(word) >> unused};
  return width;
}

// A variable-length integer without its marker bit.
struct Vint {
  std::uint64_t value;
  std::uint64_t ones;  // the largest value of this width
  std::uint64_t width;
};

[[nodiscard]] std::uint64_t decode(const Piece& piece, Vint& vint,
                                   std::uint64_t from = 0,
                                   std::uint64_t widest = 8) noexcept {
  if (from >= piece.have) return from + 1;
  const std::uint64_t word = load(piece.bytes + from);
  const auto width = static_cast<std::uint64_t>(std::countl_zero(word)) + 1;
  if (width > widest) return kRefused;
  const std::uint64_t ones = (std::uint64_t{1} << (7 * width)) - 1;
  vint = {word >> (64 - 8 * width) & ones, ones, width};
  return from + width;
}

// The header of an element, and where its data is.
struct Element {
  std::uint32_t id;
  std::uint32_t sizeWidth;
  bool unknownSize;
  Range data;
};

[[nodiscard]] std::uint64_t decode(const Piece& piece,
                                   Element& element) noexcept {
  Vint id;
  std::uint64_t used = decode(piece, id, 0, 4);
  if (used > piece.have) return used;
  // The shortest form, and not all ones. This lets 0x80 pass, which is legal.
  if (id.value == id.ones || id.value < id.ones >> 7U) return kRefused;
  Vint size;
  used = decode(piece, size, used);
  if (used > piece.have) return used;
  const std::uint64_t data = piece.range.at + used;
  const bool unknown = size.value == size.ones;
  if (!unknown && size.value > piece.range.end - data) return kRefused;
  element = {static_cast<std::uint32_t>(id.value | (id.ones + 1)),
             static_cast<std::uint32_t>(size.width),
             unknown,
             {data, unknown ? piece.range.end : data + size.value}};
  return used;
}

// The start of a Block, and where its lace or only frame is.
struct Head {
  std::uint64_t track;
  std::int16_t time;
  std::uint8_t flags;
  Range payload;
};

[[nodiscard]] std::uint64_t decode(const Piece& piece, Head& head) noexcept {
  Vint track;
  std::uint64_t used = decode(piece, track);
  if (used > piece.have) return used;
  if (track.value == 0) return kRefused;
  const std::uint64_t word = load(piece.bytes + used);
  used += 3;
  if (used > piece.have) return used;
  head = {track.value,
          static_cast<std::int16_t>(word >> 48U),
          static_cast<std::uint8_t>(word >> 40U),
          {piece.range.at + used, piece.range.end}};
  return head.payload.at == head.payload.end ? kRefused : used;
}

// What is known of a Block before its track is looked up.
struct Block {
  mkw_event event{};
  Range payload{0, 0};
};

// Marks a field that may come once. False if it is the second.
[[nodiscard]] bool first(mkw_event& event, std::uint32_t flag) noexcept {
  const bool seen = (event.flags & flag) != 0;
  event.flags |= flag;
  return !seen;
}

}  // namespace

// One call of next(), with what the caller lends to it.
struct ClusterWalk::Step {
  ClusterWalk& walk;
  mkw_event& out;
  std::span<mkw_frame> frames;

  // Decodes a Value from the start of a range that lies inside stop_.
  template <typename Value>
  Status take(Range range, Value& value) noexcept {
    for (;;) {
      const std::uint64_t from = std::min(range.at - walk.base_, walk.present_);
      const std::uint64_t have =
          std::min(walk.present_ - from, range.end - range.at);
      const std::uint64_t used =
          decode(Piece{walk.window_.data() + from, have, range}, value);
      if (used <= have) return Ok;
      if (used > range.end - range.at) return Invalid;
      if (Status status = fetch(range.at, used); status != Ok) return status;
    }
  }

  // Makes `count` bytes at `at` present, of which the last is not.
  Status fetch(std::uint64_t at, std::uint64_t count) noexcept {
    const auto window = std::span(walk.window_);
    const std::uint64_t from = std::min(at - walk.base_, walk.present_);
    walk.present_ -= from;
    std::copy_n(window.begin() + static_cast<std::ptrdiff_t>(from),
                walk.present_, window.begin());
    walk.base_ = at;
    const std::uint64_t need = at + count;
    std::uint64_t ahead = std::min((0 - need) % kPage, walk.stop_ - need);
    for (;; ahead = 0) {
      const std::uint64_t missing = count + ahead - walk.present_;
      const bool read = walk.reader_.readAt(
          at + walk.present_, window.subspan(walk.present_, missing));
      if (read) walk.present_ += missing;
      if (walk.token_.cancelled()) return Cancelled;
      if (read) return Ok;
      // What failed may be a byte that nobody needs: try without those.
      if (ahead == 0) return Io;
    }
  }

  Status run() noexcept {
    if (walk.token_.cancelled()) return Cancelled;
    for (;;) {
      if (walk.at_ == walk.end_) {
        if (walk.end_ == walk.stop_) return End;
        walk.end_ = walk.stop_;
        walk.level_ = Level::Segment;
      }
      if (walk.level_ != Level::Segment && walk.left_ == 0) return Limit;
      Element child;
      Status status = take({walk.at_, walk.end_}, child);
      if (status != Ok) return status;
      if (child.sizeWidth > walk.limits_.max_size_width) return Invalid;
      if (walk.level_ == Level::OpenCluster && outsideCluster(child.id)) {
        walk.level_ = Level::Segment;
      }
      status = walk.level_ == Level::Segment ? segmentChild(child)
                                             : clusterChild(child);
      if (status != Ok || out.kind != 0) return status;
    }
  }

  // Reports a Cluster and goes into it; skips anything else.
  Status segmentChild(const Element& child) noexcept {
    if (child.id != kCluster) {
      const bool isVoidOrCrc = child.id == 0xEC || child.id == 0xBF;
      if ((child.id >> 28U == 0 && !isVoidOrCrc) || child.unknownSize ||
          child.id == kSegment || child.id == kEbmlHeader) {
        return Invalid;
      }
      walk.at_ = child.data.end;
      return Ok;
    }
    if (Status status = timestamp(child.data); status != Ok) return status;
    out.kind = MKW_CLUSTER;
    out.offset = walk.at_;
    if (child.unknownSize) out.flags = MKW_UNKNOWN_SIZE;
    walk.level_ = child.unknownSize ? Level::OpenCluster : Level::Cluster;
    walk.left_ = walk.limits_.max_elements;
    walk.at_ = child.data.at;
    walk.end_ = child.data.end;
    return Ok;
  }

  // Finds the Timestamp of a Cluster, normally its first child.
  Status timestamp(Range cluster) noexcept {
    for (std::uint32_t n = walk.limits_.max_elements; n > 0; --n) {
      Element child;
      if (Status status = take(cluster, child); status != Ok) return status;
      if (child.sizeWidth > walk.limits_.max_size_width || child.unknownSize ||
          outsideCluster(child.id)) {
        return Invalid;
      }
      if (child.id == kTimestamp) {
        Number number;
        const Status status = take(child.data, number);
        out.timestamp = number.value;
        walk.timestamp_ = cluster.at;
        return status;
      }
      cluster.at = child.data.end;
    }
    return Limit;
  }

  // Reports the Block of a selected track; skips anything else.
  Status clusterChild(const Element& child) noexcept {
    if (child.unknownSize || outsideCluster(child.id)) return Invalid;
    if (child.id == kTimestamp && walk.level_ != Level::LoneCluster &&
        walk.at_ != walk.timestamp_) {
      return Invalid;
    }
    std::uint32_t left = walk.left_ - 1;
    if (child.id == kSimpleBlock || child.id == kBlockGroup) {
      if (child.data.end - walk.at_ > walk.limits_.max_block_bytes) {
        return Limit;
      }
      Block block;
      block.event.kind = MKW_BLOCK;
      block.event.offset = walk.at_;
      if (child.id == kSimpleBlock) block.event.flags = MKW_SIMPLE;
      Status status = child.id == kSimpleBlock
                          ? head(child.data, 0x70, block)
                          : blockGroup(child.data, left, block);
      if (status != Ok) return status;
      const auto tracks = std::span(walk.tracks_).first(walk.trackCount_);
      const auto track =
          std::ranges::find(tracks, block.event.track, &mkw_track::number);
      if (track == tracks.end()) return Invalid;
      if (block.event.lacing != MKW_LACE_NONE && track->lacing_allowed == 0) {
        return Invalid;
      }
      if (track->selected != 0) {
        status = lace(block.payload, track->max_frame_bytes, block.event);
        if (status != Ok) return status;
        out = block.event;
      }
    }
    walk.left_ = left;
    walk.at_ = child.data.end;
    return Ok;
  }

  // Of a SimpleBlock, or of the Block in a BlockGroup.
  Status head(Range data, std::uint32_t reservedFlags, Block& block) noexcept {
    Head head;
    if (Status status = take(data, head); status != Ok) return status;
    if ((head.flags & reservedFlags) != 0) return Invalid;
    block.event.track = head.track;
    block.event.relative_time = head.time;
    block.event.lacing = head.flags >> 1U & 3U;
    // The first and the last of these are reserved in a BlockGroup.
    if ((head.flags & 0x80U) != 0) block.event.flags |= MKW_KEY;
    if ((head.flags & 0x08U) != 0) block.event.flags |= MKW_INVISIBLE;
    if ((head.flags & 0x01U) != 0) block.event.flags |= MKW_DISCARDABLE;
    block.payload = head.payload;
    return Ok;
  }

  Status blockGroup(Range group, std::uint32_t& left, Block& block) noexcept {
    mkw_event& event = block.event;
    bool hasBlock = false;
    bool hasZeroReference = false;
    while (group.at < group.end) {
      Element child;
      Status status = take(group, child);
      if (status != Ok) return status;
      if (left == 0) return Limit;
      --left;
      if (child.sizeWidth > walk.limits_.max_size_width || child.unknownSize) {
        return Invalid;
      }
      Number number;
      switch (child.id) {
        case 0xA1:  // Block
          if (hasBlock) return Invalid;
          hasBlock = true;
          if (child.data.end - group.at > walk.limits_.max_block_bytes) {
            return Limit;
          }
          status = head(child.data, 0xF1, block);
          break;
        case 0x9B:  // BlockDuration
          if (!first(event, MKW_HAS_DURATION)) return Invalid;
          status = take(child.data, number);
          event.duration = number.value;
          break;
        case 0x75A2:  // DiscardPadding
          if (!first(event, MKW_HAS_PADDING)) return Invalid;
          status = take(child.data, number);
          event.discard_padding = number.signedValue;
          break;
        case 0xFB:  // ReferenceBlock
          if (event.references >= walk.limits_.max_references) return Limit;
          ++event.references;
          status = take(child.data, number);
          hasZeroReference = hasZeroReference || number.value == 0;
          break;
        case 0xA4:  // CodecState
          if (!first(event, MKW_CODEC_STATE)) return Invalid;
          if (child.data.end - child.data.at >
              walk.limits_.max_codec_state_bytes) {
            return Limit;
          }
          break;
        case 0x75A1:  // BlockAdditions
          if (!first(event, MKW_ADDITIONS)) return Invalid;
          break;
        default:
          break;
      }
      if (status != Ok) return status;
      group.at = child.data.end;
    }
    if (!hasBlock || (event.references > 1 && hasZeroReference)) return Invalid;
    if (event.references == 0) event.flags |= MKW_KEY;
    return Ok;
  }

  // Finds the frames of a Block. A stated size is checked against the cap as it
  // is read, and against the payload once all of them are known.
  Status lace(Range payload, std::uint64_t cap, mkw_event& event) noexcept {
    std::uint8_t last = 0;  // the frame whose size is not stated
    if (event.lacing != MKW_LACE_NONE) {
      if (Status status = take(payload, last); status != Ok) return status;
      ++payload.at;
      if (last == 0 || last >= walk.limits_.max_frames) return Limit;
    }
    if (last >= frames.size()) return Limit;
    event.frame_count = last + 1U;
    const std::uint64_t bytes = payload.end - payload.at;
    if (event.lacing == MKW_LACE_FIXED &&
        (bytes == 0 || bytes % event.frame_count != 0)) {
      return Invalid;
    }
    const auto stated = frames.first(last);
    std::uint64_t size = 0;
    for (mkw_frame& frame : stated) {
      if (event.lacing == MKW_LACE_FIXED) {
        size = bytes / event.frame_count;
      } else if (event.lacing == MKW_LACE_XIPH) {
        size = 0;
        for (std::uint8_t part = 255; part == 255 && size <= cap;
             ++payload.at) {
          if (Status status = take(payload, part); status != Ok) return status;
          size += part;
        }
      } else {
        Vint vint;
        if (Status status = take(payload, vint); status != Ok) return status;
        payload.at += vint.width;
        // All but the first are differences, with a bias that makes them
        // positive. 255 numbers below 2^56 do not overflow.
        const auto bias = &frame == stated.data() ? 0 : vint.ones >> 1U;
        if (size + vint.value <= bias) return Invalid;
        size = size + vint.value - bias;
      }
      if (size > cap) return Limit;
      frame.size = size;
    }
    for (mkw_frame& frame : stated) {
      if (frame.size == 0 || frame.size >= payload.end - payload.at) {
        return Invalid;
      }
      frame.offset = payload.at;
      payload.at += frame.size;
    }
    frames[last] = {payload.at, payload.end - payload.at};
    return frames[last].size > cap ? Limit : Ok;
  }
};

ClusterWalk::ClusterWalk(SeekableByteReader& reader, CancellationToken token,
                         const mkw_limits& limits,
                         std::span<const mkw_track> tracks) noexcept
    : reader_(reader),
      token_(token),
      limits_(limits),
      trackCount_(tracks.size()) {
  const auto kept = tracks.first(std::min(tracks.size(), tracks_.size()));
  std::copy(kept.begin(), kept.end(), tracks_.begin());
}

ClusterWalk::Status ClusterWalk::enter(std::uint32_t scope,
                                       std::uint64_t offset,
                                       std::uint64_t size) noexcept {
  if (trackCount_ > tracks_.size()) return Limit;
  if (offset > reader_.size() || size > reader_.size() - offset) return Invalid;
  at_ = offset;
  end_ = stop_ = offset + size;
  level_ = scope == MKW_CLUSTER_DATA ? Level::LoneCluster : Level::Segment;
  left_ = limits_.max_elements;
  present_ = 0;
  return Ok;
}

ClusterWalk::Status ClusterWalk::next(mkw_event& out,
                                      std::span<mkw_frame> frames) noexcept {
  return Step{*this, out, frames}.run();
}

}  // namespace wam::media::matroska
