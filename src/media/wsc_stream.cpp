#include "media/wsc_stream.hpp"

#include "media/matroska_demuxer.hpp"
#include "media/media_codec_facts.hpp"

#include "wsc.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <poll.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace wam::media::wsc {
namespace {

constexpr std::uint64_t kNanosecondsPerSecond{1'000'000'000};
constexpr std::uint64_t kMillisecondTickNanoseconds{1'000'000};
// The raw view keeps about 80 bytes per frame (two 32-byte pieces and a
// 13-byte block header), so 1M frames -- 9.7 hours at 30 fps -- is ~80 MiB.
// Ceiling: a longer recording is refused; a sparse piece map (one piece per
// cluster, block headers recomputed on read) is the upgrade.
constexpr std::size_t kMaximumFrames{std::size_t{1} << 20};
// Clusters stay well inside the demuxer's 64 MiB cluster cap.
constexpr std::uint64_t kClusterSplitBytes{32ULL * 1024ULL * 1024ULL};

std::uint32_t le32(const std::byte* p) noexcept {
  return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 |
         std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}
std::uint64_t le64(const std::byte* p) noexcept {
  return std::uint64_t(le32(p)) | std::uint64_t(le32(p + 4)) << 32;
}

// CRC-32 (IEEE, reflected), the checksum the trailer index carries.
std::uint32_t crc32(std::span<const std::byte> bytes) noexcept {
  static const auto table = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1U) ? 0xEDB88320U ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  std::uint32_t c = 0xFFFFFFFFU;
  for (const std::byte b : bytes) c = table[(c ^ std::uint32_t(b)) & 0xFFU] ^ (c >> 8);
  return c ^ 0xFFFFFFFFU;
}

struct Record {
  std::uint64_t offset;
  std::uint32_t bytes;  // header + payload
  bool key;
};

// The trailer index (DESIGN.md 4.3), proven by magic, exact size and CRC.
// Record extents are the gaps between successive offsets; the decoder checks
// each record's own magic and CRC when it decodes it.
std::optional<std::vector<Record>> readIndex(SeekableByteReader& raw) noexcept {
  try {
    const std::uint64_t size = raw.size();
    if (size < kStreamHeaderBytes + 16 + 12) return std::nullopt;
    std::array<std::byte, 16> trailer{};
    if (!raw.readAt(size - 16, trailer) || std::memcmp(trailer.data(), "WSCE", 4) != 0)
      return std::nullopt;
    const std::uint64_t indexOffset = le64(trailer.data() + 8);
    if (indexOffset < kStreamHeaderBytes || indexOffset > size - 16 - 12) return std::nullopt;
    const std::uint64_t indexBytes = size - 16 - indexOffset;
    std::array<std::byte, 8> head{};
    if (!raw.readAt(indexOffset, head) || std::memcmp(head.data(), "WSCI", 4) != 0)
      return std::nullopt;
    const std::uint64_t count = le32(head.data() + 4);
    if (count == 0 || count > kMaximumFrames || indexBytes != 12 + count * 8) return std::nullopt;
    std::vector<std::byte> entries(static_cast<std::size_t>(count * 8 + 4));
    if (!raw.readAt(indexOffset + 8, entries)) return std::nullopt;
    const auto body = std::span<const std::byte>(entries).first(entries.size() - 4);
    if (crc32(body) != le32(entries.data() + body.size())) return std::nullopt;
    std::vector<Record> records;
    records.reserve(static_cast<std::size_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint64_t value = le64(entries.data() + i * 8);
      const std::uint64_t offset = value & ~(std::uint64_t{1} << 63);
      const std::uint64_t end = i + 1 < count
                                    ? le64(entries.data() + (i + 1) * 8) & ~(std::uint64_t{1} << 63)
                                    : indexOffset;
      if (offset < kStreamHeaderBytes || end <= offset || end - offset < kFrameHeaderBytes ||
          end - offset > std::numeric_limits<std::uint32_t>::max() ||
          (i == 0 && offset != kStreamHeaderBytes))
        return std::nullopt;
      records.push_back({offset, static_cast<std::uint32_t>(end - offset), (value >> 63) != 0});
    }
    return records;
  } catch (...) {
    return std::nullopt;
  }
}

// No usable index: walk the record headers. The chain must tile the file
// exactly, up to EOF or up to a trailer index.
bool walkRecords(SeekableByteReader& raw, std::vector<Record>* records,
                 std::string* error) {
  const std::uint64_t size = raw.size();
  std::uint64_t position = kStreamHeaderBytes;
  while (position < size) {
    std::array<std::byte, kFrameHeaderBytes> header{};
    const auto available = static_cast<std::size_t>(
        std::min<std::uint64_t>(header.size(), size - position));
    if (!raw.readAt(position, std::span(header).first(available))) {
      *error = "WSC stream could not be read";
      return false;
    }
    // A trailer index (even a damaged one) ends the record chain.
    if (available >= 4 && std::memcmp(header.data(), "WSCI", 4) == 0 && !records->empty())
      break;
    if (available < header.size()) {
      *error = "WSC stream ends inside a frame record header";
      return false;
    }
    const auto frame = parseFrameHeader(header);
    if (!frame) {
      *error = "WSC stream has a damaged frame record header";
      return false;
    }
    const std::uint64_t bytes = kFrameHeaderBytes + std::uint64_t{frame->payloadBytes};
    if (bytes > size - position) {
      *error = "WSC stream is truncated inside a frame record";
      return false;
    }
    if (records->size() == kMaximumFrames) {
      *error = "WSC stream has more frames than this player indexes";
      return false;
    }
    records->push_back({position, static_cast<std::uint32_t>(bytes), frame->keyFrame});
    position += bytes;
  }
  if (records->empty()) {
    *error = "WSC stream has no frames";
    return false;
  }
  return true;
}

// ---- Minimal EBML writer for the synthesized element headers. -------------

void putId(std::vector<std::byte>& out, std::uint32_t id) {
  const unsigned width = id > 0xFFFFFFU ? 4 : id > 0xFFFFU ? 3 : id > 0xFFU ? 2 : 1;
  for (unsigned i = width; i > 0; --i) out.push_back(std::byte((id >> ((i - 1) * 8)) & 0xFF));
}
void putSize(std::vector<std::byte>& out, std::uint64_t size, unsigned width = 0) {
  if (width == 0) {
    width = 1;
    while (width < 8 && size > (std::uint64_t{1} << (7 * width)) - 2) ++width;
  }
  const std::uint64_t encoded = (std::uint64_t{1} << (7 * width)) | size;
  for (unsigned i = width; i > 0; --i) out.push_back(std::byte((encoded >> ((i - 1) * 8)) & 0xFF));
}
void putElement(std::vector<std::byte>& out, std::uint32_t id, std::span<const std::byte> payload) {
  putId(out, id);
  putSize(out, payload.size());
  out.insert(out.end(), payload.begin(), payload.end());
}
void putUint(std::vector<std::byte>& out, std::uint32_t id, std::uint64_t value) {
  std::vector<std::byte> payload;
  unsigned width = 1;
  while (width < 8 && value >= (std::uint64_t{1} << (8 * width))) ++width;
  for (unsigned i = width; i > 0; --i) payload.push_back(std::byte((value >> ((i - 1) * 8)) & 0xFF));
  putElement(out, id, payload);
}
void putAscii(std::vector<std::byte>& out, std::uint32_t id, std::string_view text) {
  putElement(out, id, std::as_bytes(std::span(text.data(), text.size())));
}
void putDouble(std::vector<std::byte>& out, std::uint32_t id, double value) {
  std::uint64_t bits;
  std::memcpy(&bits, &value, sizeof bits);
  std::array<std::byte, 8> payload{};
  for (unsigned i = 0; i < 8; ++i) payload[i] = std::byte((bits >> ((7 - i) * 8)) & 0xFF);
  putElement(out, id, payload);
}

// The virtual document: synthesized bytes interleaved with file ranges.
class RawMatroskaView final : public SeekableByteReader {
 public:
  RawMatroskaView(std::shared_ptr<SeekableByteReader> raw, const StreamInfo& info,
                  const TickGrid& grid, std::span<const std::byte> header,
                  const std::vector<Record>& records)
      : raw_(std::move(raw)) {
    constexpr std::uint32_t kSegment{0x18538067}, kInfo{0x1549A966},
        kTracks{0x1654AE6B}, kTrackEntry{0xAE}, kVideo{0xE0}, kCluster{0x1F43B675},
        kSimpleBlock{0xA3};
    std::vector<std::byte> ebml;
    putUint(ebml, 0x4286, 1);  // EBMLVersion
    putUint(ebml, 0x42F7, 1);  // EBMLReadVersion
    putUint(ebml, 0x42F2, 4);  // EBMLMaxIDLength
    putUint(ebml, 0x42F3, 8);  // EBMLMaxSizeLength
    putAscii(ebml, 0x4282, "matroska");
    putUint(ebml, 0x4287, 4);
    putUint(ebml, 0x4285, 2);
    putElement(synthetic_, 0x1A45DFA3, ebml);

    std::vector<std::byte> infoPayload;
    putUint(infoPayload, 0x2AD7B1, grid.timestampScaleNanoseconds);
    putDouble(infoPayload, 0x4489, double(grid.tickOfFrame(records.size())));
    std::vector<std::byte> videoPayload;
    putUint(videoPayload, 0xB0, info.width);
    putUint(videoPayload, 0xBA, info.height);
    std::vector<std::byte> track;
    putUint(track, 0xD7, 1);  // TrackNumber
    putUint(track, 0x73C5, 1);  // TrackUID
    putUint(track, 0x83, 1);  // TrackType video
    putUint(track, 0x9C, 0);  // FlagLacing
    // DefaultDuration only when it is exact. On the rounded millisecond grid
    // it would overlap each frame into its successor by the rounding; without
    // it the demuxer bounds every frame by its successor's timestamp.
    if (grid.oneTickPerFrame) putUint(track, 0x23E383, grid.frameDurationNanoseconds);
    putAscii(track, 0x86, kMatroskaCodecId);
    putElement(track, 0x63A2, header);
    putElement(track, kVideo, videoPayload);
    std::vector<std::byte> tracks;
    putElement(tracks, kTrackEntry, track);
    std::vector<std::byte> head;
    putElement(head, kInfo, infoPayload);
    putElement(head, kTracks, tracks);

    // Cluster boundaries: every key frame, a relative timestamp that would
    // leave int16, or a cluster past the split size.
    struct ClusterPlan { std::size_t first, end; std::uint64_t payloadBytes; };
    std::vector<ClusterPlan> clusters;
    for (std::size_t i = 0; i < records.size(); ++i) {
      const std::uint64_t blockBytes = 1 + 8 + 4 + std::uint64_t{records[i].bytes};
      if (clusters.empty() || records[i].key ||
          grid.tickOfFrame(i) - grid.tickOfFrame(clusters.back().first) > 32767 ||
          clusters.back().payloadBytes + blockBytes > kClusterSplitBytes) {
        clusters.push_back({i, i, 0});
      }
      clusters.back().end = i + 1;
      clusters.back().payloadBytes += blockBytes;
    }
    clusterCount_ = clusters.size();

    // Segment and Cluster sizes use fixed 8-byte widths so the total is known
    // before the clusters are laid out.
    std::uint64_t segmentBytes = head.size();
    for (const auto& c : clusters) {
      std::vector<std::byte> timestamp;
      putUint(timestamp, 0xE7, grid.tickOfFrame(c.first));
      segmentBytes += 4 + 8 + timestamp.size() + c.payloadBytes;
    }
    putId(synthetic_, kSegment);
    putSize(synthetic_, segmentBytes, 8);
    synthetic_.insert(synthetic_.end(), head.begin(), head.end());

    for (const auto& c : clusters) {
      std::vector<std::byte> timestamp;
      const std::uint64_t base = grid.tickOfFrame(c.first);
      putUint(timestamp, 0xE7, base);
      putId(synthetic_, kCluster);
      putSize(synthetic_, timestamp.size() + c.payloadBytes, 8);
      synthetic_.insert(synthetic_.end(), timestamp.begin(), timestamp.end());
      for (std::size_t i = c.first; i < c.end; ++i) {
        const auto relative = static_cast<std::uint16_t>(grid.tickOfFrame(i) - base);
        putId(synthetic_, kSimpleBlock);
        putSize(synthetic_, 4 + std::uint64_t{records[i].bytes}, 8);
        synthetic_.push_back(std::byte{0x81});  // track 1
        synthetic_.push_back(std::byte(relative >> 8));
        synthetic_.push_back(std::byte(relative & 0xFF));
        synthetic_.push_back(records[i].key ? std::byte{0x80} : std::byte{0});
        pieces_.push_back({virtualEnd(), synthStart_, synthetic_.size() - synthStart_, false});
        synthStart_ = synthetic_.size();
        pieces_.push_back({virtualEnd(), records[i].offset, records[i].bytes, true});
      }
    }
    if (synthetic_.size() > synthStart_)
      pieces_.push_back({virtualEnd(), synthStart_, synthetic_.size() - synthStart_, false});
    size_ = virtualEnd();
  }

