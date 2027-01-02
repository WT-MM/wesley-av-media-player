#pragma once
#include "media/byte_source.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// The sample tables of a fragmented MP4, read from its headers alone: the
// tracks from the moov, then every sample's place, size and times from each
// moof, without a byte of media. What it does not recognise it names, and
// libavformat reads that file whole.
namespace wam::media::fmp4 {

enum class Status : std::uint8_t {
  Ok,
  End,
  Cancelled,
  ReadFailed,
  // The file is one for libavformat, which may well play it, because of:
  BadBox,              // a box that does not fit its parent or its contents
  UnknownBox,          // one that may change what the others say
  UnknownTrack,        // samples of a track the moov does not have
  Protected,           // encryption
  TooManyTracks,
  MovieHasSamples,     // samples in the moov as well
  SampleDescription,   // more than one, or not the first; another codec
  SyncSampleTable,     // libavformat then looks for key frames in the media
  IncompleteTrack,     // no id, timescale, sample table or mvex/trex
  NoDecodeTime,        // a fragment without tfdt
  NoDataOffset,        // a run or a track fragment that leaves it to guess
  DecodeOrder,         // decode times that do not increase
  TimesStartOver,      // FLV: they go back, as where a recorder began again
  EmptySample,         // no bytes or no duration
  OutsideMedia,        // a sample not in the mdat that follows its moof
};
[[nodiscard]] constexpr bool needsLibavformat(Status status) noexcept {
  return status > Status::ReadFailed;
}

struct Track {
  std::uint32_t id{};
  std::uint32_t timescale{};
  std::uint32_t defaultDuration{}, defaultSize{}, defaultFlags{};
};
inline constexpr std::size_t kMaximumTracks{32};

// Contiguous bytes of a file, out of memory that someone else owns. A view
// lives until the next call.
class Window {
 public:
  Window(SeekableByteReader& file, std::span<std::byte> memory) noexcept
      : file_(file), memory_(memory) {}
  // `count` bytes at `offset`, or null. A read takes what lies ahead as well,
  // as far as `until` and the memory reach.
  [[nodiscard]] const std::byte* at(std::uint64_t offset, std::size_t count,
                                    std::uint64_t until) noexcept {
    const std::byte* const here = held(offset, count);
    return here != nullptr ? here : read(offset, count, until);
  }
  // The same without a read: null if the memory does not hold them.
  [[nodiscard]] const std::byte* held(std::uint64_t offset, std::size_t count) const noexcept {
    return offset >= start_ && offset - start_ <= length_ &&
                   count <= length_ - (offset - start_)
               ? memory_.data() + (offset - start_)
               : nullptr;
  }
  // Why `at` returned null.
  [[nodiscard]] Status fault() const noexcept {
    return failed_ ? Status::ReadFailed : Status::BadBox;
  }

