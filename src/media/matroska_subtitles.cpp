#include "media/matroska_subtitles.hpp"
#include "media/matroska_file.hpp"

#include "media/subtitle_pgs.hpp"
#include "media/subtitle_vobsub.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#ifdef __APPLE__
#include <zlib.h>
#endif

namespace wam::media::matroska {
namespace {

using subtitles::Cue;
using subtitles::TextCodec;

constexpr std::uint64_t kVideoTrackType{1}, kAudioTrackType{2}, kSubtitleTrackType{0x11},
    kMetadataTrackType{0x21};
// One text Block. Generous next to a subtitle line, tiny next to a video
// frame, and it bounds what a malformed file can make us allocate per cue.
constexpr std::size_t kMaximumSubtitleBlockBytes{64U * 1024U};
// One bitmap Block. A full-width presentation graphic is tens of kilobytes of
// run-length data and a VobSub sub-picture packet is bounded at 64 KiB by its
// own u16 size field, so 1 MiB is generous for both while still bounding what a
// malformed file can make us allocate per Block.
constexpr std::size_t kMaximumBitmapBlockBytes{1024U * 1024U};
// Blocks kept of a bitmap track, of which only the places are held. A fading
// caption is a Block per step; a film of them has some 50,000.
constexpr std::size_t kMaximumBitmapBlocks{1U << 20U};
// Payloads held while going back to where an epoch began. A disc fades a
// caption in some twenty steps, and all but the first are a palette.
constexpr std::size_t kMaximumStepBytes{16U * 1024U * 1024U};

// Latest block time admitted, ~73 years. Deliberately far below INT64_MAX so
// that start + duration, and the decoders' later small offsets, cannot
// overflow either; a time past it is refused rather than wrapped.
constexpr std::int64_t kMaximumBlockNanoseconds{INT64_MAX / 4};

// ticks * scale in nanoseconds, exact in 128 bits like the demuxer's own
// timing, or empty when negative or past kMaximumBlockNanoseconds.
[[nodiscard]] std::optional<std::int64_t>
blockNanoseconds(__int128 ticks, std::int64_t scale) noexcept {
  if (ticks < 0 || scale <= 0 || ticks > kMaximumBlockNanoseconds)
    return std::nullopt;
  const __int128 value = ticks * scale;
  if (value > kMaximumBlockNanoseconds)
    return std::nullopt;
  return static_cast<std::int64_t>(value);
}

// A subtitle read opens its own reader, so it shares no descriptor and no
// state with playback. An empty file has no subtitles to read.
[[nodiscard]] OpenedFile openSubtitleFile(const std::filesystem::path& path,
                                          CancellationToken cancellation,
                                          Extent extent = Extent::All) noexcept {
  auto opened = openFile(path, cancellation, extent);
  return opened.file && opened.file->size() > 0 ? opened : OpenedFile{};
}

[[nodiscard]] std::string inlineString(const InlineAscii& value) {
  const auto view = value.view();
  return std::string(view.data(), view.size());
}

// What a subtitle read needs from the head of the Segment.
class HeadVisitor final : public Visitor {
 public:
  // `wanted` is the track to keep whole; zero keeps none.
  explicit HeadVisitor(SeekableByteReader& reader, std::uint64_t wanted = 0)
      : reader_(reader), wanted_(wanted) {}

  VisitorAction onEbmlHeader(const EbmlHeader& value) noexcept override {
    sizeWidth = static_cast<std::uint8_t>(
        std::clamp<std::uint64_t>(value.maximumSizeLength, 1, 8));
    return VisitorAction::Continue;
  }

  VisitorAction onSegment(const SegmentInfo& value) noexcept override {
    segment = value.data;
    return VisitorAction::Stop;
  }

