#include "block_walk.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace wam::media::matroska {
namespace {

constexpr std::uint32_t kEbml{0x1A45DFA3};
constexpr std::uint32_t kSegment{0x18538067};
constexpr std::uint32_t kCluster{0x1F43B675};
constexpr std::uint32_t kVoid{0xEC};
constexpr std::uint32_t kCrc32{0xBF};
constexpr std::uint32_t kTimestamp{0xE7};
constexpr std::uint32_t kSimpleBlock{0xA3};
constexpr std::uint32_t kBlockGroup{0xA0};
constexpr std::uint32_t kBlock{0xA1};
constexpr std::uint32_t kBlockDuration{0x9B};
constexpr std::uint32_t kReferenceBlock{0xFB};
constexpr std::uint32_t kDiscardPadding{0x75A2};
constexpr std::uint32_t kCodecState{0xA4};
constexpr std::uint32_t kBlockAdditions{0x75A1};

// What only a Segment or a document can hold. After the named ones: SeekHead,
// Info, Tracks, Cues, Chapters, Attachments, Tags.
constexpr std::array<std::uint32_t, 10> kAboveCluster{
    kEbml,      kSegment,   kCluster,   0x114D9B74, 0x1549A966,
    0x1654AE6B, 0x1C53BB6B, 0x1043A770, 0x1941A469, 0x1254C367};

bool isAboveCluster(std::uint32_t id) noexcept {
  return std::find(kAboveCluster.begin(), kAboveCluster.end(), id) != kAboveCluster.end();
}

// The flag for an element that a BlockGroup may hold once, else 0.
std::uint32_t onceFlag(std::uint32_t id) noexcept {
  switch (id) {
    case kBlockDuration: return MKW_HAS_DURATION;
    case kDiscardPadding: return MKW_HAS_PADDING;
    case kCodecState: return MKW_CODEC_STATE;
    case kBlockAdditions: return MKW_ADDITIONS;
    default: return 0;
  }
}

struct Element {
  std::uint32_t id;
  unsigned size_width;
  bool unknown_size;
  std::uint64_t at;
  Cursor data;  // reading the element's fields takes them off the front

  [[nodiscard]] std::uint64_t size() const noexcept { return data.end - at; }
};

struct BlockHead {
  std::uint64_t track;
  std::int16_t time;
  std::uint8_t flags;
};

struct Vint {
  unsigned width;
  std::uint64_t value;
  std::uint64_t ones;  // the largest value of this width
};

// Takes it off the front of `from`. The first byte says how many there are.
WalkStatus readVint(ReadWindow& window, Cursor& from, unsigned widest, Vint& out) noexcept {
  std::uint64_t word = 0;
  out.width = 1;
  do {
    if (const auto stop = window.peek(from, out.width, word)) return stop;
    out.width = static_cast<unsigned>(std::countl_zero(word)) + 1U;
    if (out.width > widest) return kInvalid;
  } while (out.width > from.held - from.at);
  from.at += out.width;
  const unsigned unused = 64U - 7U * out.width;
  out.value = word << out.width >> unused;
  out.ones = ~std::uint64_t{0} >> unused;
  return kOk;
}

WalkStatus readElement(ReadWindow& window, Range parent, Element& out) noexcept {
  Cursor from = window.cursor(parent);
  Vint id;
  if (const auto stop = readVint(window, from, 4, id)) return stop;
  // A shorter ID can say all that is less than `ones >> 7`. For one byte that is
  // 0, which is why 0x80 is an ID.
  if (id.value == id.ones || id.value < id.ones >> 7U) return kInvalid;
  Vint size;
  if (const auto stop = readVint(window, from, 8, size)) return stop;
  const bool unknown = size.value == size.ones;
  if (!unknown && size.value > from.left()) return kInvalid;
  if (!unknown) from = from.first(size.value);
  out = {static_cast<std::uint32_t>(id.value | (id.ones + 1U)), size.width, unknown, parent.at, from};
  return kOk;
}

WalkStatus readNumber(ReadWindow& window, Cursor& from, bool is_signed, std::uint64_t& out) noexcept {
  out = 0;
  if (from.left() == 0) return kOk;
  if (from.left() > 8) return kInvalid;
  if (const auto stop = window.peek(from, from.left(), out)) return stop;
  const std::uint64_t unused = 64U - 8U * from.left();
  out = is_signed ? static_cast<std::uint64_t>(static_cast<std::int64_t>(out) >> unused) : out >> unused;
  return kOk;
}

WalkStatus readBlockHead(ReadWindow& window, Cursor& from, unsigned reserved, BlockHead& out) noexcept {
  Vint track;
  if (const auto stop = readVint(window, from, 8, track)) return stop;
  if (track.value == 0) return kInvalid;
  std::uint64_t word = 0;
  if (const auto stop = window.peek(from, 3, word)) return stop;
  from.at += 3;
  out.track = track.value;
  out.time = static_cast<std::int16_t>(word >> 48U);
  out.flags = static_cast<std::uint8_t>(word >> 40U);
  return (out.flags & reserved) != 0 || from.left() == 0 ? kInvalid : kOk;
}

}  // namespace

