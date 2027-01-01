#include "media/software_color_qualification.hpp"
#include "media/audio_track_admission.hpp"
#include "media/matroska_demuxer.hpp"
#include "media/software_audio_packet.hpp"

#include "media/audio_codec_timing.hpp"
#include "media/matroska_aac.hpp"
#include "media/matroska_apple_audio.hpp"
#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/codec/opus.hpp"
#include "media/matroska_flac.hpp"
#include "media/matroska_vorbis.hpp"
#include "media/media_iso_color.hpp"
#include "media/media_codec_facts.hpp"
#include "media/video_codec_configuration.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace wam::media::matroska {
namespace {

using codec::AacLcAdmission;
using codec::aacSbrSignaled;
using codec::Ac3Admission;
using codec::Ac3Configuration;
using codec::ac3SyncframeMatches;
using codec::buildAacLcEsDescriptorCookie;
using codec::kAc3DecoderDelayFrames;
using codec::kAc3DecoderTailShortfallFrames;
using codec::kAc3MinimumSyncframeBytes;
using codec::kHeAacDecoderDelayRefusal;
using codec::kMaximumOpusPacketFrames;
using codec::kMpegLayer3DecoderDelayFrames;
using codec::kOpusOutputSampleRate;
using codec::MpegAudioAdmission;
using codec::MpegAudioConfiguration;
using codec::mpegAudioFrameMatches;
using codec::OpusAdmission;
using codec::OpusConfiguration;
using codec::opusHeadTrimFrames;
using codec::opusPacketFrameCount;
using codec::parseAacLcAudioSpecificConfig;
using codec::parseAc3Syncframe;
using codec::parseMpegAudioFrameHeader;
using codec::parseOpusIdentificationHeader;

[[nodiscard]] std::string inlineString(const InlineAscii& value) {
  const std::span<const char> bytes = value.view();
  return std::string(bytes.begin(), bytes.end());
}

[[nodiscard]] std::optional<MediaTrackId>
trackId(std::uint64_t number) noexcept {
  if (number == 0 || number > std::numeric_limits<MediaTrackId>::max()) {
    return std::nullopt;
  }
  return static_cast<MediaTrackId>(number);
}

[[nodiscard]] std::optional<MediaTime>
timeFromNanosecondsUnsigned(std::uint64_t nanoseconds) noexcept {
  return mediaTimeFromTicks(nanoseconds, UINT64_C(1'000'000'000));
}

[[nodiscard]] std::optional<MediaTime>
timeFromSignedTick(std::int64_t tick,
                   std::uint64_t scaleNanoseconds) noexcept {
  return mediaTimeFromTicks(static_cast<__int128_t>(tick) * scaleNanoseconds,
                            UINT64_C(1'000'000'000));
}

[[nodiscard]] std::optional<std::int64_t>
signedBlockTick(std::uint64_t clusterTick, std::int16_t relative) noexcept {
  const __int128 value = static_cast<__int128>(clusterTick) + relative;
  if (value < std::numeric_limits<std::int64_t>::min() ||
      value > std::numeric_limits<std::int64_t>::max()) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(value);
}

[[nodiscard]] MediaRefusalClass parseError(ParseOutcome outcome) noexcept {
  if (outcome.status == ParseStatus::Cancelled) {
    return MediaRefusalClass::Cancelled;
  }
  if (outcome.status == ParseStatus::IoError) {
    return outcome.error == ParseError::FileChanged
               ? MediaRefusalClass::FileChanged
               : MediaRefusalClass::Io;
  }
  if (outcome.status == ParseStatus::Unsupported) {
    return MediaRefusalClass::UnsupportedContainer;
  }
  if (outcome.status == ParseStatus::LimitExceeded) {
    return outcome.error == ParseError::CueLimit
               ? MediaRefusalClass::IndexLimit
               : MediaRefusalClass::SampleLimit;
  }
  return MediaRefusalClass::InvalidContainer;
}

struct CollectedDocument final : Visitor {
  explicit CollectedDocument(std::size_t maximumTracks,
                             std::size_t maximumCues) {
    tracks.reserve(maximumTracks);
    clusters.reserve(kMaximumMatroskaClusters);
    cuePositions.reserve(maximumCues);
  }

  VisitorAction onEbmlHeader(const EbmlHeader& value) noexcept override {
    header = value;
    ++headerCount;
    return VisitorAction::Continue;
  }
  VisitorAction onSegment(const SegmentInfo& value) noexcept override {
    segment = value;
    ++segmentCount;
    return VisitorAction::Continue;
  }
  VisitorAction onInfo(const Info& value) noexcept override {
    info = value;
    ++infoCount;
    return VisitorAction::Continue;
  }
  VisitorAction onTrackEntry(const TrackEntry& value) noexcept override {
    try {
      tracks.push_back(value);
      return VisitorAction::Continue;
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Reject;
    }
  }
  VisitorAction onCluster(const Cluster& value) noexcept override {
    // Header-probe mode: prepareMatroska's cheap pre-admission pass wants only
    // the EBML header, Info and Tracks, all of which precede the first Cluster
    // in a non-streaming mux -- and a master element is never delivered
    // piecewise, so Tracks is complete by the time this fires. Stopping here
    // is what keeps that pass cheap: it never reaches the Cues, which can hold
    // the parser's 65,536-cue maximum and cost on the order of a million reads
    // on their own.
    if (stopAtFirstCluster) {
      return VisitorAction::Stop;
    }
    try {
      if (clusters.empty() ||
          clusters.back().encoded.offset != value.encoded.offset) {
        clusters.push_back(value);
      }
      return VisitorAction::Continue;
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Reject;
    }
  }
  VisitorAction
  onCueTrackPosition(const CueTrackPosition& value) noexcept override {
    try {
      cuePositions.push_back(value);
      return VisitorAction::Continue;
    } catch (...) {
      allocationFailure = true;
      return VisitorAction::Reject;
    }
  }
  VisitorAction onChapterFeatures(const ChapterFeatures& value) noexcept override {
    chapters = value;
    return VisitorAction::Continue;
  }
  VisitorAction onDocumentSummary(const DocumentSummary& value) noexcept override {
    summary = value;
    return VisitorAction::Continue;
  }

  // Returns the collector to its just-constructed state while KEEPING the
  // reserved capacity. prepareMatroska reuses one collector for its second,
  // fallback parse rather than constructing a second one, so the 65,536-cue
  // and 65,536-cluster reservations are paid once per open however many passes
  // run.
  void reset() noexcept {
    header.reset();
    segment.reset();
    info.reset();
    chapters.reset();
    summary.reset();
    tracks.clear();
    clusters.clear();
    cuePositions.clear();
    headerCount = 0;
    segmentCount = 0;
    infoCount = 0;
    allocationFailure = false;
  }

  std::optional<EbmlHeader> header;
  std::optional<SegmentInfo> segment;
  std::optional<Info> info;
  std::optional<ChapterFeatures> chapters;
  std::optional<DocumentSummary> summary;
  std::vector<TrackEntry> tracks;
  std::vector<Cluster> clusters;
  std::vector<CueTrackPosition> cuePositions;
  std::size_t headerCount{0};
  std::size_t segmentCount{0};
  std::size_t infoCount{0};
  bool allocationFailure{false};
  // Opt-in for the header-probe pass only; see onCluster above. Off for every
  // authoritative parse, which needs the whole cluster list.
  bool stopAtFirstCluster{false};
};

// Exact extents of an audio track whose packets differ in length (Vorbis with
// unequal block sizes), proved at preparation against every Block timestamp.
// Ordinal k presents [starts[k], starts[k + 1]) in track-rate frames. Blocks
// are named by their file offset rather than by tick: short packets lie under
// three ticks apart, too close for a millisecond tick to name one.
struct AudioPacketTimeline {
  struct Block {
    std::uint64_t offset;
    std::uint64_t ordinal;
  };
  std::vector<std::int64_t> starts;
  std::vector<Block> blocks;

  [[nodiscard]] std::optional<AacTickGridProjection> project(
      std::uint64_t blockOffset) const noexcept {
    const auto found = std::lower_bound(
        blocks.begin(), blocks.end(), blockOffset,
        [](const Block& block, std::uint64_t offset) {
          return block.offset < offset;
        });
    if (found == blocks.end() || found->offset != blockOffset) {
      return std::nullopt;
    }
    return AacTickGridProjection{found->ordinal, {}, 0, 0, true};
  }
  [[nodiscard]] std::optional<std::uint64_t> ordinalContaining(
      std::int64_t frame) const noexcept {
    const auto after = std::upper_bound(starts.begin(), starts.end() - 1, frame);
    if (after == starts.begin()) {
      return std::nullopt;
    }
    return static_cast<std::uint64_t>(after - starts.begin() - 1);
  }
};

struct TrackRuntime {
  TrackEntry entry;
  MediaTrackId id{0};
  MediaTrackKind kind{MediaTrackKind::Metadata};
  MediaCodec codec{MediaCodec::Unknown};
  std::uint32_t audioSampleRate{0};
  std::uint16_t audioMinorSyncOrigin{0};
  // Two grids, deliberately separate.
  //
  // Container ticks always live on the CODEC grid: Matroska defines a Block's
  // timestamp as the codec time, from which CodecDelay MUST be subtracted to
  // obtain the presentation time. Ordinal k's tick is therefore
  // k * samplesPerAccessUnit / sampleRate with origin zero for every codec.
  //
  // Presentation times live on the PRESENTATION grid, whose origin is
  // -CodecDelay. Ordinal 0 of an Opus track legitimately presents preSkip
  // frames before media time zero.
  //
  // Both begin audioOrigin later in a track whose first Block does: the codec
  // grid at exactly that Block's tick.
  std::uint32_t audioSamplesPerAccessUnit{kAacLcSamplesPerAccessUnit};
  MediaTime audioPresentationOrigin{0, 1};
  std::int64_t audioOriginTick{0};
  // Where the sound that is meant to be heard begins, if that is after zero.
  std::int64_t audioOriginFrame{0};
  // Presentation frame index of ordinal 0 is -audioGridOffsetFrames. It is the
  // codec delay, less the origin.
  std::int64_t audioGridOffsetFrames{0};
  // Always assigned by makeAudioDescriptor; the literal keeps this struct
  // declarable above kMaximumAacGridTickResidual, which is 1.
  std::int64_t audioTickResidualTolerance{1};
  std::uint64_t audioPrimingAccessUnits{0};
  // The one Block permitted to carry DiscardPadding, and the exact value it
  // must carry. Both are proven at preparation; the cursor accepts nothing
  // else, so a mid-stream padding element still fails the generation closed.
  bool audioTailBlockKnown{false};
  std::uint64_t audioTailBlockOffset{0};
  std::int64_t audioTailDiscardPaddingNanoseconds{0};
  // Nonzero only for an AAC end trim spanning the last two Blocks: the Block
  // before the tail, and the remainder it must carry.
  std::uint64_t audioPenultimateBlockOffset{0};
  std::int64_t audioPenultimateDiscardPaddingNanoseconds{0};
  // Set only for a track whose packets differ in length; it then replaces the
  // constant grid above for every tick projection and presentation time.
  std::shared_ptr<const AudioPacketTimeline> audioPacketTimeline;
};

struct AssetState {
  std::shared_ptr<SeekableByteReader> reader;
  std::shared_ptr<StableFileReader> localReader;
  std::uint64_t readerSize{0};
  std::filesystem::path path;
  MediaSourceLimits limits;
  std::shared_ptr<const MediaSourceDescriptor> descriptor;
  std::uint64_t timestampScaleNanoseconds{1'000'000};
  std::vector<TrackConstraint> constraints;
  // Both lanes are optional and exactly symmetric. `video` is absent for
  // audio-only media (MKA, and an audio-only MKV/WebM): the clock is
  // audio-authoritative, so a generation with no video lane is the simpler of
  // the two degenerate cases -- the silent-video one has to manufacture a
  // timebase, this one already owns the authority.
  std::optional<TrackRuntime> video;
  std::optional<TrackRuntime> audio;
  std::vector<MatroskaClusterIndexEntry> clusters;
  std::vector<MatroskaCueIndexEntry> cues;

  [[nodiscard]] bool unchanged() const noexcept {
    return reader != nullptr && reader->size() == readerSize &&
           (localReader == nullptr || localReader->unchanged());
  }
};

// Takes the limits rather than the AssetState because the VP9 keyframe probe
// below runs during preparation, before the AssetState's Cluster directory
// exists; every other caller still passes state.limits.
[[nodiscard]] ParseOptions parserOptions(
    const MediaSourceLimits& limits,
    std::span<const TrackConstraint> constraints) noexcept {
  ParseOptions options;
  options.maximumReadBytes = ParseOptions::kHardMaximumReadBytes;
  options.maximumTracks = limits.maximumTracks;
  options.maximumCodecPrivateBytes = limits.maximumCodecConfigurationBytes;
  options.maximumBlockBytes = std::max(limits.maximumVideoSampleBytes,
                                       limits.maximumAudioSampleBytes);
  options.maximumEncodedBlockBytes = kMaximumMatroskaEncodedBlockBytes;
  options.maximumTrackTextBytes = limits.maximumTrackTextBytes;
  options.maximumLaceFrames = std::min(
      ParseOptions::kHardMaximumLaceFrames,
      limits.maximumAudioSampleCount);
  options.trackConstraints = constraints;
  return options;
}

// A muxer does not have to land AAC Blocks exactly on the access-unit grid.
// FFmpeg writes each Block's timestamp relative to its Cluster and rounds both
// values independently, so a 48 kHz stream in a 1 ms timebase legitimately
// reports ticks 0, 21, 42, 64, 85, 106 where the exact grid is 0, 21, 43, 64,
// 85, 107. Demanding an exact requantization match would reject essentially
// every real AAC-in-Matroska file for being one tick off.
//
// One tick of container jitter is the most double rounding can introduce, so
// admit that and no more. This does not weaken timing: presentation times are
// still reconstructed from the exact ordinal grid rather than the container
// tick, and the ordinal-continuity check at the cursor remains strict, so a
// genuinely misplaced Block (off by whole access units, ~21 ticks here) is
// still rejected.
inline constexpr std::int64_t kMaximumAacGridTickResidual{1};

// Opus needs one tick more. Matroska stores a Block's timestamp on the codec
// grid and states CodecDelay separately, and FFmpeg builds that timestamp as
// round(presentationMilliseconds) + round(delayMilliseconds) -- two roundings
// of values that are exactly half a tick apart for every ffmpeg Opus mux. The
// result is a systematic +1 tick on top of the one tick of ordinary container
// jitter. Two ticks is still an order of magnitude below one access unit (20
// ticks at 20 ms packets), so a genuinely misplaced Block is still rejected.
inline constexpr std::int64_t kMaximumOpusGridTickResidual{2};

// Hostile-value ceiling on the AAC head trim, not a format fact: every
// measured encoder delay is under three access units.
inline constexpr std::uint32_t kAacLcMaximumCodecDelayFrames{
    8U * kAacLcSamplesPerAccessUnit};

// Opus states its own decoder warm-up as SeekPreRoll (80 ms from every real
// encoder). Two 20 ms packets would stage only 40 ms, so the priming is the
// larger of the shared audioPrimingFrames and whatever the track asks for.
inline constexpr std::uint64_t kMaximumAudioPrimingAccessUnits{64};

// How far back from the end of file the last audio Block is looked for. The
// tail trim is only representable when it is found, so this bound is a
// fall-back-to-mpv threshold rather than a heuristic.
inline constexpr std::size_t kOpusTailProbeClusters{8};

[[nodiscard]] bool aacProjectionOnGrid(
    const std::optional<AacTickGridProjection>& projection,
    std::int64_t tolerance = kMaximumAacGridTickResidual) noexcept {
  if (!projection) {
    return false;
  }
  if (projection->exactTickMatch) {
    return true;
  }
  const std::int64_t residual = projection->signedTickResidual;
  return residual >= -tolerance && residual <= tolerance;
}

[[nodiscard]] bool readRange(SeekableByteReader& reader, ByteRange range,
                             std::vector<std::byte>* bytes,
                             CancellationToken cancellation) {
  if (range.size > std::numeric_limits<std::size_t>::max()) {
    return false;
  }
  try {
    bytes->resize(static_cast<std::size_t>(range.size));
  } catch (...) {
    return false;
  }
  std::size_t copied = 0;
  while (copied < bytes->size()) {
    if (cancellation.cancelled()) {
      return false;
    }
    const std::size_t amount =
        std::min(kSequentialReadBytes, bytes->size() - copied);
    if (!reader.readAt(range.offset + copied,
                       std::span<std::byte>(*bytes).subspan(copied, amount))) {
      return false;
    }
    copied += amount;
  }
  return !cancellation.cancelled();
}

// How an audio CodecID's descriptor is built, and whether it has a
// header-decidable refusal. Switches over it carry no default, so a new
// builder must state both explicitly.
enum class MatroskaAudioBuilder : std::uint8_t {
  None,
  Software,
  Apple,
  Opus,
  Vorbis,
  Ac3,
  Eac3,
  Mpeg,
  Flac,
  Aac,
};

struct MatroskaCodecRow {
  std::string_view codecId;
  std::uint64_t trackType;  // 1 video, 2 audio
  MediaCodec codec;
  MediaCodecConfigurationKind kind;
  // Audio only; video was never DocType-gated. WebM's audio codec set is
  // Vorbis and Opus. Every other CodecID this source admits is legal in
  // Matroska and NOT legal in WebM, so a file whose DocType says "webm" while
  // carrying one of them is malformed. Admitting it would mean this source
  // plays a file that no other WebM decoder would, which is a worse outcome
  // than the mpv fallback -- mpv is not bound by the DocType either, so the
  // file still plays, just not down this path.
  //
  // AAC is the one deliberate exception: it is not WebM-legal either, but an
  // AAC track in a WebM DocType plays correctly down this path, so refusing
  // it would only turn working files into fallbacks.
  bool webm;
  MatroskaAudioBuilder builder;
};

// Every CodecID this source selects. A missing CodecID is never selected, so
// there is no catch-all row to mis-dispatch.
inline constexpr MatroskaCodecRow kMatroskaCodecs[] = {
    {"V_MPEG4/ISO/AVC", 1, MediaCodec::H264, MediaCodecConfigurationKind::AvcC,
     false, MatroskaAudioBuilder::None},
    {"V_MPEGH/ISO/HEVC", 1, MediaCodec::Hevc,
     MediaCodecConfigurationKind::HvcC, false, MatroskaAudioBuilder::None},
    {"V_AV1", 1, MediaCodec::Av1, MediaCodecConfigurationKind::Av1C, false,
     MatroskaAudioBuilder::None},
    {"V_VP9", 1, MediaCodec::Vp9, MediaCodecConfigurationKind::VpcC, false,
     MatroskaAudioBuilder::None},
    // MPEG-4 Part 2. Both CodecIDs are named because the CodecID is not a
    // profile signal: ffmpeg writes V_MPEG4/ISO/ASP for every mpeg4 track it
    // muxes, Simple Profile included (measured across the whole fixture set),
    // so a track selected here is profile-gated later, on the CodecPrivate
    // headers, by inspectMpeg4VisualHeaders(). Advanced Simple Profile is
    // refused there, cleanly, and falls back. CodecPrivate names the esds
    // makeVideoDescriptor synthesizes from the VisualObjectSequence/
    // VideoObjectLayer headers, the same way VpcC names the record
    // synthesized for VP8 and VP9.
    //
    // V_MS/VFW/FOURCC -- the old AVI-remux carriage that wraps DIVX/XVID/DX50
    // in a BITMAPINFOHEADER -- is deliberately NOT named: its CodecPrivate is
    // a Windows structure rather than a VisualObjectSequence, and the payload
    // it wraps is Advanced Simple or MS-MPEG-4 v3 in every case this project
    // has seen.
    {"V_MPEG4/ISO/ASP", 1, MediaCodec::Mpeg4Visual,
     MediaCodecConfigurationKind::CodecPrivate, false,
     MatroskaAudioBuilder::None},
    {"V_MPEG4/ISO/SP", 1, MediaCodec::Mpeg4Visual,
     MediaCodecConfigurationKind::CodecPrivate, false,
     MatroskaAudioBuilder::None},
#if defined(WAM_ENABLE_SOFTWARE_VP8)
    // VP8 has no hardware decoder on any Apple platform, so it is a
    // selectable CodecID exactly when this build linked the libvpx software
    // stage. Naming it in a build that cannot decode it would select the
    // track and then fail the open, which is a strictly worse fallback than
    // never selecting it. A VPCodecConfigurationBox describes vp08 as well as
    // vp09; WebM never carries one for VP8, so VpcC names the record
    // makeVideoDescriptor synthesizes from the key frame, as for VP9.
    {"V_VP8", 1, MediaCodec::Vp8, MediaCodecConfigurationKind::VpcC, false,
     MatroskaAudioBuilder::None},
#endif
    // The Apple builder derives the codec from the track itself.
    {"A_ALAC", 2, MediaCodec::Unknown, MediaCodecConfigurationKind::None,
     false, MatroskaAudioBuilder::Apple},
    {"A_PCM/INT/LIT", 2, MediaCodec::Unknown,
     MediaCodecConfigurationKind::None, false, MatroskaAudioBuilder::Apple},
    {"A_PCM/FLOAT/IEEE", 2, MediaCodec::Unknown,
     MediaCodecConfigurationKind::None, false, MatroskaAudioBuilder::Apple},
    {"A_MS/ACM", 2, MediaCodec::Unknown, MediaCodecConfigurationKind::None,
     false, MatroskaAudioBuilder::Apple},
    {"A_AAC", 2, MediaCodec::Aac, MediaCodecConfigurationKind::None, true,
     MatroskaAudioBuilder::Aac},
    {"A_OPUS", 2, MediaCodec::Opus, MediaCodecConfigurationKind::None, true,
     MatroskaAudioBuilder::Opus},
    {"A_VORBIS", 2, MediaCodec::Vorbis, MediaCodecConfigurationKind::None,
     true, MatroskaAudioBuilder::Vorbis},
    {"A_AC3", 2, MediaCodec::Ac3, MediaCodecConfigurationKind::None, false,
     MatroskaAudioBuilder::Ac3},
    {"A_EAC3", 2, MediaCodec::Eac3, MediaCodecConfigurationKind::None, false,
     MatroskaAudioBuilder::Eac3},
    {"A_FLAC", 2, MediaCodec::Flac, MediaCodecConfigurationKind::None, false,
     MatroskaAudioBuilder::Flac},
    {"A_MPEG/L3", 2, MediaCodec::Mp3, MediaCodecConfigurationKind::None,
     false, MatroskaAudioBuilder::Mpeg},
    {"A_DTS", 2, MediaCodec::Dts, MediaCodecConfigurationKind::None, false,
     MatroskaAudioBuilder::Software},
    {"A_TRUEHD", 2, MediaCodec::TrueHd, MediaCodecConfigurationKind::None,
     false, MatroskaAudioBuilder::Software},
    {"A_MLP", 2, MediaCodec::Mlp, MediaCodecConfigurationKind::None, false,
     MatroskaAudioBuilder::Software},
};

[[nodiscard]] constexpr const MatroskaCodecRow* matroskaCodecRow(
    std::string_view codecId) noexcept {
  for (const MatroskaCodecRow& row : kMatroskaCodecs) {
    if (row.codecId == codecId) {
      return &row;
    }
  }
  return nullptr;
}

// Structural invariants only: one row per CodecID, and the audio builder and
// WebM legality columns apply to audio rows alone.
[[nodiscard]] constexpr bool matroskaCodecTableConsistent() noexcept {
  for (const MatroskaCodecRow& row : kMatroskaCodecs) {
    if (matroskaCodecRow(row.codecId) != &row ||
        (row.trackType == 1) != (row.builder == MatroskaAudioBuilder::None) ||
        (row.trackType == 1 && row.webm)) {
      return false;
    }
  }
  return true;
}
static_assert(matroskaCodecTableConsistent());

// Whether a track of `type` carrying `codecId` may be selected in a document
// of `documentType`.
[[nodiscard]] constexpr bool selectableCodec(
    std::string_view codecId, std::uint64_t type,
    EbmlDocumentType documentType) noexcept {
  const MatroskaCodecRow* row = matroskaCodecRow(codecId);
  return row != nullptr && row->trackType == type &&
         (type != 2 || documentType != EbmlDocumentType::Webm || row->webm);
}

[[nodiscard]] const TrackEntry* chooseTrack(
    const std::vector<TrackEntry>& tracks, std::uint64_t type,
    std::optional<MediaTrackId> preferred,
    EbmlDocumentType documentType) noexcept {
  const auto admitted = [type, documentType](const TrackEntry& track) {
    const std::string_view codec(track.codecId.view().data(),
                                 track.codecId.view().size());
    return track.enabled && track.type == type && trackId(track.number) &&
           selectableCodec(codec, type, documentType);
  };
  if (preferred) {
    const auto found = std::find_if(
        tracks.begin(), tracks.end(), [preferred, &admitted](const TrackEntry& t) {
          return t.number == *preferred && admitted(t);
        });
    return found == tracks.end() ? nullptr : &*found;
  }
  const auto preferredDefault = std::find_if(
      tracks.begin(), tracks.end(), [&admitted](const TrackEntry& track) {
        return track.defaultTrack && admitted(track);
      });
  if (preferredDefault != tracks.end()) {
    return &*preferredDefault;
  }
  const auto first = std::find_if(tracks.begin(), tracks.end(), admitted);
  return first == tracks.end() ? nullptr : &*first;
}

[[nodiscard]] const TrackEntry* chooseAudioTrack(
    const std::vector<TrackEntry>& tracks,
    const MediaSourceOpenOptions& requested,
    EbmlDocumentType documentType) noexcept {
  return requested.selection.ignoreAudio
             ? nullptr
             : chooseTrack(tracks, 2, requested.selection.preferredAudio,
                           documentType);
}

// CodecDelay and SeekPreRoll are refused by default (allowCodecDelay false):
// honouring a delay the pipeline did not actually apply is a silent A/V shift.
// Only the audio descriptors pass allowCodecDelay, each of which then proves
// its codec's delay exactly at admission (e.g. Opus CodecDelay must equal the
// OpusHead pre-skip in nanoseconds; AAC's must be a whole frame count).
// BlockAddIDType 'dvcC' / 'dvvC': a Dolby Vision configuration record, the
// one BlockAdditionMapping this player admits. Its 24 bytes are
// dv_version_major, dv_version_minor, then profile(7) level(6) rpu_present(1)
// el_present(1) bl_present(1) and bl_signal_compatibility_id(4).
constexpr std::uint64_t kBlockAddIdTypeDvcC{0x64766343};
constexpr std::uint64_t kBlockAddIdTypeDvvC{0x64767643};

// The record is admitted only when the base layer is a complete HEVC stream
// on its own: profile 8 with a cross-compatibility id (1 HDR10, 2 SDR, 4 HLG)
// and no enhancement layer. The record is then IGNORED -- the RPU NAL units
// stay in-band and VideoToolbox decodes the base layer as plain HEVC.
// Profile 5 (IPT-PQ-C2, no standalone base layer), profile 7 (enhancement
// layer), profile 8.0 (no compatible base) and every other mapping type are
// refused.
[[nodiscard]] bool dolbyVisionBaseLayerStandalone(
    const BlockAdditionMapping& mapping) noexcept {
  if ((mapping.type != kBlockAddIdTypeDvcC &&
       mapping.type != kBlockAddIdTypeDvvC) ||
      mapping.value ||
      mapping.extraDataSize != BlockAdditionMapping::kRetainedExtraDataBytes) {
    return false;
  }
  const auto octet = [&mapping](std::size_t index) {
    return std::to_integer<std::uint8_t>(mapping.extraData[index]);
  };
  const std::uint8_t profile = octet(2) >> 1U;
  const bool enhancementLayerPresent = ((octet(3) >> 1U) & 1U) != 0U;
  const bool baseLayerPresent = (octet(3) & 1U) != 0U;
  const std::uint8_t compatibility = octet(4) >> 4U;
  return octet(0) == 1U && profile == 8U && baseLayerPresent &&
         !enhancementLayerPresent &&
         (compatibility == 1U || compatibility == 2U || compatibility == 4U);
}

[[nodiscard]] bool selectedTrackFeaturesSupported(
    const TrackEntry& track, bool allowCodecDelay = false) noexcept {
  return track.timestampScale == 1.0 && !track.timestampOffsetPresent &&
         (allowCodecDelay ||
          (track.codecDelayNanoseconds == 0 &&
           track.seekPreRollNanoseconds == 0)) &&
         !track.contentEncodingsPresent && !track.trackOperationPresent &&
         (track.blockAdditionMappingCount == 0 ||
          (track.blockAdditionMappingCount == 1 && track.video &&
           track.blockAdditionMapping &&
           dolbyVisionBaseLayerStandalone(*track.blockAdditionMapping)));
}

// A rectangular Projection whose only pose is a roll of an exact quarter turn
// is the rotation a display matrix remuxes into (ffmpeg writes the MP4
// matrix's angle as ProjectionPoseRoll). Roll is counter-clockwise positive;
// rotationDegrees is clockwise. Spherical types, ProjectionPrivate, any yaw
// or pitch, and a roll that is not exactly a quarter turn are refused.
[[nodiscard]] std::optional<int> projectionQuarterTurn(
    const std::optional<VideoProjection>& projection) noexcept {
  if (!projection) {
    return 0;
  }
  if (projection->type != 0 || projection->privatePresent ||
      projection->poseYaw != 0.0 || projection->posePitch != 0.0) {
    return std::nullopt;
  }
  struct Turn {
    double roll;
    int degrees;
  };
  constexpr Turn kTurns[]{
      {0.0, 0}, {-90.0, 90}, {90.0, 270}, {180.0, 180}, {-180.0, 180}};
  for (const Turn& turn : kTurns) {
    if (projection->poseRoll == turn.roll) {
      return turn.degrees;
    }
  }
  return std::nullopt;
}

[[nodiscard]] MediaTrackKind inventoryKind(std::uint64_t type) noexcept {
  if (type == 1) {
    return MediaTrackKind::Video;
  }
  if (type == 2) {
    return MediaTrackKind::Audio;
  }
  if (type == 0x11) {
    return MediaTrackKind::Subtitle;
  }
  return MediaTrackKind::Metadata;
}

void incrementInventory(MediaTrackInventory* inventory,
                        MediaTrackKind kind) noexcept {
  auto increment = [](std::uint8_t* value) {
    if (*value != std::numeric_limits<std::uint8_t>::max()) {
      ++*value;
    }
  };
  switch (kind) {
  case MediaTrackKind::Video:
    increment(&inventory->video);
    break;
  case MediaTrackKind::Audio:
    increment(&inventory->audio);
    break;
  case MediaTrackKind::Subtitle:
    increment(&inventory->subtitle);
    break;
  case MediaTrackKind::Text:
    increment(&inventory->text);
    break;
  case MediaTrackKind::ClosedCaption:
    increment(&inventory->closedCaption);
    break;
  case MediaTrackKind::Metadata:
    increment(&inventory->metadata);
    break;
  }
  increment(&inventory->total);
}

[[nodiscard]] std::optional<MediaTime>
trackDuration(const Info& info) noexcept {
  if (!info.durationTicks || !std::isfinite(*info.durationTicks) ||
      *info.durationTicks < 0.0) {
    return std::nullopt;
  }
  // Matroska stores Duration as a float tick count measured in TimestampScale
  // units. Converting it to seconds first destroys exactness: a real 72.021 s
  // file becomes a binary64 whose exact rational needs a 2^46 denominator,
  // which does not fit MediaTime's int32 timescale, so the conversion would
  // fail closed and the whole container would be rejected. Essentially every
  // real file has a duration that is not a binary-exact number of seconds.
  //
  // Build the exact nanosecond rational instead and reduce it. Wherever the
  // seconds path would succeed this yields the identical reduced value.
  //
  // A FRACTIONAL tick count is admitted the same way, because Duration is a
  // float element and nothing requires a muxer to land on a whole tick.
  // GStreamer's matroskamux does not (e.g. Duration 491295.376732 against
  // TimestampScale 1 ms). Such a value has no exact int32-timescale rational
  // in SECONDS, so the seconds fallback below would refuse the container with
  // InvalidTimeline.
  //
  // The fraction is resolved at the timeline's own resolution. MediaTime's
  // finest representable step here is one nanosecond (denominator 1e9), so a
  // tick count is converted to nanoseconds and rounded to the nearest whole
  // nanosecond: nothing representable is lost, and the result is exact in the
  // only units the timeline can express. The integral part is multiplied in
  // __int128 so it stays exact for any tick count, and only the sub-tick
  // remainder -- strictly less than one tick -- goes through double.
  const double ticks = *info.durationTicks;
  double integralTicks = 0.0;
  const double fractionalTicks = std::modf(ticks, &integralTicks);
  if (integralTicks <=
      static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
    const auto wholeTicks = static_cast<std::int64_t>(integralTicks);
    const auto scale = static_cast<std::int64_t>(
        info.timestampScaleNanoseconds);
    constexpr std::int64_t kNanosecondsPerSecond{1'000'000'000};
    if (scale > 0) {
      // `fractionalTicks` is in [0, 1) and `scale` is a nanosecond count, so
      // the product is in [0, scale) and llround is exact for every scale a
      // Matroska file can state -- binary64 represents every integer below
      // 2^53 exactly, and TimestampScale is bounded far below that.
      const auto fractionalNanoseconds = static_cast<std::int64_t>(
          std::llround(fractionalTicks * static_cast<double>(scale)));
      const auto nanoseconds =
          static_cast<__int128>(wholeTicks) * static_cast<__int128>(scale) +
          static_cast<__int128>(fractionalNanoseconds);
      if (nanoseconds >= 0 &&
          nanoseconds <=
          static_cast<__int128>(std::numeric_limits<std::int64_t>::max())) {
        if (const auto exact =
                mediaTimeFromTicks(nanoseconds, kNanosecondsPerSecond)) {
          return *exact;
        }
      }
    }
  }
  // Past int64 nanoseconds (about 292 years) there is no exact value to
  // give. A seconds conversion here is NOT a fail-closed fallback: a double
  // tick count that large is still a dyadic rational, so it would convert
  // "exactly" to the binary value rather than the stated duration. Refuse.
  return std::nullopt;
}

// Reused as a workspace across blocks, never constructed per block. The
// `frames` member is 256 * sizeof(FrameRange) = 4 KiB and a fresh instance
// zero-fills all of it, so constructing one per parsed block would spend 4 KiB
// of stores to learn about a Block that carries one frame (video) or four
// (laced AAC). On the seek path that is not a rounding error: a planGeneration
// audio scan walks up to kMaximumMatroskaSeekClusters (8,192) Clusters, so a
// dense file would cost hundreds of megabytes of memset per seek. Only `emitted`
// needs clearing between parses -- every other field is written by onBlock
// before it is read, and `frames` is only ever read below `frameCount`.
struct CapturedBlockVisitor final : Visitor {
  void reset() noexcept { emitted = false; }

  VisitorAction onBlock(const BlockHeader& value,
                        std::span<const FrameRange> frameValues,
                        const BlockGroupFields& groupValues,
                        std::span<const std::int64_t> referenceValues) noexcept override {
    header = value;
    group = groupValues;
    referenceCount = referenceValues.size();
    frameCount = static_cast<std::uint16_t>(frameValues.size());
    std::copy(frameValues.begin(), frameValues.end(), frames.begin());
    emitted = true;
    return VisitorAction::Continue;
  }

  BlockHeader header;
  BlockGroupFields group;
  std::array<FrameRange, ParseOptions::kHardMaximumLaceFrames> frames{};
  std::size_t referenceCount{0};
  std::uint16_t frameCount{0};
  bool emitted{false};
};

// VP9 and VP8 in Matroska/WebM normally carry no CodecPrivate, so their facts
// have to come from the bitstream. Reads the leading bytes of the first
// keyframe of `trackNumber` within the first `maximumClusters` Clusters --
// enough for the VP9 uncompressed frame header or the VP8 key frame header and
// no more. Keyframe identification is the same codec-agnostic rule the cursor
// uses.
constexpr std::size_t kVp9KeyframeProbeClusters{4};

[[nodiscard]] bool readFirstVideoKeyframePrefix(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    std::span<std::byte> prefix, std::size_t* copied,
    CancellationToken cancellation) {
  CapturedBlockVisitor visitor;
  const std::size_t end =
      std::min<std::size_t>(clusters.size(), kVp9KeyframeProbeClusters);
  for (std::size_t index = 0; index < end; ++index) {
    if (cancellation.cancelled()) {
      return false;
    }
    auto cursor =
        beginClusterChildCursor(reader, clusters[index].data, options);
    if (!cursor) {
      return false;
    }
    while (!cursor->done()) {
      visitor.reset();
      const ParseOutcome outcome = parseClusterChildAt(
          reader, *cursor, visitor, options, cancellation);
      if (!outcome.ok()) {
        return false;
      }
      if (!visitor.emitted || visitor.header.trackNumber != trackNumber) {
        continue;
      }
      const bool keyFrame = visitor.header.simpleBlock
                                ? visitor.header.keyFrame
                                : visitor.referenceCount == 0;
      if (!keyFrame) {
        continue;
      }
      // A laced or multi-frame video Block is rejected by the cursor anyway;
      // proving facts from one is not something this admission will attempt.
      if (visitor.frameCount != 1 ||
          visitor.header.lacing != Lacing::None) {
        return false;
      }
      const ByteRange frame = visitor.frames[0].bytes;
      const auto amount = static_cast<std::size_t>(
          std::min<std::uint64_t>(frame.size, prefix.size()));
      if (amount == 0 || !reader.readAt(frame.offset, prefix.first(amount))) {
        return false;
      }
      *copied = amount;
      return true;
    }
  }
  return false;
}

// Two sources speak the ISO/IEC 23091-2 numbers here -- the SPS/VUI (via
// VideoCodecColorFacts) and the Matroska Colour element -- and both go
// through the shared mapping in media/media_iso_color.hpp.

[[nodiscard]] bool makeVideoDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, MediaTime duration,
    std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    CancellationToken cancellation, MediaTrackDescriptor* result,
    TrackRuntime* runtime) {
  if (!entry.video || !selectedTrackFeaturesSupported(entry)) {
    return false;
  }
  const auto id = trackId(entry.number);
  if (!id) {
    return false;
  }
  const MatroskaCodecRow* row = matroskaCodecRow(inlineString(entry.codecId));
  if (row == nullptr || row->trackType != 1) {
    return false;
  }
  const MediaCodec codec = row->codec;
  const MediaCodecConfigurationKind kind = row->kind;
  // CodecPrivate is the only fact source for AVC, HEVC, and AV1, so it stays
  // mandatory for them. VP9 and VP8 are the exceptions: WebM muxers routinely
  // write no CodecPrivate at all because both bitstreams are self-describing,
  // so a missing one is normal rather than a defect. VP8 goes further -- RFC
  // 6386 defines no configuration record, so a VP8 CodecPrivate is refused
  // outright below rather than adopted.
  if (codec == MediaCodec::Unknown ||
      (!entry.codecPrivate && codec != MediaCodec::Vp9 &&
       codec != MediaCodec::Vp8)) {
    return false;
  }
  // FlagInterlaced 0 (undetermined) and 2 (progressive) are the only values a
  // progressive-only v1 renderer can admit; 1 is interlaced content.
  //
  // MasteringMetadata / MaxCLL / MaxFALL are not refused here; they are
  // MODELLED facts on MediaVideoFormat instead (below), matching what the MP4
  // route does: VideoToolbox copies the real
  // 24-byte MDCV and 4-byte CLLI onto the decoded surface from the in-band
  // SEI, so the container's copy is a presence signal and never a payload we
  // re-carry. Re-carrying it would create a second copy that could only ever
  // disagree with the decoder's.
  const std::optional<int> rotationDegrees =
      projectionQuarterTurn(entry.video->projection);
  if ((entry.video->interlaced != 0 && entry.video->interlaced != 2) ||
      entry.video->stereoMode != 0 || entry.video->alphaMode != 0 ||
      !rotationDegrees) {
    return false;
  }
  std::vector<std::byte> configuration;
  if (entry.codecPrivate &&
      !readRange(reader, *entry.codecPrivate, &configuration, cancellation)) {
    return false;
  }
  auto codecLimits = VideoCodecConfigurationLimits::from(limits);
  // Matroska may carry BT.2020/PQ/HLG. This route earns the flag because
  // matroska_sample_builder.mm puts the matching colour extensions on the
  // CMVideoFormatDescription it synthesizes; see the field's comment in
  // video_codec_configuration.hpp for why that is a precondition and not a
  // detail. Whether the colour is ADMITTED is still decided once, below, by
  // media::mediaVideoColorAdmitted() -- this flag only stops the codec
  // inspector from refusing the stream before the modelled rule is consulted.
  codecLimits.admitHighDynamicRangeColor = true;
  codecLimits.admitHardwareH264Profiles = true;
#if defined(WAM_ENABLE_AVCODEC_STAGE)
  codecLimits.admitSoftwareProfiles = true;
#endif

  VideoCodecConfigurationInspection inspection;
  if (codec == MediaCodec::Vp8) {
    // RFC 6386 defines no VP8 configuration record, so a CodecPrivate on a
    // V_VP8 track describes nothing this decoder could honour and is refused
    // rather than ignored: adopting it silently would make a mux that carries
    // one indistinguishable from a conforming one.
    if (!configuration.empty()) {
      return false;
    }
    std::array<std::byte, kVp8KeyframeHeaderMaximumBytes> keyframe{};
    std::size_t keyframeBytes = 0;
    const ParseOptions options = parserOptions(limits, constraints);
    if (!readFirstVideoKeyframePrefix(reader, clusters, options, entry.number,
                                      keyframe, &keyframeBytes,
                                      cancellation) ||
        keyframeBytes != keyframe.size()) {
      return false;
    }
    inspection = inspectVp8BitstreamKeyframe(keyframe, codecLimits);
    if (!inspection.admitted()) {
      return false;
    }
    // Nothing in the native lane parses this back -- libvpx needs no
    // configuration at all -- but the whole pipeline's codec-configuration
    // envelope is "nonempty and bounded", so VP8 states its proven facts as a
    // vpcC rather than becoming the one codec with an empty record.
    std::array<std::byte, kVideoCodecVpcCBytes> synthesized{};
    if (!buildVp8CodecConfiguration(*inspection.facts, synthesized)) {
      return false;
    }
    configuration.assign(synthesized.begin(), synthesized.end());
  } else if (codec == MediaCodec::Vp9) {
    // The proven facts come from the bitstream in every VP9 case, present
    // CodecPrivate or not, because a vpcC carries no dimensions and the exact
    // PixelWidth/PixelHeight cross-check below must keep working.
    std::array<std::byte, kVp9KeyframeHeaderMaximumBytes> keyframe{};
    std::size_t keyframeBytes = 0;
    const ParseOptions options = parserOptions(limits, constraints);
    if (!readFirstVideoKeyframePrefix(reader, clusters, options, entry.number,
                                      keyframe, &keyframeBytes,
                                      cancellation)) {
      return false;
    }
    inspection = inspectVp9BitstreamKeyframe(
        std::span<const std::byte>(keyframe).first(keyframeBytes), codecLimits);
    if (!inspection.admitted()) {
      return false;
    }
    if (configuration.empty()) {
      // VideoToolbox returns kVTCouldNotFindVideoDecoderErr for VP9 unless the
      // format description carries a vpcC atom, so one is synthesized from the
      // proven bitstream facts rather than left absent.
      std::array<std::byte, kVideoCodecVpcCBytes> synthesized{};
      if (!buildVp9CodecConfiguration(*inspection.facts, synthesized)) {
        return false;
      }
      configuration.assign(synthesized.begin(), synthesized.end());
    } else {
      // A real vpcC is adopted byte-identically, mirroring avcC and hvcC, but
      // only after it is shown to describe the same stream the keyframe does.
      const auto declared = inspectVideoCodecConfiguration(
          codec, kind, configuration, codecLimits);
      if (!declared.admitted() ||
          declared.facts->profile != inspection.facts->profile ||
          declared.facts->bitDepth != inspection.facts->bitDepth ||
          declared.facts->sampleFormat != inspection.facts->sampleFormat) {
        return false;
      }
    }
  } else if (codec == MediaCodec::Mpeg4Visual) {
    // CodecPrivate is the raw start-code-delimited VisualObjectSequence, which
    // is where every fact lives -- including the profile gate that refuses
    // Advanced Simple Profile, the one thing VideoToolbox will not decode.
    inspection = inspectMpeg4VisualHeaders(configuration, codecLimits);
    if (!inspection.admitted()) {
      return false;
    }
    // CoreMedia will not build an 'mp4v' format description from the raw
    // headers; it needs them inside an ES_Descriptor. Synthesizing the esds
    // here, once, is the same move VP8 and VP9 make with their vpcC, and it
    // keeps both CoreMedia attachment sites free of any codec-specific
    // transform: they hand the stored record to CFDataCreate verbatim, exactly
    // as they do for avcC and hvcC.
    std::vector<std::byte> esds(kMpeg4VisualEsdsOverheadBytes +
                                configuration.size());
    std::size_t esdsBytes = 0;
    if (!buildMpeg4VisualEsds(configuration, esds, &esdsBytes, codecLimits) ||
        esdsBytes != esds.size() ||
        esds.size() > limits.maximumCodecConfigurationBytes) {
      return false;
    }
    configuration = std::move(esds);
  } else {
    inspection =
        inspectVideoCodecConfiguration(codec, kind, configuration, codecLimits);
    if (!inspection.admitted()) {
      return false;
    }
  }
  const VideoCodecConfigurationFacts& facts = *inspection.facts;
  // Pixel display dimensions define an exact sample aspect ratio. The
  // native layer presenter already consumes that rational geometry; physical
  // units and unspecified dimensions remain outside this source's model.
  const auto displayWidth = entry.video->displayWidth.value_or(facts.width);
  const auto displayHeight = entry.video->displayHeight.value_or(facts.height);
  const bool displayGeometryAdmitted =
      (entry.video->displayUnit == 0 && displayWidth > 0 && displayHeight > 0 &&
       displayWidth <= UINT32_MAX && displayHeight <= UINT32_MAX &&
       limits.codedDimensionsAdmitted(static_cast<std::uint32_t>(displayWidth),
                                     static_cast<std::uint32_t>(displayHeight))) ||
      (entry.video->displayUnit == 4 && !entry.video->displayWidth &&
       !entry.video->displayHeight);
  if (!entry.video->pixelWidth || !entry.video->pixelHeight ||
      *entry.video->pixelWidth != facts.width ||
      *entry.video->pixelHeight != facts.height ||
      entry.video->cropTop != 0 || entry.video->cropBottom != 0 ||
      entry.video->cropLeft != 0 || entry.video->cropRight != 0 ||
      !displayGeometryAdmitted) {
    return false;
  }

  MediaVideoFormat format;
  format.codedWidth = facts.width;
  format.codedHeight = facts.height;
  // Coded orientation, as on the MP4 route: mediaVideoDisplaySize() is the
  // one place the quarter turn transposes the rectangle.
  format.displayWidth = static_cast<std::uint32_t>(displayWidth);
  format.displayHeight = static_cast<std::uint32_t>(displayHeight);
  const std::uint64_t sarNumerator = displayWidth * facts.height;
  const std::uint64_t sarDenominator = displayHeight * facts.width;
  const auto sarDivisor = std::gcd(sarNumerator, sarDenominator);
  if (sarNumerator / sarDivisor > UINT32_MAX ||
      sarDenominator / sarDivisor > UINT32_MAX) {
    return false;
  }
  format.pixelAspectNumerator = static_cast<std::uint32_t>(sarNumerator / sarDivisor);
  format.pixelAspectDenominator = static_cast<std::uint32_t>(sarDenominator / sarDivisor);
  format.rotationDegrees = static_cast<std::int16_t>(*rotationDegrees);
  format.identityTransform = *rotationDegrees == 0;
  format.bitsPerComponent = facts.bitDepth;
  format.progressive = true;
  format.sampleFormat = facts.sampleFormat;
  if (facts.color.colorDescriptionPresent) {
    // ISO/IEC 23091-2 value 2 is "unspecified", which carries no color
    // information at all and is therefore Unknown, not OtherExplicit.
    // OtherExplicit means "an explicit value this renderer does not support"
    // and is a fallback proof; mapping unspecified onto it would make every
    // stream with a partial VUI (an explicit matrix but unspecified primaries
    // and transfer, which is what encoders commonly emit) fail consumer
    // configuration even though it carries no unsupported metadata.
    format.colorPrimaries = mediaColorPrimariesFromIso(facts.color.colorPrimaries);
    format.transferFunction =
        mediaTransferFunctionFromIso(facts.color.transferCharacteristics);
    format.matrixCoefficients =
        mediaMatrixCoefficientsFromIso(facts.color.matrixCoefficients);
  }
  // The container's Colour element overrides the bitstream VUI where present.
  // It does not REFUSE a value it does not recognise: an unrecognised value
  // maps to OtherExplicit and the single modelled rule below decides, exactly
  // as the MP4 route does. Refusing here as well would be a second colour
  // rule that could drift from mediaVideoColorAdmitted().
  //
  // The reason the two sources must both be mapped rather than one
  // preferred: an ffmpeg `-c copy` remux of PQ H.264 into Matroska writes
  // a Colour element carrying MatrixCoefficients ONLY, leaving the PQ transfer
  // and BT.2020 primaries readable solely from the SPS VUI. Dropping the VUI
  // in favour of the container would lose the very facts that make it HDR.
  const VideoColour& colour = entry.video->colour;
  const auto range = colour.range.value_or(0);
  format.fullRangeVideo = range == 1 ? false : range == 2 ? true : facts.color.fullRange;
  if (format.sampleFormat == MediaVideoSampleFormat::Yuv444EightBit &&
      (range >= 3 || facts.color.fullRange)) {
    return false;
  }
  if (colour.primaries) {
    format.colorPrimaries = mediaColorPrimariesFromIso(*colour.primaries);
  }
  if (colour.transferCharacteristics) {
    format.transferFunction =
        mediaTransferFunctionFromIso(*colour.transferCharacteristics);
  }
  if (colour.matrixCoefficients) {
    format.matrixCoefficients =
        mediaMatrixCoefficientsFromIso(*colour.matrixCoefficients);
  }
  // Presence facts, never payloads -- see the note at the interlaced gate.
  format.masteringDisplayColorVolumePresent = colour.masteringMetadataPresent;
  format.contentLightLevelInfoPresent =
      colour.maximumContentLightLevel.has_value() ||
      colour.maximumFrameAverageLightLevel.has_value();
  // ONE colour rule, shared with the AVFoundation route and the consumer.
  // Asking it here rather than letting the consumer refuse later is
  // deliberate: a source that admits a descriptor the consumer then refuses
  // turns a clean `Unsupported` verdict into a mid-startup `Failed` one.
  if (!mediaVideoColorAdmitted(format)) {
    return false;
  }

  result->id = *id;
  result->kind = MediaTrackKind::Video;
  result->codec = codec;
  result->timeBase = MediaTime{1, 1'000'000'000};
  result->duration = duration;
  result->language = inlineString(entry.language);
  result->codecConfigurationKind = kind;
  result->codecConfiguration = std::move(configuration);
  result->video = format;
  runtime->entry = entry;
  runtime->id = *id;
  runtime->kind = MediaTrackKind::Video;
  runtime->codec = codec;
  return true;
}

// Both ends of the Opus packet grid, proven from the bitstream rather than
// assumed. The head gives the constant packet duration; the tail gives the
// exact sample count, which is the only way to state a duration that agrees
// with the DiscardPadding trim.
struct OpusPacketGridProbe {
  std::uint32_t samplesPerAccessUnit{0};
  std::uint64_t tailBlockOffset{0};
  std::int64_t tailBlockTick{0};
  std::uint16_t tailBlockFrameCount{0};
  std::int64_t tailDiscardPaddingNanoseconds{0};
  // The Block before the tail, as it stood when the tail was found. Only an
  // AAC end trim longer than one access unit puts DiscardPadding here (see
  // exactAudioDurationFromTail).
  std::uint64_t penultimateBlockOffset{0};
  std::int64_t penultimateBlockTick{0};
  std::uint16_t penultimateBlockFrameCount{0};
  std::int64_t penultimateDiscardPaddingNanoseconds{0};
  bool found{false};
};

// Visits every Block belonging to one track inside one cluster. Shared by the
// Opus and Vorbis probes so the tail search below has exactly one
// implementation.
template <typename OnBlock>
[[nodiscard]] bool visitTrackBlocksInCluster(
    SeekableByteReader& reader, const Cluster& cluster,
    const ParseOptions& options, std::uint64_t trackNumber,
    CancellationToken cancellation, std::size_t index, const OnBlock& onBlock) {
  auto cursor = beginClusterChildCursor(reader, cluster.data, options);
  if (!cursor) {
    return false;
  }
  CapturedBlockVisitor visitor;
  while (!cursor->done()) {
    visitor.reset();
    const ParseOutcome outcome =
        parseClusterChildAt(reader, *cursor, visitor, options, cancellation);
    if (!outcome.ok()) {
      return false;
    }
    if (!visitor.emitted || visitor.header.trackNumber != trackNumber) {
      continue;
    }
    if (!onBlock(index, visitor)) {
      return false;
    }
  }
  return true;
}

// Tail: the last audio Block in the file carries the DiscardPadding, so the
// exact end of the decoded stream is its grid end minus that padding. Codec
// independent -- both Opus and Vorbis state their end-of-stream overrun this
// way.
[[nodiscard]] bool probeAudioTailBlock(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    CancellationToken cancellation, OpusPacketGridProbe* probe) {
  const std::size_t tailStart =
      clusters.size() > kOpusTailProbeClusters
          ? clusters.size() - kOpusTailProbeClusters
          : 0;
  for (std::size_t index = tailStart; index < clusters.size(); ++index) {
    if (cancellation.cancelled()) {
      return false;
    }
    if (!clusters[index].timestamp) {
      return false;
    }
    bool failed = false;
    if (!visitTrackBlocksInCluster(
            reader, clusters[index], options, trackNumber, cancellation, index,
            [&](std::size_t clusterIndex, const CapturedBlockVisitor& block) {
              const auto tick = signedBlockTick(
                  *clusters[clusterIndex].timestamp,
                  block.header.relativeTimestamp);
              if (!tick || block.frameCount == 0) {
                failed = true;
                return false;
              }
              if (probe->found) {
                probe->penultimateBlockOffset = probe->tailBlockOffset;
                probe->penultimateBlockTick = probe->tailBlockTick;
                probe->penultimateBlockFrameCount = probe->tailBlockFrameCount;
                probe->penultimateDiscardPaddingNanoseconds =
                    probe->tailDiscardPaddingNanoseconds;
              }
              probe->tailBlockOffset = block.header.containerEncoded.offset;
              probe->tailBlockTick = *tick;
              probe->tailBlockFrameCount = block.frameCount;
              probe->tailDiscardPaddingNanoseconds =
                  block.group.discardPaddingNanoseconds.value_or(0);
              probe->found = true;
              return true;
            })) {
      return false;
    }
    if (failed) {
      return false;
    }
  }
  return probe->found;
}

[[nodiscard]] bool probeOpusPacketGrid(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    CancellationToken cancellation, OpusPacketGridProbe* probe) {
  if (clusters.empty()) {
    return false;
  }
  const auto visitCluster = [&](std::size_t index,
                                const auto& onBlock) -> bool {
    return visitTrackBlocksInCluster(reader, clusters[index], options,
                                     trackNumber, cancellation, index, onBlock);
  };

  // Head: the first audio Block's first frame states the packet duration the
  // whole track must keep. Every later Block is re-checked in the cursor.
  bool headFound = false;
  for (std::size_t index = 0; index < clusters.size() && !headFound; ++index) {
    if (cancellation.cancelled()) {
      return false;
    }
    bool failed = false;
    if (!visitCluster(index, [&](std::size_t, const CapturedBlockVisitor& block) {
          if (headFound) {
            return true;
          }
          if (block.frameCount == 0) {
            failed = true;
            return false;
          }
          std::array<std::byte, 2> toc{};
          const ByteRange frame = block.frames[0].bytes;
          const auto amount = static_cast<std::size_t>(
              std::min<std::uint64_t>(frame.size, toc.size()));
          if (amount == 0 ||
              !reader.readAt(frame.offset, std::span<std::byte>(toc).first(amount))) {
            failed = true;
            return false;
          }
          const auto frames = opusPacketFrameCount(
              std::span<const std::byte>(toc).first(amount));
          if (!frames) {
            failed = true;
            return false;
          }
          probe->samplesPerAccessUnit = *frames;
          headFound = true;
          return true;
        })) {
      return false;
    }
    if (failed) {
      return false;
    }
  }
  if (!headFound) {
    return false;
  }

  return probeAudioTailBlock(reader, clusters, options, trackNumber,
                             cancellation, probe);
}

// Reads the first frame of the first Block belonging to an audio track.
//
// AC-3, E-AC-3 and MP3 carry NO CodecPrivate -- every parameter the pipeline
// needs is restated in each syncframe -- so this is where their admission gets
// its bytes. It is the exact analogue of the head half of
// probeOpusPacketGrid, which reads the first packet's TOC for the same reason.
[[nodiscard]] bool probeFirstAudioFrame(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    std::size_t maximumBytes, CancellationToken cancellation,
    std::vector<std::byte>* bytes) {
  bool found = false;
  for (std::size_t index = 0; index < clusters.size() && !found; ++index) {
    if (cancellation.cancelled()) {
      return false;
    }
    bool failed = false;
    if (!visitTrackBlocksInCluster(
            reader, clusters[index], options, trackNumber, cancellation, index,
            [&](std::size_t, const CapturedBlockVisitor& block) {
              if (found) {
                return true;
              }
              if (block.frameCount == 0) {
                failed = true;
                return false;
              }
              const ByteRange frame = block.frames[0].bytes;
              if (frame.size == 0 || frame.size > maximumBytes) {
                failed = true;
                return false;
              }
              try {
                bytes->resize(static_cast<std::size_t>(frame.size));
              } catch (...) {
                failed = true;
                return false;
              }
              if (!reader.readAt(frame.offset, std::span<std::byte>(*bytes))) {
                failed = true;
                return false;
              }
              found = true;
              return true;
            })) {
      return false;
    }
    if (failed) {
      return false;
    }
  }
  return found;
}

// The tick of a track's first Block, without reading past it.
[[nodiscard]] std::optional<std::int64_t> firstBlockTick(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    CancellationToken cancellation) {
  for (std::size_t index = 0; index < clusters.size(); ++index) {
    if (cancellation.cancelled() || !clusters[index].timestamp) {
      return std::nullopt;
    }
    bool found = false;
    std::optional<std::int64_t> tick;
    const bool visited = visitTrackBlocksInCluster(
        reader, clusters[index], options, trackNumber, cancellation, index,
        [&](std::size_t, const CapturedBlockVisitor& block) {
          tick = signedBlockTick(*clusters[index].timestamp,
                                 block.header.relativeTimestamp);
          found = true;
          return false;
        });
    if (found || !visited) {
      return tick;
    }
  }
  return std::nullopt;
}

// Where a sound track begins: the silence before its first Block, which the
// container states by that Block's timestamp. Ticks are too coarse to name a
// frame, so it is the nearest, as in ffmpeg.
struct AudioOrigin {
  std::int64_t tick{0};
  std::int64_t frame{0};
};
[[nodiscard]] std::optional<AudioOrigin> audioOrigin(
    SeekableByteReader& reader, std::span<const Cluster> clusters,
    const ParseOptions& options, std::uint64_t trackNumber,
    std::uint32_t sampleRate, std::uint64_t timestampScaleNanoseconds,
    std::int64_t tickTolerance, CancellationToken cancellation) {
  const auto tick = firstBlockTick(reader, clusters, options, trackNumber,
                                   cancellation);
  if (!tick) {
    return std::nullopt;
  }
  // Within a muxer's rounding of zero it is zero.
  if (*tick <= tickTolerance) {
    return AudioOrigin{};
  }
  const auto time = timeFromSignedTick(*tick, timestampScaleNanoseconds);
  const auto frame =
      time ? nearestAudioFrameIndex(*time, sampleRate) : std::nullopt;
  if (!frame) {
    return std::nullopt;
  }
  return AudioOrigin{*tick, *frame};
}

// The exact end of a decoded audio stream, in track-rate frames from media
// zero, shared by every codec whose duration is derived rather than read:
//
//   published = origin + (lastOrdinal + lacedFrames) * S - CodecDelay - tailTrim
//
// which is the Opus identity with the pre-skip generalised to CodecDelay. The
// tail trim is the LARGER of what the container asks for (DiscardPadding) and
// what the decoder withholds anyway (kAc3DecoderTailShortfallFrames for AC-3,
// zero for everything else). Taking the maximum is what keeps the stated
// duration equal to what the pipeline can actually render: a ceiling above the
// renderable count would leave the clock waiting at end of file for frames
// that never arrive, and one below it would truncate audible samples.
struct ExactAudioDuration {
  MediaTime duration{0, 1};
  std::uint32_t discardFrames{0};
};

[[nodiscard]] bool exactAudioDurationFromTail(
    const OpusPacketGridProbe& probe, const AudioOrigin& start,
    std::uint32_t sampleRate, std::uint32_t samplesPerAccessUnit,
    std::uint64_t timestampScaleNanoseconds, std::uint32_t codecDelayFrames,
    std::uint32_t decoderTailShortfallFrames, std::int64_t tickTolerance,
    ExactAudioDuration* out, bool trimMaySpanTwoBlocks = false) noexcept {
  if (sampleRate == 0U || samplesPerAccessUnit == 0U) {
    return false;
  }
  // Normally only the final Block carries DiscardPadding, and less than one
  // access unit of it. An encoder whose end trim exceeds one access unit
  // (ffmpeg 9.1's aac_at mux: 1344 frames) states it as the penultimate
  // Block's remainder plus a final, unlaced Block discarded whole -- stamped
  // where the kept audio ends, off the AU grid. That Block contributes no
  // PCM, so the grid is proved on the penultimate one and the tail must
  // merely follow it within one access unit. Admitted only where the
  // caller's cursor admits that shape too (see blockFeaturesSupported).
  const bool twoBlocks =
      trimMaySpanTwoBlocks && probe.penultimateDiscardPaddingNanoseconds != 0;
  const auto tailProjection = nearestAudioPacketForMatroskaTick(
      (twoBlocks ? probe.penultimateBlockTick : probe.tailBlockTick) - start.tick,
      MediaTime{0, 1}, sampleRate, timestampScaleNanoseconds,
      samplesPerAccessUnit);
  if (!aacProjectionOnGrid(tailProjection, tickTolerance)) {
    return false;
  }
  std::optional<std::uint32_t> discardFrames;
  std::uint32_t wholeBlockFrames = 0;
  std::uint32_t endBlockFrames = probe.tailBlockFrameCount;
  if (twoBlocks) {
    const auto whole = matroskaFramesFromNanoseconds(
        probe.tailDiscardPaddingNanoseconds, sampleRate, samplesPerAccessUnit);
    const auto follower = nearestAudioPacketForMatroskaTick(
        probe.tailBlockTick - start.tick, MediaTime{0, 1}, sampleRate,
        timestampScaleNanoseconds, samplesPerAccessUnit);
    if (probe.tailBlockFrameCount != 1U || probe.penultimateBlockFrameCount != 1U ||
        whole != samplesPerAccessUnit || !follower ||
        probe.tailBlockTick <= probe.penultimateBlockTick ||
        follower->accessUnitOrdinal > tailProjection->accessUnitOrdinal + 1U) {
      return false;
    }
    wholeBlockFrames = samplesPerAccessUnit;
    endBlockFrames = 2U;
    discardFrames = matroskaFramesFromNanoseconds(
        probe.penultimateDiscardPaddingNanoseconds, sampleRate,
        samplesPerAccessUnit - 1U);
  } else {
    discardFrames = matroskaFramesFromNanoseconds(
        probe.tailDiscardPaddingNanoseconds, sampleRate,
        samplesPerAccessUnit - 1U);
  }
  if (!discardFrames) {
    return false;
  }
  const std::uint32_t partialTrim =
      std::max(*discardFrames, decoderTailShortfallFrames);
  if (partialTrim >= samplesPerAccessUnit) {
    return false;
  }
  const std::uint32_t tailTrim = wholeBlockFrames + partialTrim;
  const __int128 endOrdinal =
      static_cast<__int128>(tailProjection->accessUnitOrdinal) +
      static_cast<__int128>(endBlockFrames);
  const __int128 endFrame =
      static_cast<__int128>(start.frame) + endOrdinal * static_cast<__int128>(samplesPerAccessUnit) -
      static_cast<__int128>(codecDelayFrames) -
      static_cast<__int128>(tailTrim);
  if (endFrame <= 0 ||
      endFrame > static_cast<__int128>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto duration = mediaTimeFromTicks(endFrame, sampleRate);
  if (!duration) {
    return false;
  }
  out->duration = *duration;
  out->discardFrames = wholeBlockFrames + *discardFrames;
  return true;
}

// The presentation-grid origin for a track whose access unit 0 presents
// codecDelayFrames before its start. Reduced in the frame domain so no
// nanosecond rounding can ever enter the origin.
[[nodiscard]] bool exactPresentationOrigin(const AudioOrigin& start,
                                           std::uint32_t codecDelayFrames,
                                           std::uint32_t sampleRate,
                                           MediaTime* origin) noexcept {
  const auto candidate =
      mediaTimeFromTicks(static_cast<__int128_t>(start.frame) - codecDelayFrames,
                         sampleRate);
  if (!candidate) {
    return false;
  }
  *origin = *candidate;
  return true;
}

// Shared tail of the AudioDescriptorFields-based audio descriptors: the fields
// are identical once the codec-specific admission has produced a sample rate, a
// channel count, an access unit size, a magic cookie and an exact duration.
struct AudioDescriptorFields {
  MediaCodec codec{MediaCodec::Unknown};
  std::uint32_t formatTag{0};
  std::uint32_t sampleRate{0};
  std::uint8_t channelCount{0};
  std::uint32_t samplesPerAccessUnit{0};
  std::uint32_t codecDelayFrames{0};
  MediaTime duration{0, 1};
  AudioOrigin start{};
  MediaTime origin{0, 1};
  std::span<const std::byte> magicCookie{};
  bool tailBlockKnown{false};
  std::uint64_t tailBlockOffset{0};
  std::int64_t tailDiscardPaddingNanoseconds{0};
  std::uint64_t penultimateBlockOffset{0};
  std::int64_t penultimateDiscardPaddingNanoseconds{0};
};

void fillAudioDescriptor(const TrackEntry& entry, MediaTrackId id,
                         const AudioDescriptorFields& fields,
                         MediaTrackDescriptor* result, TrackRuntime* runtime) {
  result->id = id;
  result->kind = MediaTrackKind::Audio;
  result->codec = fields.codec;
  result->timeBase =
      MediaTime{1, static_cast<std::int32_t>(fields.sampleRate)};
  // As with Opus and Vorbis, this is NOT the container's declared Duration: it
  // is the exact decoded sample count after every trim, which the audio
  // consumer uses as the tail-trim ceiling.
  result->duration = fields.duration;
  result->language = inlineString(entry.language);
  result->codecConfigurationKind = MediaCodecConfigurationKind::AudioMagicCookie;
  result->codecConfiguration.assign(fields.magicCookie.begin(),
                                    fields.magicCookie.end());
  MediaAudioFormat format;
  format.sampleRate = fields.sampleRate;
  format.channels = fields.channelCount;
  format.formatTag = fields.formatTag;
  format.framesPerPacket = fields.samplesPerAccessUnit;
  applyChannelLayoutTag(&format, fields.channelCount);
  result->audio = format;
  runtime->entry = entry;
  runtime->id = id;
  runtime->kind = MediaTrackKind::Audio;
  runtime->codec = fields.codec;
  runtime->audioSampleRate = fields.sampleRate;
  runtime->audioSamplesPerAccessUnit = fields.samplesPerAccessUnit;
  runtime->audioPresentationOrigin = fields.origin;
  // Two ticks, for the reason given at kMaximumOpusGridTickResidual: ffmpeg
  // builds a Block timestamp as round(presentationMs) + round(delayMs), two
  // roundings that add a systematic tick on top of ordinary cluster jitter.
  // Still an order of magnitude below one access unit for every codec here (32 ticks for AC-3,
  // 26 for MP3, 21 for AAC, 104 for FLAC), so a Block misplaced by whole
  // access units is still rejected.
  runtime->audioTickResidualTolerance = kMaximumOpusGridTickResidual;
  runtime->audioOriginTick = fields.start.tick;
  runtime->audioOriginFrame = fields.start.frame;
  runtime->audioGridOffsetFrames = fields.codecDelayFrames - fields.start.frame;
  runtime->audioPrimingAccessUnits = kAudioPrimingAccessUnits;
  runtime->audioTailBlockKnown = fields.tailBlockKnown;
  runtime->audioTailBlockOffset = fields.tailBlockOffset;
  runtime->audioTailDiscardPaddingNanoseconds =
      fields.tailDiscardPaddingNanoseconds;
  runtime->audioPenultimateBlockOffset = fields.penultimateBlockOffset;
  runtime->audioPenultimateDiscardPaddingNanoseconds =
      fields.penultimateDiscardPaddingNanoseconds;
}

// Common admission gates for the AudioDescriptorFields-based codecs.
// CodecDelay is allowed (and then proven exactly, per codec); SeekPreRoll is
// not -- none of these formats states one, and a mux that does is describing
// warm-up this path has not reasoned about.
[[nodiscard]] bool sweepTrackFeaturesSupported(const TrackEntry& entry) noexcept {
  return entry.audio && entry.seekPreRollNanoseconds == 0 &&
         selectedTrackFeaturesSupported(entry, true) &&
         !entry.audio->outputSamplingFrequency;
}

[[nodiscard]] bool audioFormatAgrees(const TrackEntry& entry,
                                     const MediaSourceLimits& limits,
                                     std::uint32_t sampleRate,
                                     std::uint8_t channelCount) noexcept {
  // The output chain is stereo (NativePcmRing::kChannels == 2), but
  // AudioConverter's own 5.1 downmix is unacceptable: AC-3 gets a normalised
  // Lt/Rt at -10.70 dB against ffmpeg's Lo/Ro, and FLAC has centre, LFE and
  // both surrounds silently dropped. So the player never asks AudioConverter
  // to downmix. It decodes the full native layout and folds it to stereo
  // itself with exact BS.775 coefficients (media::applyStereoDownmix). The
  // count bound here is therefore simply the neutral source limit; a layout
  // the fold cannot state exactly is refused by the platform layer, which can
  // actually see the decoder's channel labels.
  return channelCount >= 1U &&
         sampleRate <= limits.maximumAudioSampleRate &&
         channelCount <= limits.maximumAudioChannels &&
         entry.audio->samplingFrequency == static_cast<double>(sampleRate) &&
         entry.audio->channels == channelCount;
}

[[nodiscard]] bool makeAc3AudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, bool enhanced,
    CancellationToken cancellation, MediaTrackDescriptor* result,
    TrackRuntime* runtime) {
  const auto id = trackId(entry.number);
  // AC-3 states everything in-band, so a CodecPrivate would be a blob this
  // source does not interpret. Refuse rather than ignore it.
  if (!id || !sweepTrackFeaturesSupported(entry) ||
      (entry.codecPrivate && entry.codecPrivate->size != 0)) {
    return false;
  }
  ParseOptions options = parserOptions(limits, constraints);
  std::vector<std::byte> frame;
  if (!probeFirstAudioFrame(reader, clusters, options, entry.number,
                            static_cast<std::size_t>(
                                limits.maximumAudioSampleBytes),
                            cancellation, &frame)) {
    return false;
  }
  const Ac3Admission admission = parseAc3Syncframe(frame, enhanced);
  if (!admission.admitted()) {
    return false;
  }
  const Ac3Configuration& configuration = *admission.configuration;
  if (!audioFormatAgrees(entry, limits, configuration.sampleRate,
                         configuration.channelCount)) {
    return false;
  }
  // AudioToolbox swallows a fixed 256-frame decoder delay, which ffmpeg states
  // as CodecDelay: access unit 0 then presents 256 frames early and the
  // decoder's first output lands exactly on media zero. A mux that states no
  // CodecDelay (mkvmerge) presents the raw decode from access unit 0's
  // timestamp, so AudioToolbox's first output lands 256 frames late and those
  // frames -- which no decode can return -- are declared leading silence by
  // the plan (firstDecodableAudioTime). A
  // CodecDelay above the decoder delay would owe a head trim nothing here has
  // measured, so it falls back. The comparison is made in the frame domain the
  // nanosecond value was rounded from.
  if (entry.codecDelayNanoseconds >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto codecDelayFrames = matroskaFramesFromNanoseconds(
      static_cast<std::int64_t>(entry.codecDelayNanoseconds),
      configuration.sampleRate, configuration.samplesPerAccessUnit - 1U);
  if (!codecDelayFrames || *codecDelayFrames > kAc3DecoderDelayFrames) {
    return false;
  }

  OpusPacketGridProbe probe;
  probe.samplesPerAccessUnit = configuration.samplesPerAccessUnit;
  if (!probeAudioTailBlock(reader, clusters, options, entry.number,
                           cancellation, &probe)) {
    return false;
  }
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 configuration.sampleRate, timestampScaleNanoseconds,
                                 kMaximumOpusGridTickResidual, cancellation);
  if (!start) {
    return false;
  }
  ExactAudioDuration exact;
  if (!exactAudioDurationFromTail(
          probe, *start, configuration.sampleRate, configuration.samplesPerAccessUnit,
          timestampScaleNanoseconds, *codecDelayFrames,
          kAc3DecoderTailShortfallFrames, kMaximumOpusGridTickResidual,
          &exact)) {
    return false;
  }
  MediaTime origin;
  if (!exactPresentationOrigin(*start, *codecDelayFrames, configuration.sampleRate,
                               &origin)) {
    return false;
  }

  AudioDescriptorFields fields;
  fields.codec = enhanced ? MediaCodec::Eac3 : MediaCodec::Ac3;
  fields.formatTag =
      mediaCodecFacts(enhanced ? MediaCodec::Eac3 : MediaCodec::Ac3)
          .coreAudioFormatTag;
  fields.sampleRate = configuration.sampleRate;
  fields.channelCount = configuration.channelCount;
  fields.samplesPerAccessUnit = configuration.samplesPerAccessUnit;
  fields.codecDelayFrames = *codecDelayFrames;
  fields.duration = exact.duration;
  fields.start = *start;
  fields.origin = origin;
  // AC-3 takes no magic cookie at all -- measured: AudioConverterNew succeeds
  // and decodes with the property never set.
  fields.magicCookie = {};
  fields.tailBlockKnown = true;
  fields.tailBlockOffset = probe.tailBlockOffset;
  fields.tailDiscardPaddingNanoseconds = probe.tailDiscardPaddingNanoseconds;
  fillAudioDescriptor(entry, *id, fields, result, runtime);
  result->codecConfigurationKind = MediaCodecConfigurationKind::None;
  return true;
}

[[nodiscard]] bool makeMpegAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, CancellationToken cancellation,
    MediaTrackDescriptor* result, TrackRuntime* runtime) {
  const auto id = trackId(entry.number);
  if (!id || !sweepTrackFeaturesSupported(entry) ||
      (entry.codecPrivate && entry.codecPrivate->size != 0)) {
    return false;
  }
  ParseOptions options = parserOptions(limits, constraints);
  std::vector<std::byte> frame;
  if (!probeFirstAudioFrame(reader, clusters, options, entry.number,
                            static_cast<std::size_t>(
                                limits.maximumAudioSampleBytes),
                            cancellation, &frame)) {
    return false;
  }
  const MpegAudioAdmission admission = parseMpegAudioFrameHeader(frame);
  if (!admission.admitted()) {
    return false;
  }
  const MpegAudioConfiguration& configuration = *admission.configuration;
  if (!audioFormatAgrees(entry, limits, configuration.sampleRate,
                         configuration.channelCount)) {
    return false;
  }
  if (entry.codecDelayNanoseconds >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  // MP3's CodecDelay is the LAME encoder delay PLUS the 529-frame decoder
  // delay, and AudioToolbox swallows the decoder half itself. So the container
  // must state at least the decoder's own delay -- a smaller value could not
  // have come from a real mux and would ask for a negative head trim.
  const auto codecDelayFrames = matroskaFramesFromNanoseconds(
      static_cast<std::int64_t>(entry.codecDelayNanoseconds),
      configuration.sampleRate, configuration.samplesPerAccessUnit - 1U);
  if (!codecDelayFrames || *codecDelayFrames < kMpegLayer3DecoderDelayFrames) {
    return false;
  }

  OpusPacketGridProbe probe;
  probe.samplesPerAccessUnit = configuration.samplesPerAccessUnit;
  if (!probeAudioTailBlock(reader, clusters, options, entry.number,
                           cancellation, &probe)) {
    return false;
  }
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 configuration.sampleRate, timestampScaleNanoseconds,
                                 kMaximumOpusGridTickResidual, cancellation);
  if (!start) {
    return false;
  }
  ExactAudioDuration exact;
  if (!exactAudioDurationFromTail(probe, *start, configuration.sampleRate,
                                  configuration.samplesPerAccessUnit,
                                  timestampScaleNanoseconds, *codecDelayFrames,
                                  0U, kMaximumOpusGridTickResidual, &exact)) {
    return false;
  }
  MediaTime origin;
  if (!exactPresentationOrigin(*start, *codecDelayFrames, configuration.sampleRate,
                               &origin)) {
    return false;
  }

  AudioDescriptorFields fields;
  fields.codec = MediaCodec::Mp3;
  fields.formatTag = mediaCodecFacts(MediaCodec::Mp3).coreAudioFormatTag;
  fields.sampleRate = configuration.sampleRate;
  fields.channelCount = configuration.channelCount;
  fields.samplesPerAccessUnit = configuration.samplesPerAccessUnit;
  fields.codecDelayFrames = *codecDelayFrames;
  fields.duration = exact.duration;
  fields.start = *start;
  fields.origin = origin;
  fields.magicCookie = {};
  fields.tailBlockKnown = true;
  fields.tailBlockOffset = probe.tailBlockOffset;
  fields.tailDiscardPaddingNanoseconds = probe.tailDiscardPaddingNanoseconds;
  fillAudioDescriptor(entry, *id, fields, result, runtime);
  result->codecConfigurationKind = MediaCodecConfigurationKind::None;
  return true;
}

[[nodiscard]] bool makeFlacAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, CancellationToken cancellation,
    MediaTrackDescriptor* result, TrackRuntime* runtime) {
  const auto id = trackId(entry.number);
  // FLAC states no CodecDelay: its decoder swallows nothing and its first
  // sample is media frame 0. A mux that claims otherwise is describing a
  // stream this path has not reasoned about.
  if (!id || !sweepTrackFeaturesSupported(entry) || !entry.codecPrivate ||
      entry.codecDelayNanoseconds != 0) {
    return false;
  }
  std::vector<std::byte> codecPrivate;
  if (!readRange(reader, *entry.codecPrivate, &codecPrivate, cancellation)) {
    return false;
  }
  const FlacAdmission admission = parseFlacCodecPrivate(codecPrivate);
  if (!admission.admitted()) {
    return false;
  }
  const FlacConfiguration& configuration = *admission.configuration;
  if (!audioFormatAgrees(entry, limits, configuration.sampleRate,
                         configuration.channelCount)) {
    return false;
  }
  const auto cookie = buildFlacMagicCookie(codecPrivate);
  if (!cookie) {
    return false;
  }

  // FLAC is the one codec here whose duration is READ rather than derived:
  // STREAMINFO carries the total decoded sample count. That number is still
  // cross-checked against the container, because two independent statements of
  // the same length that disagree mean one of them is wrong: the last Block
  // must be the access unit that CONTAINS the final sample.
  ParseOptions options = parserOptions(limits, constraints);
  OpusPacketGridProbe probe;
  probe.samplesPerAccessUnit = configuration.blockSize;
  if (!probeAudioTailBlock(reader, clusters, options, entry.number,
                           cancellation, &probe)) {
    return false;
  }
  // No FLAC mux states DiscardPadding, and honouring one would double-count
  // against STREAMINFO's total, so any value at all falls back.
  if (probe.tailDiscardPaddingNanoseconds != 0) {
    return false;
  }
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 configuration.sampleRate, timestampScaleNanoseconds,
                                 kMaximumOpusGridTickResidual, cancellation);
  if (!start) {
    return false;
  }
  const auto tailProjection = nearestAudioPacketForMatroskaTick(
      probe.tailBlockTick - start->tick, MediaTime{0, 1}, configuration.sampleRate,
      timestampScaleNanoseconds, configuration.blockSize);
  if (!aacProjectionOnGrid(tailProjection, kMaximumOpusGridTickResidual)) {
    return false;
  }
  const __int128 lastOrdinal =
      static_cast<__int128>(tailProjection->accessUnitOrdinal);
  const __int128 endOrdinal =
      lastOrdinal + static_cast<__int128>(probe.tailBlockFrameCount);
  const __int128 blockSize = static_cast<__int128>(configuration.blockSize);
  const __int128 total = static_cast<__int128>(configuration.totalSamples);
  // Strictly after the start of the final access unit and no later than its
  // end: FLAC's last frame is legitimately short, so equality is expected at
  // the top and impossible at the bottom.
  if (total <= (endOrdinal - 1) * blockSize || total > endOrdinal * blockSize) {
    return false;
  }
  if (total > static_cast<__int128>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto exactDuration =
      mediaTimeFromTicks(start->frame + total, configuration.sampleRate);
  MediaTime origin;
  if (!exactDuration || !exactPresentationOrigin(*start, 0, configuration.sampleRate, &origin)) {
    return false;
  }
  const MediaTime duration = *exactDuration;

  AudioDescriptorFields fields;
  fields.codec = MediaCodec::Flac;
  fields.formatTag = mediaCodecFacts(MediaCodec::Flac).coreAudioFormatTag;
  fields.sampleRate = configuration.sampleRate;
  fields.channelCount = configuration.channelCount;
  fields.samplesPerAccessUnit = configuration.blockSize;
  fields.codecDelayFrames = 0;
  fields.duration = duration;
  fields.start = *start;
  fields.origin = origin;
  fields.magicCookie = cookie->view();
  // Deliberately false: with no DiscardPadding admitted anywhere, the cursor's
  // blockFeaturesSupported refuses every Block that carries one.
  fields.tailBlockKnown = false;
  fillAudioDescriptor(entry, *id, fields, result, runtime);
  return true;
}

// The descriptor and runtime fields both Vorbis timelines share.
void fillVorbisDescriptor(const TrackEntry& entry, MediaTrackId id,
                          const VorbisConfiguration& configuration,
                          std::span<const std::byte> header,
                          MediaTime exactDuration, MediaTime origin,
                          MediaTrackDescriptor* result, TrackRuntime* runtime) {
  const std::uint32_t sampleRate = configuration.sampleRate;
  const std::uint32_t samplesPerAccessUnit =
      configuration.samplesPerAccessUnit();
  result->id = id;
  result->kind = MediaTrackKind::Audio;
  result->codec = MediaCodec::Vorbis;
  result->timeBase = MediaTime{1, static_cast<std::int32_t>(sampleRate)};
  // As with Opus, this is the exact decoded sample count after both trims, not
  // the container's declared Duration: the audio consumer uses it as the
  // tail-trim ceiling.
  result->duration = exactDuration;
  result->language = inlineString(entry.language);
  result->codecConfigurationKind = MediaCodecConfigurationKind::AudioMagicCookie;
  result->codecConfiguration.assign(header.begin(), header.end());
  MediaAudioFormat format;
  format.sampleRate = sampleRate;
  format.channels = configuration.channelCount;
  format.formatTag = mediaCodecFacts(MediaCodec::Vorbis).coreAudioFormatTag;
  format.framesPerPacket = samplesPerAccessUnit;
  format.variableFramesPerPacket = configuration.variableBlockSize();
  applyChannelLayoutTag(&format, configuration.channelCount);
  result->audio = format;
  runtime->entry = entry;
  runtime->id = id;
  runtime->kind = MediaTrackKind::Audio;
  runtime->codec = MediaCodec::Vorbis;
  runtime->audioSampleRate = sampleRate;
  runtime->audioSamplesPerAccessUnit = samplesPerAccessUnit;
  runtime->audioPresentationOrigin = origin;
}

// Unequal block sizes: packet k decodes to (blocksize[k-1] + blocksize[k]) / 4
// frames and packet 0 to none (Vorbis I 4.3.8), so the extents are read from
// every packet's mode and accumulated rather than placed on a constant grid.
// Packet 0 is given its notional blocksize[0] / 2 frames ending at the first
// decoded frame, which is exactly the one-packet lead-in the decoder
// swallows; every later packet's extent is its decoded output.
//
// Muxers stamp the Blocks one of two ways, both measured: at the packet's
// first decoded frame plus CodecDelay (current ffmpeg, the Matroska rule), or
// at its last decoded frame, the Ogg granule position (ffmpeg 4.x's libvorbis
// wrapper). Every Block must fit one of them within a tick; the two differ by
// a whole packet per Block, so no real stream fits both. Either way the
// decoded stream is contiguous from the first Block's stamp; a player that
// reads granule stamps as start times presents the audio one packet late.
[[nodiscard]] bool makeVariableVorbisDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const VorbisConfiguration& configuration,
    std::span<const std::byte> header, const MediaSourceLimits& limits,
    std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, CancellationToken cancellation,
    MediaTrackDescriptor* result, TrackRuntime* runtime) {
  constexpr std::int64_t kTolerance = kMaximumAacGridTickResidual;
  const std::uint32_t rate = configuration.sampleRate;
  const auto id = trackId(entry.number);
  if (!id || timestampScaleNanoseconds == 0 ||
      entry.codecDelayNanoseconds >
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto codecDelay =
      entry.codecDelayNanoseconds == 0
          ? std::optional<std::uint32_t>(0)
          : matroskaFramesFromNanoseconds(
                static_cast<std::int64_t>(entry.codecDelayNanoseconds), rate,
                kMaximumVorbisPacketFrames);
  if (!codecDelay) {
    return false;
  }
  auto timeline = std::make_shared<AudioPacketTimeline>();
  // Relative extents first: packet 1 starts at frame zero, packet 0 ends there.
  std::vector<std::int64_t>& starts = timeline->starts;
  std::int64_t end = 0, firstTickFrame = 0;
  std::uint32_t previousBlock = 0;
  bool startStamped = true, endStamped = true, tail = false, valid = true;
  std::uint64_t tailOffset = 0;
  std::int64_t padding = 0;
  std::optional<std::uint32_t> trim(0);
  const auto fits = [&](std::int64_t tick, std::int64_t frame) {
    const auto quantized = nearestMatroskaTick(
        {MediaTime{frame, static_cast<std::int32_t>(rate)}, 0, rate, 1U},
        timestampScaleNanoseconds);
    return quantized && tick - *quantized >= -kTolerance &&
           tick - *quantized <= kTolerance;
  };
  const auto options = parserOptions(limits, constraints);
  WindowedReader window(reader);
  for (std::size_t ci = 0; ci < clusters.size(); ++ci) {
    if (cancellation.cancelled() || !clusters[ci].timestamp) return false;
    if (!visitTrackBlocksInCluster(
            window, clusters[ci], options, entry.number, cancellation, ci,
            [&](std::size_t, const CapturedBlockVisitor& block) {
              const auto tick = signedBlockTick(*clusters[ci].timestamp,
                                                block.header.relativeTimestamp);
              valid = tick && block.frameCount != 0 && !tail &&
                      starts.size() + block.frameCount <=
                          kMaximumAudioIndexScanPackets &&
                      (timeline->blocks.empty() ||
                       block.header.containerEncoded.offset >
                           timeline->blocks.back().offset);
              const std::size_t first = starts.size();
              if (valid) {
                timeline->blocks.push_back(
                    {block.header.containerEncoded.offset, first});
              }
              for (std::uint16_t i = 0; valid && i < block.frameCount; ++i) {
                std::array<std::byte, 1> byte{};
                const ByteRange range = block.frames[i].bytes;
                const auto blockSize =
                    range.size != 0 && window.readAt(range.offset, byte)
                        ? vorbisPacketBlockSize(configuration, byte[0])
                        : std::nullopt;
                if (!blockSize) {
                  valid = false;
                  break;
                }
                const std::int64_t frames =
                    previousBlock == 0 ? *blockSize / 2U
                                       : (previousBlock + *blockSize) / 4U;
                previousBlock = *blockSize;
                starts.push_back(first == 0 && i == 0 ? -frames : end);
                end = starts.back() + frames;
              }
              if (!valid) return false;
              if (first == 0) {
                const auto time =
                    timeFromSignedTick(*tick, timestampScaleNanoseconds);
                const auto frame =
                    time ? nearestAudioFrameIndex(*time, rate) : std::nullopt;
                if (!frame) return valid = false;
                firstTickFrame = *frame;
              }
              if (block.group.discardPaddingNanoseconds) {
                padding = *block.group.discardPaddingNanoseconds;
                tailOffset = block.header.containerEncoded.offset;
                tail = true;
                trim = matroskaFramesFromNanoseconds(
                    padding, rate, kMaximumVorbisPacketFrames);
                if (!trim) return valid = false;
              }
              // A granule position is the last frame kept, after the trim.
              const std::int64_t packetEnd =
                  first + 1U < starts.size()
                      ? starts[first + 1U]
                      : end - static_cast<std::int64_t>(*trim);
              startStamped = startStamped &&
                  fits(*tick, starts[first] + firstTickFrame - starts[0]);
              endStamped = endStamped && fits(*tick, packetEnd + firstTickFrame);
              return startStamped || endStamped;
            }) ||
        !valid || !(startStamped || endStamped)) {
      return false;
    }
  }
  // A granule-stamped mux states no CodecDelay; one that did would be
  // describing a shift this path has not reasoned about.
  if (starts.empty() || startStamped == endStamped ||
      (endStamped && *codecDelay != 0)) {
    return false;
  }
  const std::int64_t base = startStamped
                                ? firstTickFrame - starts[0] - *codecDelay
                                : firstTickFrame;
  for (std::int64_t& start : starts) start += base;
  starts.push_back(end + base);
  if (*trim >= starts.back() - starts[starts.size() - 2U] ||
      starts.back() - *trim <= 0) {
    return false;
  }
  const auto exactDuration = mediaTimeFromTicks(starts.back() - *trim, rate);
  const auto origin = mediaTimeFromTicks(starts[0], rate);
  if (!exactDuration || !origin) {
    return false;
  }
  fillVorbisDescriptor(entry, *id, configuration, header, *exactDuration,
                       *origin, result, runtime);
  runtime->audioTickResidualTolerance = kTolerance;
  runtime->audioGridOffsetFrames = -starts[0];
  runtime->audioPrimingAccessUnits = kAudioPrimingAccessUnits;
  runtime->audioTailBlockKnown = tail;
  runtime->audioTailBlockOffset = tailOffset;
  runtime->audioTailDiscardPaddingNanoseconds = padding;
  runtime->audioPacketTimeline = std::move(timeline);
  return true;
}

[[nodiscard]] bool makeVorbisAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, CancellationToken cancellation,
    MediaTrackDescriptor* result, TrackRuntime* runtime) {
  const auto id = trackId(entry.number);
  // Vorbis carries a CodecDelay -- measured, not assumed: ffmpeg writes
  // 23,219,955 ns for a 44.1 kHz track, which is one 1024-frame block. It
  // states no SeekPreRoll, and a track that does is describing warm-up this
  // path has not reasoned about, so it falls back.
  if (!id || !entry.audio || !entry.codecPrivate ||
      !selectedTrackFeaturesSupported(entry, true) ||
      entry.seekPreRollNanoseconds != 0U || clusters.empty()) {
    return false;
  }
  std::vector<std::byte> header;
  if (!readRange(reader, *entry.codecPrivate, &header, cancellation)) {
    return false;
  }
  const VorbisAdmission admission = parseVorbisCodecPrivate(header);
  if (!admission.admitted()) {
    return false;
  }
  const VorbisConfiguration& configuration = *admission.configuration;
  const std::uint32_t sampleRate = configuration.sampleRate;
  const std::uint32_t samplesPerAccessUnit =
      configuration.samplesPerAccessUnit();
  // The identification header and the Matroska Audio element must agree; a
  // disagreement means the container is describing a stream different from the
  // one the decoder would produce.
  if (entry.audio->samplingFrequency != static_cast<double>(sampleRate) ||
      entry.audio->channels != configuration.channelCount ||
      entry.audio->outputSamplingFrequency ||
      sampleRate > limits.maximumAudioSampleRate ||
      configuration.channelCount > limits.maximumAudioChannels ||
      samplesPerAccessUnit == 0U) {
    return false;
  }
  if (configuration.variableBlockSize()) {
    return makeVariableVorbisDescriptor(
        reader, entry, configuration, header, limits, clusters, constraints,
        timestampScaleNanoseconds, cancellation, result, runtime);
  }

  // THE identity that makes the Vorbis trim exact: the offset of the
  // presentation grid is
  // derived from the format (one overlap-add block, samplesPerAccessUnit
  // frames), and the container states the same number independently as
  // CodecDelay. Requiring them to agree means a file whose muxer disagreed
  // with the format falls back instead of being trimmed on a guess. The
  // comparison is made in the frame domain the nanosecond value was rounded
  // from, because 1024/44100 s is not a whole number of nanoseconds.
  if (entry.codecDelayNanoseconds >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto codecDelayFrames = matroskaFramesFromNanoseconds(
      static_cast<std::int64_t>(entry.codecDelayNanoseconds), sampleRate,
      kMaximumVorbisPacketFrames);
  if (!codecDelayFrames || *codecDelayFrames != samplesPerAccessUnit) {
    return false;
  }

  ParseOptions options = parserOptions(limits, constraints);
  OpusPacketGridProbe probe;
  probe.samplesPerAccessUnit = samplesPerAccessUnit;
  if (!probeAudioTailBlock(reader, clusters, options, entry.number,
                           cancellation, &probe)) {
    return false;
  }
  // Vorbis states no SeekPreRoll. The AAC floor of two access units is already
  // what the format needs: one packet is swallowed as the decoder's lead-in and
  // the next primes the overlap-add window, so the first published frame after
  // a seek is fully reconstructed.
  const std::uint64_t priming = kAudioPrimingAccessUnits;
  static_assert(kAudioPrimingAccessUnits <= kMaximumAudioPrimingAccessUnits);

  // Presentation-grid origin is one access unit before zero: Vorbis' first
  // packet carries only half an overlap-add window and decodes to no samples,
  // so ordinal 0 presents samplesPerAccessUnit frames early. This is the exact
  // structural analogue of the Opus pre-skip and it flows through the same
  // fields. Reduced in the frame domain so no rounding enters the origin.
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 sampleRate, timestampScaleNanoseconds,
                                 kMaximumOpusGridTickResidual, cancellation);
  MediaTime origin;
  if (!start || !exactPresentationOrigin(*start, samplesPerAccessUnit, sampleRate, &origin)) {
    return false;
  }

  // Exact end of the decoded stream, in track-rate frames from media zero:
  //   (lastOrdinal + lacedFrames) * samplesPerAccessUnit
  //     - samplesPerAccessUnit - discardPadding
  ExactAudioDuration exact;
  if (!exactAudioDurationFromTail(probe, *start, sampleRate, samplesPerAccessUnit,
                                  timestampScaleNanoseconds,
                                  samplesPerAccessUnit, 0U,
                                  kMaximumOpusGridTickResidual, &exact)) {
    return false;
  }
  const MediaTime exactDuration = exact.duration;

  fillVorbisDescriptor(entry, *id, configuration, header, exactDuration,
                       origin, result, runtime);
  // Measured worst residual on an ffmpeg mux is 0.72 ticks, which the AAC
  // tolerance of 1 would already pass. Two is kept because the residual is a
  // cluster-timestamp rounding artefact whose sign varies, and two ticks is
  // still an order of magnitude below one access unit (23 ticks at 1024
  // frames / 44.1 kHz).
  runtime->audioTickResidualTolerance = kMaximumOpusGridTickResidual;
  runtime->audioOriginTick = start->tick;
  runtime->audioOriginFrame = start->frame;
  runtime->audioGridOffsetFrames = samplesPerAccessUnit - start->frame;
  runtime->audioPrimingAccessUnits = priming;
  runtime->audioTailBlockKnown = true;
  runtime->audioTailBlockOffset = probe.tailBlockOffset;
  runtime->audioTailDiscardPaddingNanoseconds =
      probe.tailDiscardPaddingNanoseconds;
  return true;
}

[[nodiscard]] bool makeOpusAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds, CancellationToken cancellation,
    MediaTrackDescriptor* result, TrackRuntime* runtime) {
  const auto id = trackId(entry.number);
  if (!id || !entry.audio || !entry.codecPrivate ||
      !selectedTrackFeaturesSupported(entry, true)) {
    return false;
  }
  std::vector<std::byte> header;
  if (!readRange(reader, *entry.codecPrivate, &header, cancellation)) {
    return false;
  }
  const OpusAdmission admission = parseOpusIdentificationHeader(header);
  if (!admission.admitted()) {
    return false;
  }
  const OpusConfiguration& configuration = *admission.configuration;
  // SamplingFrequency is the encoder input rate; only an explicit output
  // rate constrains the decoded frame grid.
  if (entry.audio->channels != configuration.channelCount ||
      (entry.audio->outputSamplingFrequency &&
       *entry.audio->outputSamplingFrequency != kOpusOutputSampleRate) ||
      kOpusOutputSampleRate > limits.maximumAudioSampleRate ||
      configuration.channelCount > limits.maximumAudioChannels) {
    return false;
  }
  // THE identity that makes the whole trim exact: the container's CodecDelay
  // must be the header's pre-skip and nothing else. Everything downstream --
  // the presentation-grid origin, the head trim of preSkip - 120, the stated
  // duration -- is derived from one number, so the container's and the
  // header's statements of it must agree or the file falls back. CodecDelay is
  // stated in nanoseconds, which cannot express every frame count exactly, so
  // the comparison is made in the frame domain the value was rounded from.
  if (entry.codecDelayNanoseconds >
          static_cast<std::uint64_t>(
              std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto codecDelayFrames = matroskaFramesFromNanoseconds(
      static_cast<std::int64_t>(entry.codecDelayNanoseconds),
      kOpusOutputSampleRate, kMaximumOpusPacketFrames);
  if (!codecDelayFrames || *codecDelayFrames != configuration.preSkipFrames) {
    return false;
  }
  ParseOptions options = parserOptions(limits, constraints);
  OpusPacketGridProbe probe;
  if (!probeOpusPacketGrid(reader, clusters, options, entry.number, cancellation,
                           &probe)) {
    return false;
  }
  // SeekPreRoll is what the encoder says the decoder needs after a jump.
  const std::uint64_t preRollFrames =
      entry.seekPreRollNanoseconds / UINT64_C(1'000'000'000) >
              kMaximumOpusPacketFrames
          ? 0U
          : entry.seekPreRollNanoseconds * kOpusOutputSampleRate /
                UINT64_C(1'000'000'000);
  const std::uint64_t primingFrames = std::max<std::uint64_t>(
      preRollFrames, static_cast<std::uint64_t>(audioPrimingFrames(
                         MediaCodec::Opus, probe.samplesPerAccessUnit)));
  const std::uint64_t priming =
      (primingFrames + probe.samplesPerAccessUnit - 1U) /
      probe.samplesPerAccessUnit;
  if (priming > kMaximumAudioPrimingAccessUnits) {
    return false;
  }

  // Presentation-grid origin is -CodecDelay exactly: ordinal 0 presents
  // preSkip frames before media time zero. Reduced in the 48 kHz frame domain
  // so no nanosecond rounding can ever enter the origin.
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 kOpusOutputSampleRate, timestampScaleNanoseconds,
                                 kMaximumOpusGridTickResidual, cancellation);
  MediaTime origin;
  if (!start || !exactPresentationOrigin(*start, configuration.preSkipFrames,
                               kOpusOutputSampleRate, &origin)) {
    return false;
  }

  // Exact end of the decoded stream, in 48 kHz frames from media time zero:
  //   (lastOrdinal + lacedFrames) * samplesPerAccessUnit
  //     - preSkip - discardPadding
  ExactAudioDuration exact;
  if (!opusHeadTrimFrames(configuration) ||
      !exactAudioDurationFromTail(probe, *start, kOpusOutputSampleRate,
                                  probe.samplesPerAccessUnit,
                                  timestampScaleNanoseconds,
                                  configuration.preSkipFrames, 0U,
                                  kMaximumOpusGridTickResidual, &exact)) {
    return false;
  }
  const MediaTime exactDuration = exact.duration;

  result->id = *id;
  result->kind = MediaTrackKind::Audio;
  result->codec = MediaCodec::Opus;
  result->timeBase =
      MediaTime{1, static_cast<std::int32_t>(kOpusOutputSampleRate)};
  // Like every derived audio duration in this demuxer, this one is NOT the
  // container's declared Duration: it is the exact decoded sample count after
  // both trims. The audio consumer uses it as the tail-trim ceiling, so an
  // approximate value here would be an approximate end of file.
  result->duration = exactDuration;
  result->language = inlineString(entry.language);
  result->codecConfigurationKind = MediaCodecConfigurationKind::AudioMagicCookie;
  result->codecConfiguration.assign(header.begin(), header.end());
  MediaAudioFormat format;
  format.sampleRate = kOpusOutputSampleRate;
  format.channels = configuration.channelCount;
  format.formatTag = mediaCodecFacts(MediaCodec::Opus).coreAudioFormatTag;
  format.framesPerPacket = probe.samplesPerAccessUnit;
  applyChannelLayoutTag(&format, configuration.channelCount);
  result->audio = format;
  runtime->entry = entry;
  runtime->id = *id;
  runtime->kind = MediaTrackKind::Audio;
  runtime->codec = MediaCodec::Opus;
  runtime->audioSampleRate = kOpusOutputSampleRate;
  runtime->audioSamplesPerAccessUnit = probe.samplesPerAccessUnit;
  runtime->audioPresentationOrigin = origin;
  runtime->audioTickResidualTolerance = kMaximumOpusGridTickResidual;
  runtime->audioOriginTick = start->tick;
  runtime->audioOriginFrame = start->frame;
  runtime->audioGridOffsetFrames = configuration.preSkipFrames - start->frame;
  runtime->audioPrimingAccessUnits = priming;
  runtime->audioTailBlockKnown = true;
  runtime->audioTailBlockOffset = probe.tailBlockOffset;
  runtime->audioTailDiscardPaddingNanoseconds =
      probe.tailDiscardPaddingNanoseconds;
  return true;
}

// The half of AAC-LC admission that is decided entirely by the track header:
// the CodecPrivate AudioSpecificConfig, and the Audio element that must agree
// with it. Nothing here reads a Cluster, which is what lets the cheap
// pre-admission pass in prepareMatroska ask exactly this question before the
// expensive cluster scan runs (see matroskaHeaderRefusal).
//
// Extracted rather than duplicated on purpose: this predicate and the caller
// below are the SAME rule, and a second copy of it drifting would mean the
// pre-pass refusing a file the authoritative pass admits, or the reverse.
//
// OutputSamplingFrequency must stay absent: a differing output rate signals
// SBR/HE-AAC, which is outside the AAC-LC envelope this source decodes.
//
// BitDepth is deliberately NOT a rejection. Matroska defines it for PCM; for
// a compressed AAC track it is informational and has no effect on the
// bitstream, the ASC, or the ES_Descriptor cookie. FFmpeg writes BitDepth=32
// on every AAC track it muxes (reflecting float decoder output), so rejecting
// its presence would reject essentially all real AAC-in-Matroska while the
// identical stream is admitted from MP4.
[[nodiscard]] bool aacLcHeaderAdmitted(const AacLcAdmission& admission,
                                       const TrackEntry& entry,
                                       const MediaSourceLimits& limits) {
  return entry.audio && admission.admitted() &&
         admission.configuration->sampleRate <= limits.maximumAudioSampleRate &&
         admission.configuration->channelCount <=
             limits.maximumAudioChannels &&
         entry.audio->samplingFrequency ==
             static_cast<double>(admission.configuration->sampleRate) &&
         entry.audio->channels == admission.configuration->channelCount &&
         !entry.audio->outputSamplingFrequency;
}

[[nodiscard]] bool makeAppleAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints, std::uint64_t tickScale,
    CancellationToken cancellation, MediaTrackDescriptor* result,
    TrackRuntime* runtime) {
  if (!sweepTrackFeaturesSupported(entry) || entry.codecDelayNanoseconds != 0 ||
      !entry.audio || !trackId(entry.number)) return false;
  const double rate = entry.audio->samplingFrequency;
  if (!std::isfinite(rate) || rate <= 0 || rate > limits.maximumAudioSampleRate ||
      rate != std::floor(rate) || entry.audio->channels > 2) return false;
  std::vector<std::byte> privateBytes;
  if (entry.codecPrivate && !readRange(reader, *entry.codecPrivate, &privateBytes, cancellation)) return false;
  auto format = appleAudioPacketFormat(inlineString(entry.codecId), privateBytes,
      static_cast<std::uint32_t>(rate), static_cast<std::uint32_t>(entry.audio->channels),
      static_cast<std::uint32_t>(entry.audio->bitDepth.value_or(0)));
  if (format.codec == MediaCodec::Unknown) return false;
  const auto options = parserOptions(limits, constraints);
  std::uint64_t ordinal = 0, totalFrames = 0;
  bool shortTail = false, valid = true;
  std::uint64_t tailOffset = 0;
  std::int64_t tailPadding = 0;
  const auto start = audioOrigin(reader, clusters, options, entry.number,
      static_cast<std::uint32_t>(rate), tickScale, kMaximumOpusGridTickResidual, cancellation);
  if (!start) return false;
  for (std::size_t ci = 0; ci < clusters.size(); ++ci) {
    if (cancellation.cancelled() || !clusters[ci].timestamp) return false;
    if (!visitTrackBlocksInCluster(reader, clusters[ci], options, entry.number, cancellation, ci,
        [&](std::size_t, const CapturedBlockVisitor& block) {
          const auto tick = signedBlockTick(*clusters[ci].timestamp, block.header.relativeTimestamp);
          if (!tick || block.frameCount == 0 || shortTail) { valid = false; return false; }
          for (unsigned i = 0; i < block.frameCount; ++i) {
            const auto bytes = block.frames[i].bytes;
            std::uint32_t count = format.blockFrames;
            if (format.codec == MediaCodec::Pcm) {
              if (bytes.size % format.format.bytesPerFrame != 0 ||
                  bytes.size / format.format.bytesPerFrame > limits.maximumAudioSampleCount) { valid = false; return false; }
              count = static_cast<std::uint32_t>(bytes.size / format.format.bytesPerFrame);
              if (format.blockFrames == 0) format.blockFrames = count;
            } else if (format.codec == MediaCodec::Alac) {
              std::array<std::byte, 7> header{};
              if (bytes.size < header.size() || !reader.readAt(bytes.offset, header)) { valid = false; return false; }
              count = alacPacketFrames(header, format.blockFrames);
            } else if (bytes.size != format.format.bytesPerPacket) { valid = false; return false; }
            if (count == 0 || count > format.blockFrames || shortTail) { valid = false; return false; }
            if (i == 0) {
              const auto projected = nearestAudioPacketForMatroskaTick(*tick - start->tick, {0,1},
                  static_cast<std::uint32_t>(rate), tickScale, format.blockFrames);
              if (!aacProjectionOnGrid(projected, kMaximumOpusGridTickResidual) ||
                  projected->accessUnitOrdinal != ordinal) { valid = false; return false; }
            }
            shortTail = count < format.blockFrames;
            if (totalFrames > static_cast<std::uint64_t>(INT64_MAX) - count) { valid = false; return false; }
            totalFrames += count;
            ++ordinal;
          }
          if (block.group.discardPaddingNanoseconds) {
            tailPadding = *block.group.discardPaddingNanoseconds;
            const auto trim = matroskaFramesFromNanoseconds(tailPadding,
                static_cast<std::uint32_t>(rate), format.blockFrames - 1U);
            if (!trim || *trim >= totalFrames) { valid = false; return false; }
            totalFrames -= *trim;
            tailOffset = block.header.containerEncoded.offset;
            shortTail = true;
          }
          return true;
        }) || !valid) return false;
  }
  if (!totalFrames || totalFrames > INT64_MAX) return false;
  const auto duration = mediaTimeFromTicks(static_cast<__int128_t>(start->frame) + totalFrames, rate);
  MediaTime origin;
  if (!duration || !exactPresentationOrigin(*start, 0, static_cast<std::uint32_t>(rate), &origin)) return false;
  AudioDescriptorFields fields;
  fields.codec = format.codec;
  fields.formatTag = format.format.formatTag;
  fields.sampleRate = static_cast<std::uint32_t>(rate);
  fields.channelCount = static_cast<std::uint8_t>(entry.audio->channels);
  fields.samplesPerAccessUnit = format.blockFrames;
  fields.duration = *duration;
  fields.start = *start;
  fields.origin = origin;
  fields.magicCookie = format.cookie;
  fields.tailBlockKnown = tailOffset != 0;
  fields.tailBlockOffset = tailOffset;
  fields.tailDiscardPaddingNanoseconds = tailPadding;
  fillAudioDescriptor(entry, *trackId(entry.number), fields, result, runtime);
  applyChannelLayoutTag(&format.format, fields.channelCount);
  result->audio = format.format;
  if (format.cookie.empty()) result->codecConfigurationKind = MediaCodecConfigurationKind::None;
  return true;
}

[[nodiscard]] bool makeSoftwareAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry, MediaCodec codec,
    const MediaSourceLimits& limits, std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints, std::uint64_t tickScale,
    CancellationToken cancellation, MediaTrackDescriptor* result,
    TrackRuntime* runtime) {
#if !defined(WAM_ENABLE_AVCODEC_STAGE)
  return false;
#endif
  if (!sweepTrackFeaturesSupported(entry) || entry.codecDelayNanoseconds || !entry.audio ||
      entry.audio->samplingFrequency != 48000 || entry.audio->channels == 0 ||
      entry.audio->channels > limits.maximumAudioChannels || !trackId(entry.number)) return false;
  const unsigned frames = codec == MediaCodec::Dts ? 512 : 40;
  const auto options = parserOptions(limits, constraints);
  std::uint64_t ordinal{}, tailOffset{};
  std::int64_t padding{};
  std::uint16_t inputOrigin{};
  bool valid = true, tail = false;
  for (std::size_t ci = 0; ci < clusters.size(); ++ci) {
    if (cancellation.cancelled() || !clusters[ci].timestamp) return false;
    if (!visitTrackBlocksInCluster(reader, clusters[ci], options, entry.number, cancellation, ci,
        [&](std::size_t, const CapturedBlockVisitor& block) {
          const auto tick = signedBlockTick(*clusters[ci].timestamp, block.header.relativeTimestamp);
          if (!tick || !block.frameCount || tail || !softwareAudioTickAdmitted(*tick, ordinal, frames, tickScale)) {
            valid = false; return false;
          }
          for (unsigned i = 0; i < block.frameCount; ++i) {
            const auto range = block.frames[i].bytes;
            std::array<std::byte, 32> header{};
            const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(range.size, header.size()));
            if (!reader.readAt(range.offset, std::span(header).first(size))) { valid = false; return false; }
            const auto facts = inspectSoftwareAudioPacket(codec, std::span(header).first(size), range.size);
            if (!facts || facts->frames != frames || (!ordinal && !facts->majorSync)) { valid = false; return false; }
            if (!ordinal) inputOrigin = facts->inputTiming;
            if (codec != MediaCodec::Dts && facts->inputTiming != std::uint16_t(inputOrigin + ordinal * frames)) {
              valid = false; return false;
            }
            if (ordinal >= std::uint64_t(INT64_MAX) / frames) { valid = false; return false; }
            ++ordinal;
          }
          if (block.group.discardPaddingNanoseconds) {
            padding = *block.group.discardPaddingNanoseconds;
            tailOffset = block.header.containerEncoded.offset;
            tail = true;
          }
          return true;
        }) || !valid) return false;
  }
  const auto trim = padding ? matroskaFramesFromNanoseconds(padding, 48000, frames - 1U)
                            : std::optional<std::uint32_t>(0);
  if (!ordinal || !trim || *trim >= ordinal * frames) return false;
  const auto total = ordinal * frames - *trim;
  const auto duration = mediaTimeFromTicks(total, 48000);
  if (!duration) return false;
  std::vector<std::byte> privateBytes;
  if (entry.codecPrivate && !readRange(reader, *entry.codecPrivate, &privateBytes, cancellation)) return false;
  AudioDescriptorFields fields;
  fields.codec = codec; fields.sampleRate = 48000;
  fields.channelCount = static_cast<std::uint8_t>(entry.audio->channels);
  fields.samplesPerAccessUnit = frames;
  fields.duration = *duration;
  fields.tailBlockKnown = tail; fields.tailBlockOffset = tailOffset;
  fields.tailDiscardPaddingNanoseconds = padding;
  fillAudioDescriptor(entry, *trackId(entry.number), fields, result, runtime);
  result->codecConfigurationKind = MediaCodecConfigurationKind::CodecPrivate;
  result->codecConfiguration = std::move(privateBytes);
  runtime->audioMinorSyncOrigin = inputOrigin;
  return true;
}

[[nodiscard]] bool makeAudioDescriptor(
    SeekableByteReader& reader, const TrackEntry& entry,
    const MediaSourceLimits& limits, MediaTime duration,
    std::span<const Cluster> clusters,
    std::span<const TrackConstraint> constraints,
    std::uint64_t timestampScaleNanoseconds,
    CancellationToken cancellation, MediaTrackDescriptor* result,
    TrackRuntime* runtime) {
  const MatroskaCodecRow* row = matroskaCodecRow(inlineString(entry.codecId));
  if (row == nullptr) {
    return false;
  }
  switch (row->builder) {
    case MatroskaAudioBuilder::None:
      return false;
    case MatroskaAudioBuilder::Software:
      return makeSoftwareAudioDescriptor(reader, entry, row->codec, limits,
                                         clusters, constraints,
                                         timestampScaleNanoseconds,
                                         cancellation, result, runtime);
    case MatroskaAudioBuilder::Apple:
      return makeAppleAudioDescriptor(reader, entry, limits, clusters,
                                      constraints, timestampScaleNanoseconds,
                                      cancellation, result, runtime);
    case MatroskaAudioBuilder::Opus:
      return makeOpusAudioDescriptor(reader, entry, limits, clusters,
                                     constraints, timestampScaleNanoseconds,
                                     cancellation, result, runtime);
    case MatroskaAudioBuilder::Vorbis:
      return makeVorbisAudioDescriptor(reader, entry, limits, clusters,
                                       constraints, timestampScaleNanoseconds,
                                       cancellation, result, runtime);
    case MatroskaAudioBuilder::Ac3:
    case MatroskaAudioBuilder::Eac3:
      return makeAc3AudioDescriptor(
          reader, entry, limits, clusters, constraints,
          timestampScaleNanoseconds,
          row->builder == MatroskaAudioBuilder::Eac3, cancellation, result,
          runtime);
    case MatroskaAudioBuilder::Mpeg:
      return makeMpegAudioDescriptor(reader, entry, limits, clusters,
                                     constraints, timestampScaleNanoseconds,
                                     cancellation, result, runtime);
    case MatroskaAudioBuilder::Flac:
      return makeFlacAudioDescriptor(reader, entry, limits, clusters,
                                     constraints, timestampScaleNanoseconds,
                                     cancellation, result, runtime);
    case MatroskaAudioBuilder::Aac:
      break;
  }
  (void)duration;
  // AAC's CodecDelay (stated by every AAC track FFmpeg encodes, as opposed to
  // copies) is honoured exactly, and the proof is the same shape as Opus': the
  // container's stated delay must be a number the format could have produced,
  // and the head trim is derived from it rather than guessed.
  if (!entry.audio || !entry.codecPrivate ||
      !selectedTrackFeaturesSupported(entry, true) ||
      entry.seekPreRollNanoseconds != 0) {
    return false;
  }
  const auto id = trackId(entry.number);
  if (!id) {
    return false;
  }
  std::vector<std::byte> configuration;
  if (!readRange(reader, *entry.codecPrivate, &configuration, cancellation)) {
    return false;
  }
  const AacLcAdmission admission =
      parseAacLcAudioSpecificConfig(configuration);
  // See aacLcHeaderAdmitted above: this exact rule is also asked, ahead of the
  // cluster scan, by prepareMatroska's cheap pre-admission pass.
  if (!aacLcHeaderAdmitted(admission, entry, limits)) {
    return false;
  }
  const auto cookie = buildAacLcEsDescriptorCookie(*admission.configuration);
  if (!cookie) {
    return false;
  }
  const std::uint32_t sampleRate = admission.configuration->sampleRate;

  // AAC's CodecDelay is the encoder's priming, and it is honoured as an exact
  // head trim whenever it is a whole number of frames: 1024 (ffmpeg's native
  // encoder), 2048 (FDK) and 2112 (Apple, hence every iPhone capture) are all
  // real. A value that is not a rounded frame count, or one past the ceiling,
  // is priming this path cannot prove and falls back -- the same discipline
  // as the Opus CodecDelay == preSkip identity.
  //
  // AudioToolbox's AAC decoder swallows NOTHING of its own (measured: a
  // 283-packet track decodes to exactly 283 * 1024 frames), so the head trim
  // the pipeline owes is the whole CodecDelay. At that offset the decode
  // matches ffmpeg's own container-trimmed decode over every frame.
  if (entry.codecDelayNanoseconds >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  const auto codecDelayFrames = matroskaFramesFromNanoseconds(
      static_cast<std::int64_t>(entry.codecDelayNanoseconds), sampleRate,
      kAacLcMaximumCodecDelayFrames);
  if (!codecDelayFrames) {
    return false;
  }

  ParseOptions options = parserOptions(limits, constraints);
  OpusPacketGridProbe probe;
  probe.samplesPerAccessUnit = kAacLcSamplesPerAccessUnit;
  if (!probeAudioTailBlock(reader, clusters, options, entry.number,
                           cancellation, &probe)) {
    return false;
  }
  // Its first stamp counts to the tick: FFmpeg rounds an AAC track's to zero.
  const auto start = audioOrigin(reader, clusters, options, entry.number,
                                 sampleRate, timestampScaleNanoseconds, 0,
                                 cancellation);
  if (!start) {
    return false;
  }
  ExactAudioDuration exact;
  if (!exactAudioDurationFromTail(probe, *start, sampleRate,
                                  kAacLcSamplesPerAccessUnit,
                                  timestampScaleNanoseconds, *codecDelayFrames,
                                  0U, kMaximumOpusGridTickResidual, &exact,
                                  true)) {
    return false;
  }
  MediaTime origin;
  if (!exactPresentationOrigin(*start, *codecDelayFrames, sampleRate, &origin)) {
    return false;
  }

  AudioDescriptorFields fields;
  fields.codec = MediaCodec::Aac;
  fields.formatTag = mediaCodecFacts(MediaCodec::Aac).coreAudioFormatTag;
  fields.sampleRate = sampleRate;
  fields.channelCount = admission.configuration->channelCount;
  fields.samplesPerAccessUnit = kAacLcSamplesPerAccessUnit;
  fields.codecDelayFrames = *codecDelayFrames;
  fields.duration = exact.duration;
  fields.start = *start;
  fields.origin = origin;
  fields.magicCookie = cookie->view();
  fields.tailBlockKnown = true;
  fields.tailBlockOffset = probe.tailBlockOffset;
  fields.tailDiscardPaddingNanoseconds = probe.tailDiscardPaddingNanoseconds;
  fields.penultimateBlockOffset = probe.penultimateBlockOffset;
  fields.penultimateDiscardPaddingNanoseconds =
      probe.penultimateDiscardPaddingNanoseconds;
  fillAudioDescriptor(entry, *id, fields, result, runtime);
  return true;
}


[[nodiscard]] std::vector<TrackConstraint>
cursorConstraints(const AssetState& state, MediaTrackId selected) {
  std::vector<TrackConstraint> result = state.constraints;
  for (TrackConstraint& constraint : result) {
    constraint.selected = constraint.number == selected;
    if (constraint.selected) {
      constraint.maximumBlockBytes =
          (state.video && selected == state.video->id)
              ? state.limits.maximumVideoSampleBytes
              : state.limits.maximumAudioSampleBytes;
    }
  }
  return result;
}

// DiscardPadding is honoured for exactly one Block per file: the last Block of
// the selected audio track, whose offset and value were both proven at
// preparation -- or, for an AAC end trim longer than one access unit, the
// last two, both proven the same way. It is
// a PCM tail trim, so admitting it anywhere else -- or admitting a value the
// stated duration was not derived from -- would let decoded audio outrun the
// timeline the clock counts.
[[nodiscard]] bool blockFeaturesSupported(
    const CapturedBlockVisitor& block,
    const std::optional<TrackRuntime>& audio) noexcept {
  if (block.group.codecState || block.group.blockAdditionsPresent) {
    return false;
  }
  if (!block.group.discardPaddingNanoseconds) {
    return true;
  }
  if (!audio || !audio->audioTailBlockKnown ||
      block.header.trackNumber != audio->entry.number) {
    return false;
  }
  const std::uint64_t offset = block.header.containerEncoded.offset;
  const std::int64_t padding = *block.group.discardPaddingNanoseconds;
  return (offset == audio->audioTailBlockOffset &&
          padding == audio->audioTailDiscardPaddingNanoseconds) ||
         (audio->audioPenultimateDiscardPaddingNanoseconds != 0 &&
          offset == audio->audioPenultimateBlockOffset &&
          padding == audio->audioPenultimateDiscardPaddingNanoseconds);
}

// Element id of Cluster>Timestamp (Matroska calls it ClusterTimestamp; older
// specs called it Timecode). One byte, because the id's VINT marker makes 0xE7
// its whole encoding.
constexpr std::uint32_t kClusterTimestampElementId{0xE7};

// How far into a Cluster the harvest below will look for that Timestamp before
// it gives up and asks for the whole-file scanClusterMetadata walk. Matroska
// requires the Timestamp to be present and muxers write it as the first or
// second child, so 16 is generous by an order of magnitude while still keeping
// the pass O(1) per Cluster.
constexpr std::size_t kMaximumClusterHeadElements{16};

// Fills in each known-size Cluster's Timestamp WITHOUT the whole-file walk.
//
// ParseOptions::scanClusterMetadata exists to collect exactly one fact per
// Cluster -- its Timestamp -- and it pays for that fact by abandoning the
// parser's O(1) skip-by-declared-size and reading an element header for EVERY
// SimpleBlock and BlockGroup in EVERY Cluster in the file. Each of those
// headers is four unbuffered pread(2) calls, because a header is a trust
// boundary. On a multi-gigabyte file that is millions of reads scattered
// across the whole file to recover a few thousand integers that sit in the
// first 100 bytes of their Clusters.
//
// So the authoritative pass runs with scanClusterMetadata OFF -- every
// known-size Cluster skipped in O(1), exactly as the cheap pre-admission probe
// does -- and this walks the bounded HEAD of each Cluster afterwards to read
// the one element that was skipped: roughly two orders of magnitude fewer
// reads, for byte-identical values.
//
// It reads through readElementHeader(), the parser's own trust boundary, so no
// structure is trusted that the parser would not have trusted; the difference
// is only how many elements are visited. What the full walk additionally does
// -- charge every in-Cluster child against the element budget and prove its
// size at OPEN time -- is deliberately given up: those same headers are parsed
// and proven by the same parser when a cursor actually reads them, and nothing
// downstream trusts a Block header it has not itself parsed.
//
// Returns false if any Cluster's Timestamp is not in its bounded head. The
// caller then falls back to the full scanClusterMetadata walk, so a file this
// cannot serve is still prepared rather than refused.
[[nodiscard]] bool harvestClusterTimestamps(
    SeekableByteReader& reader, std::vector<Cluster>& clusters,
    CancellationToken cancellation) noexcept {
  for (Cluster& cluster : clusters) {
    // An unknown-size Cluster is walked by the parser whatever this option
    // says (it has to find the terminator), so it already carries its
    // Timestamp and must not be re-read.
    if (cluster.timestamp) {
      continue;
    }
    if (cancellation.cancelled()) {
      return false;
    }
    const std::uint64_t end = cluster.data.offset + cluster.data.size;
    if (end < cluster.data.offset) {
      return false;
    }
    std::uint64_t position = cluster.data.offset;
    bool found = false;
    for (std::size_t step = 0;
         step < kMaximumClusterHeadElements && position < end; ++step) {
      const ElementHeaderOutcome child =
          readElementHeader(reader, position, end, cancellation);
      if (!child.outcome.ok() || !child.header) {
        return false;
      }
      if (child.header->id == kClusterTimestampElementId) {
        if (child.header->data.size > 8) {
          return false;
        }
        const auto width = static_cast<std::size_t>(child.header->data.size);
        std::byte encoded[8]{};
        if (width != 0 &&
            !reader.readAt(child.header->data.offset,
                           std::span<std::byte>(encoded, width))) {
          return false;
        }
        // EBML unsigned integer: big endian, zero width means zero.
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < width; ++index) {
          value = (value << 8) | std::to_integer<std::uint64_t>(encoded[index]);
        }
        cluster.timestamp = value;
        found = true;
        break;
      }
      const std::uint64_t next =
          child.header->data.offset + child.header->data.size;
      if (next <= position) {
        return false;
      }
      position = next;
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool clusterRangeValid(
    const Cluster& cluster, MatroskaClusterIndexEntry* output) noexcept {
  if (!cluster.timestamp || cluster.encoded.size > kMaximumMatroskaClusterBytes ||
      cluster.encoded.size > std::numeric_limits<std::uint32_t>::max() ||
      cluster.data.offset < cluster.encoded.offset ||
      cluster.data.offset - cluster.encoded.offset >
          std::numeric_limits<std::uint16_t>::max() ||
      cluster.data.size > cluster.encoded.size -
                              (cluster.data.offset - cluster.encoded.offset)) {
    return false;
  }
  output->encodedOffset = cluster.encoded.offset;
  output->timestampTick = *cluster.timestamp;
  output->encodedSize = static_cast<std::uint32_t>(cluster.encoded.size);
  output->dataOffsetDelta = static_cast<std::uint16_t>(
      cluster.data.offset - cluster.encoded.offset);
  output->flags = cluster.unknownSize ? 1U : 0U;
  return true;
}

[[nodiscard]] std::optional<std::uint32_t>
findCluster(const std::vector<MatroskaClusterIndexEntry>& clusters,
            std::uint64_t encodedOffset) noexcept {
  const auto found = std::lower_bound(
      clusters.begin(), clusters.end(), encodedOffset,
      [](const MatroskaClusterIndexEntry& entry, std::uint64_t value) {
        return entry.encodedOffset < value;
      });
  if (found == clusters.end() || found->encodedOffset != encodedOffset) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(found - clusters.begin());
}

struct ScanResult {
  MediaRefusalClass error{MediaRefusalClass::None};
  std::optional<CapturedBlockVisitor> block;
  std::uint32_t clusterIndex{0};
};

template <typename Predicate>
[[nodiscard]] ScanResult scanTrack(
    const AssetState& state, MediaTrackId track, std::uint32_t firstCluster,
    std::uint32_t maximumClusters, Predicate&& predicate,
    CancellationToken cancellation, const bool* stop = nullptr) {
  ScanResult result;
  std::vector<TrackConstraint> constraints = cursorConstraints(state, track);
  ParseOptions options = parserOptions(state.limits, constraints);
  CapturedBlockVisitor visitor;
  const std::size_t end = std::min<std::size_t>(
      state.clusters.size(), static_cast<std::size_t>(firstCluster) + maximumClusters);
  for (std::size_t clusterIndex = firstCluster; clusterIndex < end;
       ++clusterIndex) {
    if (cancellation.cancelled()) {
      result.error = MediaRefusalClass::Cancelled;
      return result;
    }
    const ByteRange data = state.clusters[clusterIndex].dataRange();
    auto cursor = beginClusterChildCursor(*state.reader, data, options);
    if (!cursor) {
      result.error = MediaRefusalClass::InvalidContainer;
      return result;
    }
    while (!cursor->done()) {
      visitor.reset();
      const ParseOutcome outcome = parseClusterChildAt(
          *state.reader, *cursor, visitor, options, cancellation);
      if (!outcome.ok()) {
        result.error = parseError(outcome);
        return result;
      }
      if (visitor.emitted && predicate(
                                 static_cast<std::uint32_t>(clusterIndex),
                                 visitor)) {
        result.block = visitor;
        result.clusterIndex = static_cast<std::uint32_t>(clusterIndex);
        return result;
      }
      if (stop && *stop) return result;
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// The scanned random access index that repairs unusable Cues.
// ---------------------------------------------------------------------------

struct ScannedCueIndexOutcome {
  MediaSourceOpenStatus status{MediaSourceOpenStatus::Ready};
  MediaRefusalClass error{MediaRefusalClass::None};
  const char* message{""};
};

// Rebuilds the selected-video index from the container's own skeleton when the
// file's Cues cannot serve as one.
//
// A Cues element is OPTIONAL, and so is the CueRelativePosition inside it. Live
// muxes exercise both freedoms: GStreamer's matroskamux writes CuePoints with
// no CueRelativePosition, an interrupted capture writes none at all, and OBS
// writes them for one track. In every such case the random access points still
// exist and are still discoverable, because a Cluster states its timestamp and
// every Block header states its track, its offset from that timestamp, and
// whether it is a keyframe. Walking those headers rebuilds exactly the index
// Cues would have carried -- from the bytes rather than from a muxer's promise.
//
// This reads ELEMENT HEADERS only. Frame payloads are described by FrameRange
// offsets the visitor never dereferences, so the pass touches the container's
// skeleton and not its frame payloads. Blocks of unselected tracks are skipped
// by offset arithmetic without a read at all.
//
// Bounded three ways, all derived in matroska_demuxer.hpp: entries are capped
// at kMaximumMatroskaCues, 1 MiB,
// decimated to one per kMatroskaScannedCueSpacingNanoseconds so that cap spans
// 18.2 hours, and each entry's Block offset is relative to a Cluster already
// capped inside 32 bits.
[[nodiscard]] ScannedCueIndexOutcome buildScannedVideoCueIndex(
    const AssetState& state, MediaTrackId track,
    std::vector<MatroskaCueIndexEntry>* out, CancellationToken cancellation) {
  out->clear();
  // Decimation in the container's own tick units. A timescale coarser than the
  // spacing floors to zero ticks, which would decimate nothing; one tick is
  // then the finest spacing that still keeps the index strictly increasing.
  const std::uint64_t spacingTicks = std::max<std::uint64_t>(
      1U, kMatroskaScannedCueSpacingNanoseconds /
              std::max<std::uint64_t>(1U, state.timestampScaleNanoseconds));
  std::vector<TrackConstraint> constraints = cursorConstraints(state, track);
  ParseOptions options = parserOptions(state.limits, constraints);
  CapturedBlockVisitor visitor;
  bool seeded = false;
  std::uint64_t lastTick = 0;
  for (std::size_t clusterIndex = 0; clusterIndex < state.clusters.size();
       ++clusterIndex) {
    if (cancellation.cancelled()) {
      return {MediaSourceOpenStatus::Cancelled, MediaRefusalClass::Cancelled,
              "the Cluster scan was cancelled"};
    }
    const ByteRange data = state.clusters[clusterIndex].dataRange();
    auto cursor = beginClusterChildCursor(*state.reader, data, options);
    if (!cursor) {
      return {MediaSourceOpenStatus::Failed, MediaRefusalClass::InvalidContainer,
              "a Cluster data range could not be walked"};
    }
    while (!cursor->done()) {
      visitor.reset();
      const ParseOutcome outcome = parseClusterChildAt(
          *state.reader, *cursor, visitor, options, cancellation);
      if (!outcome.ok()) {
        const MediaRefusalClass error = parseError(outcome);
        return {error == MediaRefusalClass::Cancelled
                    ? MediaSourceOpenStatus::Cancelled
                    : MediaSourceOpenStatus::Failed,
                error, "a Cluster Block header could not be parsed"};
      }
      if (!visitor.emitted || visitor.header.trackNumber != track) {
        continue;
      }
      // The same codec-agnostic random access rule the cursor and the Cue
      // commit proof already apply, so a scanned entry is admissible exactly
      // where a Cue-derived one is.
      if (!(visitor.header.simpleBlock ? visitor.header.keyFrame
                                       : visitor.referenceCount == 0)) {
        continue;
      }
      const auto tick = signedBlockTick(state.clusters[clusterIndex].timestampTick,
                                        visitor.header.relativeTimestamp);
      if (!tick || *tick < 0) {
        continue;
      }
      const auto ticks = static_cast<std::uint64_t>(*tick);
      if (seeded && ticks < lastTick + spacingTicks) {
        continue;
      }
      const std::uint64_t offset = visitor.header.containerEncoded.offset;
      if (offset < data.offset ||
          offset - data.offset > std::numeric_limits<std::uint32_t>::max()) {
        continue;
      }
      if (out->size() >= kMaximumMatroskaCues) {
        return {MediaSourceOpenStatus::Unsupported, MediaRefusalClass::IndexLimit,
                "the scanned random access index is over its bounded budget"};
      }
      out->push_back({ticks, static_cast<std::uint32_t>(clusterIndex),
                      static_cast<std::uint32_t>(offset - data.offset)});
      lastTick = ticks;
      seeded = true;
    }
  }
  return {};
}

}  // namespace

struct MatroskaPreparedAsset::Impl {
  explicit Impl(std::shared_ptr<AssetState> value) : state(std::move(value)) {}
  std::shared_ptr<AssetState> state;
};

struct MatroskaCursor::Impl {
  std::shared_ptr<const AssetState> state;
  MediaTrackId track{0};
  bool video{false};
  std::uint32_t clusterIndex{0};
  std::uint64_t startBlockOffset{0};
  std::uint16_t startFrameIndex{0};
  std::uint64_t expectedAudioOrdinal{0};
  codec::AacImplicitSbrCheck aacSbrCheck;
  bool aacSbrCheckArmed{false};
  // SeekingStart skips Blocks before the plan's start Block; Ended is final.
  // A failed or cancelled read is not a phase: it leaves the position
  // untouched, and the caller decides whether to read again.
  enum class Phase : std::uint8_t { SeekingStart, Streaming, Ended };
  Phase phase{Phase::SeekingStart};
  std::vector<TrackConstraint> constraints;
  ParseOptions options;
  std::optional<ClusterChildCursor> clusterCursor;
  // THE ONE-BLOCK LOOKAHEAD.
  //
  // A video Block carries no duration of its own unless its BlockGroup holds a
  // BlockDuration, and a track carries none unless its TrackEntry holds a
  // DefaultDuration. GStreamer's matroskamux writes NEITHER for a
  // variable-frame-rate capture, and such a file plays from its origin fine
  // but cannot serve an Accurate seek: matroskaAccurateVideoDecodeOnly()
  // refuses a sample whose interval is not exact and positive.
  //
  // The next Block's timestamp is the missing bound, so one sample is held
  // back and released once its successor has been parsed. This DEFERS work,
  // it never repeats it: `pending` owns the already-parsed successor, so every
  // Block is still parsed exactly once and the cursor's structural read
  // budget is unchanged.
  std::optional<MatroskaCompressedSample> pending;
  // The last duration this cursor derived, used for the final frame of a
  // durationless track -- see readNext().
  MediaTime lastVideoDuration{};
  // One workspace per cursor, so the 4 KiB frame array is zero-filled once per
  // generation instead of once per sample, while keeping its member
  // initialiser so no indeterminate values reach a public record.
  CapturedBlockVisitor visitor;
};

MatroskaCursor::MatroskaCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
MatroskaCursor::~MatroskaCursor() = default;
MatroskaCursor::MatroskaCursor(MatroskaCursor&&) noexcept = default;
MatroskaCursor& MatroskaCursor::operator=(MatroskaCursor&&) noexcept = default;

// One Block in, one sample out: the STEP. readNext() below is the policy that
// may hold one step back in order to bound a durationless video frame by its
// successor.
MatroskaCursorReadResult
MatroskaCursor::readNextRaw(CancellationToken cancellation) noexcept {
  try {
    if (impl_ == nullptr || impl_->state == nullptr) {
      return MatroskaCursorFailure{MediaRefusalClass::InvalidRequest,
                                   "cursor is not initialized"};
    }
    if (impl_->phase == Impl::Phase::Ended) {
      return MatroskaCursorEnd{};
    }
    if (cancellation.cancelled()) {
      return MatroskaCursorCancelled{};
    }
    const AssetState& state = *impl_->state;
    if (!state.unchanged()) {
      return MatroskaCursorFailure{MediaRefusalClass::FileChanged,
                                   "Matroska file changed"};
    }

    CapturedBlockVisitor& visitor = impl_->visitor;
    while (impl_->clusterIndex < state.clusters.size()) {
      if (!impl_->clusterCursor) {
        auto clusterCursor = beginClusterChildCursor(
            *state.reader, state.clusters[impl_->clusterIndex].dataRange(),
            impl_->options);
        if (!clusterCursor) {
          return MatroskaCursorFailure{MediaRefusalClass::InvalidContainer,
                                       "invalid Cluster data range"};
        }
        impl_->clusterCursor.emplace(std::move(*clusterCursor));
      }
      while (!impl_->clusterCursor->done()) {
        visitor.reset();
        const ParseOutcome outcome = parseClusterChildAt(
            *state.reader, *impl_->clusterCursor, visitor, impl_->options,
            cancellation);
        if (!outcome.ok()) {
          const MediaRefusalClass error = parseError(outcome);
          if (error == MediaRefusalClass::Cancelled) {
            return MatroskaCursorCancelled{};
          }
          return MatroskaCursorFailure{error, "Cluster child parse failed"};
        }
        if (!visitor.emitted) {
          continue;
        }
        if (impl_->phase == Impl::Phase::SeekingStart) {
          if (visitor.header.containerEncoded.offset < impl_->startBlockOffset) {
            continue;
          }
          if (visitor.header.containerEncoded.offset != impl_->startBlockOffset) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidCue,
                                         "generation block was not found"};
          }
          impl_->phase = Impl::Phase::Streaming;
        }
        if (!blockFeaturesSupported(visitor, state.audio)) {
          return MatroskaCursorFailure{MediaRefusalClass::UnsupportedTrack,
                                       "unsupported BlockGroup feature"};
        }
        const auto tick = signedBlockTick(
            state.clusters[impl_->clusterIndex].timestampTick,
            visitor.header.relativeTimestamp);
        if (!tick) {
          return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                       "block timestamp overflow"};
        }

        MatroskaCompressedSample sample;
        sample.track = impl_->track;
        sample.kind = impl_->video ? MediaSampleKind::EncodedVideo
                                   : MediaSampleKind::EncodedAudio;
        sample.invisible = visitor.header.invisible;
        sample.discardable = visitor.header.discardable;
        if (impl_->video) {
          if (visitor.frameCount != 1 || visitor.header.lacing != Lacing::None) {
            return MatroskaCursorFailure{MediaRefusalClass::UnsupportedTrack,
                                         "video lacing is not supported"};
          }
          sample.frames[0] = visitor.frames[0];
          sample.frameCount = 1;
          sample.aggregateBytes =
              static_cast<std::size_t>(visitor.frames[0].bytes.size);
          const auto presentation =
              timeFromSignedTick(*tick, state.timestampScaleNanoseconds);
          if (!presentation || presentation->value < 0) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "invalid video presentation time"};
          }
          sample.presentationTime = *presentation;
          sample.keyFrame = visitor.header.simpleBlock
                                ? visitor.header.keyFrame
                                : visitor.referenceCount == 0;
          if (visitor.group.duration) {
            const auto duration = timeFromSignedTick(
                static_cast<std::int64_t>(*visitor.group.duration),
                state.timestampScaleNanoseconds);
            if (!duration) {
              return MatroskaCursorFailure{
                  MediaRefusalClass::InvalidTimeline,
                  "invalid BlockDuration"};
            }
            sample.duration = *duration;
          } else if (state.video &&
                     state.video->entry.defaultDurationNanoseconds) {
            const auto duration = timeFromNanosecondsUnsigned(
                *state.video->entry.defaultDurationNanoseconds);
            if (!duration) {
              return MatroskaCursorFailure{
                  MediaRefusalClass::InvalidTimeline,
                  "invalid DefaultDuration"};
            }
            sample.duration = *duration;
          }
        } else {
          if (!state.audio || visitor.referenceCount != 0 ||
              visitor.frameCount == 0 ||
              visitor.frameCount > state.limits.maximumAudioSampleCount) {
            return MatroskaCursorFailure{MediaRefusalClass::UnsupportedTrack,
                                         "invalid audio Block"};
          }
          const std::uint32_t samplesPerAccessUnit =
              state.audio->audioSamplesPerAccessUnit;
          const bool softwareAudio = softwareAudioCodec(state.audio->codec);
          const AudioPacketTimeline* timeline =
              state.audio->audioPacketTimeline.get();
          const bool wholeDiscardTail =
              state.audio->audioPenultimateDiscardPaddingNanoseconds != 0 &&
              visitor.header.containerEncoded.offset ==
                  state.audio->audioTailBlockOffset;
          const auto projection = timeline
              ? timeline->project(visitor.header.containerEncoded.offset)
              : wholeDiscardTail
              ? std::optional<AacTickGridProjection>(AacTickGridProjection{impl_->expectedAudioOrdinal})
              : softwareAudio
              ? (softwareAudioTickAdmitted(*tick, impl_->expectedAudioOrdinal, samplesPerAccessUnit,
                                   state.timestampScaleNanoseconds)
                  ? std::optional<AacTickGridProjection>(AacTickGridProjection{impl_->expectedAudioOrdinal})
                  : std::nullopt)
              : nearestAudioPacketForMatroskaTick(*tick - state.audio->audioOriginTick, MediaTime{0, 1}, state.audio->audioSampleRate,
                  state.timestampScaleNanoseconds, samplesPerAccessUnit);
          if (!aacProjectionOnGrid(projection,
                                   state.audio->audioTickResidualTolerance)) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "audio Block is off the exact AU grid"};
          }
          // Opus packets carry their own duration in the TOC byte. A track
          // that changes packet duration mid-stream would silently desync the
          // ordinal grid the timestamps are rebuilt from, so every emitted
          // packet is re-proved against the duration admission recorded.
          if (state.audio->codec == MediaCodec::Opus) {
            for (std::uint16_t index = 0; index < visitor.frameCount; ++index) {
              std::array<std::byte, 2> toc{};
              const ByteRange frame = visitor.frames[index].bytes;
              const auto amount = static_cast<std::size_t>(
                  std::min<std::uint64_t>(frame.size, toc.size()));
              if (amount == 0 ||
                  !state.reader->readAt(
                      frame.offset, std::span<std::byte>(toc).first(amount))) {
                return MatroskaCursorFailure{MediaRefusalClass::Io,
                                             "Opus packet TOC is unreadable"};
              }
              const auto frames = opusPacketFrameCount(
                  std::span<const std::byte>(toc).first(amount));
              if (!frames || *frames != samplesPerAccessUnit) {
                return MatroskaCursorFailure{
                    MediaRefusalClass::UnsupportedTrack,
                    "Opus packet duration is not constant"};
              }
            }
          }
          // A_AAC's CodecPrivate cannot say whether SBR rides implicitly in
          // the access units; the first ones each cursor emits are scanned.
          if (state.audio->codec == MediaCodec::Aac) {
            if (!impl_->aacSbrCheckArmed) {
              impl_->aacSbrCheckArmed = true;
              const auto config = codec::aacLcAudioSpecificConfig(
                  state.audio->audioSampleRate,
                  state.audio->entry.audio ? state.audio->entry.audio->channels : 0U);
              impl_->aacSbrCheck.reset(
                  config ? std::span<const std::byte>(*config) : std::span<const std::byte>{},
                  state.audio->audioSampleRate);
            }
            std::vector<std::byte> unit;
            for (std::uint16_t index = 0;
                 index < visitor.frameCount && impl_->aacSbrCheck.pending();
                 ++index) {
              const ByteRange frame = visitor.frames[index].bytes;
              if (frame.size > state.limits.maximumAudioSampleBytes) {
                return MatroskaCursorFailure{MediaRefusalClass::UnsupportedTrack,
                                             "AAC access unit exceeds native bounds"};
              }
              unit.resize(static_cast<std::size_t>(frame.size));
              if (!state.reader->readAt(frame.offset, unit)) {
                return MatroskaCursorFailure{MediaRefusalClass::Io,
                                             "AAC access unit is unreadable"};
              }
              if (const char* refusal = impl_->aacSbrCheck.add(unit)) {
                return MatroskaCursorFailure{MediaRefusalClass::UnsupportedTrack,
                                             refusal};
              }
            }
          }
          // AC-3, E-AC-3 and MP3 restate every stream parameter in each frame
          // header rather than in a CodecPrivate, so the same argument applies
          // with more force than it does for Opus: nothing but the header
          // would reveal a mid-stream change of sample rate or channel mode,
          // and either one silently desyncs the ordinal grid the timestamps
          // are rebuilt from. Each emitted frame is re-proved against the
          // admission.
          if (state.audio->codec == MediaCodec::Ac3 ||
              state.audio->codec == MediaCodec::Eac3 ||
              state.audio->codec == MediaCodec::Mp3) {
            const bool mpeg = state.audio->codec == MediaCodec::Mp3;
            const bool enhanced = state.audio->codec == MediaCodec::Eac3;
            Ac3Configuration ac3Configuration;
            ac3Configuration.sampleRate = state.audio->audioSampleRate;
            ac3Configuration.channelCount = static_cast<std::uint8_t>(
                state.audio->entry.audio ? state.audio->entry.audio->channels
                                         : 0U);
            ac3Configuration.samplesPerAccessUnit = samplesPerAccessUnit;
            ac3Configuration.enhanced = enhanced;
            MpegAudioConfiguration mpegConfiguration;
            mpegConfiguration.sampleRate = ac3Configuration.sampleRate;
            mpegConfiguration.channelCount = ac3Configuration.channelCount;
            mpegConfiguration.samplesPerAccessUnit = samplesPerAccessUnit;
            for (std::uint16_t index = 0; index < visitor.frameCount; ++index) {
              std::array<std::byte, kAc3MinimumSyncframeBytes> header{};
              const ByteRange frame = visitor.frames[index].bytes;
              const auto amount = static_cast<std::size_t>(
                  std::min<std::uint64_t>(frame.size, header.size()));
              if (amount == 0 ||
                  !state.reader->readAt(
                      frame.offset,
                      std::span<std::byte>(header).first(amount))) {
                return MatroskaCursorFailure{MediaRefusalClass::Io,
                                             "audio frame header is unreadable"};
              }
              const std::span<const std::byte> bytes =
                  std::span<const std::byte>(header).first(amount);
              const bool matched =
                  mpeg ? mpegAudioFrameMatches(bytes, frame.size,
                                               mpegConfiguration)
                       : ac3SyncframeMatches(bytes, frame.size,
                                             ac3Configuration, enhanced);
              if (!matched) {
                return MatroskaCursorFailure{
                    MediaRefusalClass::UnsupportedTrack,
                    "audio frame header does not match the admitted stream"};
              }
            }
          }
          if (softwareAudio) {
            for (unsigned index = 0; index < visitor.frameCount; ++index) {
              const auto range = visitor.frames[index].bytes;
              std::array<std::byte, 32> header{};
              const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(range.size, header.size()));
              if (!state.reader->readAt(range.offset, std::span(header).first(size)))
                return MatroskaCursorFailure{MediaRefusalClass::Io, "SoftwareAudioPacketUnreadable"};
              const auto facts = inspectSoftwareAudioPacket(state.audio->codec, std::span(header).first(size), range.size);
              const auto ordinal = impl_->expectedAudioOrdinal + index;
              if (!facts || facts->frames != samplesPerAccessUnit || (!ordinal && !facts->majorSync) ||
                  (state.audio->codec != MediaCodec::Dts &&
                   facts->inputTiming != std::uint16_t(state.audio->audioMinorSyncOrigin + ordinal * samplesPerAccessUnit)))
                return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline, "SoftwareAudioPacketOrdinalMismatch"};
            }
          }
          std::uint16_t firstFrame = 0;
          if (visitor.header.containerEncoded.offset == impl_->startBlockOffset) {
            firstFrame = impl_->startFrameIndex;
          }
          if (firstFrame >= visitor.frameCount ||
              projection->accessUnitOrdinal + firstFrame !=
                  impl_->expectedAudioOrdinal) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "audio ordinal discontinuity"};
          }
          std::size_t bytes = 0;
          for (std::uint16_t index = firstFrame; index < visitor.frameCount;
               ++index) {
            const std::uint64_t frameBytes = visitor.frames[index].bytes.size;
            if (frameBytes > state.limits.maximumAudioSampleBytes ||
                bytes > state.limits.maximumAudioSampleBytes - frameBytes) {
              return MatroskaCursorFailure{MediaRefusalClass::SampleLimit,
                                           "audio sample exceeds byte cap"};
            }
            sample.frames[sample.frameCount++] = visitor.frames[index];
            bytes += static_cast<std::size_t>(frameBytes);
          }
          sample.aggregateBytes = bytes;
          const std::uint64_t ordinal = impl_->expectedAudioOrdinal;
          if (timeline != nullptr &&
              ordinal + sample.frameCount >= timeline->starts.size()) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "audio packet outside its timeline"};
          }
          const auto presentation = timeline
              ? mediaTimeFromTicks(timeline->starts[ordinal],
                                   state.audio->audioSampleRate)
              : audioPacketGridTime(
                    {state.audio->audioPresentationOrigin, ordinal,
                     state.audio->audioSampleRate, samplesPerAccessUnit});
          const auto duration = timeFromNanosecondsUnsigned(
              (static_cast<std::uint64_t>(sample.frameCount) *
               samplesPerAccessUnit * UINT64_C(1'000'000'000)) /
              state.audio->audioSampleRate);
          if (!presentation) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "audio presentation overflow"};
          }
          sample.presentationTime = *presentation;
          std::uint64_t frameCount =
              static_cast<std::uint64_t>(sample.frameCount) * samplesPerAccessUnit;
          if (timeline != nullptr) {
            for (std::uint16_t index = 0; index < sample.frameCount; ++index) {
              sample.audioPacketFrames[index] = static_cast<std::uint16_t>(
                  timeline->starts[ordinal + index + 1U] -
                  timeline->starts[ordinal + index]);
            }
            frameCount = static_cast<std::uint64_t>(
                timeline->starts[ordinal + sample.frameCount] -
                timeline->starts[ordinal]);
          }
          if (state.audio->codec == MediaCodec::Pcm) {
            const auto* descriptor = findMediaTrack(*state.descriptor, state.audio->id);
            if (!descriptor || !descriptor->audio || descriptor->audio->bytesPerFrame == 0 ||
                bytes % descriptor->audio->bytesPerFrame != 0) {
              return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline, "PCM block is not frame aligned"};
            }
            frameCount = bytes / descriptor->audio->bytesPerFrame;
          }
          const auto exactDuration =
              mediaTimeFromTicks(frameCount, state.audio->audioSampleRate);
          if (!duration || !exactDuration) {
            return MatroskaCursorFailure{MediaRefusalClass::InvalidTimeline,
                                         "audio duration overflow"};
          }
          sample.duration = *exactDuration;
          impl_->expectedAudioOrdinal += sample.frameCount;
        }
        return sample;
      }
      impl_->clusterCursor.reset();
      ++impl_->clusterIndex;
    }
    impl_->phase = Impl::Phase::Ended;
    return MatroskaCursorEnd{};
  } catch (...) {
    return MatroskaCursorFailure{MediaRefusalClass::Io,
                                 "cursor allocation failed"};
  }
}