  [[nodiscard]] std::uint64_t size() const noexcept override { return size_; }
  [[nodiscard]] std::size_t clusterCount() const noexcept { return clusterCount_; }

  [[nodiscard]] bool readAt(std::uint64_t offset,
                            std::span<std::byte> destination) noexcept override {
    if (offset > size_ || destination.size() > size_ - offset) return false;
    auto piece = std::upper_bound(pieces_.begin(), pieces_.end(), offset,
                                  [](std::uint64_t value, const Piece& p) { return value < p.start; });
    if (piece == pieces_.begin()) return false;
    --piece;
    while (!destination.empty()) {
      const std::uint64_t within = offset - piece->start;
      const std::size_t count = static_cast<std::size_t>(
          std::min<std::uint64_t>(destination.size(), piece->length - within));
      if (piece->file) {
        if (!raw_->readAt(piece->source + within, destination.first(count))) return false;
      } else {
        std::memcpy(destination.data(), synthetic_.data() + piece->source + within, count);
      }
      destination = destination.subspan(count);
      offset += count;
      ++piece;
    }
    return true;
  }

 private:
  struct Piece {
    std::uint64_t start;   // virtual offset
    std::uint64_t source;  // file offset, or offset into synthetic_
    std::uint64_t length;
    bool file;
  };
  [[nodiscard]] std::uint64_t virtualEnd() const noexcept {
    return pieces_.empty() ? 0 : pieces_.back().start + pieces_.back().length;
  }