// A read costs about as much as copying 15 KB more. If less than that was
// skipped since the last one, reading on through the frames is cheaper than
// skipping them. If more, the next gap is probably as long, and only the small
// Blocks around this header are worth having. When the longer read fails, the
// bytes asked for may still be readable, and only they count.
WalkStatus ReadWindow::fill(Range from, std::uint64_t count) noexcept {
  if (count > from.left()) return kInvalid;
  const auto bytes = std::as_writable_bytes(std::span(bytes_));
  const bool careful = from.at >= failed_.at && from.at < failed_.end;
  const std::uint64_t ahead = from.at < end_ + 16384 ? kWindow : 4096;
  std::uint64_t size = careful ? count : std::min(ahead, file_size_ - from.at);
  end_ = 0;
  bool read = reader_.readAt(from.at, bytes.first(size));
  if (!read && size > count && !cancelled()) {
    failed_ = {from.at, from.at + size};
    size = count;
    read = reader_.readAt(from.at, bytes.first(size));
  }
  if (cancelled()) return kCancelled;
  if (!read) return kReadFailed;
  std::fill_n(bytes_.begin() + static_cast<std::ptrdiff_t>(size), kWord, std::uint8_t{0});
  begin_ = from.at;
  end_ = from.at + size;
  return kOk;
}

BlockWalk::BlockWalk(SeekableByteReader& reader, CancellationToken token, const mkw_limits& limits,
                     std::span<const mkw_track> tracks) noexcept
    : limits_(limits), track_count_(tracks.size()), window_(reader, token) {
  std::copy(tracks.begin(), tracks.end(), tracks_.begin());
}

WalkStatus BlockWalk::enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) noexcept {
  at_ = end_ = 0;
  cluster_.reset();
  if (offset > window_.fileSize() || size > window_.fileSize() - offset) return kInvalid;
  at_ = offset;
  end_ = offset + size;
  if (scope == MKW_CLUSTER_DATA) cluster_ = {end_, false, limits_.max_elements, std::nullopt};
  return kOk;
}

// What it takes to report one event. Each function checks in the order of
// CONTRACT.md, and fills in `out` as it goes.
struct BlockWalk::Step {
  BlockWalk& walk;
  mkw_event& out;
  std::span<mkw_frame> frames;
  const mkw_limits& limits{walk.limits_};
  ReadWindow& window{walk.window_};

  // What holds for every element in a Cluster, at any depth.
  WalkStatus admit(const Element& child, std::uint32_t& elements_left) const noexcept {
    if (elements_left == 0) return kLimit;
    --elements_left;
    return child.unknown_size || child.size_width > limits.max_size_width ? kInvalid : kOk;
  }

