#include "media/matroska_walk.hpp"

#include <algorithm>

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

// A bit for each element that a BlockGroup holds at most once, else 0.
[[nodiscard]] unsigned onceBit(std::uint32_t id) noexcept {
  switch (id) {
    case kBlock: return 1;
    case kBlockDuration: return 2;
    case kDiscardPadding: return 4;
    case kCodecState: return 8;
    case kBlockAdditions: return 16;
    default: return 0;
  }
}

// Something to read, from its next byte to the end it must not pass.
struct Range {
  std::uint64_t at{0};
  std::uint64_t end{0};

  [[nodiscard]] std::uint64_t left() const noexcept { return end - at; }
};

struct Element {
  std::uint32_t id{0};
  unsigned sizeWidth{0};
  bool unknownSize{false};
  std::uint64_t at{0};
  Range data;

  [[nodiscard]] std::uint64_t encodedSize() const noexcept { return data.end - at; }
};

struct BlockHead {
  std::uint64_t track{0};
  std::int16_t time{0};
  std::uint8_t flags{0};
};

// The functions below take what they read off the front of `from`.

WalkStatus readVint(ReadWindow& window, Range& from, unsigned widest, Vint& out) noexcept {
  std::uint64_t word = 0;
  if (const auto stop = window.peek(from.at, from.end, 1, word)) return stop;
  const unsigned width = Vint::widthOf(word);
  if (width > widest) return WalkInvalid;
  if (const auto stop = window.peek(from.at, from.end, width, word)) return stop;
  from.at += width;
  out = Vint::of(word, width);
  return WalkOk;
}

WalkStatus readElement(ReadWindow& window, Range parent, Element& out) noexcept {
  Range from = parent;
  Vint id{};
  if (const auto stop = readVint(window, from, 4, id)) return stop;
  // All that is less than `ones >> 7` fits a shorter ID. For one byte that is
  // 0, which makes 0x80 an ID, as Matroska wants it.
  if (id.value == id.ones || id.value < id.ones >> 7U) return WalkInvalid;
  Vint size{};
  if (const auto stop = readVint(window, from, 8, size)) return stop;
  const bool unknown = size.value == size.ones;
  if (!unknown) {
    if (size.value > from.left()) return WalkInvalid;
    from.end = from.at + size.value;
  }
  out = {static_cast<std::uint32_t>(id.value | (id.ones + 1U)), size.width, unknown,
         parent.at, from};
  return WalkOk;
}

// All of `from` as one number, moved to the top of `word`. Empty is 0.
WalkStatus readNumber(ReadWindow& window, Range from, std::uint64_t& word) noexcept {
  word = 0;
  if (from.left() > 8) return WalkInvalid;
  return from.left() == 0 ? WalkOk : window.peek(from.at, from.end, from.left(), word);
}
WalkStatus readUnsigned(ReadWindow& window, Range from, std::uint64_t& out) noexcept {
  std::uint64_t word = 0;
  const auto status = readNumber(window, from, word);
  if (status == WalkOk) out = from.left() == 0 ? 0 : word >> (64U - 8U * from.left());
  return status;
}
WalkStatus readSigned(ReadWindow& window, Range from, std::int64_t& out) noexcept {
  std::uint64_t word = 0;
  const auto status = readNumber(window, from, word);
  if (status == WalkOk) {
    out = from.left() == 0 ? 0 : static_cast<std::int64_t>(word) >> (64U - 8U * from.left());
  }
  return status;
}

WalkStatus readBlockHead(ReadWindow& window, Range& from, unsigned reserved,
                         BlockHead& out) noexcept {
  Vint track{};
  if (const auto stop = readVint(window, from, 8, track)) return stop;
  if (track.value == 0) return WalkInvalid;
  std::uint64_t word = 0;
  if (const auto stop = window.peek(from.at, from.end, 3, word)) return stop;
  from.at += 3;
  out = {track.value, static_cast<std::int16_t>(word >> 48U),
         static_cast<std::uint8_t>(word >> 40U)};
  return (out.flags & reserved) != 0 || from.left() == 0 ? WalkInvalid : WalkOk;
}

}  // namespace