MatroskaCursorReadResult
MatroskaCursor::readNext(CancellationToken cancellation) noexcept {
  if (impl_ == nullptr) {
    return MatroskaCursorFailure{MediaRefusalClass::InvalidRequest,
                                 "cursor is not initialized"};
  }
  MatroskaCursorReadResult current;
  if (impl_->pending) {
    current = std::move(*impl_->pending);
    impl_->pending.reset();
  } else {
    current = readNextRaw(cancellation);
  }
  auto* sample = std::get_if<MatroskaCompressedSample>(&current);
  // Audio is untouched: its duration comes from the exact access-unit grid and
  // never from a container element, so it must never pay for a lookahead.
  if (sample == nullptr || sample->kind != MediaSampleKind::EncodedVideo) {
    return current;
  }
  if (sample->duration.valid()) {
    impl_->lastVideoDuration = sample->duration;
    return current;
  }

  // No BlockDuration and no DefaultDuration. Bound this frame by the next one.
  MatroskaCursorReadResult next = readNextRaw(cancellation);
  if (auto* nextSample = std::get_if<MatroskaCompressedSample>(&next)) {
    // Exact rational difference; the same checked arithmetic the rest of this
    // demuxer uses, so a nanosecond-timescale delta cannot round.
    const auto delta =
        subtractMediaTime(nextSample->presentationTime,
                            sample->presentationTime);
    // A non-positive delta is a non-monotonic or duplicated timestamp, and
    // this cursor may not invent a duration for it. The frame keeps its absent
    // duration and the Accurate-seek path names its own refusal.
    //
    // THE LIMIT OF THIS TECHNIQUE, stated so it is not mistaken for general:
    // Blocks are emitted in STORAGE order, which equals presentation order
    // only when the stream carries no reordered frames. On a B-frame stream
    // the successor's timestamp routinely precedes this one's (packet deltas
    // alternate sign), so this branch declines and such a stream gains nothing. That is the right
    // outcome rather than a gap: a correct duration for reordered material
    // needs the reorder window, not the next Block. The target case, a
    // screencast/VFR capture from matroskamux, is IPPP with no reordering,
    // and that is where this pays.
    if (delta && delta->value > 0) {
      sample->duration = *delta;
      impl_->lastVideoDuration = *delta;
    }
    impl_->pending = std::move(*nextSample);
    return current;
  }
  if (std::holds_alternative<MatroskaCursorEnd>(next)) {
    // THE LAST-FRAME RULE. There is no successor to measure against, so the
    // final frame of a durationless track is given the last duration this
    // cursor actually derived from this file -- for VFR material that is the
    // preceding inter-frame delta, which is bounded by construction because it
    // came from two real timestamps in this same file.
    //
    // When there is no such duration (a single-frame track), the frame keeps
    // NO duration rather than a fabricated one. Inventing a number for a file
    // that has told us nothing is worse than the honest refusal downstream.
    if (impl_->lastVideoDuration.valid()) {
      sample->duration = impl_->lastVideoDuration;
    }
    return current;
  }
  // A failure or cancellation while looking ahead is returned now, and the
  // held sample goes back to `pending` so a later read resumes with it rather
  // than skipping it.
  impl_->pending = std::move(*sample);
  return next;
}

