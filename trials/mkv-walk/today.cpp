// Today's C++ behind mkw.h, from the public entry points of
// media/matroska_ebml.hpp. Built twice:
//   control   what the app runs today: a Cluster of a Segment is walked once
//             to validate it and find its Timestamp, then again for its Blocks.
//   oracle    (MKW_ORACLE) the same code stepped one child at a time and one
//             byte per read, which is what CONTRACT.md asks for: faults in
//             file order, and no byte read that is not needed. Every other
//             implementation is compared with it. mkw_break is its own test.
#include "seam.hpp"

#include "media/matroska_ebml.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

#if defined(MKW_ORACLE)
extern "C" int mkw_break;
int mkw_break{0};
#endif

namespace {

using namespace wam::media::matroska;
using wam::media::ByteRange;
using wam::media::CancellationToken;
using wam::media::FrameRange;
using wam::media::SeekableByteReader;

static_assert(sizeof(FrameRange) == sizeof(mkw_frame));

int statusOf(const ParseOutcome& outcome) {
  switch (outcome.status) {
    case ParseStatus::Complete:
    case ParseStatus::Stopped: return MKW_OK;
    case ParseStatus::Cancelled: return MKW_CANCELLED;
    case ParseStatus::IoError: return MKW_IO;
    case ParseStatus::LimitExceeded: return MKW_LIMIT;
    default: return MKW_INVALID;
  }
}

// Writes the one Block a step may report straight into the caller's event.
class EventVisitor final : public Visitor {
 public:
  EventVisitor(mkw_event& out, std::span<mkw_frame> frames) : out_(out), frames_(frames) {}

  VisitorAction onCluster(const Cluster& cluster) noexcept override {
    out_.timestamp = cluster.timestamp.value_or(0);
    return VisitorAction::Continue;
  }
  VisitorAction onBlock(const BlockHeader& header, std::span<const FrameRange> frames,
                        const BlockGroupFields& group,
                        std::span<const std::int64_t> references) noexcept override {
    const bool key = header.simpleBlock ? header.keyFrame : references.empty();
    out_.kind = MKW_BLOCK;
    out_.flags = (key ? MKW_KEY : 0U) | (header.simpleBlock ? MKW_SIMPLE : 0U) |
                 (header.invisible ? MKW_INVISIBLE : 0U) |
                 (header.discardable ? MKW_DISCARDABLE : 0U) |
                 (group.duration ? MKW_HAS_DURATION : 0U) |
                 (group.discardPaddingNanoseconds ? MKW_HAS_PADDING : 0U) |
                 (group.codecState ? MKW_CODEC_STATE : 0U) |
                 (group.blockAdditionsPresent ? MKW_ADDITIONS : 0U);
    out_.offset = header.containerEncoded.offset;
    out_.track = header.trackNumber;
    out_.duration = group.duration.value_or(0);
    out_.discard_padding = group.discardPaddingNanoseconds.value_or(0);
    out_.relative_time = header.relativeTimestamp;
    out_.lacing = static_cast<std::uint32_t>(header.lacing);
    out_.references = static_cast<std::uint32_t>(references.size());
    out_.frame_count = static_cast<std::uint32_t>(frames.size());
    std::memcpy(frames_.data(), frames.data(), frames.size_bytes());
    return VisitorAction::Continue;
  }