  VisitorAction onInfo(const Info& value) noexcept override {
    timestampScaleNanoseconds = value.timestampScaleNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onTrackEntry(const TrackEntry& entry) noexcept override {
    try {
      constraints.push_back({.number = entry.number,
                             .lacingAllowed = entry.lacingAllowed,
                             .selected = entry.number == wanted_});
      if (entry.number == wanted_)
        track = entry;
      // FFmpeg has a stream for each of these kinds, and for no other.
      if (entry.type == kVideoTrackType || entry.type == kAudioTrackType ||
          entry.type == kSubtitleTrackType || entry.type == kMetadataTrackType)
        ++streams;
      if (entry.type == kAudioTrackType && entry.enabled && audio.size() < kMaximumAudioTracks)
        audio.push_back({.number = entry.number,
                         .stream = std::to_string(streams - 1),
                         .language = inlineString(entry.language),
                         .title = entry.name ? readText(*entry.name) : std::string(),
                         .codec = inlineString(entry.codecId),
                         .channels = entry.audio ? static_cast<unsigned>(std::min<std::uint64_t>(
                                                       entry.audio->channels, 64))
                                                 : 0U,
                         .defaultFlag = entry.defaultTrack});
      if (entry.type != kSubtitleTrackType)
        return VisitorAction::Continue;
      SubtitleTrackInfo info;
      info.number = entry.number;
      info.codec =
          subtitles::textCodecFromMatroskaCodecId(inlineString(entry.codecId));
      info.language = inlineString(entry.language);
      info.defaultFlag = entry.defaultTrack;
      info.forcedFlag = entry.forced;
      info.enabled = entry.enabled;
      if (entry.name)
        info.name = readText(*entry.name);
      // A track is text or bitmap, never both: the two codec-ID tables are
      // disjoint. Anything neither table claims is a subtitle codec this player
      // cannot show and is simply not a track.
      if (!subtitles::isTextCodec(info.codec)) {
        info.bitmapCodec =
            subtitles::bitmapCodecFromMatroskaCodecId(inlineString(entry.codecId));
      }
      if (subtitles::isTextCodec(info.codec) ||
          subtitles::isBitmapCodec(info.bitmapCodec))
        tracks.push_back(std::move(info));
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Stop;
    }
    return VisitorAction::Continue;
  }

  [[nodiscard]] std::string readText(ByteRange range) {
    if (range.size == 0 || range.size > MediaSourceLimits::kHardMaximumTrackTextBytes)
      return {};
    std::string text(static_cast<std::size_t>(range.size), '\0');
    if (!reader_.readAt(range.offset,
                        std::as_writable_bytes(std::span<char>(text)))) {
      return {};
    }
    // TrackEntry/Name is a UTF-8 string element; trailing NUL padding is legal.
    while (!text.empty() && text.back() == '\0')
      text.pop_back();
    return text;
  }

  ByteRange segment, seekHead, info;
  std::uint8_t sizeWidth{8};
  std::uint64_t timestampScaleNanoseconds{1'000'000};
  std::vector<SubtitleTrackInfo> tracks;
  std::vector<AudioTrackInfo> audio;
  std::size_t streams{0};
  // A row for every track of the file, which the Cluster walk insists on.
  std::vector<TrackConstraint> constraints;
  std::optional<TrackEntry> track;
  bool allocationFailure{false};

 private:
  SeekableByteReader& reader_;
  std::uint64_t wanted_;
};

// Reads the Segment's children up to the first Cluster, or up to Tracks where
// that comes later. Clusters are skipped by their size and the SeekHead is
// only noted: proving its entries visits every Cluster of the film.
[[nodiscard]] bool readHead(SeekableByteReader& reader, HeadVisitor& head,
                            CancellationToken cancellation) noexcept {
  ParseOptions options;
  options.maximumElements = ParseOptions::kMinimumElementBudget;
  static_cast<void>(parseDocument(reader, head, options, cancellation));
  options.maximumElementSizeWidth = head.sizeWidth;
  auto cursor = beginSegmentChildCursor(reader, head.segment, options);
  bool tracksRead = false;
  while (cursor && !(tracksRead && head.info.size != 0)) {
    const auto child =
        readNextSegmentChild(reader, *cursor, options, cancellation).child;
    if (!child || (tracksRead && child->kind() == MasterKind::Cluster))
      break;
    if (child->kind() == MasterKind::SeekHead && head.seekHead.size == 0) {
      head.seekHead = child->data();
    } else if (child->kind() == MasterKind::Info ||
               child->kind() == MasterKind::Tracks) {
      if (!parseSegmentChild(reader, *cursor, *child, *child->kind(), head,
                             options, cancellation)
               .ok())
        return false;
      if (child->kind() == MasterKind::Info)
        head.info = child->data();
      else
        tracksRead = true;
    }
  }
  return tracksRead && !head.allocationFailure;
}

// The masters below are read whole and then looked through in memory.
using Octets = std::span<const std::byte>;
constexpr std::uint32_t kCluster{0x1F43B675};
constexpr std::uint32_t kSeek{0x4DBB}, kSeekId{0x53AB}, kSeekPosition{0x53AC};
constexpr std::uint32_t kCues{0x1C53BB6B}, kCuePoint{0xBB}, kCueTime{0xB3},
    kCueTrackPositions{0xB7}, kCueTrack{0xF7}, kCueClusterPosition{0xF1},
    kCueRelativePosition{0xF0};
constexpr std::uint32_t kContentEncodings{0x6D80}, kContentEncoding{0x6240},
    kContentEncodingScope{0x5032}, kContentEncodingType{0x5033},
    kContentCompression{0x5034}, kContentCompAlgo{0x4254},
    kContentCompSettings{0x4255};
constexpr std::uint32_t kWritingApp{0x5741}, kDateUtc{0x4461};
constexpr std::uint32_t kTags{0x1254C367}, kTag{0x7373}, kTargets{0x63C0},
    kTagTrackUid{0x63C5}, kSimpleTag{0x67C8}, kTagName{0x45A3},
    kTagString{0x4487};

// What a muxer took off the front of every frame is a few bytes.
constexpr std::size_t kMaximumStrippedBytes{256};
// The Cues of three hours of nothing but key frames take 6 MB.
constexpr std::uint64_t kMaximumMasterBytes{16U * 1024U * 1024U};
// A BlockGroup has a handful of children. The index may name any number of
// Blocks, so what one of them may cost is bounded.
constexpr std::uint32_t kMaximumIndexedBlockElements{256};
// How long before the playhead a caption on screen may have begun. Only the
// order of reading depends on it.
constexpr std::int64_t kEarlierCaptionNanoseconds{10'000'000'000};

// Calls `visit(id, data)` for each child of a master, up to a damaged one.
template <class Visit>
void forEachChild(Octets master, Visit visit) {
  while (!master.empty()) {
    const auto id = decodeVint(master, VintKind::ElementId);
    if (id.status != VintStatus::Ready)
      return;
    master = master.subspan(id.vint.width);
    const auto size = decodeVint(master, VintKind::ElementSize);
    if (size.status != VintStatus::Ready || size.vint.unknown ||
        size.vint.value > master.size() - size.vint.width)
      return;
    master = master.subspan(size.vint.width);
    const auto length = static_cast<std::size_t>(size.vint.value);
    visit(static_cast<std::uint32_t>(id.vint.value), master.first(length));
    master = master.subspan(length);
  }
}

[[nodiscard]] std::uint64_t number(Octets data) noexcept {
  std::uint64_t value = 0;
  for (const std::byte octet : data.first(std::min<std::size_t>(data.size(), 8)))
    value = value << 8U | std::to_integer<std::uint64_t>(octet);
  return value;
}

// Replaces one zlib stream by what it holds, or by nothing when it is damaged or
// holds more than `maximum`.
void inflateWhole([[maybe_unused]] std::vector<std::uint8_t>& bytes,
                  [[maybe_unused]] std::size_t maximum) {
#ifdef __APPLE__
  std::vector<std::uint8_t> whole;
  z_stream stream{};
  if (inflateInit(&stream) == Z_OK) {
    const std::unique_ptr<z_stream, int (*)(z_stream*)> end(&stream, inflateEnd);
    stream.next_in = bytes.data();
    stream.avail_in = static_cast<uInt>(bytes.size());
    int status = Z_OK;
    while (status == Z_OK && whole.size() < maximum) {
      const std::size_t had = whole.size();
      whole.resize(std::min(maximum, std::max<std::size_t>(had * 2, 4096)));
      stream.next_out = whole.data() + had;
      stream.avail_out = static_cast<uInt>(whole.size() - had);
      status = inflate(&stream, Z_NO_FLUSH);
      whole.resize(whole.size() - stream.avail_out);
    }
    if (status != Z_STREAM_END)
      whole.clear();
  }
  bytes = std::move(whole);
#endif
}

// How the frames of a track are packed: zlib streams, or without their first
// bytes, or not at all.
struct Packing {
  bool packed{false};
  bool deflated{false};
  std::vector<std::uint8_t> stripped;
};

// `read` fills a span from an offset in the file, or returns false. False when
// the file could not be read. What cannot be unpacked is empty.
template <typename Read>
[[nodiscard]] bool readPayload(Read&& read, ByteRange payload,
                               const Packing& packing, std::size_t maximum,
                               std::vector<std::uint8_t>& raw) {
  raw.resize(static_cast<std::size_t>(payload.size));
  if (!read(payload.offset, std::as_writable_bytes(std::span(raw))))
    return false;
  if (packing.packed && packing.deflated)
    inflateWhole(raw, maximum);
  else if (packing.packed)
    raw.insert(raw.begin(), packing.stripped.begin(), packing.stripped.end());
  return true;
}

[[nodiscard]] std::string_view characters(Octets data) noexcept {
  const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
  return text.substr(0, text.find('\0'));
}

}  // namespace

SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    const std::filesystem::path& path, CancellationToken cancellation) noexcept {
  const auto opened = openSubtitleFile(path, cancellation, Extent::Head);
  if (!opened.file)
    return {};
  return inspectMatroskaSubtitleTracks(*opened.reader, cancellation);
}

SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    SeekableByteReader& reader, CancellationToken cancellation) noexcept {
  HeadVisitor head(reader);
  if (!readHead(reader, head, cancellation))
    return {};
  return {.tracks = std::move(head.tracks), .audio = std::move(head.audio), .valid = true};
}

// ---------------------------------------------------------------------------

struct SubtitleTrackReader::State {
  enum class Phase : std::uint8_t { Open, Index, Walk, Done };