MatroskaPreparedAsset::MatroskaPreparedAsset(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
MatroskaPreparedAsset::~MatroskaPreparedAsset() = default;

const std::filesystem::path& MatroskaPreparedAsset::path() const noexcept {
  return impl_->state->path;
}
const std::shared_ptr<const MediaSourceDescriptor>&
MatroskaPreparedAsset::descriptor() const noexcept {
  return impl_->state->descriptor;
}
const MediaSourceLimits& MatroskaPreparedAsset::limits() const noexcept {
  return impl_->state->limits;
}
std::uint64_t
MatroskaPreparedAsset::timestampScaleNanoseconds() const noexcept {
  return impl_->state->timestampScaleNanoseconds;
}
std::span<const MatroskaClusterIndexEntry>
MatroskaPreparedAsset::clusters() const noexcept {
  return impl_->state->clusters;
}
std::span<const MatroskaCueIndexEntry>
MatroskaPreparedAsset::cues() const noexcept {
  return impl_->state->cues;
}

MatroskaPlanOutcome MatroskaPreparedAsset::planGeneration(
    MediaTime target, MediaSeekMode mode,
    CancellationToken cancellation) const noexcept {
  MatroskaPlanOutcome outcome;
  try {
    const AssetState& state = *impl_->state;
    if (!target.valid() || target.value < 0 || !state.unchanged()) {
      outcome.error = state.unchanged() ? MediaRefusalClass::InvalidTimeline
                                        : MediaRefusalClass::FileChanged;
      outcome.message = "invalid target or changed file";
      return outcome;
    }
    if (cancellation.cancelled()) {
      outcome.status = MediaSourceOpenStatus::Cancelled;
      outcome.error = MediaRefusalClass::Cancelled;
      return outcome;
    }
    const auto beforeEnd = compareMediaTime(target, state.descriptor->duration);
    if (!beforeEnd || *beforeEnd != MediaTimeOrder::Less) {
      outcome.error = MediaRefusalClass::InvalidTimeline;
      outcome.message = "target is outside the finite duration";
      return outcome;
    }
    // The Cue index is strictly increasing in tick (enforced at preparation)
    // and timeFromSignedTick is monotone in tick, so "this Cue starts at or
    // before the target" is a monotone predicate and the last index satisfying
    // it is a binary search rather than a scan. A linear scan would cost one
    // gcd reduction plus one exact rational compare per Cue *passed*, so its
    // price would grow with how far into the file the user seeks (hundreds of
    // times slower at the end of a 65,536-Cue index), paid on every seek and
    // every open that carries an initial position.
    //
    // Evaluating only O(log n) Cues loses no rejection: preparation's Cue-gap
    // check already converts every Cue tick through timeFromSignedTick and
    // fails closed on any that is not representable, so a prepared asset has
    // no unconvertible Cue left for this loop to find.
    MatroskaGenerationPlan plan;
    plan.requestedTarget = target;
    plan.mode = mode;
    // Seed cluster for the Block scans. With a video lane it is the Cue that
    // covers the target and doubles as the generation's decode start; without
    // one it is simply the last Cluster that starts at or before the target,
    // which the Cluster directory answers by the same binary search (Cluster
    // ticks are proven non-decreasing at preparation).
    std::size_t seedCluster = 0;
    if (state.video) {
      std::size_t cueIndex = 0;
      {
        std::size_t low = 0;
        std::size_t high = state.cues.size();
        while (low < high) {
          const std::size_t middle = low + (high - low) / 2U;
          const auto cueTime = timeFromSignedTick(
              static_cast<std::int64_t>(state.cues[middle].timestampTick),
              state.timestampScaleNanoseconds);
          if (!cueTime) {
            outcome.error = MediaRefusalClass::InvalidTimeline;
            return outcome;
          }
          const auto order = compareMediaTime(*cueTime, target);
          if (!order) {
            outcome.error = MediaRefusalClass::InvalidTimeline;
            return outcome;
          }
          if (*order == MediaTimeOrder::Greater) {
            high = middle;
          } else {
            cueIndex = middle;
            low = middle + 1U;
          }
        }
      }
      const MatroskaCueIndexEntry& cue = state.cues[cueIndex];
      plan.videoClusterIndex = cue.clusterIndex;
      plan.videoBlockOffset =
          state.clusters[cue.clusterIndex].dataRange().offset +
          cue.relativeBlockOffset;
      const auto decodeStart = timeFromSignedTick(
          static_cast<std::int64_t>(cue.timestampTick),
          state.timestampScaleNanoseconds);
      if (!decodeStart) {
        outcome.error = MediaRefusalClass::InvalidTimeline;
        return outcome;
      }
      plan.actualDecodeStart = *decodeStart;

      // The seek COMMIT PROOF for a video generation: the Cue must name a real
      // random access point, or the first submitted sample would reference
      // frames this generation never decoded.
      const ScanResult videoProof = scanTrack(
          state, state.video->id, cue.clusterIndex, 1,
          [&plan](std::uint32_t, const CapturedBlockVisitor& block) {
            return block.header.containerEncoded.offset == plan.videoBlockOffset;
          },
          cancellation);
      if (videoProof.error != MediaRefusalClass::None || !videoProof.block ||
          !(videoProof.block->header.simpleBlock
                ? videoProof.block->header.keyFrame
                : videoProof.block->referenceCount == 0)) {
        outcome.error = videoProof.error == MediaRefusalClass::None
                            ? MediaRefusalClass::InvalidCue
                            : videoProof.error;
        outcome.message = "Cue does not identify a video random access point";
        return outcome;
      }
      seedCluster = cue.clusterIndex;
    } else {
      if (!state.audio) {
        outcome.error = MediaRefusalClass::TrackSelection;
        outcome.message = "generation has neither a video nor an audio lane";
        return outcome;
      }
      std::size_t low = 0;
      std::size_t high = state.clusters.size();
      while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const auto clusterTime = timeFromSignedTick(
            static_cast<std::int64_t>(state.clusters[middle].timestampTick),
            state.timestampScaleNanoseconds);
        if (!clusterTime) {
          outcome.error = MediaRefusalClass::InvalidTimeline;
          return outcome;
        }
        const auto order = compareMediaTime(*clusterTime, target);
        if (!order) {
          outcome.error = MediaRefusalClass::InvalidTimeline;
          return outcome;
        }
        if (*order == MediaTimeOrder::Greater) {
          high = middle;
        } else {
          seedCluster = middle;
          low = middle + 1U;
        }
      }
    }

    if (state.audio) {
      std::optional<MediaTime> presentationStart;
      if (mode == MediaSeekMode::Accurate) {
        presentationStart =
            audioFrameAtOrAfter(target, state.audio->audioSampleRate);
      } else if (exactAudioFrameIndex(plan.actualDecodeStart,
                                      state.audio->audioSampleRate)) {
        presentationStart = plan.actualDecodeStart;
      }
      if (!presentationStart) {
        outcome.error = MediaRefusalClass::InvalidTimeline;
        outcome.message = "audio presentation floor is not representable";
        return outcome;
      }
      const auto pcmFrame = exactAudioFrameIndex(
          *presentationStart, state.audio->audioSampleRate);
      if (!pcmFrame || *pcmFrame < 0) {
        outcome.error = MediaRefusalClass::InvalidTimeline;
        return outcome;
      }
      const std::uint32_t samplesPerAccessUnit =
          state.audio->audioSamplesPerAccessUnit;
      const MediaTime presentationOrigin = state.audio->audioPresentationOrigin;
      const std::int64_t tickTolerance =
          state.audio->audioTickResidualTolerance;
      // Ordinal k spans media frames [k*S - offset, (k+1)*S - offset), so the
      // ordinal containing a media frame is (frame + offset) / S. The offset is
      // codec delay less where the track begins.
      const std::uint64_t desiredOrdinal = static_cast<std::uint64_t>(
          std::max<__int128>(0,__int128(*pcmFrame)+state.audio->audioGridOffsetFrames) /
          samplesPerAccessUnit);
      // Stage whole access units ahead of the first audible one. A decoder
      // reaches full precision only after a couple of frames, so a consumer
      // demands proof that the generation carries that preroll before it will
      // publish PCM. desiredOrdinal alone is the AU *containing* the audible
      // frame, which is never early enough to prove anything, so every
      // non-origin seek would be refused downstream. Opus states the warm-up
      // it needs as SeekPreRoll and gets that many access units instead.
      const std::uint64_t priming = state.audio->audioPrimingAccessUnits;
      // Software audio starts at the proven origin major sync; preroll is streamed.
      const bool softwareAudio = softwareAudioCodec(state.audio->codec);
      const AudioPacketTimeline* timeline =
          state.audio->audioPacketTimeline.get();
      // Packets of differing length are primed by frames: the packet holding
      // the frame audioPrimingFrames ahead of the target, at least two
      // packets back because none exceeds framesPerPacket.
      const auto primedOrdinal = timeline
          ? timeline->ordinalContaining(*pcmFrame - audioPrimingFrames(
                state.audio->codec, samplesPerAccessUnit))
          : std::optional<std::uint64_t>();
      std::uint64_t startOrdinal = softwareAudio ? 0 :
          timeline ? primedOrdinal.value_or(0) :
          desiredOrdinal >= priming ? desiredOrdinal - priming : 0;
      // decodeStart must name the first access unit the audio cursor actually
      // emits, which is startOrdinal -- not the first AU of the Block that
      // contains it. Naming the Block's first AU would disagree with the
      // cursor whenever the seek lands mid-Block.
      const auto ordinalTime = [&](std::uint64_t ordinal) {
        return timeline
            ? mediaTimeFromTicks(timeline->starts[ordinal],
                                 state.audio->audioSampleRate)
            : audioPacketGridTime({presentationOrigin, ordinal,
                                   state.audio->audioSampleRate,
                                   samplesPerAccessUnit});
      };
      // The first packet decodes to nothing, so with packets of differing
      // length the first decodable frame is where the second one starts. What a
      // late track decodes before its own start is the encoder's priming, and
      // silence as the rest of that span.
      const auto gridStart = ordinalTime(timeline ? 1U : 0U);
      auto mediaStart = gridStart ? firstDecodableAudioTime(*gridStart,
          state.audio->codec, samplesPerAccessUnit, state.audio->audioSampleRate)
          : std::nullopt;
      if (!mediaStart) { outcome.error = MediaRefusalClass::InvalidTimeline; return outcome; }
      const auto stated = mediaTimeFromTicks(state.audio->audioOriginFrame,
                                             state.audio->audioSampleRate);
      if (stated && compareMediaTime(*mediaStart, *stated) == MediaTimeOrder::Less) {
        mediaStart = *stated;
      }
      // A window that begins no later than the sound does is the track's own
      // beginning, so it begins there.
      if (const auto early = ordinalTime(startOrdinal);
          !early || compareMediaTime(*early, *mediaStart) != MediaTimeOrder::Greater) {
        startOrdinal = 0;
      }
      // One Cluster of backoff covers the priming access units, which are tens
      // of milliseconds against Clusters that are whole seconds long. An
      // audio-only generation backs off two, because its seed is the Cluster
      // containing the target rather than a Cue at or before it and it has no
      // video RAP to anchor the lower bound.
      const std::size_t backoff = state.video ? 1U : 2U;
      const std::size_t searchStart =
          softwareAudio ? 0 : (seedCluster > backoff ? seedCluster - backoff : 0);
      bool passedTarget = false;
      const ScanResult audioBlock = scanTrack(
          state, state.audio->id, static_cast<std::uint32_t>(searchStart),
          kMaximumMatroskaSeekClusters,
          [&state, &passedTarget, startOrdinal, samplesPerAccessUnit, tickTolerance, timeline](
              std::uint32_t clusterIndex, const CapturedBlockVisitor& block) {
            const auto tick = signedBlockTick(
                state.clusters[clusterIndex].timestampTick,
                block.header.relativeTimestamp);
            if (!tick) {
              passedTarget = true;
              return false;
            }
            const auto projection = timeline
                ? timeline->project(block.header.containerEncoded.offset)
                : nearestAudioPacketForMatroskaTick(
                      *tick - state.audio->audioOriginTick, MediaTime{0, 1}, state.audio->audioSampleRate,
                      state.timestampScaleNanoseconds, samplesPerAccessUnit);
            passedTarget = !aacProjectionOnGrid(projection,tickTolerance) ||
                           projection->accessUnitOrdinal > startOrdinal;
            return aacProjectionOnGrid(projection, tickTolerance) &&
                   projection->accessUnitOrdinal <= startOrdinal &&
                   startOrdinal < projection->accessUnitOrdinal +
                                      block.frameCount;
          },
          cancellation, &passedTarget);
      if (audioBlock.error != MediaRefusalClass::None || !audioBlock.block) {
        outcome.error = audioBlock.error == MediaRefusalClass::None
                            ? MediaRefusalClass::InvalidTimeline
                            : audioBlock.error;
        outcome.message = "audio access unit for seek target was not found";
        return outcome;
      }
      const auto audioTick = signedBlockTick(
          state.clusters[audioBlock.clusterIndex].timestampTick,
          audioBlock.block->header.relativeTimestamp);
      const auto projection = timeline
          ? timeline->project(audioBlock.block->header.containerEncoded.offset)
          : nearestAudioPacketForMatroskaTick(
                *audioTick - state.audio->audioOriginTick, MediaTime{0, 1}, state.audio->audioSampleRate,
                state.timestampScaleNanoseconds, samplesPerAccessUnit);
      plan.audioClusterIndex = audioBlock.clusterIndex;
      plan.audioBlockOffset = audioBlock.block->header.containerEncoded.offset;
      plan.audioFrameIndex = static_cast<std::uint16_t>(
          startOrdinal - projection->accessUnitOrdinal);
      plan.audioAccessUnitOrdinal = startOrdinal;
      const auto decode = ordinalTime(startOrdinal);
      if (!decode) {
        outcome.error = MediaRefusalClass::InvalidTimeline;
        return outcome;
      }
      plan.audioWindow = {*decode, *presentationStart, startOrdinal == 0};
      if (mediaStart->value > 0) {
        plan.audioWindow.mediaStart = *mediaStart;
        if (compareMediaTime(*mediaStart,plan.audioWindow.presentationStart)==MediaTimeOrder::Greater)
          plan.audioWindow.presentationStart = *mediaStart;
      }
      if (!state.video) {
        // With no video lane the generation's decode start IS the audio
        // window's, floored at the stream origin. Opus states a negative
        // presentation origin (the pre-skip), and the downstream timeline
        // contract requires 0 <= actualDecodeStart <= target; the audio window
        // keeps the exact signed value, which is where the pre-skip, or the
        // silence before a late start, is actually honoured.
        constexpr MediaTime kOrigin{0, 1};
        const auto againstOrigin = compareMediaTime(*decode, kOrigin);
        const auto againstTarget = compareMediaTime(*decode, target);
        if (!againstOrigin || !againstTarget) {
          outcome.error = MediaRefusalClass::InvalidTimeline;
          return outcome;
        }
        plan.actualDecodeStart =
            *againstOrigin == MediaTimeOrder::Less      ? kOrigin
            : *againstTarget == MediaTimeOrder::Greater ? target
                                                        : *decode;
      }
    }
    outcome.status = MediaSourceOpenStatus::Ready;
    outcome.error = MediaRefusalClass::None;
    outcome.plan = plan;
    return outcome;
  } catch (...) {
    outcome.error = MediaRefusalClass::Io;
    outcome.message = "generation planning allocation failed";
    return outcome;
  }
}

