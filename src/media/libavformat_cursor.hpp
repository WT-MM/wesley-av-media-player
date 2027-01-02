#pragma once
#include "media/byte_source.hpp"
#include "media/flv_tags.hpp"
#include "media/fragmented_mp4.hpp"
#include "media/native_media_source.hpp"
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <vector>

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
    // Of the whole packet: a scan of fragment tables delivers no bytes.
    std::size_t size{};
    bool key{}, corrupt{};
    std::uint32_t skipStart{}, skipEnd{};
  };
  FileIdentity identity() const noexcept;
  // What a scan of a fragmented MP4's tables, or of an FLV's tags, leaves for
  // later cursors, which then need neither libavformat nor an index of every
  // sample.
  struct Fragments {
    struct Lane {
      unsigned stream{};
      fmp4::Track track{};
      // From the container's times to libavformat's, which apply the edit list.
      std::int64_t decodeShift{}, presentationShift{};
      std::uint32_t skipStart{};
      bool audio{};
      // Of every picture of an FLV, which does not state it.
      std::uint32_t duration{};
      std::uint32_t largestSample{};
      std::vector<fmp4::FragmentStart> starts;
    };
    std::uint64_t extent{};
    bool flv{};
    std::vector<Lane> lanes;
  };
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
  LibavformatCursor(LibavformatCursor &&) noexcept;
  LibavformatCursor(const LibavformatCursor &) = delete;
  LibavformatCursor &operator=(const LibavformatCursor &) = delete;
  static bool requiresExactDemuxTimeline(const std::filesystem::path &, CancellationToken);
  // refusal, when given, receives the typed class of a refusal that has one.
  // With `tables`, a fragmented MP4 or an FLV is scanned by fmp4::Walk or
  // flv::Walk if they can read it.
  bool open(const std::filesystem::path &, CancellationToken, std::string &error,
            MediaRefusalClass *refusal = nullptr, bool tables = false);
  // Plays one stream of a scanned file. `fragments` must outlive the cursor, and
  // say nothing of a file whose identity() is another.
  bool open(const std::filesystem::path &, CancellationToken, const Fragments &fragments,
            unsigned stream, std::string &error);
  bool open(const std::filesystem::path &,
            const std::atomic<bool> &cancellation, std::string &error,
            MediaRefusalClass *refusal = nullptr);
  Read read(Packet &, std::string &error);
  bool seek(unsigned stream, MediaTime target, std::string &error);
  // Ends the delivery of every other stream. Their packets are then skipped by
  // size, unread, where the container allows it.
  void keepOnly(unsigned stream, std::optional<unsigned> other = {}) noexcept;
  // keepOnly for reading the file once from its start to its end.
  void beginScan(unsigned stream, std::optional<unsigned> other);
  // The bytes of the packet just read, if the scan has not delivered them.
  bool load(Packet &, std::string &error);
  // A scan met something in the tables that only libavformat can judge: open
  // again without `tables`.
  bool needsLibavformat() const noexcept;
  // After a scan of the tables to the end; null after any other.
  std::unique_ptr<Fragments> takeFragments();

  // An FLV's scan may go on after the file has opened, in a cursor and a thread
  // of its own. When the last picture ends and the last sound begins, from the
  // end of the file; false if it does not say, or for any other scan.
  bool readEnds(MediaTime &pictureEnd, MediaTime &lastSound);
  // What the scan has found so far, and later what it has found since.
  std::unique_ptr<Fragments> fragmentsSoFar() const;
  void addFragments(Fragments &known) const;
  // Where the file's own list, if it has one, says that its key pictures are.
  // Editing leaves such lists out of date, so it may be wrong; null if none.
  std::unique_ptr<const Fragments> statedKeyPictures() const;
  // Lets go of libavformat and of the cancellation that the open was under.
  void continueAlone(CancellationToken cancellation);
  unsigned streamCount() const noexcept;
  Stream stream(unsigned) const noexcept;
  const char *codecName(unsigned) const noexcept;
  // A stream metadata tag ("language", "title"), or empty.
  std::string streamTag(unsigned, const char *key) const;
  // What names a stream for good: the container's own number. Where it has
  // none, which shows in a 0 among sound and picture, the position in the file
  // from 1. (Cover art has the 0 in any file.) mpv's list is numbered by the same
  // rule (PlayerController::mpvTracks).
  std::uint64_t trackNumber(unsigned) const noexcept;
  const char *formatName() const noexcept;

private:
  Read readTables(Packet &, std::string &error);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
static_assert(LibavformatCursor::kIoBytes + LibavformatCursor::kPacketBytes +
                  LibavformatCursor::kProbeBytes +
                  LibavformatCursor::kIndexBytes ==
              16'842'752);
} // namespace wam::media