  WalkStatus segmentChild(const Element& child) noexcept {
    const bool short_id = child.id < 0x10000000 && child.id != kVoid && child.id != kCrc32;
    if (short_id || child.id == kEbml || child.id == kSegment ||
        child.size_width > limits.max_size_width || (child.unknown_size && child.id != kCluster)) {
      return kInvalid;
    }
    if (child.id != kCluster) return kOk;
    // The Timestamp is nearly always the first field.
    std::uint32_t elements_left = limits.max_elements;
    Element field{};
    field.data.end = child.data.at;
    while (field.id != kTimestamp) {
      if (const auto stop = readElement(window, {field.data.end, child.data.end}, field)) return stop;
      if (const auto stop = admit(field, elements_left)) return stop;
      if (isAboveCluster(field.id)) return kInvalid;
    }
    if (const auto stop = readNumber(window, field.data, false, out.timestamp)) return stop;
    walk.cluster_ = {child.data.end, child.unknown_size, limits.max_elements, field.at};
    out.kind = MKW_CLUSTER;
    out.flags = child.unknown_size ? MKW_UNKNOWN_SIZE : 0U;
    out.offset = child.at;
    return kOk;
  }

  WalkStatus clusterChild(Element& child) noexcept {
    if (const auto stop = admit(child, walk.cluster_->elements_left)) return stop;
    if (child.id == kSimpleBlock) return simpleBlock(child);
    if (child.id == kBlockGroup) return blockGroup(child);
    if (child.id == kTimestamp) return walk.cluster_->timestamp_at.value_or(child.at) == child.at ? kOk : kInvalid;
    return isAboveCluster(child.id) ? kInvalid : kOk;
  }

  WalkStatus simpleBlock(Element& element) noexcept {
    if (element.size() > limits.max_block_bytes) return kLimit;
    BlockHead head;
    if (const auto stop = readBlockHead(window, element.data, 0x70, head)) return stop;
    out.flags = MKW_SIMPLE | ((head.flags & 0x80U) != 0 ? MKW_KEY : 0U) |
                ((head.flags & 0x01U) != 0 ? MKW_DISCARDABLE : 0U);
    return report(element.at, head, element.data);
  }

  WalkStatus blockGroup(const Element& group) noexcept {
    if (group.size() > limits.max_block_bytes) return kLimit;
    BlockHead head{};
    Range frames_at{0, 0};  // empty until there is a Block
    bool zero_reference = false;
    Element field;
    for (Range from = group.data; from.left() != 0; from.at = field.data.end) {
      if (const auto stop = readElement(window, from, field)) return stop;
      if (const auto stop = admit(field, walk.cluster_->elements_left)) return stop;
      const std::uint32_t once = onceFlag(field.id);
      if ((out.flags & once) != 0) return kInvalid;
      out.flags |= once;
      auto stop = kOk;
      std::uint64_t number = 0;
      switch (field.id) {
        case kBlock:
          if (frames_at.left() != 0) return kInvalid;
          if (field.size() > limits.max_block_bytes) return kLimit;
          stop = readBlockHead(window, field.data, 0xF1, head);
          frames_at = field.data;
          break;
        case kBlockDuration:
          stop = readNumber(window, field.data, false, out.duration);
          break;
        case kDiscardPadding:
          stop = readNumber(window, field.data, true, number);
          out.discard_padding = static_cast<std::int64_t>(number);
          break;
        case kReferenceBlock:
          if (out.references == limits.max_references) return kLimit;
          ++out.references;
          stop = readNumber(window, field.data, true, number);
          zero_reference = zero_reference || number == 0;
          break;
        case kCodecState:
          if (field.data.left() > limits.max_codec_state_bytes) return kLimit;
          break;
        default:
          break;
      }
      if (stop != kOk) return stop;
    }
    if (frames_at.left() == 0 || (out.references > 1 && zero_reference)) return kInvalid;
    if (out.references == 0) out.flags |= MKW_KEY;
    return report(group.at, head, window.cursor(frames_at));
  }