  std::shared_ptr<SeekableByteReader> raw_;
  std::vector<std::byte> synthetic_;
  std::size_t synthStart_{0};
  std::vector<Piece> pieces_;
  std::uint64_t size_{0};
  std::size_t clusterCount_{0};
};

}  // namespace

std::optional<StreamInfo> parseStreamHeader(std::span<const std::byte> header) noexcept {
  Decoder decoder;
  if (!decoder.open(header)) return std::nullopt;
  return decoder.info();
}

Decoder::Decoder() noexcept : decoder_(wsc_decoder_new()) {}
Decoder::~Decoder() { wsc_decoder_free(decoder_); }

bool Decoder::open(std::span<const std::byte> header) noexcept {
  wsc_stream_info info{};
  if (decoder_ == nullptr || header.size() != kStreamHeaderBytes ||
      wsc_decoder_open(decoder_, reinterpret_cast<const std::uint8_t*>(header.data()),
                       header.size(), &info) != 0 ||
      (info.channels != 3 && info.channels != 4) || info.width == 0 || info.height == 0 ||
      info.fps_num == 0 || info.fps_den == 0)
    return false;
  info_ = {info.width, info.height, info.channels, info.fps_num, info.fps_den};
  return true;
}

bool Decoder::decode(std::span<const std::byte> record, std::span<std::uint8_t> out) noexcept {
  // Slice decode parallelism: the codec's output never depends on it. Four
  // workers keep a 4K screen frame comfortably inside a frame interval without
  // competing with the presentation threads for every core.
  constexpr std::uint32_t kThreads{4};
  return decoder_ != nullptr && out.size() == info_.frameBytes() &&
         wsc_decoder_decode(decoder_, reinterpret_cast<const std::uint8_t*>(record.data()),
                            record.size(), out.data(), out.size(), kThreads) == 0;
}

