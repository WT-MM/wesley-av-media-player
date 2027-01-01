#pragma once

#include "media/byte_source.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

// Finds the Blocks of chosen tracks in a Matroska Cluster, or in a run of
// Segment children, without reading the frames in them. Playback, seeks, track
// admission and subtitle loads all go through here.
namespace wam::media::matroska {

// One byte of a lace counts its frames.
inline constexpr std::size_t kMaximumLaceFrames{256};

enum class Lacing : std::uint8_t {
  None,
  Xiph,
  Fixed,
  Ebml,
};

// What the Blocks of one track are held to. A walk is given all tracks of the
// file, because a Block of a track that nobody declared is damage.
struct TrackConstraint {
  std::uint64_t number{0};
  bool lacingAllowed{true};
  // The Blocks of other tracks are checked as far as their flags and skipped.
  bool selected{true};
  // Largest frame. Zero is as much as the walk or the parse allows.
  std::size_t maximumBlockBytes{0};
};

struct WalkLimits {
  std::uint64_t maximumFrameBytes{std::uint64_t{8} << 20U};
  // A SimpleBlock, BlockGroup or Block with its header, of any track.
  std::uint64_t maximumEncodedBlockBytes{std::uint64_t{512} << 20U};
  std::uint64_t maximumCodecStateBytes{std::uint64_t{256} << 10U};
  // Elements of one Cluster, at any depth. An intact one never has as many;
  // this bounds the time for one of nothing but empty elements.
  std::uint32_t maximumElements{1'000'000};
  std::uint32_t maximumLaceFrames{kMaximumLaceFrames};
  std::uint32_t maximumReferences{16};
  // The document's EBMLMaxSizeLength.
  std::uint32_t maximumElementSizeWidth{8};
};

// One Cluster or one Block. What does not apply is zero, false or empty.
struct WalkEvent {
  enum class Kind : std::uint8_t { None, Cluster, Block };

  Kind kind{Kind::None};
  // Of a Cluster: nothing in the file says where it ends.
  bool unknownSize{false};
  bool simpleBlock{false};
  // The flag of a SimpleBlock. A BlockGroup is one if it refers to no other.
  bool keyFrame{false};
  bool invisible{false};
  bool discardable{false};
  bool codecState{false};
  bool blockAdditions{false};
  Lacing lacing{Lacing::None};
  std::int16_t relativeTimestamp{0};
  std::uint16_t frameCount{0};
  std::uint16_t references{0};
  // Where the SimpleBlock, BlockGroup or Cluster starts, which identifies it.
  std::uint64_t offset{0};
  std::uint64_t track{0};
  // Of a Cluster.
  std::uint64_t timestamp{0};
  std::optional<std::uint64_t> duration;
  std::optional<std::int64_t> discardPaddingNanoseconds;
};

// 0 is good, so `if (const auto stop = f()) return stop;` passes on all else.
enum [[nodiscard]] WalkStatus : std::uint8_t {
  WalkOk = 0,
  WalkEnd,
  WalkCancelled,
  WalkReadFailed,
  WalkInvalid,
  WalkLimit,
};

// Whether only a Segment or a document can hold this element. In a Cluster of
// unknown size it is what ends the Cluster; in any other it is damage.
[[nodiscard]] bool isOutsideCluster(std::uint32_t id) noexcept;

// A variable-length integer: the first byte says how many bytes there are.
struct Vint {
  unsigned width;
  std::uint64_t value;  // without the marker bit
  std::uint64_t ones;   // the largest value of this width

  // In `word` the first byte is on top. Over 8 is no integer at all.
  [[nodiscard]] static constexpr unsigned widthOf(std::uint64_t word) noexcept {
    return static_cast<unsigned>(std::countl_zero(word)) + 1U;
  }
  // Only the top `width` bytes of `word` matter; 1 to 8.
  [[nodiscard]] static constexpr Vint of(std::uint64_t word, unsigned width) noexcept {
    const unsigned unused = 64U - 7U * width;
    return {width, word << width >> unused, ~std::uint64_t{0} >> unused};
  }
  // In its shortest form, and not all ones. All that is less than `ones >> 7`
  // fits a shorter one. For one byte that is 0, which makes 0x80 an ID, as
  // Matroska wants it.
  [[nodiscard]] constexpr bool isElementId() const noexcept {
    return width <= 4 && value != ones && value >= ones >> 7U;
  }
};

// The bytes of the last read. They belong to the file and not to a walk over
// it, so they outlive any range that was walked. They are given out as numbers
// and never as pointers: nothing can be left over from before a read.
class ReadWindow {
 public:
  explicit ReadWindow(SeekableByteReader& reader) noexcept
      : reader_(reader), fileSize_(reader.size()) {}
  ReadWindow(const ReadWindow&) = delete;

