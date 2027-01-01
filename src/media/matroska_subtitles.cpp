#include "media/matroska_subtitles.hpp"

#include "media/subtitle_pgs.hpp"
#include "media/subtitle_vobsub.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>

namespace wam::media::matroska {
namespace {

using subtitles::Cue;
using subtitles::TextCodec;

constexpr std::uint64_t kSubtitleTrackType{0x11};
// One text Block. Generous next to a subtitle line, tiny next to a video
// frame, and it bounds what a malformed file can make us allocate per cue.
constexpr std::size_t kMaximumSubtitleBlockBytes{64U * 1024U};
// One bitmap Block. A full-width presentation graphic is tens of kilobytes of
// run-length data and a VobSub sub-picture packet is bounded at 64 KiB by its
// own u16 size field, so 1 MiB is generous for both while still bounding what a
// malformed file can make us allocate per Block.
constexpr std::size_t kMaximumBitmapBlockBytes{1024U * 1024U};
// Blocks read from one bitmap track. A fading caption is a Block per step, as
// it is a cue per step.
constexpr std::size_t kMaximumBitmapBlocks{subtitles::kMaximumBitmapCues};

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
[[nodiscard]] std::shared_ptr<StableFileReader> openSubtitleFile(
    const std::filesystem::path& path) noexcept {
  auto reader = StableFileReader::open(path);
  return reader && reader->size() > 0 ? reader : nullptr;
}

[[nodiscard]] std::string inlineString(const InlineAscii& value) {
  const auto view = value.view();
  return std::string(view.data(), view.size());
}

// Every TrackEntry the file declares, in file order: the cue pass must hand
// the parser a constraint row for each one (numbers and lacing must match what
// it rediscovers) while selecting exactly one.
struct TrackShape {
  std::uint64_t number{0};
  bool lacingAllowed{true};
};

class HeaderVisitor final : public Visitor {
 public:
  explicit HeaderVisitor(SeekableByteReader& reader) : reader_(reader) {}

  VisitorAction onInfo(const Info& value) noexcept override {
    timestampScaleNanoseconds = value.timestampScaleNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onTrackEntry(const TrackEntry& entry) noexcept override {
    try {
      shapes.push_back(TrackShape{entry.number, entry.lacingAllowed});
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
          subtitles::isBitmapCodec(info.bitmapCodec)) {
        if (entry.number == codecPrivateTrackNumber && entry.codecPrivate)
          codecPrivateRange = *entry.codecPrivate;
        tracks.push_back(std::move(info));
      }
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Stop;
    }
    return VisitorAction::Continue;
  }

  // The whole point of the header pass: stop before any Cluster is entered.
  VisitorAction onCluster(const Cluster&) noexcept override {
    return stopAtFirstCluster ? VisitorAction::Stop : VisitorAction::Continue;
  }

  std::vector<SubtitleTrackInfo> tracks;
  std::vector<TrackShape> shapes;
  std::uint64_t timestampScaleNanoseconds{1'000'000};
  bool allocationFailure{false};
  bool stopAtFirstCluster{true};
  // Set by the bitmap loader before parsing: the one track whose CodecPrivate
  // it needs (VobSub's .idx palette). Zero means "collect none", which is what
  // the text paths want.
  std::uint64_t codecPrivateTrackNumber{0};
  std::optional<ByteRange> codecPrivateRange;

  // Reads a CodecPrivate range as text. Public because the bitmap loader needs
  // it after the header pass has finished.
  [[nodiscard]] std::string readCodecPrivate() {
    return codecPrivateRange ? readText(*codecPrivateRange) : std::string{};
  }

 private:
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

  SeekableByteReader& reader_;
};

class CueVisitor final : public Visitor {
 public:
  CueVisitor(SeekableByteReader& reader, std::uint64_t trackNumber,
             TextCodec codec)
      : reader_(reader), trackNumber_(trackNumber), codec_(codec) {}

