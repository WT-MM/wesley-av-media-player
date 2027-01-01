#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "media/byte_source.hpp"
#include "mkw.h"

namespace wam::media::matroska {

// Reports the Blocks of selected tracks in the bytes of one Cluster, or of a
// run of Segment children. It decodes from a window over the file and skips by
// size what it does not need. It borrows the reader for its whole life.
class ClusterWalk {
 public:
  enum [[nodiscard]] Status : std::int32_t {
    Ok = MKW_OK,
    End = MKW_END,
    Cancelled = MKW_CANCELLED,
    Io = MKW_IO,
    Invalid = MKW_INVALID,
    Limit = MKW_LIMIT
  };

  // With more than MKW_MAX_TRACKS tracks every enter() returns Limit.
  ClusterWalk(SeekableByteReader& reader, CancellationToken token,
              const mkw_limits& limits,
              std::span<const mkw_track> tracks) noexcept;
  ClusterWalk(const ClusterWalk&) = delete;

  Status enter(std::uint32_t scope, std::uint64_t offset,
               std::uint64_t size) noexcept;

  // Ok is one event in `out`, which the caller has zeroed. Anything else leaves
  // the walk before the child it was reading, and nothing of use in `frames`.
  Status next(mkw_event& out, std::span<mkw_frame> frames) noexcept;

 private:
  struct Step;

  // What at_ points into.
  enum class Level : std::uint8_t {
    Segment,
    LoneCluster,  // the range is the data of one Cluster
    Cluster,
    OpenCluster  // of unknown size
  };

  // Reads end at multiples of this in the file. It is whole pages, and the most
  // that leaves the walk under 32 KiB; 16 KiB costs 70% more reads.
  static constexpr std::uint64_t kStride{28672};
  // The longest thing that is decoded in one piece: an ID and a size.
  static constexpr std::uint64_t kLongest{12};
  // One that begins just before the stride, and room to load 8 bytes at the
  // last one.
  static constexpr std::uint64_t kWindow{kLongest + kStride + 8};

  std::uint64_t at_{0};         // the next child
  std::uint64_t end_{0};        // of the Cluster, or of the range
  std::uint64_t stop_{0};       // of the range; nothing is read past it
  std::uint64_t timestamp_{0};  // where the Timestamp of this Cluster is
  std::uint32_t left_{0};       // elements this Cluster may still have
  Level level_{Level::Segment};

  std::uint64_t base_{0};     // the file offset of window_[0]
  std::uint64_t present_{0};  // bytes in the window
  SeekableByteReader& reader_;
  CancellationToken token_;
  mkw_limits limits_;
  std::size_t trackCount_;
  std::array<mkw_track, MKW_MAX_TRACKS> tracks_{};
  std::array<std::byte, kWindow> window_{};
};

}  // namespace wam::media::matroska