  struct Block {
    // Where its element starts: its place in the file, and its identity.
    std::uint64_t offset{0};
    ByteRange payload;
    std::int64_t startNanoseconds{0};
    // Zero when none is stated.
    std::int64_t durationNanoseconds{0};
    // Rendered, for a text track.
    std::string text;
    // Met by the walk, and not only named by the index.
    bool walked{false};
  };

  // Where the index says a Block is, both positions as written there.
  struct IndexEntry {
    std::uint64_t cluster{0};
    std::uint64_t relative{0};
    std::uint64_t tick{0};
    auto operator<=>(const IndexEntry&) const = default;
  };

  // The first reason stands.
  void fail(const char* reason) noexcept {
    if (error == nullptr)
      error = reason;
    phase = Phase::Done;
  }

  // Ends the read at once: a network drive that is gone can take half a minute
  // to refuse each of a thousand more.
  void failToRead() noexcept { fail("the subtitle track could not be read"); }

  void open() {
    if (file == nullptr) {
      opened = openSubtitleFile(path, cancellation);
      if (!opened.file)
        return fail("the media file could not be opened for subtitles");
      file = opened.reader.get();
    }
    window.emplace(*file);
    HeadVisitor head(*window, trackNumber);
    if (!readHead(*window, head, cancellation))
      return fail("the media file's track header could not be read");
    segment = head.segment;
    info = head.info;
    scale = static_cast<std::int64_t>(head.timestampScaleNanoseconds);
    constraints = std::move(head.constraints);
    if (!head.track) {
      phase = Phase::Done;
      return;
    }
    const TrackEntry& track = *head.track;
    trackUid = track.uid;
    if (track.defaultDurationNanoseconds)
      defaultDurationNanoseconds =
          blockNanoseconds(*track.defaultDurationNanoseconds, 1).value_or(0);
    if (track.contentEncodingsPresent && !readPacking(track.encoded))
      return fail("this subtitle track is compressed in a way that cannot be read");
    // VobSub's .idx palette; nothing else reads it.
    if (!subtitles::isTextCodec(codec) && track.codecPrivate)
      codecPrivate = head.readText(*track.codecPrivate);
    options.maximumElementSizeWidth = head.sizeWidth;
    limits.maximumElementSizeWidth = head.sizeWidth;
    limits.maximumFrameBytes = maximumBlockBytes();
    WalkLimits indexed = limits;
    indexed.maximumElements = kMaximumIndexedBlockElements;
    walkThrough.emplace(*window, indexed, constraints);
    phase = Phase::Index;
    readIndex(head.seekHead);
  }

  // mkvmerge compresses PGS and VobSub tracks unless it is told not to. False
  // for encryption, for two encodings at once, and for bzip2 and LZO, which
  // mkvmerge gave up in 2013.
  [[nodiscard]] bool readPacking(ByteRange trackEntry) {
    std::size_t encodings = 0;
    std::uint64_t scope = 1, type = 0, algorithm = 0;
    const auto readEncoding = [&](std::uint32_t id, Octets encoding) {
      if (id != kContentEncoding)
        return;
      ++encodings;
      forEachChild(encoding, [&](std::uint32_t field, Octets data) {
        if (field == kContentEncodingScope)
          scope = number(data);
        else if (field == kContentEncodingType)
          type = number(data);
        else if (field == kContentCompression)
          forEachChild(data, [&](std::uint32_t part, Octets value) {
            if (part == kContentCompAlgo)
              algorithm = number(value);
            else if (part == kContentCompSettings)
              packing.stripped.assign(
                  reinterpret_cast<const std::uint8_t*>(value.data()),
                  reinterpret_cast<const std::uint8_t*>(value.data()) + value.size());
          });
      });
    };
    forEachChild(readWhole(trackEntry), [&](std::uint32_t, Octets entry) {
      forEachChild(entry, [&](std::uint32_t id, Octets data) {
        if (id == kContentEncodings)
          forEachChild(data, readEncoding);
      });
    });
    packing.deflated = algorithm == 0;
    packing.packed = (scope & 1U) != 0;
#ifndef __APPLE__
    if (packing.deflated)
      return false;
#endif
    return encodings == 1 && type == 0 && (packing.deflated || algorithm == 3) &&
           packing.stripped.size() <= kMaximumStrippedBytes;
  }