bool isOutsideCluster(std::uint32_t id) noexcept {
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

// A read costs about as much as copying 15 KB more. If less than that was
// skipped since the last one, reading on through the frames is cheaper than
// skipping them. If more, the next gap is probably as long, and only the small
// Blocks around this header are worth having. When the longer read fails, the
// bytes asked for may still be readable, and only they count.
WalkStatus ReadWindow::fill(std::uint64_t at, std::uint64_t count) noexcept {
  constexpr std::uint64_t kWorthSkipping{16U << 10U};
  constexpr std::uint64_t kGlance{4U << 10U};
  const bool careful = at >= failed_.offset && at - failed_.offset < failed_.size;
  const std::uint64_t ahead = at < begin_ + held_ + kWorthSkipping ? kBytes : kGlance;
  std::uint64_t size = careful ? count : std::min(ahead, fileSize_ - at);
  begin_ = at;
  held_ = 0;
  const auto bytes = std::span(bytes_);
  bool read = reader_.readAt(at, bytes.first(size));
  if (!read && size > count && !cancelled()) {
    failed_ = {at, size};
    size = count;
    read = reader_.readAt(at, bytes.first(size));
  }
  if (cancelled()) return WalkCancelled;
  if (!read) return WalkReadFailed;
  std::ranges::fill(bytes.subspan(size, kWord), std::byte{0});
  held_ = size;
  return WalkOk;
}

BlockWalk::BlockWalk(SeekableByteReader& reader, CancellationToken token,
                     const WalkLimits& limits,
                     std::span<const TrackConstraint> tracks) noexcept
    : limits_(limits), trackCount_(tracks.size()), window_(reader, token) {
  std::ranges::copy(tracks.first(std::min(tracks.size(), tracks_.size())), tracks_.begin());
}

WalkStatus BlockWalk::enter(ByteRange range, bool cluster) noexcept {
  at_ = end_ = 0;
  cluster_.reset();
  if (trackCount_ > tracks_.size()) return WalkLimit;
  if (range.offset > window_.fileSize() || range.size > window_.fileSize() - range.offset) {
    return WalkInvalid;
  }
  at_ = range.offset;
  end_ = range.offset + range.size;
  if (cluster) cluster_ = {end_, false, limits_.maximumElements, std::nullopt};
  return WalkOk;
}

WalkStatus BlockWalk::enterCluster(ByteRange data) noexcept { return enter(data, true); }
WalkStatus BlockWalk::enterSegment(ByteRange children) noexcept {
  return enter(children, false);
}

// Reads one child, and nothing it finds out is kept before all of it is good.
// Each function checks from top to bottom; the first fault is the one reported.
struct BlockWalk::Step {
  BlockWalk& walk;
  std::span<FrameRange> frames;
  std::uint32_t elementsLeft;
  WalkEvent event{};
  ReadWindow& window{walk.window_};
  const WalkLimits& limits{walk.limits_};

  // What holds for every element in a Cluster, at any depth.
  WalkStatus admit(const Element& element) noexcept {
    if (elementsLeft == 0) return WalkLimit;
    --elementsLeft;
    return element.unknownSize || element.sizeWidth > limits.maximumElementSizeWidth
               ? WalkInvalid
               : WalkOk;
  }

  // Goes into a Cluster, after a look for its Timestamp, which is nearly
  // always the first field. Any other child of the Segment is skipped.
  WalkStatus segmentChild(const Element& child) noexcept {
    const bool shortId = child.id < 0x10000000 && child.id != kVoid && child.id != kCrc32;
    if (shortId || child.id == kEbml || child.id == kSegment ||
        child.sizeWidth > limits.maximumElementSizeWidth ||
        (child.unknownSize && child.id != kCluster)) {
      return WalkInvalid;
    }
    if (child.id != kCluster) return WalkOk;
    elementsLeft = limits.maximumElements;
    Element field;
    field.data.end = child.data.at;
    while (field.id != kTimestamp) {
      const Range rest{field.data.end, child.data.end};
      if (const auto stop = readElement(window, rest, field)) return stop;
      if (const auto stop = admit(field)) return stop;
      if (isOutsideCluster(field.id)) return WalkInvalid;
    }
    if (const auto stop = readUnsigned(window, field.data, event.timestamp)) return stop;
    walk.cluster_ = {child.data.end, child.unknownSize, limits.maximumElements, field.at};
    event.kind = WalkEvent::Kind::Cluster;
    event.offset = child.at;
    event.unknownSize = child.unknownSize;
    return WalkOk;
  }

  WalkStatus clusterChild(Element& child) noexcept {
    if (const auto stop = admit(child)) return stop;
    if (child.id == kSimpleBlock) return simpleBlock(child);
    if (child.id == kBlockGroup) return blockGroup(child);
    if (child.id == kTimestamp) {
      return walk.cluster_->timestampAt.value_or(child.at) == child.at ? WalkOk : WalkInvalid;
    }
    return isOutsideCluster(child.id) ? WalkInvalid : WalkOk;
  }

  WalkStatus simpleBlock(Element& element) noexcept {
    if (element.encodedSize() > limits.maximumEncodedBlockBytes) return WalkLimit;
    BlockHead head;
    if (const auto stop = readBlockHead(window, element.data, 0x70, head)) return stop;
    event.simpleBlock = true;
    event.keyFrame = (head.flags & 0x80U) != 0;
    event.discardable = (head.flags & 0x01U) != 0;
    return block(element.at, head, element.data);
  }

  WalkStatus blockGroup(const Element& group) noexcept {
    if (group.encodedSize() > limits.maximumEncodedBlockBytes) return WalkLimit;
    BlockHead head;
    Range payload;
    unsigned seen = 0;
    bool zeroReference = false;
    Element field;
    for (Range from = group.data; from.left() != 0; from.at = field.data.end) {
      if (const auto stop = readElement(window, from, field)) return stop;
      if (const auto stop = admit(field)) return stop;
      const unsigned once = onceBit(field.id);
      if ((seen & once) != 0) return WalkInvalid;
      seen |= once;
      auto stop = WalkOk;
      std::int64_t reference = 1;
      switch (field.id) {
        case kBlock:
          if (field.encodedSize() > limits.maximumEncodedBlockBytes) return WalkLimit;
          stop = readBlockHead(window, field.data, 0xF1, head);
          payload = field.data;
          break;
        case kBlockDuration:
          stop = readUnsigned(window, field.data, event.duration.emplace());
          break;
        case kDiscardPadding:
          stop = readSigned(window, field.data, event.discardPaddingNanoseconds.emplace());
          break;
        case kReferenceBlock:
          if (event.references == limits.maximumReferences) return WalkLimit;
          ++event.references;
          stop = readSigned(window, field.data, reference);
          zeroReference = zeroReference || reference == 0;
          break;
        case kCodecState:
          if (field.data.left() > limits.maximumCodecStateBytes) return WalkLimit;
          event.codecState = true;
          break;
        case kBlockAdditions:
          event.blockAdditions = true;
          break;
        default:
          break;
      }
      if (stop != WalkOk) return stop;
    }
    const bool hasBlock = (seen & onceBit(kBlock)) != 0;
    if (!hasBlock || (event.references > 1 && zeroReference)) return WalkInvalid;
    event.keyFrame = event.references == 0;
    return block(group.at, head, payload);
  }

  WalkStatus block(std::uint64_t at, const BlockHead& head, Range payload) noexcept {
    const auto tracks = std::span(walk.tracks_).first(walk.trackCount_);
    const auto track = std::ranges::find(tracks, head.track, &TrackConstraint::number);
    event.lacing = static_cast<Lacing>(head.flags >> 1U & 3U);
    if (track == tracks.end() || (event.lacing != Lacing::None && !track->lacingAllowed)) {
      return WalkInvalid;
    }
    if (!track->selected) return WalkOk;
    event.kind = WalkEvent::Kind::Block;
    event.invisible = (head.flags & 0x08U) != 0;
    event.offset = at;
    event.track = head.track;
    event.relativeTimestamp = head.time;
    const std::uint64_t cap = track->maximumBlockBytes;
    return placeFrames(payload, cap == 0 ? limits.maximumFrameBytes
                                         : std::min(cap, limits.maximumFrameBytes));
  }

  // A lace states every size but the last. The sizes are collected first,
  // because where the frames start is known only after them.
  WalkStatus placeFrames(Range payload, std::uint64_t largest) noexcept {
    std::uint64_t word = 0;
    if (event.lacing != Lacing::None) {
      if (const auto stop = window.peek(payload.at, payload.end, 1, word)) return stop;
      ++payload.at;
      if (word >> 56U == 0) return WalkLimit;
    }
    event.frameCount = static_cast<std::uint16_t>((word >> 56U) + 1U);
    if (event.frameCount > std::min<std::size_t>(limits.maximumLaceFrames, frames.size())) {
      return WalkLimit;
    }
    const auto stated = frames.first(event.frameCount - 1U);
    const bool fixed = event.lacing == Lacing::Fixed;
    if (fixed && payload.left() % event.frameCount != 0) return WalkInvalid;
    std::uint64_t size = fixed ? payload.left() / event.frameCount : 0;
    for (FrameRange& frame : stated) {
      if (event.lacing == Lacing::Xiph) {
        size = 0;
        do {
          if (const auto stop = window.peek(payload.at, payload.end, 1, word)) return stop;
          ++payload.at;
          size += word >> 56U;
          if (size > largest) return WalkLimit;
        } while (word >> 56U == 255);
      } else if (event.lacing == Lacing::Ebml) {
        Vint delta{};
        if (const auto stop = readVint(window, payload, 8, delta)) return stop;
        // All but the first are differences, with half the range for negative
        // ones. 255 sizes below 2^56 do not overflow.
        const std::uint64_t bias = &frame == stated.data() ? 0 : delta.ones >> 1U;
        size += delta.value;
        if (size <= bias) return WalkInvalid;
        size -= bias;
        if (size > largest) return WalkLimit;
      }
      frame.bytes.size = size;
    }
    for (FrameRange& frame : stated) {
      if (frame.bytes.size == 0 || frame.bytes.size >= payload.left()) return WalkInvalid;
      frame.bytes.offset = payload.at;
      payload.at += frame.bytes.size;
    }
    frames[stated.size()].bytes = {payload.at, payload.left()};
    return payload.left() > largest ? WalkLimit : WalkOk;
  }
};

WalkStatus BlockWalk::next(WalkEvent& event, std::span<FrameRange> frames) noexcept {
  if (at_ == end_) return WalkEnd;
  if (window_.cancelled()) return WalkCancelled;
  while (at_ != end_) {
    if (cluster_ && at_ == cluster_->end) cluster_.reset();
    Element child;
    const Range rest{at_, cluster_ ? cluster_->end : end_};
    if (const auto stop = readElement(window_, rest, child)) return stop;
    if (cluster_ && cluster_->unknownSize && isOutsideCluster(child.id)) cluster_.reset();
    Step step{*this, frames, cluster_ ? cluster_->elementsLeft : 0};
    const bool inCluster = cluster_.has_value();
    if (const auto stop = inCluster ? step.clusterChild(child) : step.segmentChild(child)) {
      return stop;
    }
    if (inCluster) cluster_->elementsLeft = step.elementsLeft;
    at_ = step.event.kind == WalkEvent::Kind::Cluster ? child.data.at : child.data.end;
    if (step.event.kind != WalkEvent::Kind::None) {
      event = step.event;
      return WalkOk;
    }
  }
  return WalkEnd;
}

}  // namespace wam::media::matroska