std::unique_ptr<MatroskaCursor> MatroskaPreparedAsset::makeVideoCursor(
    const MatroskaGenerationPlan& plan) const noexcept {
  if (!impl_->state->video) {
    return nullptr;
  }
  try {
    auto cursor = std::make_unique<MatroskaCursor::Impl>();
    cursor->state = impl_->state;
    cursor->track = impl_->state->video->id;
    cursor->video = true;
    cursor->clusterIndex = plan.videoClusterIndex;
    cursor->startBlockOffset = plan.videoBlockOffset;
    cursor->constraints = cursorConstraints(*impl_->state, cursor->track);
    cursor->options = parserOptions(impl_->state->limits, cursor->constraints);
    return std::unique_ptr<MatroskaCursor>(
        new MatroskaCursor(std::move(cursor)));
  } catch (...) {
    return nullptr;
  }
}

std::unique_ptr<MatroskaCursor> MatroskaPreparedAsset::makeAudioCursor(
    const MatroskaGenerationPlan& plan) const noexcept {
  if (!impl_->state->audio) {
    return nullptr;
  }
  try {
    auto cursor = std::make_unique<MatroskaCursor::Impl>();
    cursor->state = impl_->state;
    cursor->track = impl_->state->audio->id;
    cursor->video = false;
    cursor->clusterIndex = plan.audioClusterIndex;
    cursor->startBlockOffset = plan.audioBlockOffset;
    cursor->startFrameIndex = plan.audioFrameIndex;
    cursor->expectedAudioOrdinal = plan.audioAccessUnitOrdinal;
    cursor->constraints = cursorConstraints(*impl_->state, cursor->track);
    cursor->options = parserOptions(impl_->state->limits, cursor->constraints);
    return std::unique_ptr<MatroskaCursor>(
        new MatroskaCursor(std::move(cursor)));
  } catch (...) {
    return nullptr;
  }
}