  [[nodiscard]] std::size_t maximumBlockBytes() const noexcept {
    return subtitles::isTextCodec(codec) ? kMaximumSubtitleBlockBytes
                                         : kMaximumBitmapBlockBytes;
  }

  [[nodiscard]] std::size_t maximumBlocks() const noexcept {
    return subtitles::isTextCodec(codec) ? subtitles::kMaximumCues
                                         : kMaximumBitmapBlocks;
  }

  [[nodiscard]] std::uint64_t segmentEnd() const noexcept {
    return segment.offset + segment.size;
  }

  [[nodiscard]] std::optional<ElementHeader> headerAt(std::uint64_t at,
                                                      std::uint64_t end) noexcept {
    const auto found = readElementHeader(*window, at, end, cancellation);
    if (found.outcome.status == ParseStatus::IoError)
      failToRead();
    return found.header;
  }

  // The element at `position` of the Segment, if it is an `id`.
  [[nodiscard]] std::optional<ElementHeader> elementAt(std::uint64_t position,
                                                       std::uint32_t id) noexcept {
    if (position >= segment.size)
      return std::nullopt;
    const auto found = headerAt(segment.offset + position, segmentEnd());
    return found && found->id == id ? found : std::nullopt;
  }

  // Nothing when it is larger than any real one: the walk does without.
  [[nodiscard]] std::vector<std::byte> readWhole(ByteRange range) {
    if (range.size > kMaximumMasterBytes)
      return {};
    std::vector<std::byte> bytes(static_cast<std::size_t>(range.size));
    if (!window->readAt(range.offset, bytes))
      failToRead();
    return bytes;
  }
  [[nodiscard]] std::vector<std::byte> readWhole(
      const std::optional<ElementHeader>& master) {
    return readWhole(master ? master->data : ByteRange{});
  }

  void readIndex(ByteRange seekHead) {
    std::uint64_t cues = UINT64_MAX;
    forEachChild(readWhole(seekHead), [&](std::uint32_t id, Octets seek) {
      if (id != kSeek)
        return;
      std::uint64_t target = 0;
      std::uint64_t position = UINT64_MAX;
      forEachChild(seek, [&](std::uint32_t field, Octets data) {
        if (field == kSeekId)
          target = number(data);
        else if (field == kSeekPosition)
          position = number(data);
      });
      if (target == kCues)
        cues = position;
      else if (target == kTags)
        tags = position;
    });

    forEachChild(readWhole(elementAt(cues, kCues)), [&](std::uint32_t id, Octets point) {
      if (id != kCuePoint)
        return;
      std::uint64_t tick = 0;
      const std::size_t first = index.size();
      forEachChild(point, [&](std::uint32_t field, Octets data) {
        if (field == kCueTime)
          tick = number(data);
        if (field != kCueTrackPositions)
          return;
        std::uint64_t track = 0;
        std::uint64_t cluster = 0;
        // Without one the whole Cluster would have to be looked through. Such
        // files have no captions in their index anyway: mkvmerge began to
        // write both in the same version.
        std::optional<std::uint64_t> relative;
        forEachChild(data, [&](std::uint32_t part, Octets value) {
          if (part == kCueTrack)
            track = number(value);
          else if (part == kCueClusterPosition)
            cluster = number(value);
          else if (part == kCueRelativePosition)
            relative = number(value);
        });
        if (track == trackNumber && relative &&
            index.size() <= maximumBlocks())
          index.push_back({cluster, *relative, 0});
      });
      for (std::size_t i = first; i < index.size(); ++i)
        index[i].tick = tick;
    });
    std::sort(index.begin(), index.end());
    index.erase(std::unique(index.begin(), index.end()), index.end());
    std::rotate(index.begin(),
                std::find_if(index.begin(), index.end(),
                             [this](const IndexEntry& entry) {
                               return !isEarlier(entry.tick);
                             }),
                index.end());
  }

  // Whether a caption of this time is surely over at the playhead.
  [[nodiscard]] bool isEarlier(std::uint64_t tick) const noexcept {
    const auto start = blockNanoseconds(tick, scale);
    return start && *start < fromNanoseconds - kEarlierCaptionNanoseconds;
  }

  // Takes the walk to the next Cluster, or to the next Block of the track.
  [[nodiscard]] WalkStatus next() noexcept {
    const auto status = walkThrough->next(event, frames, cancellation);
    if (status == WalkReadFailed)
      failToRead();
    return status;
  }

  // Leaves the walk before the first child of the Cluster.
  [[nodiscard]] WalkStatus enterCluster(ByteRange encoded) noexcept {
    clusterTick.reset();
    if (const auto stop = walkThrough->enterSegment(encoded))
      return stop;
    if (const auto stop = next())
      return stop;
    clusterTick = event.timestamp;
    return WalkOk;
  }

  void readIndexed(const IndexEntry& entry) {
    if (!cluster || entry.cluster != clusterPosition) {
      clusterPosition = entry.cluster;
      cluster = ByteRange{};
      const auto found = elementAt(entry.cluster, kCluster);
      if (found && enterCluster(found->encoded) == WalkOk)
        cluster = found->data;
    }
    if (entry.relative >= cluster->size)
      return;
    // Walks over this one element. An entry may name anything, and the next
    // Block of the track may be a long way behind it.
    const auto child = headerAt(cluster->offset + entry.relative,
                                cluster->offset + cluster->size);
    if (child && walkThrough->enterCluster(child->encoded) == WalkOk &&
        next() == WalkOk)
      addBlock();
  }