std::vector<Region> Decoder::regions() const {
  std::vector<Region> result;
  const std::uint32_t count = decoder_ == nullptr ? 0 : wsc_decoder_region_count(decoder_);
  for (std::uint32_t i = 0; i < count; ++i) {
    wsc_region r{};
    if (wsc_decoder_region(decoder_, i, &r) != 0) break;
    Region region{r.slot, r.x, r.y, r.width, r.height, r.idr != 0,
                  std::as_bytes(std::span(r.data, r.data_len)), {}};
    for (std::uint32_t p = 0; p < r.param_count && p < 8; ++p)
      region.parameterSets.push_back(std::as_bytes(std::span(r.params[p], r.param_len[p])));
    result.push_back(std::move(region));
  }
  return result;
}

bool Decoder::compositeRegionsInCodec() noexcept {
  return decoder_ != nullptr && wsc_decoder_enable_videotoolbox(decoder_) == 0;
}

void Decoder::reset() noexcept {
  if (decoder_ != nullptr) wsc_decoder_reset(decoder_);
}

const char* Decoder::error() const noexcept {
  return decoder_ == nullptr ? "WSC decoder allocation failed" : wsc_decoder_error(decoder_);
}

std::optional<FrameHeader> parseFrameHeader(std::span<const std::byte> header) noexcept {
  std::uint32_t payload = 0;
  int key = 0;
  if (wsc_frame_header(reinterpret_cast<const std::uint8_t*>(header.data()), header.size(),
                       &payload, &key) != 0)
    return std::nullopt;
  return FrameHeader{payload, key != 0};
}