 private:
  mkw_event& out_;
  std::span<mkw_frame> frames_;
};

class WalkBase {
 public:
  WalkBase(SeekableByteReader& reader, CancellationToken token, const mkw_limits& limits,
           std::span<const mkw_track> tracks)
      : reader_(reader), token_(token), trackCount_(tracks.size()) {
    std::transform(tracks.begin(), tracks.end(), tracks_.begin(), [](const mkw_track& track) {
      return TrackConstraint{track.number, track.lacing_allowed != 0, track.selected != 0,
                             static_cast<std::size_t>(track.max_frame_bytes)};
    });
    options_.maximumEncodedBlockBytes = limits.max_block_bytes;
    options_.maximumCodecPrivateBytes = static_cast<std::size_t>(limits.max_codec_state_bytes);
    options_.maximumElements = limits.max_elements;
    options_.maximumLaceFrames = limits.max_frames;
    options_.maximumReferenceBlocks = limits.max_references;
    options_.maximumElementSizeWidth = static_cast<std::uint8_t>(limits.max_size_width);
  }

  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    options_.trackConstraints = {tracks_.data(), trackCount_};
    cluster_.reset();
    position_ = end_ = 0;
    if (offset > reader_.size() || size > reader_.size() - offset) {
      return MKW_INVALID;
    }
    if (scope == MKW_CLUSTER_DATA) {
      openCluster({offset, size});
    } else {
      position_ = offset;
      end_ = offset + size;
    }
    return MKW_OK;
  }

 protected:
  void openCluster(ByteRange data) {
    auto cursor = beginClusterChildCursor(reader_, data, options_);
    cluster_.emplace(std::move(*cursor));
  }
  // One Cluster child: MKW_OK with out.kind == 0 when it was no selected Block.
  int step(mkw_event& out, std::span<mkw_frame> frames) {
    EventVisitor visitor(out, frames);
    return statusOf(parseClusterChildAt(reader_, *cluster_, visitor, options_, token_));
  }

  SeekableByteReader& reader_;
  CancellationToken token_;
  std::array<TrackConstraint, MKW_MAX_TRACKS> tracks_{};
  std::size_t trackCount_;
  ParseOptions options_;
  std::optional<ClusterChildCursor> cluster_;
  std::uint64_t position_{0};  // next Segment child
  std::uint64_t end_{0};
};

#if !defined(MKW_ORACLE)

class TodayWalk final : public WalkBase {
 public:
  using WalkBase::WalkBase;

  int next(mkw_event& out, std::span<mkw_frame> frames) {
    for (;;) {
      if (cluster_) {
        while (!cluster_->done()) {
          const int status = step(out, frames);
          if (status != MKW_OK || out.kind != 0) {
            return status;
          }
        }
        if (position_ == end_) {
          return MKW_END;
        }
        cluster_.reset();
      }
      if (position_ == end_) {
        return MKW_END;
      }
      auto directory = beginSegmentChildCursor(reader_, {position_, end_ - position_}, options_);
      const auto found = readNextSegmentChild(reader_, *directory, options_, token_);
      if (!found.outcome.ok() || !found.child) {
        return statusOf(found.outcome);
      }
      if (found.child->kind() == MasterKind::Cluster) {
        EventVisitor visitor(out, frames);
        const auto validated = parseSegmentChild(reader_, *directory, *found.child,
                                                 MasterKind::Cluster, visitor, options_, token_);
        if (!validated.ok()) {
          out = {};
          return statusOf(validated);
        }
        openCluster(found.child->data());
        position_ = directory->nextOffset();
        out.kind = MKW_CLUSTER;
        out.flags = found.child->unknownSize() ? MKW_UNKNOWN_SIZE : 0U;
        out.offset = found.child->encoded().offset;
        return MKW_OK;
      }
      position_ = directory->nextOffset();
    }
  }
};

#else

constexpr std::uint32_t kClusterId{0x1F43B675};
constexpr std::uint32_t kTimestampId{0xE7};

[[nodiscard]] bool endsCluster(std::uint32_t id) {
  switch (id) {
    case 0x114D9B74: case 0x1549A966: case 0x1654AE6B: case kClusterId:
    case 0x1C53BB6B: case 0x1043A770: case 0x1941A469: case 0x1254C367:
    case kEbmlHeaderId: case 0x18538067:
      return mkw_break != 5 || id == kClusterId;
    default:
      return false;
  }
}