  // How many Blocks the track has, by the writer's own count. mkvmerge keeps
  // it in the track's tags since version 7. It is about the file it was written
  // into, which two more tags name: FFmpeg copies all three into files that
  // hold less, or more. It counts frames, so a laced Block, of which only the
  // first frame is shown, never adds up.
  [[nodiscard]] std::optional<std::uint64_t> statedBlocks() {
    std::string app;
    std::string date;
    forEachChild(readWhole(info), [&](std::uint32_t id, Octets data) {
      if (id == kWritingApp)
        app = characters(data);
      if (id == kDateUtc && data.size() == 8) {
        using namespace std::chrono;
        const sys_seconds time =
            sys_days{year{2001} / January / 1} +
            floor<seconds>(nanoseconds{static_cast<std::int64_t>(number(data))});
        const auto day = floor<days>(time);
        const year_month_day calendar{day};
        const hh_mm_ss clock{time - day};
        std::array<char, 32> text{};
        std::snprintf(text.data(), text.size(), "%04d-%02u-%02u %02d:%02d:%02d",
                      static_cast<int>(calendar.year()),
                      static_cast<unsigned>(calendar.month()),
                      static_cast<unsigned>(calendar.day()),
                      static_cast<int>(clock.hours().count()),
                      static_cast<int>(clock.minutes().count()),
                      static_cast<int>(clock.seconds().count()));
        date = text.data();
      }
    });
    std::optional<std::uint64_t> stated;
    forEachChild(readWhole(elementAt(tags, kTags)), [&](std::uint32_t id, Octets tag) {
      if (id != kTag)
        return;
      bool ours = false;
      std::string_view count, countedBy, countedOn;
      forEachChild(tag, [&](std::uint32_t field, Octets data) {
        std::string_view name, value;
        forEachChild(data, [&](std::uint32_t part, Octets content) {
          if (field == kTargets && part == kTagTrackUid)
            ours = number(content) == trackUid;
          else if (field == kSimpleTag && part == kTagName)
            name = characters(content);
          else if (field == kSimpleTag && part == kTagString)
            value = characters(content);
        });
        if (name == "NUMBER_OF_FRAMES")
          count = value;
        else if (name == "_STATISTICS_WRITING_APP")
          countedBy = value;
        else if (name == "_STATISTICS_WRITING_DATE_UTC")
          countedOn = value;
      });
      std::uint64_t value = 0;
      if (ours && !app.empty() && countedBy == app && countedOn == date &&
          std::from_chars(count.data(), count.data() + count.size(), value).ec == std::errc{})
        stated = value;
    });
    return stated;
  }

  void finishIndex() {
    std::sort(blocks.begin(), blocks.end(), [](const Block& a, const Block& b) {
      return a.offset < b.offset;
    });
    indexed = blocks.size();
    std::sort(named.begin(), named.end());
    const auto count = std::unique(named.begin(), named.end()) - named.begin();
    if (count != 0 && statedBlocks() == static_cast<std::uint64_t>(count))
      phase = Phase::Done;
    if (phase == Phase::Done)
      return;
    skippedWithoutDuration = 0;
    walkFrom = segment.offset;
    phase = Phase::Walk;
    // The walk reads as much as suits it. `window` is for a header here and
    // there, and would read four times as much for it.
    walkThrough.emplace(*file, limits, constraints);
  }

  // Visits one child of the Segment. Three times over: past the Clusters before
  // the playhead, without a look inside; from there to the end; and from the
  // start to there.
  void walk() {
    if (pass == Pass::Find && fromNanoseconds <= kEarlierCaptionNanoseconds)
      pass = Pass::After;
    if (!cursor) {
      const std::uint64_t start = pass == Pass::After ? walkFrom : segment.offset;
      const std::uint64_t end = pass == Pass::Before ? walkFrom : segmentEnd();
      auto begun = beginSegmentChildCursor(*window, {start, end - start}, options);
      if (!begun)
        return fail("the subtitle track could not be parsed");
      cursor.emplace(std::move(*begun));
    }
    const auto step = readNextSegmentChild(*window, *cursor, options, cancellation);
    const ParseOutcome& outcome = step.outcome;
    const bool isCluster = step.child && step.child->kind() == MasterKind::Cluster;
    if (pass == Pass::Find) {
      const bool read =
          isCluster && enterCluster(step.child->encoded()) == WalkOk;
      if (step.child && (!read || isEarlier(*clusterTick))) {
        if (read)
          walkFrom = step.child->encoded().offset;
        return;
      }
      pass = Pass::After;
      cursor.reset();
      return;
    }
    if (isCluster)
      readCluster(step.child->encoded());
    if (outcome.status == ParseStatus::IoError)
      return failToRead();
    if (step.child)
      return;
    // A walk that a limit ended has not seen the later Blocks.
    truncated |= outcome.status == ParseStatus::LimitExceeded;
    damaged |= !outcome.ok();
    if (pass == Pass::After && walkFrom != segment.offset) {
      pass = Pass::Before;
      cursor.reset();
      return;
    }
    if (damaged && blocks.empty())
      return fail("the subtitle track could not be parsed");
    // What the index named and a whole walk has not met is not there.
    if (!damaged && !truncated)
      changed |= std::erase_if(blocks, [](const Block& block) {
                   return !block.walked;
                 }) != 0;
    phase = Phase::Done;
  }

  // Damage in a Cluster costs its own captions, from there on, and not those of
  // the Clusters after it.
  void readCluster(ByteRange encoded) noexcept {
    auto status = enterCluster(encoded);
    while (status == WalkOk && phase == Phase::Walk) {
      status = next();
      if (status == WalkOk)
        addBlock();
    }
    truncated |= status == WalkLimit;
    damaged |= status == WalkInvalid;
  }

