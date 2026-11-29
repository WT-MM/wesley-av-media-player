#pragma once
#include "media/byte_source.hpp"
#include "media/native_media_source.hpp"
#include <atomic>
#include <memory>
#include <span>

namespace wam::media {
// One owner worker calls every method except cancellation. The packet view
// expires on the next read/seek; retained payload belongs to the consumer.
class LibavformatCursor final {
public:
  static constexpr std::size_t kIoBytes = kSequentialReadBytes;
  static constexpr std::size_t kPacketBytes = 4 * 1024 * 1024;
  static constexpr std::size_t kProbeBytes = 8 * 1024 * 1024;
  static constexpr std::size_t kIndexBytes = 4 * 1024 * 1024;
  struct Packet {
    unsigned stream{};
    MediaTime pts{}, dts{}, duration{};
    std::span<const std::byte> bytes{};
    bool key{}, corrupt{};
    std::uint32_t skipStart{}, skipEnd{};
  };
  FileIdentity identity() const noexcept;
  struct Stream {
    int codecId{};
    int containerTrackId{};
    bool video{}, audio{}, attached{}, unsupportedMetadata{}, defaultTrack{};
    unsigned primaries{}, transfer{}, matrix{};
    bool fullRange{}, rangeSpecified{};
    unsigned width{}, height{}, rate{}, channels{}, frameSize{};
    unsigned blockAlign{};
    std::int64_t bitRate{};
    MediaTime timeBase{}, duration{}, start{};
    std::span<const std::byte> extradata{};
  };
  enum class Read { Packet, End, Cancelled, Failed };
  static std::string runtimeFailure();
  // The bundled library version and required demuxers, as built.
  static std::string runtimeDescription();
  LibavformatCursor();
  ~LibavformatCursor();
  LibavformatCursor(const LibavformatCursor &) = delete;
  LibavformatCursor &operator=(const LibavformatCursor &) = delete;
  static bool requiresExactDemuxTimeline(const std::filesystem::path &, CancellationToken);
  // refusal, when given, receives the typed class of a refusal that has one.
  bool open(const std::filesystem::path &, CancellationToken, std::string &error,
            MediaRefusalClass *refusal = nullptr);
  // Reads through `source` instead of opening the path (network sources).
  bool open(const std::filesystem::path &, std::shared_ptr<SeekableByteReader> source,
            CancellationToken, std::string &error, MediaRefusalClass *refusal = nullptr);
  bool open(const std::filesystem::path &,
            const std::atomic<bool> &cancellation, std::string &error,
            MediaRefusalClass *refusal = nullptr);
  Read read(Packet &, std::string &error);
  bool seek(unsigned stream, MediaTime target, std::string &error);
  unsigned streamCount() const noexcept;
  Stream stream(unsigned) const noexcept;
  const char *codecName(unsigned) const noexcept;
  // A stream metadata tag ("language", "title"), or empty.
  std::string streamTag(unsigned, const char *key) const;
  const char *formatName() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
static_assert(LibavformatCursor::kIoBytes + LibavformatCursor::kPacketBytes +
                  LibavformatCursor::kProbeBytes +
                  LibavformatCursor::kIndexBytes ==
              16'842'752);
} // namespace wam::media
