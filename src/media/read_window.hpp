#pragma once

#include "media/byte_source.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

// What the container readers share: the bytes of the last read, and how a walk
// over them can end.
namespace wam::media {

// 0 is good, so `if (const auto stop = f()) return stop;` passes on all else.
enum [[nodiscard]] WalkStatus : std::uint8_t {
  WalkOk = 0,
  WalkEnd,
  WalkCancelled,
  WalkReadFailed,
  WalkInvalid,
  WalkLimit,
};

// The bytes of the last read. They belong to the file and not to a walk over
// it, so they outlive any range that was walked.
//
// `Ahead` is how much one read takes, `Glance` the same at a place that is not
// near the last one: less, if most visits look at a header and leave.
template <std::size_t Ahead, std::size_t Glance = Ahead>
class ReadWindow {
 public:
  explicit ReadWindow(SeekableByteReader& reader) noexcept
      : reader_(reader), fileSize_(reader.size()) {}
  ReadWindow(const ReadWindow&) = delete;

  [[nodiscard]] std::uint64_t fileSize() const noexcept { return fileSize_; }
  // Asked before and after every read from now on.
  void watch(CancellationToken cancellation) noexcept { cancellation_ = cancellation; }
  [[nodiscard]] bool cancelled() const noexcept { return cancellation_.cancelled(); }

  // The 8 bytes at `at`, the first one on top. Only `count` of them, 1 to 8,
  // are sure to be there, and they must lie before `end`. Ask for what is
  // needed and no more: the byte after it may be unreadable.
  WalkStatus peek(std::uint64_t at, std::uint64_t end, std::uint64_t count,
                  std::uint64_t& word) noexcept {
    if (count > end - at) return WalkInvalid;
    if (const auto stop = reach(at, count)) return stop;
    // One load and one swap, written so that every compiler sees it.
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(&word, bytes_.data() + (at - begin_), sizeof word);
    word = (word & 0x00FF00FF00FF00FFU) << 8U | (word >> 8U & 0x00FF00FF00FF00FFU);
    word = (word & 0x0000FFFF0000FFFFU) << 16U | (word >> 16U & 0x0000FFFF0000FFFFU);
    word = word << 32U | word >> 32U;
    return WalkOk;
  }

  // `count` bytes, at most `Ahead`, that are good until the next peek or view.
  // End: the file ends before them.
  WalkStatus view(std::uint64_t at, std::size_t count,
                  std::span<const std::byte>& bytes) noexcept {
    if (at > fileSize_ || count > fileSize_ - at) return WalkEnd;
    if (const auto stop = reach(at, count)) return stop;
    bytes = std::span<const std::byte>(bytes_).subspan(at - begin_, count);
    return WalkOk;
  }

  // Any bytes of the file: from the window if it holds all of them, else
  // straight from the reader, which leaves the window as it is.
  [[nodiscard]] bool copy(std::uint64_t at, std::span<std::byte> into) noexcept {
    const std::uint64_t from = at - begin_;
    if (from > held_ || into.size() > held_ - from) return reader_.readAt(at, into);
    std::memcpy(into.data(), bytes_.data() + from, into.size());
    return true;
  }

 private:
  WalkStatus reach(std::uint64_t at, std::uint64_t count) noexcept {
    // A place before the window wraps around to one far behind it.
    const std::uint64_t into = at - begin_;
    if (into > held_ || count > held_ - into) [[unlikely]] return fill(at, count);
    return WalkOk;
  }
  WalkStatus fill(std::uint64_t at, std::uint64_t count) noexcept;

  static constexpr std::uint64_t kWord{sizeof(std::uint64_t)};

  SeekableByteReader& reader_;
  CancellationToken cancellation_;
  std::uint64_t fileSize_;
  std::uint64_t begin_{0};
  std::uint64_t held_{0};
  // Could not be read in one piece, so nothing is read ahead in it.
  ByteRange failed_;
  // A word of zeros follows the last byte that was read. Not initialized: it
  // is written before it is read, and large.
  std::array<std::byte, Ahead + kWord> bytes_;
};

// A read costs about as much as copying 15 KB more. If less than that was
// skipped since the last one, reading on is cheaper than skipping. If more, the
// next gap is probably as long, and only what is around this place is worth
// having. When the longer read fails, the bytes asked for may still be readable,
// and only they count.
template <std::size_t Ahead, std::size_t Glance>
WalkStatus ReadWindow<Ahead, Glance>::fill(std::uint64_t at, std::uint64_t count) noexcept {
  constexpr std::uint64_t kWorthSkipping{16U << 10U};
  if (cancelled()) return WalkCancelled;
  const bool careful = at >= failed_.offset && at - failed_.offset < failed_.size;
  const std::uint64_t ahead = at < begin_ + held_ + kWorthSkipping ? Ahead : Glance;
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

}  // namespace wam::media