  // Keeps the Block that the walk has come to.
  void addBlock() noexcept {
    // Ticks are signed on the relative side; a Block may legally precede its
    // Cluster's own timestamp.
    const auto start = blockNanoseconds(
        static_cast<__int128>(*clusterTick) + event.relativeTimestamp, scale);
    Block block;
    block.offset = event.offset;
    block.startNanoseconds = start.value_or(0);
    try {
      if (phase == Phase::Index) {
        named.push_back(block.offset);
      } else {
        const auto end = blocks.begin() + static_cast<std::ptrdiff_t>(indexed);
        const auto known = std::lower_bound(
            blocks.begin(), end, block.offset,
            [](const Block& a, std::uint64_t offset) { return a.offset < offset; });
        // The index may have come to the same Block from another Cluster, and so
        // to another time.
        if (known != end && known->offset == block.offset &&
            known->startNanoseconds == block.startNanoseconds) {
          known->walked = true;
          return;
        }
        block.walked = true;
      }
      if (!start)
        return;
      // BlockDuration first (which is why text tracks are muxed as
      // BlockGroups), then the track's DefaultDuration.
      block.durationNanoseconds =
          event.duration ? blockNanoseconds(*event.duration, scale).value_or(0)
                         : defaultDurationNanoseconds;
      const bool isText = subtitles::isTextCodec(codec);
      // Refuse to show rather than fail: a text Block with no stateable
      // duration has no honest on-screen lifetime, and guessing one puts a
      // stale line over the picture. A bitmap Block is kept: both formats carry
      // their own end -- PGS as a later display set that clears the screen,
      // VobSub as a stop command -- and the decoder resolves it.
      if (isText && block.durationNanoseconds <= 0) {
        ++skippedWithoutDuration;
        return;
      }
      // A laced subtitle Block is not a thing any muxer writes; take the first
      // frame and no more, which also bounds the work for one Block.
      block.payload = frames.front().bytes;
      if (block.payload.size == 0 || block.payload.size > maximumBlockBytes())
        return;
      if (blocks.size() >= maximumBlocks() ||
          textBytes >= subtitles::kMaximumTotalTextBytes) {
        truncated = true;
        phase = Phase::Done;
        return;
      }
      if (isText) {
        std::vector<std::uint8_t> raw;
        // The walk has most payloads in its window already.
        const auto fromWalk = [&](std::uint64_t at, std::span<std::byte> into) {
          return walkThrough->copy(at, into);
        };
        if (!readPayload(fromWalk, block.payload, packing, maximumBlockBytes(), raw)) {
          return failToRead();
        }
        block.text = subtitles::renderBlockPayload(
            codec, {reinterpret_cast<const char*>(raw.data()), raw.size()});
        if (block.text.empty())
          return;
        textBytes += block.text.size();
      }
      blocks.push_back(std::move(block));
      changed = true;
    } catch (...) {
      fail("out of memory while reading the subtitle track");
    }
  }

  // The Blocks so far in file order, which decides between equal times.
  [[nodiscard]] std::vector<const Block*> inFileOrder() const {
    std::vector<const Block*> order;
    order.reserve(blocks.size());
    for (const Block& block : blocks)
      order.push_back(&block);
    std::sort(order.begin(), order.end(),
              [](const Block* a, const Block* b) { return a->offset < b->offset; });
    return order;
  }

  std::filesystem::path path;
  OpenedFile opened;
  SeekableByteReader* file{nullptr};
  std::uint64_t trackNumber{0};
  TextCodec codec{TextCodec::Unknown};
  std::int64_t fromNanoseconds{0};
  CancellationToken cancellation;

  Phase phase{Phase::Open};
  // Null while nothing has failed.
  const char* error{nullptr};
  bool truncated{false};
  std::uint32_t skippedWithoutDuration{0};

  std::optional<WindowedReader> window;
  ByteRange segment, info;
  std::int64_t scale{1'000'000};
  std::vector<TrackConstraint> constraints;
  ParseOptions options;
  WalkLimits limits;
  // Goes over Clusters and single Blocks; `event` and `frames` are what it came
  // to last.
  std::optional<BlockWalk> walkThrough;
  WalkEvent event;
  std::array<FrameRange, kMaximumLaceFrames> frames;
  std::uint64_t trackUid{0};
  std::int64_t defaultDurationNanoseconds{0};
  std::string codecPrivate;
  Packing packing;

  std::vector<Block> blocks;
  std::size_t textBytes{0};
  // Whether `blocks` differs from what text() or bitmaps() gave last.
  bool changed{true};
  std::optional<std::uint64_t> clusterTick;

  // Index. Positions count from the start of the Segment's data.
  std::uint64_t tags{UINT64_MAX};
  std::vector<IndexEntry> index;
  std::size_t nextEntry{0};
  std::uint64_t clusterPosition{0};
  std::optional<ByteRange> cluster;
  // The offset of every Block the index named rightly, shown or not.
  std::vector<std::uint64_t> named;