  WalkStatus report(std::uint64_t offset, const BlockHead& head, Cursor rest) noexcept {
    const auto tracks = std::span(walk.tracks_).first(walk.track_count_);
    const auto track = std::find_if(tracks.begin(), tracks.end(), [&](const mkw_track& candidate) {
      return candidate.number == head.track;
    });
    const std::uint32_t lacing = (head.flags >> 1U) & 3U;
    if (track == tracks.end() || (lacing != MKW_LACE_NONE && track->lacing_allowed == 0)) return kInvalid;
    if (track->selected == 0) {
      out = {};
      return kOk;
    }
    out.kind = MKW_BLOCK;
    out.flags |= (head.flags & 0x08U) != 0 ? MKW_INVISIBLE : 0U;
    out.offset = offset;
    out.track = head.track;
    out.relative_time = head.time;
    out.lacing = lacing;
    return placeFrames(rest, track->max_frame_bytes);
  }

  // A lace states every size but the last. The sizes are collected first,
  // because where the frames start is known only after them.
  WalkStatus placeFrames(Cursor& rest, std::uint64_t largest) noexcept {
    std::uint64_t word = 0;
    if (out.lacing != MKW_LACE_NONE) {
      if (const auto stop = window.peek(rest, 1, word)) return stop;
      ++rest.at;
      if (word >> 56U == 0) return kLimit;
    }
    out.frame_count = static_cast<std::uint32_t>(word >> 56U) + 1U;
    if (out.frame_count > std::min<std::size_t>(limits.max_frames, frames.size())) return kLimit;
    const auto stated = frames.first(out.frame_count - 1U);
    const bool fixed = out.lacing == MKW_LACE_FIXED;
    if (fixed && rest.left() % out.frame_count != 0) return kInvalid;
    std::uint64_t size = fixed ? rest.left() / out.frame_count : 0;
    for (mkw_frame& frame : stated) {
      if (out.lacing == MKW_LACE_XIPH) {
        size = 0;
        do {
          if (const auto stop = window.peek(rest, 1, word)) return stop;
          ++rest.at;
          size += word >> 56U;
          if (size > largest) return kLimit;
        } while (word >> 56U == 255);
      } else if (out.lacing == MKW_LACE_EBML) {
        Vint delta;
        if (const auto stop = readVint(window, rest, 8, delta)) return stop;
        // All but the first are differences, with half the range for negative ones.
        const std::uint64_t bias = &frame == stated.data() ? 0 : delta.ones >> 1U;
        size += delta.value;
        if (size <= bias) return kInvalid;
        size -= bias;
        if (size > largest) return kLimit;
      }
      frame.size = size;
    }
    for (mkw_frame& frame : stated) {
      if (frame.size == 0 || frame.size >= rest.left()) return kInvalid;
      frame.offset = rest.at;
      rest.at += frame.size;
    }
    frames[stated.size()] = {rest.at, rest.left()};
    return rest.left() > largest ? kLimit : kOk;
  }
};

WalkStatus BlockWalk::next(mkw_event& out, std::span<mkw_frame> frames) noexcept {
  if (at_ == end_) return kEnd;
  if (window_.cancelled()) return kCancelled;
  Step step{*this, out, frames};
  while (at_ != end_) {
    if (cluster_ && at_ == cluster_->end) cluster_.reset();
    if (cluster_ && cluster_->elements_left == 0) return kLimit;
    Element child;
    if (const auto stop = readElement(window_, {at_, cluster_ ? cluster_->end : end_}, child)) return stop;
    if (cluster_ && cluster_->unknown_size && isAboveCluster(child.id)) cluster_.reset();
    if (const auto stop = cluster_ ? step.clusterChild(child) : step.segmentChild(child)) return stop;
    at_ = out.kind == MKW_CLUSTER ? child.data.at : child.data.end;
    if (out.kind != 0) return kOk;
  }
  return kEnd;
}

}  // namespace wam::media::matroska