bool MatroskaPreparedAsset::copyRanges(
    std::span<const FrameRange> ranges, std::span<std::byte> destination,
    CancellationToken cancellation, MediaRefusalClass* error) const noexcept {
  if (error != nullptr) {
    *error = MediaRefusalClass::None;
  }
  const AssetState& state = *impl_->state;
  if (!state.unchanged()) {
    if (error != nullptr) {
      *error = MediaRefusalClass::FileChanged;
    }
    return false;
  }
  std::size_t total = 0;
  for (const FrameRange frame : ranges) {
    if (frame.bytes.size > std::numeric_limits<std::size_t>::max() ||
        total > destination.size() -
                    std::min(destination.size(),
                             static_cast<std::size_t>(frame.bytes.size))) {
      if (error != nullptr) {
        *error = MediaRefusalClass::SampleLimit;
      }
      return false;
    }
    total += static_cast<std::size_t>(frame.bytes.size);
  }
  if (total != destination.size()) {
    if (error != nullptr) {
      *error = MediaRefusalClass::InvalidRequest;
    }
    return false;
  }
  std::size_t destinationOffset = 0;
  for (const FrameRange frame : ranges) {
    std::uint64_t sourceOffset = frame.bytes.offset;
    std::size_t remaining = static_cast<std::size_t>(frame.bytes.size);
    while (remaining != 0) {
      if (cancellation.cancelled()) {
        if (error != nullptr) {
          *error = MediaRefusalClass::Cancelled;
        }
        return false;
      }
      const std::size_t amount = std::min(kSequentialReadBytes, remaining);
      if (!state.reader->readAt(
              sourceOffset,
              destination.subspan(destinationOffset, amount))) {
        if (error != nullptr) {
          *error = state.reader->size() == state.readerSize
                       ? MediaRefusalClass::Io
                       : MediaRefusalClass::FileChanged;
        }
        return false;
      }
      sourceOffset += amount;
      destinationOffset += amount;
      remaining -= amount;
    }
  }
  // File identity brackets the whole copy rather than each 64 KiB chunk. The
  // destination is only ever reported complete when the retained identity held
  // from before the first read to after the last one, so a mid-copy
  // substitution is still caught here before this function returns true.
  // Checking per chunk would cost extra fstat calls per 64 KiB read and would
  // only make a doomed copy abandon sooner; it would never make a returned
  // buffer more trustworthy.
  if (!state.unchanged()) {
    if (error != nullptr) {
      *error = MediaRefusalClass::FileChanged;
    }
    return false;
  }
  // A cancellation raised by the final read must still be reported exactly;
  // the destination is only complete when the token never flipped.
  if (cancellation.cancelled()) {
    if (error != nullptr) {
      *error = MediaRefusalClass::Cancelled;
    }
    return false;
  }
  return true;
}