  // Walk. blocks[0, indexed) came from the index and are sorted by offset.
  std::size_t indexed{0};
  enum class Pass : std::uint8_t { Find, After, Before };
  Pass pass{Pass::Find};
  std::uint64_t walkFrom{0};
  bool damaged{false};
  std::optional<SegmentChildCursor> cursor;
};

SubtitleTrackReader::SubtitleTrackReader(std::filesystem::path path,
                                         std::uint64_t trackNumber,
                                         subtitles::TextCodec codec,
                                         std::int64_t fromNanoseconds,
                                         CancellationToken cancellation)
    : state_(std::make_unique<State>()) {
  state_->path = std::move(path);
  state_->trackNumber = trackNumber;
  state_->codec = codec;
  state_->fromNanoseconds = fromNanoseconds;
  state_->cancellation = cancellation;
}

SubtitleTrackReader::SubtitleTrackReader(SeekableByteReader& file,
                                         std::uint64_t trackNumber,
                                         subtitles::TextCodec codec,
                                         std::int64_t fromNanoseconds,
                                         CancellationToken cancellation)
    : SubtitleTrackReader(std::filesystem::path{}, trackNumber, codec,
                          fromNanoseconds, cancellation) {
  state_->file = &file;
}

SubtitleTrackReader::~SubtitleTrackReader() = default;

bool SubtitleTrackReader::readMore(std::chrono::nanoseconds budget) noexcept {
  using Phase = State::Phase;
  State& state = *state_;
  const auto begun = std::chrono::steady_clock::now();
  const auto inTime = [&] {
    return std::chrono::steady_clock::now() - begun < budget &&
           !state.cancellation.cancelled();
  };
  bool pause = false;
  try {
    if (state.phase == Phase::Open)
      state.open();
    if (state.phase == Phase::Index) {
      do {
        if (state.nextEntry == state.index.size())
          state.finishIndex();
        else
          state.readIndexed(state.index[state.nextEntry++]);
      } while (state.phase == Phase::Index && inTime());
      // What the index gave can be shown before the long part begins.
      pause = !state.blocks.empty();
    }
    if (state.phase == Phase::Walk && !pause) {
      do {
        state.walk();
      } while (state.phase == Phase::Walk && inTime());
    }
  } catch (...) {
    state.fail("out of memory while reading the subtitle track");
  }
  if (state.cancellation.cancelled())
    state.phase = Phase::Done;
  else if (state.opened.file && state.error == nullptr && !state.opened.file->unchanged())
    state.fail("the media file changed while its subtitles were read");
  return state.phase != Phase::Done;
}

bool SubtitleTrackReader::onlyChecking() const noexcept {
  return state_->phase == State::Phase::Walk && !state_->blocks.empty();
}

SubtitleTrackLoad SubtitleTrackReader::text() noexcept {
  State& state = *state_;
  SubtitleTrackLoad load;
  load.cancelled = state.cancellation.cancelled();
  load.ok = !load.cancelled && state.error == nullptr;
  if (state.error != nullptr)
    load.error = state.error;
  load.truncated = state.truncated;
  load.skippedWithoutDuration = state.skippedWithoutDuration;
  load.unchanged = !std::exchange(state.changed, false);
  if (!load.ok || load.unchanged)
    return load;
  try {
    load.cues.reserve(state.blocks.size());
    for (const State::Block* block : state.inFileOrder())
      load.cues.push_back({block->startNanoseconds,
                           block->startNanoseconds + block->durationNanoseconds,
                           block->text});
    // Overlapping text cues are not clamped: two speakers can legally share a
    // moment, and the lookup resolves to the later one.
    subtitles::finalizeCues(&load.cues, false);
  } catch (...) {
    load = {};
    load.error = "out of memory while reading the subtitle track";
  }
  return load;
}

// ---------------------------------------------------------------------------

struct BitmapTrack::State {
  struct Place {
    ByteRange payload;
    std::int64_t startNanoseconds{0};
    std::int64_t durationNanoseconds{0};
  };

  // Applies Block `block` to the decoder, and first whatever it builds on: the
  // Blocks back to the one that began its epoch, or to the one applied last.
  [[nodiscard]] bool follow(std::size_t block, std::vector<std::uint8_t> payload) {
    std::vector<std::vector<std::uint8_t>> steps;
    std::size_t held = 0;
    std::size_t at = block;
    for (;;) {
      const auto composition = subtitles::pgs::compositionOf(payload);
      held += payload.size() + sizeof payload;
      steps.push_back(std::move(payload));
      if (at == 0 || held > kMaximumStepBytes ||
          (composition && composition->state != subtitles::pgs::CompositionState::Normal)) {
        decoder = {};
        break;
      }
      --at;
      if (at == applied)
        break;
      if (!read(at, payload))
        return false;
    }
    applied.reset();
    for (; !steps.empty(); steps.pop_back())
      (void)decoder.apply(steps.back());
    applied = block;
    return true;
  }

  [[nodiscard]] bool read(std::size_t block, std::vector<std::uint8_t>& payload) {
    const auto fromFile = [&](std::uint64_t at, std::span<std::byte> into) {
      return window->readAt(at, into);
    };
    return readPayload(fromFile, places[block].payload, packing,
                       kMaximumBitmapBlockBytes, payload);
  }

  // Null for a file that the caller keeps.
  OpenedFile opened;
  std::optional<WindowedReader> window;
  Packing packing;
  // Set for VobSub, where every Block stands alone.
  std::optional<subtitles::vobsub::IdxMetadata> idx;
  // By time.
  std::vector<Place> places;

