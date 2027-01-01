#pragma once

#include "media/byte_source.hpp"
#include "media/mpegts_packet.hpp"
#include "media/native_media_source.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <variant>

namespace wam::media::mpegts {

struct MpegTsPrepareOutcome;

// ---------------------------------------------------------------------------
// Caps
// ---------------------------------------------------------------------------

// How far to look for a program clock reference. There is one at least every
// 100 ms (13818-1 2.7.2), which is 1 MB at 80 Mbit/s; preparation looks at four
// of these from the end of the file, a seek at two from any place.
inline constexpr std::size_t kMpegTsProbeWindowBytes{512U * 1024U};

// How far prepare() will scan from the start of the file to find a complete
// PAT and PMT. ffmpeg emits both within the first few packets and repeats them
// every 100 ms; 4 MiB is ~22,300 packets and is a decisive refusal boundary
// rather than an unbounded hunt through a file that is not a transport stream.
inline constexpr std::size_t kMpegTsProgramScanBytes{4U * 1024U * 1024U};

// How much later than the picture a program's sound may begin, in the 90 kHz
// of its timestamps. At 80 Mbit/s the bytes above are 0.4 s, less than sound
// that is a little late, so the scan for its first unit goes on by time; and
// no further than these bytes, whatever the timestamps say.
inline constexpr std::int64_t kMpegTsLateAudioTicks{5 * 90'000};
inline constexpr std::size_t kMpegTsLateAudioScanBytes{64U * 1024U * 1024U};

// How much a seek reads at most from one place while it looks for a unit that
// playback can start at.
inline constexpr std::size_t kMpegTsSeekScanBytes{32U * 1024U * 1024U};

// How much of the first units preparation keeps, for their parameter sets. An
// x265 HDR key frame has 5 KB of SEI in front of its picture.
inline constexpr std::size_t kMpegTsAccessUnitProbeBytes{16U * 1024U};

// Largest access unit admitted, matching the frozen source limit so a sample
// that would be rejected downstream is refused by verdict here instead.
inline constexpr std::size_t kMaximumMpegTsAccessUnitBytes{
    MediaSourceLimits::kHardMaximumVideoSampleBytes};

// ---------------------------------------------------------------------------
// Samples
// ---------------------------------------------------------------------------

// An access unit of H.264 or HEVC, or what one PES packet carries.
struct MpegTsCompressedSample {
  // Without a PES time of its own, a unit has no presentation time and keeps
  // the decode time of the one before.
  MediaTime presentationTime{};
  MediaTime decodeTime{};
  MediaTime duration{};
  // As in the stream, and where the NAL units of H.264 and HEVC are in it.
  // Good until the cursor is read again or goes away.
  std::span<const std::byte> bytes;
  std::span<const NalRange> nals;
  MediaTrackId track{0};
  MediaSampleKind kind{MediaSampleKind::EncodedVideo};
  bool keyFrame{false};
  bool decodableFromCold{false};
};

// ---------------------------------------------------------------------------
// Generation planning
// ---------------------------------------------------------------------------

struct MpegTsGenerationPlan {
  MediaTime requestedTarget{};
  MediaTime actualDecodeStart{};
  MediaAudioGenerationWindow audioWindow{};
  std::uint64_t videoPacketOffset{0};
  std::uint64_t audioPacketOffset{0};
  // H.264/HEVC: payload bytes of the PES at videoPacketOffset that precede the
  // first access unit (a unit may begin mid-PES).
  std::uint32_t videoUnitSkipBytes{0};
  // The presentation tick of that unit. Cursors unwrap their time stamps to
  // what is near it.
  std::int64_t landedTick{0};
  MediaSeekMode mode{MediaSeekMode::Accurate};
};

struct MpegTsCursorEnd {};
struct MpegTsCursorCancelled {};
struct MpegTsCursorFailure {
  MediaRefusalClass error{MediaRefusalClass::Io};
  std::string message;
};

using MpegTsCursorReadResult =
    std::variant<MpegTsCompressedSample, MpegTsCursorEnd, MpegTsCursorCancelled,
                 MpegTsCursorFailure>;

class MpegTsCursor final {
 public:
  ~MpegTsCursor();
  MpegTsCursor(MpegTsCursor&&) noexcept;
  MpegTsCursor& operator=(MpegTsCursor&&) noexcept;
  MpegTsCursor(const MpegTsCursor&) = delete;
  MpegTsCursor& operator=(const MpegTsCursor&) = delete;

  [[nodiscard]] MpegTsCursorReadResult
  readNext(CancellationToken cancellation = {}) noexcept;

  // Diagnostics the source publishes: unsignalled
  // continuity gaps and resynchronizations observed on this cursor's walk.
  [[nodiscard]] std::uint32_t continuityGaps() const noexcept;
  [[nodiscard]] std::uint32_t resynchronizations() const noexcept;

 private:
  struct Impl;
  explicit MpegTsCursor(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend class MpegTsPreparedAsset;
};

struct MpegTsPlanOutcome {
  MediaSourceOpenStatus status{MediaSourceOpenStatus::Failed};
  MediaRefusalClass error{MediaRefusalClass::InvalidTimeline};
  std::optional<MpegTsGenerationPlan> plan;
  std::string message;
};

class MpegTsPreparedAsset final
    : public std::enable_shared_from_this<MpegTsPreparedAsset> {
 public:
  ~MpegTsPreparedAsset();
  MpegTsPreparedAsset(const MpegTsPreparedAsset&) = delete;
  MpegTsPreparedAsset& operator=(const MpegTsPreparedAsset&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept;
  [[nodiscard]] const std::shared_ptr<const MediaSourceDescriptor>&
  descriptor() const noexcept;
  [[nodiscard]] const MediaSourceLimits& limits() const noexcept;
  [[nodiscard]] MpegTsFraming framing() const noexcept;
  [[nodiscard]] std::uint16_t programNumber() const noexcept;
  // The extended 90 kHz tick that the exported timeline treats as zero. Every
  // MediaTime this demuxer publishes is (extendedTick - originTick) / 90000,
  // which is what makes a file muxed across the 33-bit wrap present a plain
  // monotone timeline starting at zero.
  [[nodiscard]] std::int64_t originTick() const noexcept;
  // Exported timestamp of the FIRST video access unit. It is zero only when
  // video is also the earliest stream in the mux; every real ffmpeg transport
  // stream emits audio a few milliseconds ahead of video, so a plain open at
  // zero legitimately finds its first video picture slightly later. A media
  // source needs this to tell that case apart from a seek that really skipped
  // content, which is the same distinction Matroska draws against its first
  // Cue.
  [[nodiscard]] MediaTime videoOriginTime() const noexcept;
  // And of the first audio PES: the silence before it, if it is not zero.
  // Invalid without audio.
  [[nodiscard]] MediaTime audioOriginTime() const noexcept;
  // The StreamMuxConfig of the selected audio stream when -- and only when --
  // it is AAC in LOAS/LATM framing (stream type 0x11). Null for ADTS AAC and
  // for every other codec, so it doubles as the framing discriminator the
  // platform layer needs: MediaCodec::Aac alone cannot say which of the two
  // framings the access units arrive in.
  //
  // A LOAS frame that reuses the established config carries none of its own, so
  // the platform layer's per-frame walk cannot start from nothing. This is the
  // config preparation already proved, handed over rather than hunted for again.
  [[nodiscard]] const LatmStreamMuxConfig* latmStreamMuxConfig() const noexcept;

  [[nodiscard]] MpegTsPlanOutcome planGeneration(
      MediaTime target, MediaSeekMode mode,
      CancellationToken cancellation = {}) const noexcept;
  [[nodiscard]] std::unique_ptr<MpegTsCursor>
  makeVideoCursor(const MpegTsGenerationPlan& plan) const noexcept;
  [[nodiscard]] std::unique_ptr<MpegTsCursor>
  makeAudioCursor(const MpegTsGenerationPlan& plan) const noexcept;

 private:
  struct Impl;
  explicit MpegTsPreparedAsset(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
  friend struct MpegTsPrepareOutcome;
  friend MpegTsPrepareOutcome prepareMpegTs(std::shared_ptr<SeekableByteReader>,
                                            std::filesystem::path,
                                            const MediaSourceOpenOptions&,
                                            CancellationToken) noexcept;
  friend MpegTsPrepareOutcome prepareMpegTsLocalFile(
      const std::filesystem::path&, const MediaSourceOpenOptions&,
      CancellationToken) noexcept;
};

struct MpegTsPrepareOutcome {
  MediaSourceOpenStatus status{MediaSourceOpenStatus::Failed};
  MediaRefusalClass error{MediaRefusalClass::InvalidContainer};
  std::shared_ptr<const MpegTsPreparedAsset> asset;
  std::string message;
};

// Injected-reader seam used by deterministic tests and non-path owners. The
// asset retains exactly this reader object for its complete lifetime.
[[nodiscard]] MpegTsPrepareOutcome prepareMpegTs(
    std::shared_ptr<SeekableByteReader> reader, std::filesystem::path path,
    const MediaSourceOpenOptions& options,
    CancellationToken cancellation = {}) noexcept;

// Opens once with O_RDONLY|O_CLOEXEC and retains that descriptor. No cursor or
// payload gather reopens the path.
[[nodiscard]] MpegTsPrepareOutcome prepareMpegTsLocalFile(
    const std::filesystem::path& path, const MediaSourceOpenOptions& options,
    CancellationToken cancellation = {}) noexcept;

}  // namespace wam::media::mpegts
