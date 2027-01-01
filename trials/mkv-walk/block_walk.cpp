#include "block_walk.hpp"

#include "seam.hpp"

#include <algorithm>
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

// An element that only a Segment or a document can hold.
bool isAboveCluster(std::uint32_t id) noexcept {
  switch (id) {
    case kEbml:
    case kSegment:
    case kCluster:
    case 0x114D9B74:  // SeekHead
    case 0x1549A966:  // Info
    case 0x1654AE6B:  // Tracks
    case 0x1C53BB6B:  // Cues
    case 0x1043A770:  // Chapters
    case 0x1941A469:  // Attachments
    case 0x1254C367:  // Tags
      return true;
    default:
      return false;
  }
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

struct Vint {
  unsigned width;
  std::uint64_t value;
  std::uint64_t ones;  // the largest value of this width
};

// Takes it off the front of `from`.
WalkStatus readVint(ReadWindow& window, Cursor& from, unsigned widest, Vint& out) noexcept {
  std::uint64_t word = 0;
  if (const auto status = window.peek(from, 1, word); status != kOk) return status;
  out.width = static_cast<unsigned>(std::countl_zero(word)) + 1U;
  if (out.width > widest) return kInvalid;
  if (const auto status = window.peek(from, out.width, word); status != kOk) return status;
  from.at += out.width;
  const unsigned unused = 64U - 7U * out.width;
  out.value = word << out.width >> unused;
  out.ones = ~std::uint64_t{0} >> unused;
  return kOk;
}

WalkStatus readElement(ReadWindow& window, Range from, Element& out) noexcept {
  out.at = from.at;
  out.data = window.cursor(from);
  Vint id;
  if (const auto status = readVint(window, out.data, 4, id); status != kOk) return status;
  // A shorter ID can say all that is less than `ones >> 7`. For one byte that is
  // 0, which is why 0x80 is an ID.
  if (id.value == id.ones || id.value < id.ones >> 7U) return kInvalid;
  Vint size;
  if (const auto status = readVint(window, out.data, 8, size); status != kOk) return status;
  out.id = static_cast<std::uint32_t>(id.value | (id.ones + 1U));
  out.size_width = size.width;
  out.unknown_size = size.value == size.ones;
  if (out.unknown_size) return kOk;
  if (size.value > out.data.left()) return kInvalid;
  out.data.end = out.data.at + size.value;
  out.data.held = std::min(out.data.held, out.data.end);
  return kOk;
}

WalkStatus readNumber(ReadWindow& window, Cursor from, bool is_signed, std::uint64_t& out) noexcept {
  out = 0;
  if (from.left() == 0) return kOk;
  if (from.left() > 8) return kInvalid;
  if (const auto status = window.peek(from, from.left(), out); status != kOk) return status;
  const std::uint64_t unused = 64U - 8U * from.left();
  out = is_signed ? static_cast<std::uint64_t>(static_cast<std::int64_t>(out) >> unused) : out >> unused;
  return kOk;
}

WalkStatus readBlockHead(ReadWindow& window, Cursor from, unsigned reserved, BlockHead& out) noexcept {
  Vint track;
  if (const auto status = readVint(window, from, 8, track); status != kOk) return status;
  if (track.value == 0) return kInvalid;
  std::uint64_t word = 0;
  if (const auto status = window.peek(from, 3, word); status != kOk) return status;
  from.at += 3;
  out = {track.value, static_cast<std::int16_t>(word >> 48U), static_cast<std::uint8_t>(word >> 40U), from};
  return (out.flags & reserved) != 0 || from.left() == 0 ? kInvalid : kOk;
}

}  // namespace