  std::mutex mutex;
  subtitles::pgs::Decoder decoder;
  // The Block whose state the decoder is in.
  std::optional<std::size_t> applied;
};

BitmapTrack::BitmapTrack(std::unique_ptr<State> state) : state_(std::move(state)) {}
BitmapTrack::~BitmapTrack() = default;

std::size_t BitmapTrack::size() const noexcept { return state_->places.size(); }

std::int64_t BitmapTrack::startOf(std::size_t block) const noexcept {
  return state_->places[block].startNanoseconds;
}

std::optional<std::size_t> BitmapTrack::at(std::int64_t nanoseconds) const noexcept {
  const auto& places = state_->places;
  const auto after = std::upper_bound(
      places.begin(), places.end(), nanoseconds,
      [](std::int64_t time, const State::Place& place) {
        return time < place.startNanoseconds;
      });
  if (after == places.begin())
    return std::nullopt;
  return static_cast<std::size_t>(after - places.begin()) - 1;
}

std::optional<subtitles::BitmapPicture> BitmapTrack::picture(std::size_t block) noexcept {
  State& state = *state_;
  const State::Place& place = state.places[block];
  subtitles::BitmapPicture picture;
  try {
    const std::lock_guard lock(state.mutex);
    std::vector<std::uint8_t> payload;
    if ((state.opened.file && !state.opened.file->unchanged()) || !state.read(block, payload))
      return std::nullopt;
    if (state.idx) {
      picture = subtitles::vobsub::decodePicture(payload, *state.idx, place.startNanoseconds,
                                                 place.durationNanoseconds);
    } else {
      // Most Blocks either begin an epoch or take the caption away.
      const auto composition = subtitles::pgs::compositionOf(payload);
      if (!composition || !composition->objects.empty()) {
        if (state.applied != block && !state.follow(block, std::move(payload)))
          return std::nullopt;
        picture = state.decoder.picture();
      }
      picture.startNanoseconds = place.startNanoseconds;
    }
  } catch (...) {
    // Too little memory for it: a caption is lost, not the track.
    picture = {};
    picture.startNanoseconds = place.startNanoseconds;
  }
  // A final caption that nothing takes away still has an honest lifetime.
  const std::int64_t end =
      block + 1 < state.places.size()
          ? state.places[block + 1].startNanoseconds
          : place.startNanoseconds + place.durationNanoseconds +
                subtitles::kMaximumBitmapCueDurationNanoseconds;
  picture.endNanoseconds = std::min(picture.endNanoseconds, end);
  return picture;
}

BitmapSubtitleTrackLoad SubtitleTrackReader::bitmaps(
    subtitles::BitmapCodec codec) noexcept {
  State& state = *state_;
  BitmapSubtitleTrackLoad load;
  load.cancelled = state.cancellation.cancelled();
  load.ok = !load.cancelled && state.error == nullptr;
  if (state.error != nullptr)
    load.error = state.error;
  load.truncated = state.truncated;
  load.unchanged = !std::exchange(state.changed, false);
  if (!load.ok || load.unchanged)
    return load;
  try {
    auto track = std::make_unique<BitmapTrack::State>();
    track->opened = state.opened;
    track->window.emplace(*state.file);
    track->packing = state.packing;
    if (codec == subtitles::BitmapCodec::VobSub)
      (void)subtitles::vobsub::parseIdxMetadata(state.codecPrivate, &track->idx.emplace(), nullptr);
    track->places.reserve(state.blocks.size());
    for (const State::Block* block : state.inFileOrder())
      track->places.push_back(
          {block->payload, block->startNanoseconds, block->durationNanoseconds});
    std::stable_sort(track->places.begin(), track->places.end(),
                     [](const auto& a, const auto& b) {
                       return a.startNanoseconds < b.startNanoseconds;
                     });
    load.track.reset(new BitmapTrack(std::move(track)));
  } catch (...) {
    load = {};
    load.error = "out of memory while reading the subtitle track";
  }
  return load;
}

namespace {

template <class File>
[[nodiscard]] SubtitleTrackLoad loadText(File& file, std::uint64_t trackNumber,
                                         subtitles::TextCodec codec,
                                         CancellationToken cancellation) {
  if (trackNumber == 0 || !subtitles::isTextCodec(codec)) {
    SubtitleTrackLoad load;
    load.error = "no readable subtitle track was requested";
    return load;
  }
  SubtitleTrackReader reader(file, trackNumber, codec, 0, cancellation);
  while (reader.readMore(std::chrono::nanoseconds::max())) {
  }
  return reader.text();
}

}  // namespace

SubtitleTrackLoad loadMatroskaSubtitleTrack(const std::filesystem::path& path,
                                            std::uint64_t trackNumber,
                                            subtitles::TextCodec codec,
                                            CancellationToken cancellation) noexcept {
  return loadText(path, trackNumber, codec, cancellation);
}

SubtitleTrackLoad loadMatroskaSubtitleTrack(SeekableByteReader& file,
                                            std::uint64_t trackNumber,
                                            subtitles::TextCodec codec,
                                            CancellationToken cancellation) noexcept {
  return loadText(file, trackNumber, codec, cancellation);
}

namespace {

class ChapterVisitor final : public Visitor {
 public:
  VisitorAction onChapterFeatures(const ChapterFeatures& value) noexcept override {
    try {
      features = value;
    } catch (...) {
      allocationFailure = true;
    }
    seen = true;
    return VisitorAction::Stop;
  }

  ChapterFeatures features;
  bool seen{false};
  bool allocationFailure{false};
};

// A ChapString is a short UTF-8 string; read a little past the title cap so
// the sanitizer can cut on a character boundary, never more.
constexpr std::uint64_t kMaximumChapStringReadBytes{
    chapters::kMaximumTitleBytes + 8};

}  // namespace

chapters::ChapterLoad loadMatroskaChapters(
    const std::filesystem::path& path, CancellationToken cancellation) noexcept {
  const auto opened = openSubtitleFile(path, cancellation);
  if (!opened.file)
    return {};
  chapters::ChapterLoad load = loadMatroskaChapters(*opened.reader, cancellation);
  if (load.ok && !opened.file->unchanged())
    return {};
  return load;
}

chapters::ChapterLoad loadMatroskaChapters(SeekableByteReader& fileReader,
                                           CancellationToken cancellation) noexcept {
  chapters::ChapterLoad load;
  std::optional<WindowedReader> window;
  try {
    window.emplace(fileReader);
  } catch (...) {
    return load;
  }
  SeekableByteReader& reader = *window;
  ParseOptions options;
  options.visitCues = false;
  options.collectChapterAtoms = true;
  ChapterVisitor visitor;
  const ParseOutcome outcome =
      parseDocument(reader, visitor, options, cancellation);
  if (cancellation.cancelled() || visitor.allocationFailure)
    return load;
  if (!visitor.seen) {
    // No Chapters element: a whole, valid walk means "no chapters"; anything
    // else means "could not tell".
    load.ok = outcome.ok();
    return load;
  }
  if (visitor.features.orderedEditionPresent) {
    load.ok = true;
    load.deferToEngine = true;
    return load;
  }
  try {
    load.chapters.reserve(visitor.features.atoms.size());
    for (const ChapterAtomRecord& atom : visitor.features.atoms) {
      chapters::Chapter chapter;
      // ChapterTimeStart is unsigned nanoseconds; past INT64_MAX is not a
      // time on any real timeline.
      if (atom.startNanoseconds >
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        continue;
      chapter.startNanoseconds = static_cast<std::int64_t>(atom.startNanoseconds);
      if (atom.title && atom.title->size > 0) {
        std::string bytes(static_cast<std::size_t>(
                              std::min(atom.title->size, kMaximumChapStringReadBytes)),
                          '\0');
        if (reader.readAt(atom.title->offset,
                          std::as_writable_bytes(std::span<char>(bytes))))
          chapter.title = chapters::sanitizeTitle(bytes);
      }
      load.chapters.push_back(std::move(chapter));
    }
    chapters::finalizeChapters(&load.chapters);
  } catch (...) {
    return {};
  }
  load.truncated = visitor.features.atomsTruncated;
  load.ok = true;
  return load;
}

}  // namespace wam::media::matroska