 private:
  [[nodiscard]] const std::byte* read(std::uint64_t offset, std::size_t count,
                                      std::uint64_t until) noexcept;
  SeekableByteReader& file_;
  std::span<std::byte> memory_;
  std::uint64_t start_{};
  std::size_t length_{};
  bool failed_{};
};

struct Movie {
  std::array<Track, kMaximumTracks> tracks{};
  std::size_t count{};
  [[nodiscard]] const Track* find(std::uint32_t id) const noexcept;
};
// `moov` is the whole box.
[[nodiscard]] Status readMovie(Window& window, ByteRange moov, Movie& movie) noexcept;

// Whether an MP4 or MOV of any kind, fragmented or not, has a sound track that
// is enabled and not empty. Nothing if its boxes cannot be read that far.
[[nodiscard]] std::optional<bool> hasSound(Window& window, std::uint64_t fileBytes) noexcept;

// How long each sample of a track in an ordinary MP4 or MOV lasts, as the file
// keeps it: runs of samples that last equally long.
struct SampleDurations {
  std::uint32_t timescale{};
  std::uint32_t samples{};       // in all
  std::uint32_t runs{};          // not yet read
  std::uint64_t at{}, end{};     // the next run, and the end of the table
  // End after the last run.
  [[nodiscard]] Status next(Window& window, std::uint32_t& count, std::uint32_t& duration) noexcept;
};
// Fails for a track whose samples are in fragments or are shown in another
// order than they are decoded.
[[nodiscard]] Status findSampleDurations(Window& window, std::uint64_t fileBytes, std::uint32_t track,
                                         SampleDurations& durations) noexcept;

// Times are the container's own, in the track's timescale: no edit list yet.
struct Sample {
  std::uint64_t offset{};
  std::int64_t decodeTime{};
  std::uint32_t size{}, duration{};
  std::int32_t compositionOffset{};
  std::uint8_t lane{};
  bool key{};
  bool opensFragment{};  // its track's first in this moof
};

// Where a track's samples begin in one moof. A list of these finds any sample.
struct FragmentStart {
  std::uint64_t offset{};
  std::int64_t decodeTime{};
  std::uint32_t bytes{};
};

// Visits the samples of one or two tracks in file order. It holds a place in
// the tables, never a list of samples, so that a fragment of hours costs no
// more memory than one of a second.
class Walk {
 public:
  static constexpr std::size_t kLanes{2};
  // Samples end at `end`, the last whole box of the file. `movie` is for a
  // first walk, which checks that every fragment belongs to a track it has.
  Walk(Window& window, std::uint64_t begin, std::uint64_t end,
       std::span<const Track> lanes, const Movie* movie = nullptr) noexcept;
  [[nodiscard]] Status next(Sample& sample, CancellationToken cancellation) noexcept;
  // The moof the last sample came from.
  [[nodiscard]] FragmentStart fragment(const Sample& first) const noexcept {
    return {at_.moof, first.decodeTime, static_cast<std::uint32_t>(at_.moofEnd - at_.moof)};
  }
  // For a walk of one track: makes `next` return its last key sample shown at or
  // before `time`, or the first sample if there is none. A sample is shown
  // `delay` and its composition offset after it is decoded, never before.
  [[nodiscard]] Status seek(std::span<const FragmentStart> starts, std::int64_t time,
                            std::int64_t delay, CancellationToken cancellation) noexcept;
  // How many bytes follow the last sample that belong to the next ones, as far
  // as the tables in memory tell and not much past `enough`.
  [[nodiscard]] std::uint64_t contiguousAfter(std::uint64_t enough) const noexcept;

 private:
  struct Position {
    std::uint64_t box{};                    // the next top-level box
    std::uint64_t moof{}, moofEnd{};
    std::uint64_t child{};                  // the next box in the moof
    std::uint64_t trafChild{}, trafEnd{};   // the next box in the traf
    std::uint64_t base{};                   // what data offsets count from
    std::uint32_t duration{}, size{}, flags{};
    std::uint8_t lane{};
    bool first{};       // this traf is the moof's first
    bool headed{};      // its tfhd was read
    bool timed{};       // and its tfdt
    bool opens{};       // and no sample of it yet
    std::uint64_t entry{};                  // the next entry of the run
    std::uint32_t left{}, runFlags{}, firstFlags{};
    std::uint8_t entryBytes{};
    std::uint64_t data{};                   // where the next sample's bytes are
    std::int64_t time{};                    // when it decodes
    std::uint64_t samplesEnd{}, mediaEnd{}; // of this fragment, so far
    std::array<std::int64_t, kLanes> last{};
  };
  [[nodiscard]] Status step(CancellationToken cancellation) noexcept;
  [[nodiscard]] Status enterFragmentHeader(std::uint64_t at, std::uint64_t end) noexcept;
  [[nodiscard]] Status enterRun(std::uint64_t at, std::uint64_t end) noexcept;
  void placeAt(const FragmentStart& start) noexcept;

  Window& window_;
  const Movie* movie_;
  std::uint64_t end_;
  std::array<Track, kLanes> lanes_{};
  std::size_t laneCount_;
  // Bytes from a fragment's first box to the end of its moof, the last time:
  // what one read has to take to have the next one whole.
  std::uint64_t headerBytes_{4096};
  Position at_{};
};

}  // namespace wam::media::fmp4