// Reads on to the end of the page that holds the last byte asked for: the
// kernel handles that page whole. If that fails, the bytes asked for may still
// be readable, and only they count.
WalkStatus ReadWindow::fill(Cursor& from, std::uint64_t count) noexcept {
  if (count > from.left()) return kInvalid;
  const auto bytes = std::as_writable_bytes(std::span(bytes_));
  const bool careful = from.at >= failed_.at && from.at < failed_.end;
  const std::uint64_t page_left = kPage - (from.at + count - 1U) % kPage;
  const std::uint64_t ahead = std::min(count - 1U + page_left, file_size_ - from.at);
  std::uint64_t size = careful ? count : ahead;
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
  from = cursor(from);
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

WalkStatus BlockWalk::next(mkw_event& out, std::span<mkw_frame> frames) noexcept {
  if (at_ == end_) return kEnd;
  if (window_.cancelled()) return kCancelled;
  while (at_ != end_) {
    if (cluster_ && at_ == cluster_->end) cluster_.reset();
    if (cluster_ && cluster_->elements_left == 0) return kLimit;
    Element child;
    if (const auto status = readElement(window_, {at_, cluster_ ? cluster_->end : end_}, child); status != kOk) return status;
    if (cluster_ && cluster_->unknown_size && isAboveCluster(child.id)) cluster_.reset();
    const auto status = cluster_ ? clusterChild(child, out, frames) : segmentChild(child, out);
    if (status != kOk) return status;
    at_ = out.kind == MKW_CLUSTER ? child.data.at : child.data.end;
    if (out.kind != 0) return kOk;
  }
  return kEnd;
}

WalkStatus BlockWalk::segmentChild(const Element& child, mkw_event& out) noexcept {
  const bool short_id = child.id < 0x10000000 && child.id != kVoid && child.id != kCrc32;
  if (short_id || child.id == kEbml || child.id == kSegment ||
      child.size_width > limits_.max_size_width || (child.unknown_size && child.id != kCluster)) {
    return kInvalid;
  }
  if (child.id != kCluster) return kOk;
  // The Timestamp is nearly always the first field.
  std::uint32_t elements_left = limits_.max_elements;
  Element field{};
  field.data.end = child.data.at;
  while (field.id != kTimestamp) {
    if (const auto status = readElement(window_, {field.data.end, child.data.end}, field); status != kOk) return status;
    if (const auto status = admit(field, elements_left); status != kOk) return status;
    if (isAboveCluster(field.id)) return kInvalid;
  }
  if (const auto status = readNumber(window_, field.data, false, out.timestamp); status != kOk) return status;
  cluster_ = {child.data.end, child.unknown_size, limits_.max_elements, field.at};
  out.kind = MKW_CLUSTER;
  out.flags = child.unknown_size ? MKW_UNKNOWN_SIZE : 0U;
  out.offset = child.at;
  return kOk;
}

// What holds for every element in a Cluster, at any depth.
WalkStatus BlockWalk::admit(const Element& child, std::uint32_t& elements_left) const noexcept {
  if (elements_left == 0) return kLimit;
  --elements_left;
  return child.unknown_size || child.size_width > limits_.max_size_width ? kInvalid : kOk;
}

WalkStatus BlockWalk::clusterChild(const Element& child, mkw_event& out,
                                   std::span<mkw_frame> frames) noexcept {
  if (const auto status = admit(child, cluster_->elements_left); status != kOk) return status;
  switch (child.id) {
    case kSimpleBlock: {
      if (child.size() > limits_.max_block_bytes) return kLimit;
      BlockHead block;
      if (const auto status = readBlockHead(window_, child.data, 0x70, block); status != kOk) return status;
      out.flags = MKW_SIMPLE | ((block.flags & 0x80U) != 0 ? MKW_KEY : 0U) |
                  ((block.flags & 0x01U) != 0 ? MKW_DISCARDABLE : 0U);
      return report(child, block, out, frames);
    }
    case kBlockGroup:
      return blockGroup(child, out, frames);
    case kTimestamp:
      return cluster_->timestamp_at.value_or(child.at) == child.at ? kOk : kInvalid;
    default:
      return isAboveCluster(child.id) ? kInvalid : kOk;
  }
}

WalkStatus BlockWalk::blockGroup(const Element& group, mkw_event& out,
                                 std::span<mkw_frame> frames) noexcept {
  if (group.size() > limits_.max_block_bytes) return kLimit;
  std::optional<BlockHead> block;
  bool zero_reference = false;
  Element field;
  for (Range from = group.data; from.left() != 0; from.at = field.data.end) {
    if (const auto status = readElement(window_, from, field); status != kOk) return status;
    if (const auto status = admit(field, cluster_->elements_left); status != kOk) return status;
    const std::uint32_t once = onceFlag(field.id);
    if ((out.flags & once) != 0) return kInvalid;
    out.flags |= once;
    auto status = kOk;
    std::uint64_t number = 0;
    switch (field.id) {
      case kBlock:
        if (block) return kInvalid;
        if (field.size() > limits_.max_block_bytes) return kLimit;
        status = readBlockHead(window_, field.data, 0xF1, block.emplace());
        break;
      case kBlockDuration:
        status = readNumber(window_, field.data, false, out.duration);
        break;
      case kDiscardPadding:
        status = readNumber(window_, field.data, true, number);
        out.discard_padding = static_cast<std::int64_t>(number);
        break;
      case kReferenceBlock:
        if (out.references == limits_.max_references) return kLimit;
        ++out.references;
        status = readNumber(window_, field.data, true, number);
        zero_reference = zero_reference || number == 0;
        break;
      case kCodecState:
        if (field.data.left() > limits_.max_codec_state_bytes) return kLimit;
        break;
      default:
        break;
    }
    if (status != kOk) return status;
  }
  if (!block || (out.references > 1 && zero_reference)) return kInvalid;
  if (out.references == 0) out.flags |= MKW_KEY;
  return report(group, *block, out, frames);
}

WalkStatus BlockWalk::report(const Element& element, const BlockHead& block, mkw_event& out,
                             std::span<mkw_frame> frames) noexcept {
  const auto tracks = std::span(tracks_).first(track_count_);
  const auto track = std::find_if(tracks.begin(), tracks.end(), [&](const mkw_track& candidate) {
    return candidate.number == block.track;
  });
  const std::uint32_t lacing = (block.flags >> 1U) & 3U;
  if (track == tracks.end() || (lacing != MKW_LACE_NONE && track->lacing_allowed == 0)) return kInvalid;
  if (track->selected == 0) {
    out = {};
    return kOk;
  }
  out.kind = MKW_BLOCK;
  out.flags |= (block.flags & 0x08U) != 0 ? MKW_INVISIBLE : 0U;
  out.offset = element.at;
  out.track = block.track;
  out.relative_time = block.time;
  out.lacing = lacing;
  return placeFrames(window_.cursor(block.rest), track->max_frame_bytes, out, frames);
}

// A lace states every size but the last. The sizes are collected first,
// because where the frames start is known only after them.
WalkStatus BlockWalk::placeFrames(Cursor rest, std::uint64_t largest, mkw_event& out,
                                  std::span<mkw_frame> frames) noexcept {
  std::uint64_t word = 0;
  if (out.lacing != MKW_LACE_NONE) {
    if (const auto status = window_.peek(rest, 1, word); status != kOk) return status;
    ++rest.at;
    if (word >> 56U == 0) return kLimit;
  }
  out.frame_count = static_cast<std::uint32_t>(word >> 56U) + 1U;
  if (out.frame_count > std::min<std::size_t>(limits_.max_frames, frames.size())) return kLimit;
  const auto stated = frames.first(out.frame_count - 1U);
  std::uint64_t size = 0;
  for (mkw_frame& frame : stated) {
    if (out.lacing == MKW_LACE_FIXED) {
      if (rest.left() % out.frame_count != 0) return kInvalid;
      size = rest.left() / out.frame_count;
    } else if (out.lacing == MKW_LACE_XIPH) {
      size = 0;
      do {
        if (const auto status = window_.peek(rest, 1, word); status != kOk) return status;
        ++rest.at;
        size += word >> 56U;
        if (size > largest) return kLimit;
      } while (word >> 56U == 255);
    } else {
      Vint delta;
      if (const auto status = readVint(window_, rest, 8, delta); status != kOk) return status;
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

}  // namespace wam::media::matroska

MKW_EXPORT_WALK(wam::media::matroska::BlockWalk)