// Two of the mistakes are about reading.
struct SpoiledReader final : SeekableByteReader {
  explicit SpoiledReader(SeekableByteReader& value) : reader(value) {}
  [[nodiscard]] std::uint64_t size() const noexcept override { return reader.size(); }
  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (mkw_break == 13) {
      return static_cast<mkw::SeamReader&>(reader).readSome(offset, destination) > 0;
    }
    if (mkw_break == 14) {
      std::array<std::byte, 64> ahead{};
      const auto count = std::min<std::uint64_t>(ahead.size(), size() - offset);
      if (!reader.readAt(offset, std::span(ahead).first(static_cast<std::size_t>(count)))) {
        return false;
      }
    }
    return reader.readAt(offset, destination);
  }
  SeekableByteReader& reader;
};
struct SpoiledReaderMember {
  SpoiledReader spoiled;
};

class OracleWalk final : private SpoiledReaderMember, public WalkBase {
 public:
  OracleWalk(SeekableByteReader& reader, CancellationToken token, const mkw_limits& limits,
             std::span<const mkw_track> tracks)
      : SpoiledReaderMember{SpoiledReader(reader)}, WalkBase(spoiled, token, limits, tracks) {
    options_.maximumReadBytes = 1;
    for (std::size_t i = 0; i < trackCount_; ++i) {
      if (mkw_break == 10 && tracks_[i].maximumBlockBytes > 1) tracks_[i].maximumBlockBytes -= 1;
      if (mkw_break == 11) tracks_[i].lacingAllowed = true;
    }
    if (mkw_break == 12) options_.maximumElements = ParseOptions::kHardMaximumElements;
  }

