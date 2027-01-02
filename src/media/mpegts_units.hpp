#pragma once

#include "media/mpegts_packet.hpp"
#include "media/read_window.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

// From the packets of a transport stream to the units that a decoder takes.
// Playback, sound and seeks all go through here.
namespace wam::media::mpegts {

// All of a transport stream is read, so a window is as long as one read.
using ReadWindow = media::ReadWindow<kSequentialReadBytes>;

// Goes from packet to packet, and to the next one where the sync is lost.
class PacketWalker {
 public:
  PacketWalker(ReadWindow& window, MpegTsFraming framing) noexcept
      : window_(window), framing_(framing) {}

  // Ok: `packet` is the one at `offset` or, if there is none, the next one,
  // and `offset` is where the one after it should be. Else `offset` stays.
  // End: the file is over, or there is no packet in the next 4 MiB.
  WalkStatus next(std::uint64_t& offset,
                  std::span<const std::byte>& packet) noexcept {
    std::span<const std::byte> bytes;
    if (const auto stop = window_.view(offset, kTsPacketBytes, bytes)) return stop;
    if (bytes[0] != kSyncByte) [[unlikely]] return resynchronize(offset, packet);
    packet = bytes;
    offset += framing_.packetStride;
    return WalkOk;
  }

  // Of the packet that `next` gave when it moved `offset` to here.
  [[nodiscard]] std::uint64_t startOf(std::uint64_t offset) const noexcept {
    return offset - framing_.packetStride;
  }
  [[nodiscard]] std::uint32_t resynchronizations() const noexcept {
    return resynchronizations_;
  }

 private:
  WalkStatus resynchronize(std::uint64_t& offset,
                           std::span<const std::byte>& packet) noexcept;

  ReadWindow& window_;
  MpegTsFraming framing_;
  std::uint32_t resynchronizations_{0};
};

// An access unit of H.264 or HEVC; for all else what one PES packet carries,
// unless the packet says that the file ends in the middle of it.
struct Unit {
  // Ticks of 90 kHz, without the wraps of the 33 bits in the file. The time
  // of a PES is that of the first unit that begins in it (13818-1 2.4.3.7).
  // Any other has none, and keeps the decode time of the one before.
  std::optional<std::int64_t> pts;
  std::int64_t dts{0};
  // The packet that starts the PES in which the unit begins, and how much of
  // what that PES carries comes before the unit. A walk can start here.
  std::uint64_t pesOffset{0};
  std::uint32_t pesSkip{0};
  bool keyFrame{false};
  // A decoder that has the parameter sets of the stream can start here: an IDR,
  // CRA or BLA picture or a recovery point. Pictures that come after it but are
  // shown before it may still need what was before. MPEG-2, which has no record
  // of its parameters, also needs a sequence header in the unit.
  bool cold{false};
  // Packets were lost inside it or right behind it; or since the unit before it
  // began.
  bool holed{false};
  bool afterLoss{false};
  // As in the stream. Like `nals`, good until the reader is used again.
  std::span<const std::byte> bytes;
  // H.264 and HEVC only: where the NAL units are in `bytes`.
  std::span<const NalRange> nals;
};

// The units of one elementary stream.
//
// A call that failed or was cancelled can be made again and goes on as if
// nothing had been: a packet is taken whole or not at all. Only after
// std::bad_alloc it has to be started over.
class UnitReader {
 public:
  // `codec` decides how units are cut and what makes a key frame; Unknown is
  // sound. Borrows `file` for its life.
  UnitReader(SeekableByteReader& file, MpegTsFraming framing, std::uint16_t pid,
             MediaCodec codec)
      : window_(file), walker_(window_, framing), pid_(pid), codec_(codec) {}

  // Starts over at the packet at `offset`. `skip` says that the first PES from
  // there carries that much before a unit that begins exactly there; without
  // it, the reader finds out where units begin. Of two readings of a time
  // stamp, which differ by the 26 hours in which it wraps, the one nearest to
  // `expected` is right. Ends at `end` as it does where the file ends.
  void start(std::uint64_t offset, std::optional<std::uint32_t> skip,
             std::int64_t expected,
             std::uint64_t end = std::numeric_limits<std::uint64_t>::max()) noexcept;

