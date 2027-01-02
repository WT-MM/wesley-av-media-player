#pragma once
#include "media/byte_source.hpp"
#include "media/fragmented_mp4.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

// The tags of an FLV file, read from their headers alone. An FLV has no index
// to speak of, so this is how its samples are found; what else it holds, or
// what is wrong with it, is named and left to libavformat.
namespace wam::media::flv {

using fmp4::FragmentStart;
using fmp4::Sample;
using fmp4::Status;
using fmp4::Window;

enum class Kind : std::uint8_t { Avc, Aac };

// Visits the samples of one or two streams in file order. Times are the
// tags', in milliseconds; an FLV states no durations.
class Walk {
 public:
  static constexpr std::size_t kLanes{2};
  // Every header read takes `ahead` bytes with it, or, if that is zero, more or
  // less depending on how long the tags are.
  Walk(Window& window, std::uint64_t begin, std::uint64_t end, std::span<const Kind> lanes,
       std::uint64_t ahead) noexcept;
  [[nodiscard]] Status next(Sample& sample, CancellationToken cancellation) noexcept;
  // Where a walk can begin to find `sample`. It is asked for at each sample
  // that says so: every key picture, and sound once a second.
  [[nodiscard]] FragmentStart fragment(const Sample& sample) const noexcept {
    return {start_, sample.decodeTime, 0};
  }
  [[nodiscard]] Status seek(std::span<const FragmentStart> starts, std::int64_t time,
                            std::int64_t delay, CancellationToken cancellation) noexcept;
  // The tags follow each other without a gap.
  [[nodiscard]] std::uint64_t contiguousAfter(std::uint64_t enough) const noexcept { return enough; }

 private:
  struct Position {
    std::uint64_t at{};        // of the size of the tag before, then the tag
    std::uint64_t before{};    // what that size has to be, or zero
    std::array<std::int64_t, kLanes> last{};      // decode time of the last sample
    std::array<std::int64_t, kLanes> opened{};    // and of the last that opened
    std::uint32_t soundFormat{};                  // the byte each AAC tag begins with
  };
  void placeAt(std::uint64_t offset) noexcept;

  Window& window_;
  std::uint64_t end_;
  std::array<Kind, kLanes> lanes_{};
  std::size_t laneCount_;
  std::uint64_t ahead_;
  std::uint64_t typicalTag_{0};
  std::uint64_t start_{};      // the position of the tag of the last sample
  Position at_{};
};

// Where the file's tags begin, or zero if it is not an FLV.
[[nodiscard]] std::uint64_t firstTag(Window& window) noexcept;

// When the last picture is shown and the last sound begins, from the end of
// the file. Each tag is followed by its size, so that they can be read backwards.
struct Ends {
  std::int64_t picture{INT64_MIN}, sound{INT64_MIN};
};
[[nodiscard]] Status readEnds(Window& window, std::uint64_t begin, std::uint64_t end,
                              std::span<const Kind> lanes, Ends& ends) noexcept;

}  // namespace wam::media::flv