  int enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) {
    inSegment_ = scope == MKW_SEGMENT_DATA;
    return WalkBase::enter(scope, offset, size);
  }

  int next(mkw_event& out, std::span<mkw_frame> frames) {
    const int status = walk(out, frames);
    if (status == MKW_OK && mkw_break != 0) {
      spoil(out, frames);
    }
    if (status == MKW_CANCELLED && mkw_break == 7) {
      skipNext_ = true;
    } else if (status == MKW_OK && skipNext_) {
      skipNext_ = false;
      out = {};
      return next(out, frames);
    }
    return status == MKW_IO && mkw_break == 8 ? static_cast<int>(MKW_END) : status;
  }

 private:
  int header(std::uint64_t offset, std::uint64_t parentEnd, ElementHeader& result) {
    const auto read = readElementHeader(reader_, offset, parentEnd, token_);
    if (!read.header) {
      return statusOf(read.outcome);
    }
    result = *read.header;
    return result.sizeWidth <= options_.maximumElementSizeWidth ? MKW_OK : MKW_INVALID;
  }

  // One step with the budget as CONTRACT.md has it, which the app's code does
  // not: an element is charged once its header is read, and a step that did
  // not finish is not charged at all.
  int budgeted(mkw_event& out, std::span<mkw_frame> frames) {
    const std::uint64_t at = cluster_->nextOffset();
    const std::uint64_t end = cluster_->clusterData().offset + cluster_->clusterData().size;
    const std::size_t left = cluster_->remainingElements();
    if (left == 0 && mkw_break != 12) {
      const auto read = readElementHeader(reader_, at, end, token_);
      return read.header ? static_cast<int>(MKW_LIMIT) : statusOf(read.outcome);
    }
    const int status = step(out, frames);
    if (status != MKW_OK) {
      const std::size_t all = std::exchange(options_.maximumElements, left);
      openCluster({at, end - at});
      options_.maximumElements = all;
    }
    return status;
  }

  int walk(mkw_event& out, std::span<mkw_frame> frames) {
    for (;;) {
      if (cluster_) {
        while (!cluster_->done()) {
          ElementHeader child;
          if (inSegment_) {
            const ByteRange data = cluster_->clusterData();
            const int status = header(cluster_->nextOffset(), data.offset + data.size, child);
            if (status != MKW_OK) return status;
            if (unknownSize_ && endsCluster(child.id)) break;
            if (child.id == kTimestampId && timestampAt_ != child.encoded.offset &&
                mkw_break != 9) {
              return MKW_INVALID;
            }
          }
          const int status = budgeted(out, frames);
          if (status != MKW_OK || out.kind != 0) {
            return status;
          }
        }
        if (!inSegment_) {
          return MKW_END;
        }
        position_ = cluster_->nextOffset();
        cluster_.reset();
      }
      if (position_ == end_) {
        return MKW_END;
      }
      ElementHeader child;
      if (const int status = header(position_, end_, child); status != MKW_OK) {
        return status;
      }
      if (child.id == kEbmlHeaderId || child.id == 0x18538067 ||
          (child.idWidth != 4 && child.id != 0xEC && child.id != 0xBF) ||
          (child.unknownSize && child.id != kClusterId)) {
        return MKW_INVALID;
      }
      if (child.id != kClusterId) {
        position_ = child.encoded.offset + child.encoded.size;
        continue;
      }
      unknownSize_ = child.unknownSize;
      if (const int status = findTimestamp(child.data, out.timestamp); status != MKW_OK) {
        out = {};
        return status;
      }
      openCluster(child.data);
      out.kind = MKW_CLUSTER;
      out.flags = unknownSize_ ? MKW_UNKNOWN_SIZE : 0U;
      out.offset = child.encoded.offset;
      return MKW_OK;
    }
  }

  int findTimestamp(ByteRange data, std::uint64_t& value) {
    const std::uint64_t end = data.offset + data.size;
    for (std::uint64_t at = data.offset; at < end;) {
      ElementHeader child;
      if (const int status = header(at, end, child); status != MKW_OK) return status;
      if (endsCluster(child.id)) {
        return MKW_INVALID;  // ends without a Timestamp, or nests where it may not
      }
      if (child.unknownSize) return MKW_INVALID;
      if (child.id == kTimestampId) {
        if (child.data.size > 8) return MKW_INVALID;
        value = 0;
        for (std::uint64_t i = 0; i < child.data.size; ++i) {
          std::array<std::byte, 1> byte{};
          if (token_.cancelled()) return MKW_CANCELLED;
          const bool read = reader_.readAt(child.data.offset + i, byte);
          if (token_.cancelled()) return MKW_CANCELLED;
          if (!read) return MKW_IO;
          value = (value << 8U) | std::to_integer<std::uint64_t>(byte[0]);
        }
        timestampAt_ = child.encoded.offset;
        return MKW_OK;
      }
      at = child.encoded.offset + child.encoded.size;
    }
    return MKW_INVALID;
  }

  // The mistakes an implementation could make, for the harness to find.
  static void spoil(mkw_event& out, std::span<mkw_frame> frames) {
    if (out.kind != MKW_BLOCK) return;
    const auto last = out.frame_count - 1U;
    if (mkw_break == 1 && out.lacing == MKW_LACE_XIPH && frames[0].size % 255 == 0) {
      frames[0].size -= 255;  // a size that is a multiple of 255 ends early
    }
    if (mkw_break == 2 && out.lacing == MKW_LACE_EBML && last > 1 &&
        frames[1].size < frames[0].size) {
      frames[1].size += 1;  // the bias of a negative delta is off by one
    }
    if (mkw_break == 3) out.relative_time &= 0xFFFF;
    if (mkw_break == 4 && out.references != 0) out.flags |= MKW_KEY;
    if (mkw_break == 6) out.discard_padding &= 0xFFFFFFFF;
  }

  bool inSegment_{false};
  bool unknownSize_{false};
  bool skipNext_{false};
  std::uint64_t timestampAt_{0};
};

#endif

}  // namespace

#if defined(MKW_ORACLE)
MKW_EXPORT_WALK(OracleWalk)
#else
MKW_EXPORT_WALK(TodayWalk)
#endif