namespace {

// The track-selection envelope verdict, decided entirely from the Tracks
// header. std::nullopt means "nothing here refuses the file"; it never admits
// one on its own.
[[nodiscard]] std::optional<MatroskaPrepareOutcome> trackSelectionRefusal(
    std::span<const TrackEntry> tracks, const TrackEntry* video,
    const TrackEntry* audio, const MediaSourceOpenOptions& requested) {
  // A file that carries audio the native path cannot decode must fall back
  // as a WHOLE FILE, not prepare video-only. Preparing video-only here would
  // play a VP9+Opus WebM natively and completely silently, which is worse
  // than the mpv fallback in every way; mpv plays the same file with sound.
  // A file with no audio track at all is a different thing entirely and
  // stays admitted video-only, which is the correct silent-video path.
  const bool audioTrackPresent =
      !requested.selection.ignoreAudio &&
      std::any_of(tracks.begin(), tracks.end(), [](const TrackEntry& track) {
        return track.enabled && track.type == 2;
      });
  // The mirror of the rule above, for the audio-only route. A file that
  // carries video the native path cannot decode must still fall back as a
  // WHOLE FILE rather than prepare audio-only: playing a VP9+Opus WebM as a
  // black window with sound is worse than the mpv fallback, which shows the
  // picture. A file with no video track at all is a different thing entirely
  // and is admitted audio-only, which is the correct music-file path.
  const bool videoTrackPresent =
      std::any_of(tracks.begin(), tracks.end(), [](const TrackEntry& track) {
        return track.enabled && track.type == 1;
      });
  if (!((videoTrackPresent && video == nullptr) ||
        (audioTrackPresent && audio == nullptr) ||
        (video == nullptr && audio == nullptr) ||
        (requested.selection.requireVideo && video == nullptr) ||
        (requested.selection.requireAudio && audio == nullptr) ||
        (requested.selection.preferredVideo && video == nullptr) ||
        (requested.selection.preferredAudio && audio == nullptr) ||
        requested.selection.preferredSubtitle)) {
    return std::nullopt;
  }
  MatroskaPrepareOutcome result;
  // No admissible track for this request is an envelope verdict, not an
  // error: an unsupported-codec or subtitle-only Matroska must reach the
  // caller as Unsupported so it falls back cleanly, rather than as Failed,
  // which the session reports as a hard protocol fault on a blocking
  // surface.
  result.status = MediaSourceOpenStatus::Unsupported;
  // Name the dimension refusal specifically. Everything else that lands
  // here is genuinely "the track you asked for is not available", but an
  // over-ceiling video track IS available and readable -- it is the v1
  // envelope that declines it -- and saying so with both numbers is the
  // difference between a one-line diagnosis and a rebuild cycle. The scan
  // is over the raw TrackEntry list rather than over anything the admission
  // path produced, because the admission path is exactly what dropped it.
  const TrackEntry* overCeiling = nullptr;
  if (videoTrackPresent && video == nullptr) {
    for (const TrackEntry& track : tracks) {
      if (!track.enabled || track.type != 1 || !track.video ||
          !track.video->pixelWidth || !track.video->pixelHeight) {
        continue;
      }
      if (!MediaSourceLimits::codedDimensionsWithinHardCeiling(*track.video->pixelWidth,
                                          *track.video->pixelHeight)) {
        overCeiling = &track;
        break;
      }
    }
  }
  if (overCeiling != nullptr) {
    result.error = MediaRefusalClass::CodedDimensionLimit;
    result.message = codedDimensionRefusalMessage(
        *overCeiling->video->pixelWidth, *overCeiling->video->pixelHeight);
  } else {
    result.error = MediaRefusalClass::TrackSelection;
    result.message = "requested Matroska tracks are unavailable";
  }
  return result;
}

// The header-decidable audio refusals, each spelled once. `specific` marks the
// reasons that name a precise cause and so outrank every other candidate's
// reason when an audio candidate list is summarised.
enum class AudioHeaderVerdict : std::uint8_t {
  SoftwareStageNotBuilt,
  OpusOutputSampleRate,
  HeAacDecoderDelay,
  AacLcNotAdmitted,
};
struct AudioHeaderVerdictRow {
  std::string_view message;
  bool specific;
};
inline constexpr AudioHeaderVerdictRow kAudioHeaderVerdicts[] = {
    {"SoftwareAudioStageNotBuilt", false},
    {"OpusOutputSampleRateUnsupported", true},
    {kHeAacDecoderDelayRefusal, true},
    {"selected AAC-LC or Opus track was not admitted", false},
};
[[nodiscard]] constexpr const AudioHeaderVerdictRow& audioHeaderVerdictRow(
    AudioHeaderVerdict verdict) noexcept {
  return kAudioHeaderVerdicts[static_cast<std::size_t>(verdict)];
}

// Only header-decidable audio refusals are judged here: a software-only codec
// in a build without the software stage, an Opus output rate other than
// 48 kHz, and AAC-LC, whose whole admissible-or-not answer is in
// CodecPrivate. Everything else needs a Block (AC-3, MP3, FLAC, Vorbis, and
// the rest of Opus admission), so it waits for the authoritative pass rather
// than being second-guessed here.
[[nodiscard]] std::optional<AudioHeaderVerdict> audioHeaderRefusal(
    SeekableByteReader& reader, const TrackEntry& audio,
    const MediaSourceLimits& limits, CancellationToken cancellation) {
  const MatroskaCodecRow* row = matroskaCodecRow(inlineString(audio.codecId));
  if (row == nullptr) {
    return std::nullopt;
  }
  switch (row->builder) {
    case MatroskaAudioBuilder::Software:
#if !defined(WAM_ENABLE_AVCODEC_STAGE)
      return AudioHeaderVerdict::SoftwareStageNotBuilt;
#else
      return std::nullopt;
#endif
    case MatroskaAudioBuilder::Opus:
      if (audio.audio && audio.audio->outputSamplingFrequency &&
          *audio.audio->outputSamplingFrequency != kOpusOutputSampleRate) {
        return AudioHeaderVerdict::OpusOutputSampleRate;
      }
      return std::nullopt;
    case MatroskaAudioBuilder::Aac:
      break;
    case MatroskaAudioBuilder::None:
    case MatroskaAudioBuilder::Apple:
    case MatroskaAudioBuilder::Vorbis:
    case MatroskaAudioBuilder::Ac3:
    case MatroskaAudioBuilder::Eac3:
    case MatroskaAudioBuilder::Mpeg:
    case MatroskaAudioBuilder::Flac:
      return std::nullopt;
  }
  if (!audio.audio || !audio.codecPrivate) {
    return std::nullopt;
  }
  std::vector<std::byte> configuration;
  if (!readRange(reader, *audio.codecPrivate, &configuration, cancellation)) {
    return std::nullopt;
  }
  if (aacLcHeaderAdmitted(parseAacLcAudioSpecificConfig(configuration), audio,
                          limits)) {
    return std::nullopt;
  }
  return aacSbrSignaled(configuration) ? AudioHeaderVerdict::HeAacDecoderDelay
                                       : AudioHeaderVerdict::AacLcNotAdmitted;
}

// Cheap pre-admission verdict, asked BEFORE the cluster scan.
//
// Preparation's authoritative parse sets ParseOptions::scanClusterMetadata so
// the parser descends into every Block of every Cluster, purely to collect the
// Preparation's authoritative parse can need the ClusterTimestamp of every
// Cluster for the cluster index and the cue index -- both built at the very
// END of preparation. Every header read at that trust boundary is deliberately
// unbuffered, so a whole-file walk costs millions of reads scattered across a
// multi-gigabyte file, over a second warm and far worse cold, with the window
// sitting dead for that entire time.
//
// All of that is wasted when the verdict is "this file cannot play natively"
// and the facts that produce that verdict are stated in the Tracks header at
// the HEAD of the file. So preparation runs a cheap pass first, with
// scanClusterMetadata off, which skips each Cluster in O(1) by its declared
// size, and asks exactly the header-only questions here.
//
// This gate can only ever REFUSE. Anything it does not refuse falls through to
// the authoritative pass completely unchanged, so a file it cannot judge --
// including one where the cheap parse itself failed -- is judged by the
// authoritative pass alone. Its refusals come from the same predicates the
// authoritative pass uses (trackSelectionRefusal, and audioHeaderRefusal,
// which the authoritative pass also calls to name an audio candidate's
// refusal reason). The track-selection refusal is identical; an
// audio refusal carries the same status, error and reason, but the
// authoritative pass's message additionally lists every audio candidate.
[[nodiscard]] std::optional<MatroskaPrepareOutcome> matroskaHeaderRefusal(
    SeekableByteReader& reader, const std::vector<TrackEntry>& tracks,
    EbmlDocumentType documentType, const MediaSourceOpenOptions& requested,
    const MediaSourceLimits& limits, CancellationToken cancellation) {
  // No Tracks element was reached, so there is nothing to judge. This is the
  // late-Tracks mux (Tracks written after the Clusters): the probe stops at
  // the first Cluster and legitimately sees no tracks, and refusing on that
  // would deny a file the authoritative pass admits.
  if (tracks.empty()) {
    return std::nullopt;
  }
  const TrackEntry* video =
      chooseTrack(tracks, 1, requested.selection.preferredVideo, documentType);
  const TrackEntry* audio = chooseAudioTrack(tracks, requested, documentType);
  if (auto refusal =
          trackSelectionRefusal(tracks, video, audio, requested)) {
    return refusal;
  }
  if (!requested.selection.preferredAudio &&
      std::count_if(tracks.begin(), tracks.end(), [](const TrackEntry& track) {
        return track.enabled && track.type == 2;
      }) > 1) {
    return std::nullopt;
  }
  const auto verdict =
      audio ? audioHeaderRefusal(reader, *audio, limits, cancellation)
            : std::nullopt;
  if (!verdict) {
    return std::nullopt;
  }
  return MatroskaPrepareOutcome{
      MediaSourceOpenStatus::Unsupported, MediaRefusalClass::CodecConfiguration,
      nullptr, std::string(audioHeaderVerdictRow(*verdict).message)};
}

// The per-track table the parser and every cursor are driven by. It is built
// twice from the same inputs -- once provisionally, to tell the targeted Cues
// parse which tracks will actually be read, and once authoritatively into
// AssetState -- so it lives here rather than being spelled out at both sites.
[[nodiscard]] std::vector<TrackConstraint> trackConstraintsFor(
    const std::vector<TrackEntry>& tracks, const TrackEntry* video,
    const TrackEntry* audio, const MediaSourceLimits& limits) {
  std::vector<TrackConstraint> constraints;
  constraints.reserve(tracks.size());
  for (const TrackEntry& track : tracks) {
    TrackConstraint constraint;
    constraint.number = track.number;
    constraint.lacingAllowed = track.lacingAllowed;
    const bool isVideo = video != nullptr && track.number == video->number;
    constraint.selected =
        isVideo || (audio != nullptr && track.number == audio->number);
    constraint.maximumBlockBytes = isVideo ? limits.maximumVideoSampleBytes
                                           : limits.maximumAudioSampleBytes;
    constraints.push_back(constraint);
  }
  return constraints;
}

// ---- The authoritative pass stops before EOF ---------------------------
//
// harvestClusterTimestamps lets the admitted path skip every Cluster payload,
// but parseDocument() still runs to EOF, and on a large file most of its
// remaining reads can be the document's own Cues -- often dominated by
// CueTrackPositions of unselected (e.g. SUBTITLE) tracks. parseDocument()
// proves every one of them by walking its Cluster's Block chain to a deep
// in-Cluster offset, and every unselected one is then discarded -- the seek
// index is selected-VIDEO-only.
//
// parseDocument() cannot be asked to stop: it parses the Cues unconditionally,
// and the three anti-polyglot facts preparation requires
// (documentCount == 1, segmentCount == 1, !trailingDocumentsPresent) are only
// emitted once it reaches EOF.
//
// So this builds the same CollectedDocument WITHOUT a whole-document parse:
//
//   * the Cluster directory comes from the parser's own Segment child cursor,
//     which skips every known-size Cluster in O(1) by its declared size;
//   * each Cluster's Timestamp comes from harvestClusterTimestamps;
//   * SeekHead, Chapters and Cues are parsed as PROVEN Segment children
//     through parseSegmentChild(), so each keeps the validation parseDocument
//     gave it, charged against one cumulative element budget;
//   * the Cues parse is the only one that changes: it is handed the track
//     table with visitUnselectedTrackCues = false, so a subtitle cue is read
//     over, however many captions there are.
//
// THE ANTI-POLYGLOT PROOF IS NOT RE-DERIVED -- IT IS GATED ON.
//
// Re-computing the summary here would move a security decision into the
// demuxer and, worse, would change the TYPED verdict for shapes the parser
// refuses outright (garbage after the Segment is a ParseStatus::Invalid, not
// an UnsupportedContainer). Instead this runs only when the document is
// positively proven to be
//
//     [EBML header at offset 0][one known-size Segment ending at reader.size()]
//
// which IS documentCount == 1, segmentCount == 1, no trailing document and no
// trailing byte: the header begins at zero, the Segment begins where the
// header ends, the Segment ends at EOF, so nothing else fits in the file.
// Every other shape -- a second document, trailing garbage, an unknown-size
// Segment, a duplicated top-level master, a late-Tracks mux -- returns false
// here and is prepared by the parseDocument() chain, which issues its own
// verdict.
//
// Returns false on any doubt whatsoever. False is never a refusal; it is a
// request for the parseDocument() path.
[[nodiscard]] bool prepareFromSegmentDirectory(
    SeekableByteReader& reader, const CollectedDocument& probe,
    const std::vector<TrackConstraint>& constraints, ParseOptions options,
    CollectedDocument* document, CancellationToken cancellation) {
  if (document == nullptr || !probe.header || !probe.segment || !probe.info ||
      probe.headerCount != 1 || probe.segmentCount != 1 ||
      probe.infoCount != 1 || probe.tracks.empty() ||
      probe.segment->unknownSize || probe.allocationFailure) {
    return false;
  }
  // The relocated anti-polyglot proof, stated once.
  const std::uint64_t fileSize = reader.size();
  const ByteRange segmentEncoded = probe.segment->encoded;
  if (segmentEncoded.offset == 0 || segmentEncoded.offset >= fileSize ||
      segmentEncoded.size != fileSize - segmentEncoded.offset) {
    return false;
  }
  if (probe.segment->documentIndex != 1 || probe.segment->segmentIndex != 1) {
    return false;
  }
  // Targeted callers state the size width the already parsed EBML Header
  // declared; parseDocument does the same at each document boundary.
  options.maximumElementSizeWidth = static_cast<std::uint8_t>(
      std::clamp<std::uint64_t>(probe.header->maximumSizeLength, 1, 8));
  options.scanClusterMetadata = false;
  options.visitClusterBlocks = false;

  auto cursor = beginSegmentChildCursor(reader, probe.segment->data, options);
  if (!cursor) {
    return false;
  }
  std::optional<SegmentChild> cues;
  std::optional<SegmentChild> chapters;
  std::vector<SegmentChild> seekHeads;
  std::size_t infoCount = 0;
  std::size_t tracksCount = 0;
  std::size_t cuesCount = 0;
  std::size_t chaptersCount = 0;
  while (!cursor->done()) {
    if (cancellation.cancelled()) {
      return false;
    }
    const SegmentChildOutcome step =
        readNextSegmentChild(reader, *cursor, options, cancellation);
    if (!step.outcome.ok() || !step.child) {
      return false;
    }
    const SegmentChild& child = *step.child;
    if (!child.kind()) {
      continue;  // Void, CRC-32 and other global children carry nothing here.
    }
    switch (*child.kind()) {
      case MasterKind::Info:
        ++infoCount;
        break;
      case MasterKind::Tracks:
        ++tracksCount;
        break;
      case MasterKind::Chapters:
        ++chaptersCount;
        chapters.emplace(child);
        break;
      case MasterKind::Cues:
        ++cuesCount;
        cues.emplace(child);
        break;
      case MasterKind::SeekHead:
        if (seekHeads.size() >= ParseOptions::kHardMaximumSeekEntries) {
          return false;
        }
        seekHeads.push_back(child);
        break;
      case MasterKind::Cluster:
        if (document->clusters.size() >= kMaximumMatroskaClusters) {
          return false;
        }
        document->clusters.push_back(Cluster{child.encoded(), child.data(),
                                             std::nullopt,
                                             child.unknownSize()});
        break;
    }
  }
  // parseSegment refuses a duplicate top-level master and a Segment with no
  // Info; both stay refusals, by declining the fast path and letting
  // parseDocument() issue the DuplicateElement/MissingElement verdict.
  if (infoCount != 1 || tracksCount != 1 || cuesCount > 1 ||
      chaptersCount > 1 || !cursor->done()) {
    return false;
  }
  for (const SegmentChild& head : seekHeads) {
    if (!parseSegmentChild(reader, *cursor, head, MasterKind::SeekHead,
                           *document, options, cancellation)
             .ok()) {
      return false;
    }
  }
  if (chapters &&
      !parseSegmentChild(reader, *cursor, *chapters, MasterKind::Chapters,
                         *document, options, cancellation)
           .ok()) {
    return false;
  }
  if (!harvestClusterTimestamps(reader, document->clusters, cancellation)) {
    return false;
  }
  if (cues) {
    ParseOptions cueOptions = options;
    cueOptions.trackConstraints = constraints;
    // The whole point of this pass.
    cueOptions.visitUnselectedTrackCues = false;
    if (!parseSegmentChild(reader, *cursor, *cues, MasterKind::Cues,
                           *document, cueOptions, cancellation)
             .ok()) {
      return false;
    }
  }
  if (document->allocationFailure) {
    return false;
  }
  document->header = probe.header;
  document->segment = probe.segment;
  document->info = probe.info;
  document->tracks = probe.tracks;
  document->headerCount = 1;
  document->segmentCount = 1;
  document->infoCount = 1;
  // Not a guess and not a re-derivation: the gate above proved exactly this.
  document->summary = DocumentSummary{1, 1, false};
  return true;
}

}  // namespace