  VisitorAction onInfo(const Info& value) noexcept override {
    timestampScaleNanoseconds_ = value.timestampScaleNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onTrackEntry(const TrackEntry& entry) noexcept override {
    if (entry.number == trackNumber_)
      defaultDurationNanoseconds_ = entry.defaultDurationNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onCluster(const Cluster& value) noexcept override {
    clusterTimestampTick_ = value.timestamp;
    return VisitorAction::Continue;
  }

  VisitorAction onBlock(const BlockHeader& header,
                        std::span<const FrameRange> frames,
                        const BlockGroupFields& group,
                        std::span<const std::int64_t>) noexcept override {
    if (header.trackNumber != trackNumber_ || frames.empty())
      return VisitorAction::Continue;
    if (!clusterTimestampTick_)
      return VisitorAction::Continue;

    // Ticks are signed on the relative side; a Block may legally precede its
    // Cluster's own timestamp.
    const std::int64_t scale =
        static_cast<std::int64_t>(timestampScaleNanoseconds_);
    const auto startTime = blockNanoseconds(
        static_cast<__int128>(*clusterTimestampTick_) + header.relativeTimestamp,
        scale);
    if (!startTime)
      return VisitorAction::Continue;
    const std::int64_t start = *startTime;

    // Refuse to show rather than fail: a text Block with no stateable duration
    // has no honest on-screen lifetime, and guessing one puts a stale line
    // over the picture. BlockDuration first (which is why text tracks are
    // muxed as BlockGroups), then the track's DefaultDuration.
    std::int64_t duration = 0;
    if (group.duration) {
      duration = blockNanoseconds(*group.duration, scale).value_or(0);
    } else if (defaultDurationNanoseconds_ && *defaultDurationNanoseconds_ > 0) {
      duration = blockNanoseconds(*defaultDurationNanoseconds_, 1).value_or(0);
    }
    if (duration <= 0) {
      ++skippedWithoutDuration;
      return VisitorAction::Continue;
    }

    // A laced text Block is not a thing any muxer writes; take the first frame
    // and no more, which also bounds this callback's work.
    const ByteRange payload = frames.front().bytes;
    if (payload.size == 0 || payload.size > kMaximumSubtitleBlockBytes)
      return VisitorAction::Continue;

    try {
      if (cues.size() >= subtitles::kMaximumCues ||
          totalTextBytes_ >= subtitles::kMaximumTotalTextBytes) {
        truncated = true;
        return VisitorAction::Stop;
      }
      std::string raw(static_cast<std::size_t>(payload.size), '\0');
      if (!reader_.readAt(payload.offset,
                          std::as_writable_bytes(std::span<char>(raw)))) {
        readFailed = true;
        return VisitorAction::Stop;
      }
      std::string text = subtitles::renderBlockPayload(codec_, raw);
      if (text.empty())
        return VisitorAction::Continue;
      totalTextBytes_ += text.size();
      cues.push_back(Cue{start, start + duration, std::move(text)});
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Stop;
    }
    return VisitorAction::Continue;
  }

  std::vector<Cue> cues;
  std::uint32_t skippedWithoutDuration{0};
  bool truncated{false};
  bool readFailed{false};
  bool allocationFailure{false};

 private:
  SeekableByteReader& reader_;
  std::uint64_t trackNumber_{0};
  TextCodec codec_{TextCodec::Unknown};
  std::uint64_t timestampScaleNanoseconds_{1'000'000};
  std::optional<std::uint64_t> clusterTimestampTick_;
  std::optional<std::uint64_t> defaultDurationNanoseconds_;
  std::size_t totalTextBytes_{0};
};

// The bitmap counterpart of CueVisitor. Structurally identical -- same timing
// arithmetic, same one-frame-per-Block rule -- but the payload goes to a format
// decoder instead of a text renderer, and the two formats differ in how a cue
// ends, which is why the duration is passed down rather than resolved here.
class BitmapCueVisitor final : public Visitor {
 public:
  BitmapCueVisitor(SeekableByteReader& reader, std::uint64_t trackNumber,
                   subtitles::BitmapCodec codec, std::string_view codecPrivate)
      : reader_(reader),
        trackNumber_(trackNumber),
        codec_(codec),
        vobsub_(codecPrivate) {}

  VisitorAction onInfo(const Info& value) noexcept override {
    timestampScaleNanoseconds_ = value.timestampScaleNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onTrackEntry(const TrackEntry& entry) noexcept override {
    if (entry.number == trackNumber_)
      defaultDurationNanoseconds_ = entry.defaultDurationNanoseconds;
    return VisitorAction::Continue;
  }

  VisitorAction onCluster(const Cluster& value) noexcept override {
    clusterTimestampTick_ = value.timestamp;
    return VisitorAction::Continue;
  }

  VisitorAction onBlock(const BlockHeader& header,
                        std::span<const FrameRange> frames,
                        const BlockGroupFields& group,
                        std::span<const std::int64_t>) noexcept override {
    if (header.trackNumber != trackNumber_ || frames.empty())
      return VisitorAction::Continue;
    if (!clusterTimestampTick_)
      return VisitorAction::Continue;

    const std::int64_t scale =
        static_cast<std::int64_t>(timestampScaleNanoseconds_);
    const auto startTime = blockNanoseconds(
        static_cast<__int128>(*clusterTimestampTick_) + header.relativeTimestamp,
        scale);
    if (!startTime)
      return VisitorAction::Continue;
    const std::int64_t start = *startTime;

    // Unlike a text Block, a bitmap Block with no duration is NOT dropped: both
    // formats carry their own end -- PGS as a later display set that clears the
    // screen, VobSub as a stop command -- so a missing BlockDuration is normal
    // and the decoder resolves it. VobSub receives the duration as a hint; PGS
    // ignores it.
    std::int64_t duration = 0;
    if (group.duration) {
      duration = blockNanoseconds(*group.duration, scale).value_or(0);
    } else if (defaultDurationNanoseconds_ && *defaultDurationNanoseconds_ > 0) {
      duration = blockNanoseconds(*defaultDurationNanoseconds_, 1).value_or(0);
    }

    const ByteRange payload = frames.front().bytes;
    if (payload.size == 0 || payload.size > kMaximumBitmapBlockBytes)
      return VisitorAction::Continue;

    try {
      if (++blocks_ > kMaximumBitmapBlocks) {
        truncated = true;
        return VisitorAction::Stop;
      }
      std::vector<std::uint8_t> raw(static_cast<std::size_t>(payload.size));
      if (!reader_.readAt(payload.offset, std::as_writable_bytes(
                                              std::span<std::uint8_t>(raw)))) {
        readFailed = true;
        return VisitorAction::Stop;
      }
      lastEnd_ = duration > 0 ? start + duration : start;
      if (codec_ == subtitles::BitmapCodec::HdmvPgs) {
        // A malformed display set is skipped, not fatal: losing one caption
        // beats losing the track.
        (void)pgs_.appendBlock(raw, start);
      } else {
        (void)vobsub_.appendBlock(raw, start, duration);
      }
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Stop;
    }
    return VisitorAction::Continue;
  }

  [[nodiscard]] subtitles::BitmapSubtitleContent finish() {
    // Close anything still open a beat after the last Block that was read, so a
    // final caption with no clear still has an honest lifetime.
    const std::int64_t end =
        lastEnd_ > 0 ? lastEnd_ + subtitles::kMaximumBitmapCueDurationNanoseconds
                     : 0;
    subtitles::BitmapSubtitleContent content =
        codec_ == subtitles::BitmapCodec::HdmvPgs ? pgs_.finish(end)
                                                  : vobsub_.finish(end);
    if (truncated)
      content.truncated = true;
    return content;
  }

  bool truncated{false};
  bool readFailed{false};
  bool allocationFailure{false};

 private:
  SeekableByteReader& reader_;
  std::uint64_t trackNumber_{0};
  subtitles::BitmapCodec codec_{subtitles::BitmapCodec::Unknown};
  subtitles::pgs::TrackDecoder pgs_;
  subtitles::vobsub::TrackDecoder vobsub_;
  std::uint64_t timestampScaleNanoseconds_{1'000'000};
  std::optional<std::uint64_t> clusterTimestampTick_;
  std::optional<std::uint64_t> defaultDurationNanoseconds_;
  std::int64_t lastEnd_{0};
  std::size_t blocks_{0};
};

}  // namespace

SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    const std::filesystem::path& path, CancellationToken cancellation) noexcept {
  auto reader = openSubtitleFile(path);
  if (!reader)
    return {};
  return inspectMatroskaSubtitleTracks(*reader, cancellation);
}

SubtitleTrackInventory inspectMatroskaSubtitleTracks(
    SeekableByteReader& fileReader, CancellationToken cancellation) noexcept {
  SubtitleTrackInventory inventory;
  SeekableByteReader* reader = &fileReader;

  ParseOptions options;
  // Header-only shape, identical in spirit to the demuxer's pre-admission
  // probe: no Cluster is descended into, so cost is O(header), not O(file).
  options.visitClusterBlocks = false;
  options.scanClusterMetadata = false;
  options.visitCues = false;
  options.maximumElements = ParseOptions::kMinimumElementBudget;

  HeaderVisitor visitor(*reader);
  const ParseOutcome outcome =
      parseDocument(*reader, visitor, options, cancellation);
  if (!outcome.ok() || visitor.allocationFailure)
    return inventory;

  inventory.tracks = std::move(visitor.tracks);
  inventory.valid = true;
  return inventory;
}

SubtitleTrackLoad loadMatroskaSubtitleTrack(const std::filesystem::path& path,
                                            std::uint64_t trackNumber,
                                            subtitles::TextCodec codec,
                                            CancellationToken cancellation) noexcept {
  SubtitleTrackLoad load;
  if (trackNumber == 0 || !subtitles::isTextCodec(codec)) {
    load.error = "no readable subtitle track was requested";
    return load;
  }
  auto file = openSubtitleFile(path);
  if (!file) {
    load.error = "the media file could not be opened for subtitles";
    return load;
  }
  load = loadMatroskaSubtitleTrack(*file, trackNumber, codec, cancellation);
  if (load.ok && !file->unchanged()) {
    load = {};
    load.error = "the media file changed while its subtitles were read";
  }
  return load;
}

SubtitleTrackLoad loadMatroskaSubtitleTrack(SeekableByteReader& fileReader,
                                            std::uint64_t trackNumber,
                                            subtitles::TextCodec codec,
                                            CancellationToken cancellation) noexcept {
  SubtitleTrackLoad load;
  if (trackNumber == 0 || !subtitles::isTextCodec(codec)) {
    load.error = "no readable subtitle track was requested";
    return load;
  }
  SeekableByteReader* reader = &fileReader;

  // Phase 1, cheap: learn every TrackEntry's number and lacing rule so phase 2
  // can hand the parser a constraint table that selects exactly one track.
  // Without it the parser builds its own table with EVERY track selected, and
  // would parse the lacing of every audio and video Block in the file.
  ParseOptions headerOptions;
  headerOptions.visitClusterBlocks = false;
  headerOptions.scanClusterMetadata = false;
  headerOptions.visitCues = false;
  headerOptions.maximumElements = ParseOptions::kMinimumElementBudget;
  HeaderVisitor headerVisitor(*reader);
  const ParseOutcome headerOutcome =
      parseDocument(*reader, headerVisitor, headerOptions, cancellation);
  if (cancellation.cancelled()) {
    load.cancelled = true;
    return load;
  }
  if (!headerOutcome.ok() || headerVisitor.shapes.empty()) {
    load.error = "the media file's track header could not be read";
    return load;
  }

  std::vector<TrackConstraint> constraints;
  std::optional<WindowedReader> blocks;
  try {
    blocks.emplace(fileReader, kHeaderWalkPageBytes, true);
    constraints.reserve(headerVisitor.shapes.size());
    for (const TrackShape& shape : headerVisitor.shapes) {
      TrackConstraint constraint;
      constraint.number = shape.number;
      constraint.lacingAllowed = shape.lacingAllowed;
      constraint.selected = shape.number == trackNumber;
      constraint.maximumBlockBytes =
          constraint.selected ? kMaximumSubtitleBlockBytes : 0;
      constraints.push_back(constraint);
    }
  } catch (...) {
    load.error = "out of memory while preparing the subtitle read";
    return load;
  }

  ParseOptions options;
  options.visitClusterBlocks = true;
  options.scanClusterMetadata = true;
  options.visitCues = false;
  options.trackConstraints = constraints;
  options.maximumBlockBytes = kMaximumSubtitleBlockBytes;

  CueVisitor visitor(*blocks, trackNumber, codec);
  const ParseOutcome outcome =
      parseDocument(*blocks, visitor, options, cancellation);
  if (cancellation.cancelled()) {
    load.cancelled = true;
    return load;
  }
  load.skippedWithoutDuration = visitor.skippedWithoutDuration;
  // A walk that a limit ended has not seen the later Blocks.
  load.truncated = visitor.truncated ||
                   outcome.status == ParseStatus::LimitExceeded;
  if (visitor.readFailed || visitor.allocationFailure) {
    load.error = "the subtitle track could not be read";
    return load;
  }
  // A Stop from the truncation guard is an ok() status; only a genuine parse
  // failure with nothing collected is worth refusing.
  if (!outcome.ok() && visitor.cues.empty()) {
    load.error = "the subtitle track could not be parsed";
    return load;
  }
  load.cues = std::move(visitor.cues);
  // Overlapping text cues are not clamped: two speakers can legally share a
  // moment, and the lookup resolves to the later one.
  subtitles::finalizeCues(&load.cues, false);
  load.ok = true;
  return load;
}

BitmapSubtitleTrackLoad loadMatroskaBitmapSubtitleTrack(
    const std::filesystem::path& path, std::uint64_t trackNumber,
    subtitles::BitmapCodec codec, CancellationToken cancellation) noexcept {
  BitmapSubtitleTrackLoad load;
  if (trackNumber == 0 || !subtitles::isBitmapCodec(codec)) {
    load.error = "no readable subtitle track was requested";
    return load;
  }
  auto file = openSubtitleFile(path);
  if (!file) {
    load.error = "the media file could not be opened for subtitles";
    return load;
  }
  load = loadMatroskaBitmapSubtitleTrack(*file, trackNumber, codec, cancellation);
  if (load.ok && !file->unchanged()) {
    load = {};
    load.error = "the media file changed while its subtitles were read";
  }
  return load;
}

BitmapSubtitleTrackLoad loadMatroskaBitmapSubtitleTrack(
    SeekableByteReader& fileReader, std::uint64_t trackNumber,
    subtitles::BitmapCodec codec, CancellationToken cancellation) noexcept {
  BitmapSubtitleTrackLoad load;
  if (trackNumber == 0 || !subtitles::isBitmapCodec(codec)) {
    load.error = "no readable subtitle track was requested";
    return load;
  }
  SeekableByteReader* reader = &fileReader;

  // Phase 1, cheap: the same constraint-table pass the text loader makes, plus
  // this track's CodecPrivate (VobSub's .idx palette lives there).
  ParseOptions headerOptions;
  headerOptions.visitClusterBlocks = false;
  headerOptions.scanClusterMetadata = false;
  headerOptions.visitCues = false;
  headerOptions.maximumElements = ParseOptions::kMinimumElementBudget;
  HeaderVisitor headerVisitor(*reader);
  headerVisitor.codecPrivateTrackNumber = trackNumber;
  const ParseOutcome headerOutcome =
      parseDocument(*reader, headerVisitor, headerOptions, cancellation);
  if (cancellation.cancelled()) {
    load.cancelled = true;
    return load;
  }
  if (!headerOutcome.ok() || headerVisitor.shapes.empty()) {
    load.error = "the media file's track header could not be read";
    return load;
  }

  std::string codecPrivate;
  std::vector<TrackConstraint> constraints;
  std::optional<WindowedReader> blocks;
  try {
    blocks.emplace(fileReader, kHeaderWalkPageBytes, true);
    codecPrivate = headerVisitor.readCodecPrivate();
    constraints.reserve(headerVisitor.shapes.size());
    for (const TrackShape& shape : headerVisitor.shapes) {
      TrackConstraint constraint;
      constraint.number = shape.number;
      constraint.lacingAllowed = shape.lacingAllowed;
      constraint.selected = shape.number == trackNumber;
      constraint.maximumBlockBytes =
          constraint.selected ? kMaximumBitmapBlockBytes : 0;
      constraints.push_back(constraint);
    }
  } catch (...) {
    load.error = "out of memory while preparing the subtitle read";
    return load;
  }

  ParseOptions options;
  options.visitClusterBlocks = true;
  options.scanClusterMetadata = true;
  options.visitCues = false;
  options.trackConstraints = constraints;
  options.maximumBlockBytes = kMaximumBitmapBlockBytes;

  BitmapCueVisitor visitor(*blocks, trackNumber, codec, codecPrivate);
  const ParseOutcome outcome =
      parseDocument(*blocks, visitor, options, cancellation);
  if (cancellation.cancelled()) {
    load.cancelled = true;
    return load;
  }
  if (visitor.readFailed || visitor.allocationFailure) {
    load.error = "the subtitle track could not be read";
    return load;
  }
  try {
    visitor.truncated |= outcome.status == ParseStatus::LimitExceeded;
    load.content = visitor.finish();
  } catch (...) {
    load.error = "out of memory while decoding the subtitle track";
    return load;
  }
  if (!outcome.ok() && load.content.cues.empty()) {
    load.error = "the subtitle track could not be parsed";
    return load;
  }
  load.ok = true;
  return load;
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
  auto file = openSubtitleFile(path);
  if (!file)
    return {};
  chapters::ChapterLoad load = loadMatroskaChapters(*file, cancellation);
  if (load.ok && !file->unchanged())
    return {};
  return load;
}

chapters::ChapterLoad loadMatroskaChapters(SeekableByteReader& fileReader,
                                           CancellationToken cancellation) noexcept {
  chapters::ChapterLoad load;
  std::optional<WindowedReader> window;
  try {
    window.emplace(fileReader, kHeaderWalkPageBytes, true);
  } catch (...) {
    return load;
  }
  SeekableByteReader& reader = *window;
  ParseOptions options;
  options.visitClusterBlocks = false;
  options.scanClusterMetadata = false;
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
