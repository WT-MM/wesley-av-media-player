// Finds the Blocks of chosen tracks in a Matroska Cluster, or in a run of
// Segment children, without reading what is in them. CONTRACT.md is the
// contract, DESIGN-B.md the design.
#pragma once

#include "mkw.h"

#include "media/byte_source.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace wam::media::matroska {

// 0 is good, so `if (const auto stop = f()) return stop;` passes on all else.
enum [[nodiscard]] WalkStatus : std::int32_t {
  kOk = 0,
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

// A Range that is being read. The window has its bytes up to `held`, until
// something else is read.
struct Cursor : Range {
  std::uint64_t held;
};

// The bytes of the last read. They belong to the file, not to a walk over it.
// They are handed out as numbers only, so that nothing can outlive a refill.
class ReadWindow {
 public:
  ReadWindow(SeekableByteReader& reader, CancellationToken token) noexcept
      : reader_(reader), token_(token), file_size_(reader.size()) {}

  [[nodiscard]] std::uint64_t fileSize() const noexcept { return file_size_; }
  [[nodiscard]] bool cancelled() const noexcept { return token_.cancelled(); }

  [[nodiscard]] Cursor cursor(Range range) const noexcept {
    const bool inside = range.at >= begin_ && range.at < end_;
    return {range, inside ? std::min(end_, range.end) : range.at};
  }
  // The next 8 bytes, the first one on top. Only `count` of them, 1 to 8, are
  // sure to be there. Ask for what is needed and no more: the byte after it may
  // be unreadable, or not in the parent.
  WalkStatus peek(Cursor& from, std::uint64_t count, std::uint64_t& word) noexcept {
    if (count > from.held - from.at) [[unlikely]] {
      if (const auto stop = fill(from, count)) return stop;
    }
    std::memcpy(&word, bytes_.data() + (from.at - begin_), sizeof word);
    word = (word & 0x00FF00FF00FF00FFU) << 8U | (word >> 8U & 0x00FF00FF00FF00FFU);
    word = (word & 0x0000FFFF0000FFFFU) << 16U | (word >> 16U & 0x0000FFFF0000FFFFU);
    word = word << 32U | word >> 32U;
    return kOk;
  }

 private:
  WalkStatus fill(Cursor& from, std::uint64_t count) noexcept;

  static constexpr std::uint64_t kPage{16384};
  static constexpr std::uint64_t kWord{8};

  SeekableByteReader& reader_;
  CancellationToken token_;
  std::uint64_t file_size_;
  std::uint64_t begin_{0};
  std::uint64_t end_{0};
  Range failed_{0, 0};  // could not be read in one piece: no reading ahead in it
  // A page, the part of a word before it, and a word of zeros after the end.
  std::array<std::uint8_t, kPage + 2 * kWord> bytes_;
};

struct Element {
  std::uint32_t id;
  unsigned size_width;
  bool unknown_size;
  std::uint64_t at;
  Cursor data;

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

  WalkStatus segmentChild(const Element& child, mkw_event& out) noexcept;
  WalkStatus clusterChild(const Element& child, mkw_event& out,
                          std::span<mkw_frame> frames) noexcept;
  WalkStatus blockGroup(const Element& group, mkw_event& out,
                        std::span<mkw_frame> frames) noexcept;
  WalkStatus admit(const Element& child, std::uint32_t& elements_left) const noexcept;
  WalkStatus report(const Element& element, const BlockHead& block, mkw_event& out,
                    std::span<mkw_frame> frames) noexcept;
  WalkStatus placeFrames(Cursor rest, std::uint64_t largest, mkw_event& out,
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