bool startsWithRawStream(SeekableByteReader& reader) noexcept {
  std::array<std::byte, 4> magic{};
  return reader.size() >= kStreamHeaderBytes && reader.readAt(0, magic) &&
         std::memcmp(magic.data(), "WSCS", 4) == 0;
}

std::uint64_t TickGrid::tickOfFrame(std::uint64_t frame) const noexcept {
  if (oneTickPerFrame) return frame;
  // round(frame * 1000 * den / num): exact in 128 bits for any 32-bit rate.
  const unsigned __int128 scaled =
      static_cast<unsigned __int128>(frame) * 1000U * fpsDenominator;
  return static_cast<std::uint64_t>((scaled + fpsNumerator / 2) / fpsNumerator);
}

std::optional<TickGrid> tickGridFor(std::uint32_t numerator, std::uint32_t denominator) noexcept {
  if (numerator == 0 || denominator == 0) return std::nullopt;
  TickGrid grid;
  grid.fpsNumerator = numerator;
  grid.fpsDenominator = denominator;
  const unsigned __int128 frameNs = static_cast<unsigned __int128>(kNanosecondsPerSecond) * denominator;
  grid.frameDurationNanoseconds =
      static_cast<std::uint64_t>((frameNs + numerator / 2) / numerator);
  if (frameNs % numerator == 0 && frameNs / numerator <= std::numeric_limits<std::uint32_t>::max()) {
    grid.oneTickPerFrame = true;
    grid.timestampScaleNanoseconds = static_cast<std::uint64_t>(frameNs / numerator);
    return grid;
  }
  if (grid.frameDurationNanoseconds < kMillisecondTickNanoseconds) return std::nullopt;
  grid.timestampScaleNanoseconds = kMillisecondTickNanoseconds;
  return grid;
}

std::shared_ptr<SeekableByteReader> makeRawMatroskaView(std::shared_ptr<SeekableByteReader> raw,
                                                        std::string* error) noexcept {
  std::string scratch;
  if (error == nullptr) error = &scratch;
  try {
    std::array<std::byte, kStreamHeaderBytes> header{};
    if (raw == nullptr || raw->size() < header.size() || !raw->readAt(0, header)) {
      *error = "WSC stream header is unreadable";
      return nullptr;
    }
    Decoder decoder;
    if (!decoder.open(header)) {
      *error = std::string("WSC stream header refused: ") + decoder.error();
      return nullptr;
    }
    const auto grid = tickGridFor(decoder.info().fpsNumerator, decoder.info().fpsDenominator);
    if (!grid) {
      *error = "WSC frame rate is outside the Matroska timestamp grid";
      return nullptr;
    }
    std::vector<Record> records;
    if (auto indexed = readIndex(*raw)) {
      records = std::move(*indexed);
    } else if (!walkRecords(*raw, &records, error)) {
      return nullptr;
    }
    auto view = std::make_shared<RawMatroskaView>(raw, decoder.info(), *grid, header, records);
    if (view->clusterCount() > matroska::kMaximumMatroskaClusters) {
      *error = "WSC stream has more key frames than the Matroska cluster cap";
      return nullptr;
    }
    return view;
  } catch (...) {
    *error = "WSC stream index could not be built";
    return nullptr;
  }
}

