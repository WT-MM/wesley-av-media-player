#pragma once

// WSC (WAM Screen Codec) stream facts, shared by the Matroska demuxer, the
// platform decode stage, the QuickLook thumbnailer and the export feed.
// Compiled only with WAM_ENABLE_WSC; see docs/wsc/PLAYBACK.md.
//
// The bitstream belongs to the vendored codec (third_party/wsc). Nothing here
// parses a header field by hand: the 32-byte stream header is validated by
// wsc_decoder_open and each frame record header by wsc_frame_header, so a
// bitstream revision that keeps the C ABI needs no change here. The one format
// this file reads itself is the optional raw-file trailer index (DESIGN.md
// section 4.3), and an index it cannot prove is ignored for a header walk.

#include "media/byte_source.hpp"
#include "media/media_time.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct WscDecoder;

namespace wam::media::wsc {

// The Matroska carriage: CodecID V_WSC, CodecPrivate is the 32-byte stream
// header, and each SimpleBlock is exactly one complete frame record with the
// key flag set on key frames.
inline constexpr std::string_view kMatroskaCodecId{"V_WSC"};
inline constexpr std::size_t kStreamHeaderBytes{32};
inline constexpr std::size_t kFrameHeaderBytes{20};

struct StreamInfo {
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t channels{0};  // 3 (RGB) or 4 (RGBA)
  std::uint32_t fpsNumerator{0};
  std::uint32_t fpsDenominator{0};

  [[nodiscard]] std::size_t frameBytes() const noexcept {
    return std::size_t{width} * height * channels;
  }
};

// The codec's own validation of a stream header (nullopt when it refuses).
[[nodiscard]] std::optional<StreamInfo> parseStreamHeader(
    std::span<const std::byte> header) noexcept;

// A v3 "video region" of the last decoded frame: a rectangle whose pixels are
// an HEVC sub-stream (one slot per region; 4-byte length-prefixed NAL units,
// parameter sets on IDR). The spans are valid until the next decoder call.
struct Region {
  std::uint32_t slot{0}, x{0}, y{0}, width{0}, height{0};
  bool idr{false};
  std::span<const std::byte> accessUnit;
  std::vector<std::span<const std::byte>> parameterSets;
};

// One decoder instance. Decoding an inter record needs the previous record's
// output; reset() forgets it, after which only a key record decodes. A failed
// decode also forgets it (the codec never decodes against a wrong reference).
// Not thread-safe; distinct instances are independent.
class Decoder final {
 public:
  Decoder() noexcept;
  ~Decoder();
  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;

  [[nodiscard]] bool open(std::span<const std::byte> header) noexcept;
  // `out` must be exactly info().frameBytes(); interleaved RGB or RGBA.
  [[nodiscard]] bool decode(std::span<const std::byte> record,
                            std::span<std::uint8_t> out) noexcept;
  void reset() noexcept;
  [[nodiscard]] const StreamInfo& info() const noexcept { return info_; }
  // v3: the regions of the last decoded frame. Their pixels in the output are
  // grey unless compositeRegionsInCodec() was called, in which case the
  // codec's own VideoToolbox client decodes and composites them.
  [[nodiscard]] std::vector<Region> regions() const;
  [[nodiscard]] bool compositeRegionsInCodec() noexcept;
  // Never null; valid until the next call on this decoder.
  [[nodiscard]] const char* error() const noexcept;

 private:
  WscDecoder* decoder_{nullptr};
  StreamInfo info_{};
};

// Frame record facts (nullopt for anything that is not a record header).
struct FrameHeader {
  std::uint32_t payloadBytes{0};
  bool keyFrame{false};
};
[[nodiscard]] std::optional<FrameHeader> parseFrameHeader(
    std::span<const std::byte> header) noexcept;

// True when the reader starts with a raw WSC stream header's magic.
[[nodiscard]] bool startsWithRawStream(SeekableByteReader& reader) noexcept;

// A raw .wsc file presented as a Matroska document: an EBML header, Info with
// the exact duration, one V_WSC track whose CodecPrivate is the file's header,
// and Clusters whose SimpleBlocks map byte-for-byte onto the file's frame
// records. Only the few hundred bytes of element headers are synthesized and
// held; every payload byte is read from `raw` on demand. The Matroska demuxer
// therefore serves raw files with its own seek planner, scanned keyframe
// index, duration and sample builders -- no second demuxer.
//
// Frame extents come from the trailer index when it is present and proven
// (magic, size and CRC), otherwise from a walk over the record headers. A file
// whose records do not exactly tile it (a truncated or damaged record chain)
// is refused here, with `error` naming why.
[[nodiscard]] std::shared_ptr<SeekableByteReader> makeRawMatroskaView(
    std::shared_ptr<SeekableByteReader> raw, std::string* error) noexcept;

// The Matroska timestamp grid for a frame rate: one tick per frame when the
// frame duration is a whole number of nanoseconds, else 1 ms ticks (the usual
// Matroska rounding). Refuses rates above 1000 fps in the second case.
struct TickGrid {
  std::uint64_t timestampScaleNanoseconds{0};
  std::uint64_t frameDurationNanoseconds{0};  // DefaultDuration, rounded
  [[nodiscard]] std::uint64_t tickOfFrame(std::uint64_t frame) const noexcept;
  std::uint32_t fpsNumerator{0};
  std::uint32_t fpsDenominator{0};
  bool oneTickPerFrame{false};
};
[[nodiscard]] std::optional<TickGrid> tickGridFor(
    std::uint32_t fpsNumerator, std::uint32_t fpsDenominator) noexcept;

// Facts the export feed needs, or nullopt when `path` is not WSC video (raw,
// or Matroska whose selected video track is V_WSC).
struct ExportSource {
  StreamInfo info;
  bool rawFile{false};  // a raw file has no audio
};
[[nodiscard]] std::optional<ExportSource> probeExportSource(
    const std::filesystem::path& path) noexcept;

// Decodes the selected WSC video track of `path` from its first frame and
// writes every decoded frame, in presentation order, to `fd` as packed
// rgb24/rgba (ExportSource::info.channels) -- an ffmpeg `-f rawvideo` input.
// `fd` may be non-blocking. Returns 0 when every frame was written, otherwise
// a nonzero error code (EPIPE when the reader went away, ECANCELED when
// `cancelled` said so, EIO for a demux or decode failure, with `error` naming
// it).
[[nodiscard]] int writeRawFrames(const std::filesystem::path& path, int fd,
                                 bool (*cancelled)(const void*) noexcept,
                                 const void* context,
                                 std::string* error) noexcept;

}  // namespace wam::media::wsc