  // Limit: a unit is over 8 MiB, or cut into 65,536 PES packets.
  WalkStatus next(Unit& unit, CancellationToken cancellation = {});

  // Packets that were lost, by their counters, and places where the sync was.
  [[nodiscard]] std::uint32_t gaps() const noexcept { return gaps_; }
  [[nodiscard]] std::uint32_t resynchronizations() const noexcept {
    return walker_.resynchronizations();
  }

 private:
  // A PES packet: a place in the stream, and what its header says about the
  // unit that begins there.
  struct Pes {
    std::uint64_t begin{0};
    std::uint64_t offset{0};  // of its first packet
    std::optional<std::int64_t> pts;
    std::optional<std::int64_t> dts;
    std::uint32_t length{0};  // of what it carries; 0 if it does not say
    bool randomAccess{false};
    bool claimed{false};
  };
  enum class Carrying : std::uint8_t { Nothing, Header, Stream };

  [[nodiscard]] bool cutsPictures() const noexcept {
    return codec_ == MediaCodec::H264 || codec_ == MediaCodec::Hevc;
  }
  [[nodiscard]] std::span<const std::byte> held() const noexcept {
    return std::span(buffer_).first(held_);
  }

  WalkStatus feed();
  WalkStatus repeats(const TsPacketHeader& header,
                     std::span<const std::byte> payload, bool& repeated) noexcept;
  [[nodiscard]] bool openPes(std::span<const std::byte>& payload);
  void append(std::span<const std::byte> bytes);
  void drop(std::size_t count) noexcept;
  void begin(bool certain);
  void forgetRun() noexcept;

  [[nodiscard]] std::optional<std::size_t> findEnd();
  [[nodiscard]] std::optional<std::size_t> findNextPicture();
  void endNal(std::size_t end) noexcept;
  [[nodiscard]] bool recovers() const noexcept;
  [[nodiscard]] bool give(std::size_t end, Unit& unit);

  ReadWindow window_;
  PacketWalker walker_;
  std::uint16_t pid_;
  MediaCodec codec_;

  // --- packets
  std::uint64_t at_{0};
  std::uint64_t end_{0};
  bool ended_{false};
  std::optional<std::uint8_t> counter_;
  ByteRange payload_;  // the last one, to tell a packet sent twice from a gap
  std::uint32_t gaps_{0};
  // Where in the stream something is missing, from the unit before on.
  std::vector<std::uint64_t> losses_;

  // --- PES packets
  Carrying carrying_{Carrying::Nothing};
  // A header can run over several packets: 9 bytes, and 255 at most.
  std::array<std::byte, 9 + 255> header_{};
  std::size_t headerHeld_{0};
  Pes opening_;
  // Those that begin in the buffer, and the one before.
  std::vector<Pes> pes_;
  TimestampUnwrapper pts_;
  TimestampUnwrapper dts_;
  bool clockRestarts_{false};
  std::optional<std::uint32_t> skip_;

  // --- the stream, from the unit that is being put together
  //
  // It is in one piece, so nothing that is looked for in it can be split.
  std::vector<std::byte> buffer_;
  std::size_t held_{0};
  std::uint64_t begin_{0};     // the place of buffer_[0] in the stream
  std::size_t searched_{0};    // no start code begins before this
  std::size_t given_{0};       // of a unit the caller has
  // Nothing that follows belongs to what is held: the file is over, or a PES
  // header made no sense and what it opened is lost.
  bool over_{false};

  // --- the unit
  bool open_{false};
  // Begun on a guess of what came before it, so it is not given. The units
  // after it are certain.
  bool doubtful_{false};
  bool untouched_{true};  // no start code was seen and nothing was dropped
  bool picture_{true};    // a slice was seen since the last unit began
  bool intra_{false};
  std::optional<std::int64_t> unitPts_;
  std::int64_t unitDts_{0};
  bool randomAccess_{false};
  std::uint64_t pesOffset_{0};
  std::uint32_t pesSkip_{0};
  std::uint32_t pesLength_{0};
  std::vector<NalRange> nals_;
};

}  // namespace wam::media::mpegts
