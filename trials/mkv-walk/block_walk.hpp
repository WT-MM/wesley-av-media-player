// Finds the Blocks of chosen tracks in a Matroska Cluster, or in a run of
// Segment children, without reading what is in them. CONTRACT.md is the
// contract, DESIGN-B.md the design.
#pragma once

#include "mkw.h"

#include "media/byte_source.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace wam::media::matroska {

enum [[nodiscard]] WalkStatus : std::int32_t {
  kOk = MKW_OK,
  kEnd = MKW_END,
  kCancelled = MKW_CANCELLED,
  kReadFailed = MKW_IO,
  kInvalid = MKW_INVALID,
  kLimit = MKW_LIMIT
};

// A place in the file and the end of the parent it must not leave.
struct Range {
  std::uint64_t at;
  std::uint64_t end;

  [[nodiscard]] std::uint64_t left() const noexcept { return end - at; }
};

// The bytes of the last read. They belong to the file, not to a walk over it.
class ReadWindow {
 public:
  ReadWindow(SeekableByteReader& reader, CancellationToken token) noexcept
      : reader_(reader), token_(token), file_size_(reader.size()) {}

  [[nodiscard]] std::uint64_t fileSize() const noexcept { return file_size_; }
  [[nodiscard]] bool cancelled() const noexcept { return token_.cancelled(); }
  // Points `bytes` at the next `count` bytes of `from`, at most 8, until the
  // next call. Ask only for what is needed: a byte more could be unreadable.
  WalkStatus peek(Range from, std::size_t count, const std::uint8_t*& bytes) noexcept {
    if (count > from.left()) return kInvalid;
    if (from.at < begin_ || from.at + count > end_) {
      if (const auto status = load(from.at, count); status != kOk) return status;
    }
    bytes = bytes_.data() + (from.at - begin_);
    return kOk;
  }

 private:
  WalkStatus load(std::uint64_t at, std::size_t count) noexcept;

  static constexpr std::size_t kPage{16384};

  SeekableByteReader& reader_;
  CancellationToken token_;
  std::uint64_t file_size_;
  std::uint64_t begin_{0};
  std::uint64_t end_{0};
  std::uint64_t exact_before_{0};  // no reading ahead before this offset
  std::array<std::uint8_t, kPage + 7> bytes_;
};

struct Element {
  std::uint32_t id;
  std::uint32_t size_width;
  bool unknown_size;
  std::uint64_t at;
  Range data;

  [[nodiscard]] std::uint64_t size() const noexcept { return data.end - at; }
};

struct BlockHead {
  std::uint64_t track;
  std::int16_t time;
  std::uint8_t flags;
  Range rest;  // the lace and the frames
};

// Borrows the reader for its life. Not to be moved while in use by a caller's
// pointer; nothing in it has to be released.
class BlockWalk {
 public:
  BlockWalk(SeekableByteReader& reader, CancellationToken token, const mkw_limits& limits,
            std::span<const mkw_track> tracks) noexcept;
  WalkStatus enter(std::uint32_t scope, std::uint64_t offset, std::uint64_t size) noexcept;
  WalkStatus next(mkw_event& out, std::span<mkw_frame> frames) noexcept;

 private:
  struct Cluster {
    std::uint64_t end;
    bool unknown_size;
    std::uint32_t elements_left;
    std::optional<std::uint64_t> timestamp_at;  // empty when the Cluster was all that was asked for
  };

  WalkStatus openCluster(const Element& element, mkw_event& out) noexcept;
  WalkStatus clusterChild(const Element& child, mkw_event& out,
                          std::span<mkw_frame> frames) noexcept;
  WalkStatus blockGroup(const Element& group, mkw_event& out,
                        std::span<mkw_frame> frames) noexcept;
  WalkStatus admit(const Element& child, std::uint32_t& elements_left) const noexcept;
  WalkStatus report(const Element& element, const BlockHead& block, mkw_event& out,
                    std::span<mkw_frame> frames) noexcept;
  WalkStatus placeFrames(Range rest, std::uint64_t largest, mkw_event& out,
                         std::span<mkw_frame> frames) noexcept;

  std::uint64_t at_{0};
  std::uint64_t end_{0};
  std::optional<Cluster> cluster_;
  mkw_limits limits_;
  std::size_t track_count_;
  std::array<mkw_track, MKW_MAX_TRACKS> tracks_;
  ReadWindow window_;
};

}  // namespace wam::media::matroska