MatroskaPrepareOutcome prepareMatroska(
    std::shared_ptr<SeekableByteReader> reader, std::filesystem::path path,
    const MediaSourceOpenOptions& requested,
    CancellationToken cancellation, const AudioTrackRejections& rejectedAudio) noexcept {
  MatroskaPrepareOutcome result;
  try {
    if (reader == nullptr || reader->size() == 0 || path.empty()) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = "a finite reader and path identity are required";
      return result;
    }
    std::string initialError;
    if (!validateMediaSourceInitialPosition(requested.initialPosition,
                                            &initialError)) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = std::move(initialError);
      return result;
    }
    if (cancellation.cancelled()) {
      result.status = MediaSourceOpenStatus::Cancelled;
      result.error = MediaRefusalClass::Cancelled;
      return result;
    }
    auto state = std::make_shared<AssetState>();
    state->reader = std::move(reader);
    state->readerSize = state->reader->size();
    state->path = std::move(path);
    state->limits = clampMediaSourceLimits(requested.limits);
    // Preparation reads structure: Cues, Cluster heads, and for audio
    // admission Block headers -- the tail clusters for every codec, the whole
    // file for PCM/ALAC/ADPCM and the software codecs. The parser reads each
    // header field with its own pread (~7 syscalls per Block, ~25 per
    // CuePoint); serve them from the page they already fault in.
    WindowedReader metadata(*state->reader, kHeaderWalkPageBytes, true);

    CollectedDocument document(state->limits.maximumTracks,
                               kMaximumMatroskaCues);
    ParseOptions options;
    options.maximumTracks = state->limits.maximumTracks;
    options.maximumCodecPrivateBytes =
        state->limits.maximumCodecConfigurationBytes;
    options.maximumBlockBytes = state->limits.maximumVideoSampleBytes;
    options.maximumEncodedBlockBytes = kMaximumMatroskaEncodedBlockBytes;
    options.maximumTrackTextBytes = state->limits.maximumTrackTextBytes;
    options.visitClusterBlocks = false;

    // Cheap pre-admission pass -- see matroskaHeaderRefusal. Refusing here
    // turns a multi-second dead window on a large unplayable file into a
    // near-instant fallback. It can only refuse; anything else falls through
    // to the authoritative pass below, unchanged.
    CollectedDocument probe(state->limits.maximumTracks, kMaximumMatroskaCues);
    bool probeUsable = false;
    {
      options.scanClusterMetadata = false;
      probe.stopAtFirstCluster = true;
      const ParseOutcome probed =
          parseDocument(metadata, probe, options, cancellation);
      probeUsable = probed.ok() && !probe.allocationFailure;
      if (probeUsable) {
        if (auto refusal = matroskaHeaderRefusal(
                metadata, probe.tracks,
                probe.header ? probe.header->documentType
                             : EbmlDocumentType::Matroska,
                requested, state->limits, cancellation)) {
          return *refusal;
        }
      }
    }

    // ---- Authoritative pass: directory-driven, not scan-driven ------------
    //
    // The pre-admission probe above makes a REFUSAL cheap. This makes an
    // ADMISSION cheap: without it, a file that plays natively would pay a
    // whole-file cluster-metadata walk (the bulk of all preparation reads on a
    // large file) before its first frame could be drawn.
    //
    // scanClusterMetadata stays OFF, so every known-size Cluster is skipped in
    // O(1) by its declared size and the Cluster directory -- offsets and sizes
    // -- is built from the Segment's own child chain. The single fact the scan
    // existed to collect, each Cluster's Timestamp, is then read directly out
    // of each Cluster's bounded head. See harvestClusterTimestamps.
    //
    // The full scanClusterMetadata walk remains the fallback, and is entered
    // only when a Cluster does not state its Timestamp within that bounded
    // head. Nothing downstream can tell the two apart: the values are
    // identical, so the cluster directory, the cue harvest, planGeneration,
    // the cursors and the scanned-index rebuild see the same data either way.
    // Further, the parse does not run to EOF at all when the document is
    // provably a single Segment that ends there. See
    // prepareFromSegmentDirectory -- including why the anti-polyglot proof is
    // gated on rather than relocated, and what a `false` from it means.
    ParseOutcome parsed;
    bool directoryDriven = false;
    if (probeUsable) {
      const EbmlDocumentType probeType =
          probe.header ? probe.header->documentType
                       : EbmlDocumentType::Matroska;
      const std::vector<TrackConstraint> provisional = trackConstraintsFor(
          probe.tracks,
          chooseTrack(probe.tracks, 1, requested.selection.preferredVideo,
                      probeType),
          chooseAudioTrack(probe.tracks, requested, probeType),
          state->limits);
      directoryDriven =
          prepareFromSegmentDirectory(metadata, probe, provisional,
                                      options, &document, cancellation);
      if (directoryDriven) {
        parsed.status = ParseStatus::Complete;
        parsed.error = ParseError::None;
        parsed.documents = 1;
        parsed.segments = 1;
      } else {
        document.reset();
      }
    }
    if (!directoryDriven) {
      if (cancellation.cancelled()) {
        result.status = MediaSourceOpenStatus::Cancelled;
        result.error = MediaRefusalClass::Cancelled;
        return result;
      }
      options.scanClusterMetadata = false;
      parsed = parseDocument(metadata, document, options, cancellation);
      if (parsed.ok() && !document.allocationFailure &&
          !harvestClusterTimestamps(metadata, document.clusters,
                                    cancellation)) {
        if (cancellation.cancelled()) {
          result.status = MediaSourceOpenStatus::Cancelled;
          result.error = MediaRefusalClass::Cancelled;
          return result;
        }
        document.reset();
        options.scanClusterMetadata = true;
        parsed = parseDocument(metadata, document, options,
                               cancellation);
      }
    }
    if (!parsed.ok() || document.allocationFailure) {
      result.error = parseError(parsed);
      result.status = result.error == MediaRefusalClass::Cancelled
                          ? MediaSourceOpenStatus::Cancelled
                          : parsed.status == ParseStatus::Unsupported
                                ? MediaSourceOpenStatus::Unsupported
                                : MediaSourceOpenStatus::Failed;
      result.message = "Matroska structure was not admitted";
      return result;
    }
    if (!state->unchanged()) {
      result.error = MediaRefusalClass::FileChanged;
      result.message = "file identity changed during preparation";
      return result;
    }
    if (document.headerCount != 1 || document.segmentCount != 1 ||
        document.infoCount != 1 || !document.info || !document.summary ||
        document.summary->documentCount != 1 ||
        document.summary->segmentCount != 1 ||
        document.summary->trailingDocumentsPresent ||
        (document.chapters &&
         (document.chapters->linkedSegmentPresent ||
          document.chapters->orderedEditionPresent))) {
      result.error = MediaRefusalClass::SegmentLayout;
      result.status = MediaSourceOpenStatus::Unsupported;
      result.message = "v1 requires one finite unlinked Matroska Segment";
      return result;
    }
    const auto duration = trackDuration(*document.info);
    if (!duration || duration->value <= 0) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "finite positive Duration is required";
      return result;
    }
    state->timestampScaleNanoseconds =
        document.info->timestampScaleNanoseconds;
    const EbmlDocumentType documentType =
        document.header ? document.header->documentType
                        : EbmlDocumentType::Matroska;
    const TrackEntry* video = chooseTrack(
        document.tracks, 1, requested.selection.preferredVideo, documentType);
    const TrackEntry* audio =
        chooseAudioTrack(document.tracks, requested, documentType);
    if (auto refusal = trackSelectionRefusal(document.tracks, video, audio,
                                             requested)) {
      return *refusal;
    }

    auto descriptor = std::make_shared<MediaSourceDescriptor>();
    descriptor->duration = *duration;
    for (const TrackEntry& track : document.tracks) {
      incrementInventory(&descriptor->inventory, inventoryKind(track.type));
      const auto id = trackId(track.number);
      if (!id) {
        result.error = MediaRefusalClass::UnsupportedTrack;
        result.message = "track number does not fit MediaTrackId";
        return result;
      }
    }
    // Same table, same order, same rule as the provisional one the targeted
    // Cues parse was driven by -- built by the one helper so they cannot drift.
    state->constraints =
        trackConstraintsFor(document.tracks, video, audio, state->limits);
    if (video != nullptr) {
      MediaTrackDescriptor videoDescriptor;
      TrackRuntime videoRuntime;
      if (!makeVideoDescriptor(metadata, *video, state->limits, *duration,
                               document.clusters, state->constraints,
                               cancellation, &videoDescriptor, &videoRuntime)) {
        result.status = MediaSourceOpenStatus::Unsupported;
        // makeVideoDescriptor folds every unadmitted trait into one bool, and
        // "not admitted" is exactly the verdict that cost a rebuild cycle to
        // attribute. The coded-dimension case is separable without guessing --
        // the container states PixelWidth/PixelHeight in the track header,
        // independently of whatever the bitstream inspection concluded -- so
        // when that is the reason, say so with both numbers.
        if (video->video && video->video->pixelWidth &&
            video->video->pixelHeight &&
            !MediaSourceLimits::codedDimensionsWithinHardCeiling(*video->video->pixelWidth,
                                            *video->video->pixelHeight)) {
          result.error = MediaRefusalClass::CodedDimensionLimit;
          result.message = codedDimensionRefusalMessage(
              *video->video->pixelWidth, *video->video->pixelHeight);
        } else {
          result.error = MediaRefusalClass::CodecConfiguration;
          result.message =
              "selected AVC/HEVC/AV1/VP9/VP8/MPEG-4 Part 2 track was not "
              "admitted";
        }
        return result;
      }
      if (videoDescriptor.codec == MediaCodec::Mpeg4Visual &&
          videoDescriptor.video->fullRangeVideo) {
        VideoCodecConfigurationLimits colorLimits;
        colorLimits.admitSoftwareProfiles = true;
        const auto color = inspectVideoCodecConfiguration(videoDescriptor.codec,
            videoDescriptor.codecConfigurationKind, videoDescriptor.codecConfiguration, colorLimits);
        if (const char* refusal = softwareContainerColorRefusal(videoDescriptor.codec, true,
                color.facts ? color.facts->profile : 0)) {
          result.status = MediaSourceOpenStatus::Unsupported;
          result.error = MediaRefusalClass::CodecConfiguration;
          result.message = refusal;
          return result;
        }
      }

      descriptor->selectedVideo = videoDescriptor.id;
      descriptor->tracks.push_back(std::move(videoDescriptor));
      state->video = videoRuntime;
    }
    if (audio != nullptr) {
      MediaTrackDescriptor audioDescriptor;
      TrackRuntime audioRuntime;
      std::array<AudioTrackCandidate, MediaSourceLimits::kHardMaximumTracks>
          candidates{};
      for (std::size_t i = 0; i < document.tracks.size(); ++i) {
        const auto& candidate = document.tracks[i];
        candidates[i] = {trackId(candidate.number).value_or(0),
                         candidate.enabled && candidate.type == 2 &&
                             !rejectedAudio.contains(trackId(candidate.number).value_or(0)) &&
                             selectableCodec(inlineString(candidate.codecId),
                                             2, documentType),
                         candidate.defaultTrack};
      }
      std::string candidateRefusals;
      std::string bestRefusal = "AudioCodecConfigurationRefused";
      int bestRank = 0;
      const auto selected = selectAdmittedAudioTrack(
          std::span(candidates).first(document.tracks.size()),
          requested.selection.preferredAudio, [&](std::size_t i) {
            if (cancellation.cancelled()) return false;
            const auto& candidate = document.tracks[i];
            auto constraints = trackConstraintsFor(
                document.tracks, video, &candidate, state->limits);
            MediaTrackDescriptor proposed;
            TrackRuntime runtime;
            if (!makeAudioDescriptor(metadata, candidate, state->limits,
                                     *duration, document.clusters, constraints,
                                     state->timestampScaleNanoseconds,
                                     cancellation, &proposed, &runtime)) {
              // The authoritative selection already passed, so of the header
              // gate only its audio half can still refuse this candidate.
              const auto header = audioHeaderRefusal(
                  metadata, candidate, state->limits, cancellation);
              const MatroskaCodecRow* row =
                  matroskaCodecRow(inlineString(candidate.codecId));
              const bool software =
                  row != nullptr && row->builder == MatroskaAudioBuilder::Software;
              const std::string reason = header
                  ? std::string(audioHeaderVerdictRow(*header).message)
                  : software ? "SoftwareAudioPacketTimelineUnqualified"
                             : "AudioPacketTimelineUnqualified";
              // A reason that names its cause, then one from the header.
              const int rank = !header ? 0 : audioHeaderVerdictRow(*header).specific ? 2 : 1;
              if (rank >= bestRank) bestRefusal = reason;
              bestRank = std::max(bestRank, rank);
              if (!candidateRefusals.empty()) candidateRefusals += "; ";
              candidateRefusals += "track " + std::to_string(candidates[i].id) +
                  " (" + std::string(inlineString(candidate.codecId)) + "): " + reason;
              return false;
            }
            audioDescriptor = std::move(proposed);
            audioRuntime = std::move(runtime);
            state->constraints = std::move(constraints);
            return true;
          });
      if (!selected) {
        result.error = cancellation.cancelled() ? MediaRefusalClass::Cancelled
                                                : MediaRefusalClass::CodecConfiguration;
        result.status = cancellation.cancelled() ? MediaSourceOpenStatus::Cancelled
                                                 : MediaSourceOpenStatus::Unsupported;
        result.message = bestRefusal + "; candidates: [" + candidateRefusals + "]";
        return result;
      }
      descriptor->selectedAudio = audioDescriptor.id;
      descriptor->tracks.push_back(std::move(audioDescriptor));
      state->audio = audioRuntime;
    }
    const auto begins = [&](const std::optional<TrackRuntime>& track)
        -> std::optional<MediaTime> {
      if (!track) return std::nullopt;
      const auto tick = firstBlockTick(
          metadata, document.clusters, parserOptions(state->limits, state->constraints),
          track->entry.number, cancellation);
      return tick ? timeFromSignedTick(*tick, state->timestampScaleNanoseconds)
                  : std::nullopt;
    };
    const auto picture = begins(state->video);
    const auto sound = begins(state->audio);
    if ((picture || sound) && !startsNearZero(picture, sound)) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message =
          "MatroskaTimelineStartsLate: neither picture nor sound in the first half second";
      return result;
    }
    std::string descriptorError;
    if (!validateMediaSourceDescriptor(*descriptor, state->limits,
                                       &descriptorError)) {
      result.error = MediaRefusalClass::CodecConfiguration;
      result.message = std::move(descriptorError);
      return result;
    }
    state->descriptor = descriptor;

    if (document.clusters.empty() ||
        document.clusters.size() > kMaximumMatroskaClusters) {
      result.error = MediaRefusalClass::IndexLimit;
      result.message = "bounded Cluster directory is required";
      return result;
    }
    // File offsets must be ordered, but Cluster timestamp bases need not be:
    // reordered video can start a later Cluster at an earlier presentation
    // time. Video seeks use the independently validated, monotonic Cue index.
    // Audio-only seeks binary-search Cluster times and still require order.
    state->clusters.reserve(document.clusters.size());
    std::uint64_t previousOffset = 0;
    std::uint64_t previousTimestamp = 0;
    for (std::size_t index = 0; index < document.clusters.size(); ++index) {
      MatroskaClusterIndexEntry cluster;
      if (!clusterRangeValid(document.clusters[index], &cluster) ||
          (index != 0 && (cluster.encodedOffset <= previousOffset ||
                         (!state->video && cluster.timestampTick < previousTimestamp)))) {
        result.error = MediaRefusalClass::InvalidTimeline;
        result.message = "Cluster directory is not finite and monotonic";
        return result;
      }
      state->clusters.push_back(cluster);
      previousOffset = cluster.encodedOffset;
      previousTimestamp = cluster.timestampTick;
    }

    // The Cue index is selected-VIDEO-only: it exists to answer
    // "which encoded byte is the random access point covering this target",
    // and only a video lane has non-random-access samples to skip. An
    // audio-only generation needs no Cue index at all -- every audio Block is
    // its own random access point -- so it seeds its Block scan from the
    // Cluster directory instead (see planGeneration). Harvesting audio Cues
    // here would build a second index with different admission rules for no
    // benefit, and would make a Cue-less MKA (which FFmpeg does emit) refuse.
    //
    // An unusable Cues element is not fatal. Every refusal below is a
    // REASON TO REBUILD: buildScannedVideoCueIndex derives the same index from
    // Cluster timestamps and Block headers, which are facts about the bytes
    // rather than a muxer's optional promise, so a file whose Cues this v1
    // index cannot represent still gets a correct index. `degenerate` records
    // WHY the file's own Cues were discarded, so a verdict can still name it if
    // the rebuild fails too.
    const char* degenerate = nullptr;
    for (const CueTrackPosition& cue : document.cuePositions) {
      if (!state->video || cue.track != state->video->id) {
        continue;
      }
      // Name WHICH feature. "an unsupported feature" is a typed verdict with
      // an untyped subject: it does not distinguish a legal file this v1
      // index cannot use from a malformed one. A missing CueRelativePosition
      // is the first kind -- the element is OPTIONAL in Matroska and
      // GStreamer's matroskamux simply does not write it, so the file is
      // conforming. Everything else in this gate is a Cue shape the index
      // cannot represent. Both route to the scan.
      if (!cue.relativePosition) {
        degenerate =
            "the selected video Cues carry no CueRelativePosition, which this "
            "index needs to locate the random access Block";
        break;
      }
      if (!cue.absoluteBlockOffset ||
          (cue.blockNumber && *cue.blockNumber != 1) ||
          cue.codecStatePosition != 0 || cue.absoluteCodecStateOffset ||
          cue.cueReferencePresent ||
          *cue.relativePosition > std::numeric_limits<std::uint32_t>::max()) {
        degenerate =
            cue.cueReferencePresent
                ? "a selected video Cue carries CueReference, which only a "
                  "non-random-access Cue needs"
                : ((cue.blockNumber && *cue.blockNumber != 1)
                       ? "a selected video Cue names a CueBlockNumber other "
                         "than 1"
                       : (cue.codecStatePosition != 0 ||
                          cue.absoluteCodecStateOffset)
                             ? "a selected video Cue carries CueCodecState"
                             : "a selected video Cue position is outside the "
                               "indexable range");
        break;
      }
      const auto cluster = findCluster(state->clusters,
                                       cue.absoluteClusterOffset);
      if (!cluster ||
          state->clusters[*cluster].dataRange().offset +
                  *cue.relativePosition !=
              *cue.absoluteBlockOffset) {
        degenerate = "a selected video Cue target does not match the Cluster "
                     "directory";
        break;
      }
      if (!state->cues.empty() &&
          cue.cueTime <= state->cues.back().timestampTick) {
        degenerate = "the selected video Cues are not strictly increasing";
        break;
      }
      state->cues.push_back(
          {cue.cueTime, *cluster,
           static_cast<std::uint32_t>(*cue.relativePosition)});
    }
    // The first Cue does not have to sit exactly on tick zero. A stream-copied
    // Matroska routinely places its first video keyframe a few milliseconds in
    // (FFmpeg emits a first CueTime of 21 ms for a 30 fps remux, which is also
    // why such a file reports 72.021 s rather than 72.000 s), and that cue is
    // the true origin of the video timeline. Requiring literal zero would
    // reject essentially every real remux. planGeneration already clamps any target
    // at or before the first entry to entry zero, so a non-zero first entry
    // needs no special case, and the strictly-increasing check in the harvest
    // above still holds. The same is true of a scanned index, whose first
    // entry is simply the earliest random access Block the Clusters carry.

    // ---- Is the file's own index usable, and if not, rebuild it -----------
    //
    // Two separate questions, deliberately kept apart, because they have
    // opposite answers for the same symptom.
    //
    //   1. Can the FILE'S Cues serve as this index? A no here says nothing
    //      about the medium -- Cues are optional metadata and a live mux
    //      routinely writes them badly or not at all -- so the answer is to
    //      rebuild the index from the Clusters, never to refuse the file.
    //   2. Does the REBUILT index hold any entry at all? A no here is a fact
    //      about the bitstream: the selected video track has no random access
    //      Block anywhere, and no index can invent one. That is the only
    //      cue-shaped refusal, and it is named for what it is.
    if (state->video) {
      if (degenerate == nullptr && state->cues.empty()) {
        degenerate = "the file carries no Cues for the selected video track";
      }
      if (degenerate != nullptr) {
        const ScannedCueIndexOutcome scanned = buildScannedVideoCueIndex(
            *state, state->video->id, &state->cues, cancellation);
        if (scanned.error != MediaRefusalClass::None) {
          result.status = scanned.status;
          result.error = scanned.error;
          result.message = std::string(scanned.message) + " while rebuilding "
                           "the seek index because " + degenerate;
          return result;
        }
        if (state->cues.empty()) {
          // A selected video track with no random access Block anywhere has
          // nothing to start decoding from, at any target.
          result.status = MediaSourceOpenStatus::Unsupported;
          result.error = MediaRefusalClass::SparseRandomAccess;
          result.message =
              std::string("no random access Block for the selected video "
                          "track exists in any Cluster, and ") +
              degenerate;
          return result;
        }

      }
    }

    auto asset = std::shared_ptr<MatroskaPreparedAsset>(
        new MatroskaPreparedAsset(
            std::make_unique<MatroskaPreparedAsset::Impl>(state)));
    if (requested.initialPosition) {
      const MatroskaPlanOutcome plan = asset->planGeneration(
          requested.initialPosition->target,
          requested.initialPosition->mode, cancellation);
      if (plan.status != MediaSourceOpenStatus::Ready) {
        result.status = plan.status;
        result.error = plan.error;
        result.message = plan.message;
        return result;
      }
    }
    result.status = MediaSourceOpenStatus::Ready;
    result.error = MediaRefusalClass::None;
    result.asset = std::move(asset);
    return result;
  } catch (...) {
    result.error = MediaRefusalClass::Io;
    result.message = "Matroska preparation allocation failed";
    return result;
  }
}

MatroskaPrepareOutcome prepareMatroskaLocalFile(
    const std::filesystem::path& path, const MediaSourceOpenOptions& options,
    CancellationToken cancellation, const AudioTrackRejections& rejectedAudio) noexcept {
  if (cancellation.cancelled()) {
    return {MediaSourceOpenStatus::Cancelled, MediaRefusalClass::Cancelled,
            nullptr, {}};
  }
  std::shared_ptr<StableFileReader> reader = StableFileReader::open(path);
  if (reader == nullptr) {
    return {MediaSourceOpenStatus::Failed, MediaRefusalClass::Io, nullptr,
            "could not open the local Matroska file"};
  }
  MatroskaPrepareOutcome outcome =
      prepareMatroska(reader, path, options, cancellation, rejectedAudio);
  if (outcome.asset) {
    const_cast<AssetState*>(outcome.asset->impl_->state.get())->localReader =
        std::move(reader);
  }
  return outcome;
}

}  // namespace wam::media::matroska