namespace {

struct PreparedWsc {
  std::shared_ptr<const matroska::MatroskaPreparedAsset> asset;
  const MediaTrackDescriptor* track{nullptr};
  StreamInfo info;
};

std::optional<PreparedWsc> prepareWsc(const std::filesystem::path& path, std::string* error) {
  MediaSourceOpenOptions options;
  options.selection.requireVideo = true;
  auto outcome = matroska::prepareMatroskaLocalFile(path, options);
  if (outcome.status != MediaSourceOpenStatus::Ready || outcome.asset == nullptr ||
      outcome.asset->descriptor() == nullptr) {
    if (error) *error = outcome.message.empty() ? "not a playable Matroska/WSC file" : outcome.message;
    return std::nullopt;
  }
  const auto& descriptor = *outcome.asset->descriptor();
  for (const auto& track : descriptor.tracks) {
    if (descriptor.selectedVideo && track.id == *descriptor.selectedVideo &&
        track.codec == MediaCodec::Wsc) {
      auto info = parseStreamHeader(track.codecConfiguration);
      if (!info) break;
      return PreparedWsc{outcome.asset, &track, *info};
    }
  }
  if (error) *error = "the selected video track is not WSC";
  return std::nullopt;
}

// `fd` may be non-blocking: a full pipe waits in 100 ms polls that recheck
// `stop`, so a reader that stops draining cannot wedge the writer.
bool writeAll(int fd, const std::uint8_t* data, std::size_t size, const CancellationToken& stop,
              int* code) noexcept {
  while (size > 0) {
    const ssize_t written = ::write(fd, data, size);
    if (written < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN) {
        if (stop.cancelled()) {
          *code = ECANCELED;
          return false;
        }
        pollfd waiting{fd, POLLOUT, 0};
        ::poll(&waiting, 1, 100);
        continue;
      }
      *code = errno;
      return false;
    }
    data += written;
    size -= static_cast<std::size_t>(written);
  }
  return true;
}

}  // namespace

std::optional<ExportSource> probeExportSource(const std::filesystem::path& path) noexcept {
  try {
    if (auto reader = StableFileReader::open(path)) {
      if (startsWithRawStream(*reader)) {
        std::array<std::byte, kStreamHeaderBytes> header{};
        if (!reader->readAt(0, header)) return std::nullopt;
        auto info = parseStreamHeader(header);
        return info ? std::optional<ExportSource>(ExportSource{*info, true}) : std::nullopt;
      }
    }
    auto prepared = prepareWsc(path, nullptr);
    if (!prepared) return std::nullopt;
    return ExportSource{prepared->info, false};
  } catch (...) {
    return std::nullopt;
  }
}

int writeRawFrames(const std::filesystem::path& path, int fd,
                   bool (*cancelled)(const void*) noexcept, const void* context,
                   std::string* error) noexcept {
  try {
    CancellationToken token{context, cancelled};
    auto prepared = prepareWsc(path, error);
    if (!prepared) return EIO;
    Decoder decoder;
    if (!decoder.open(prepared->track->codecConfiguration)) {
      if (error) *error = decoder.error();
      return EIO;
    }
    // v3 regions: this neutral layer has no access to the platform decode
    // stage, so the codec's own VideoToolbox client composites them.
    (void)decoder.compositeRegionsInCodec();
    auto plan = prepared->asset->planGeneration(MediaTime{0, 1}, MediaSeekMode::Accurate, token);
    if (!plan.plan) {
      if (error) *error = plan.message.empty() ? "WSC export could not plan a decode" : plan.message;
      return token.cancelled() ? ECANCELED : EIO;
    }
    auto cursor = prepared->asset->makeVideoCursor(*plan.plan);
    if (!cursor) {
      if (error) *error = "WSC export has no video cursor";
      return EIO;
    }
    std::vector<std::byte> record;
    std::vector<std::uint8_t> pixels(decoder.info().frameBytes());
    for (;;) {
      if (token.cancelled()) return ECANCELED;
      auto read = cursor->readNext(token);
      if (std::holds_alternative<matroska::MatroskaCursorEnd>(read)) return 0;
      if (std::holds_alternative<matroska::MatroskaCursorCancelled>(read)) return ECANCELED;
      if (const auto* failure = std::get_if<matroska::MatroskaCursorFailure>(&read)) {
        if (error) *error = failure->message;
        return EIO;
      }
      const auto& sample = std::get<matroska::MatroskaCompressedSample>(read);
      if (sample.invisible) continue;
      record.resize(sample.aggregateBytes);
      if (!prepared->asset->copyRanges({sample.frames.data(), sample.frameCount}, record, token)) {
        if (error) *error = "WSC export could not read a frame record";
        return token.cancelled() ? ECANCELED : EIO;
      }
      if (!decoder.decode(record, pixels)) {
        if (error) *error = std::string("WSC decode failed: ") + decoder.error();
        return EIO;
      }
      int code = 0;
      if (!writeAll(fd, pixels.data(), pixels.size(), token, &code)) {
        if (error) *error = "the encoder stopped reading frames";
        return code == 0 ? EIO : code;
      }
    }
  } catch (...) {
    if (error) *error = "WSC export ran out of memory";
    return ENOMEM;
  }
}

}  // namespace wam::media::wsc