  [[nodiscard]] std::uint64_t fileSize() const noexcept { return fileSize_; }
  // Asked after every read from now on.
  void watch(CancellationToken cancellation) noexcept { cancellation_ = cancellation; }
  [[nodiscard]] bool cancelled() const noexcept { return cancellation_.cancelled(); }

  // The 8 bytes at `at`, the first one on top. Only `count` of them, 1 to 8,
  // are sure to be there, and they must lie before `end`. Ask for what is
  // needed and no more: the byte after it may be unreadable.
  WalkStatus peek(std::uint64_t at, std::uint64_t end, std::uint64_t count,
                  std::uint64_t& word) noexcept {
    if (count > end - at) return WalkInvalid;
    // A place before the window wraps around to one far behind it.
    const std::uint64_t into = at - begin_;
    if (into > held_ || count > held_ - into) [[unlikely]] {
      if (const auto stop = fill(at, count)) return stop;
    }
    // One load and one swap, written so that every compiler sees it.
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(&word, bytes_.data() + (at - begin_), sizeof word);
    word = (word & 0x00FF00FF00FF00FFU) << 8U | (word >> 8U & 0x00FF00FF00FF00FFU);
    word = (word & 0x0000FFFF0000FFFFU) << 16U | (word >> 16U & 0x0000FFFF0000FFFFU);
    word = word << 32U | word >> 32U;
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
  WalkStatus fill(std::uint64_t at, std::uint64_t count) noexcept;

  static constexpr std::uint64_t kBytes{28U << 10U};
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
  std::array<std::byte, kBytes + kWord> bytes_;
};

// Borrows the reader for its life; takes a copy of everything else. About
// 31 KB, most of it the window.
class BlockWalk {
 public:
  BlockWalk(SeekableByteReader& reader, const WalkLimits& limits,
            std::span<const TrackConstraint> tracks) noexcept;

  // Starts at the first child of a Cluster, or of a run of Segment children,
  // and forgets where it was. Invalid: the range is not in the file. Limit:
  // the walk was made for more tracks than it can hold. Nothing is read.
  WalkStatus enterCluster(ByteRange data) noexcept;
  WalkStatus enterSegment(ByteRange children) noexcept;

  // Ok: `event` is the next Block of a selected track, and its frames are the
  // first `frameCount` of `frames`. In a Segment each Cluster comes first.
  // Anything else leaves `event` as it was and the walk before the child it was
  // reading, so the same call can be made again: a read may work the next time,
  // and a cancelled walk goes on where it stopped.
  WalkStatus next(WalkEvent& event, std::span<FrameRange> frames,
                  CancellationToken cancellation = {}) noexcept;

  // Bytes of a frame. The start of one is next to its header, and small frames
  // are there whole, so this seldom has to read.
  [[nodiscard]] bool copy(std::uint64_t at, std::span<std::byte> into) noexcept {
    return window_.copy(at, into);
  }

 private:
  struct Step;  // one child
  struct Cluster {
    std::uint64_t end;
    bool unknownSize;
    std::uint32_t elementsLeft;
    // Empty when the Cluster was all that was asked for.
    std::optional<std::uint64_t> timestampAt;
  };
  WalkStatus enter(ByteRange range, bool cluster) noexcept;

  static constexpr std::size_t kMaximumTracks{64};

  std::uint64_t at_{0};
  std::uint64_t end_{0};
  std::optional<Cluster> cluster_;
  WalkLimits limits_;
  std::size_t trackCount_;
  std::array<TrackConstraint, kMaximumTracks> tracks_{};
  ReadWindow window_;
};

}  // namespace wam::media::matroska
