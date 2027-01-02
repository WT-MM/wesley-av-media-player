#include "media/mpegts_demuxer.hpp"

#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/media_codec_facts.hpp"
#include "media/media_iso_color.hpp"
#include "media/mpegts_units.hpp"
#include "media/video_codec_configuration.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <numeric>
#include <utility>
#include <vector>

namespace wam::media::mpegts {

// Sharing the AAC-LC admission and ES_Descriptor cookie builder with Matroska
// is what makes an ADTS-sourced AAC track byte-identical to a Matroska-sourced
// one downstream.
using codec::AacLcAdmission;
using codec::AacLcConfiguration;
using codec::AacLcEsDescriptorCookie;
using codec::buildAacLcEsDescriptorCookie;
using codec::kAacLcSamplesPerAccessUnit;
using codec::parseAacLcAudioSpecificConfig;
using codec::Ac3SyncFrame;
using codec::MpegAudioFrame;

namespace {

// ---------------------------------------------------------------------------
// The first units, as preparation reads them
// ---------------------------------------------------------------------------

// One PES packet at a time: its header and the first bytes it carries.
struct StreamWalk {
  TimestampUnwrapper pts;
  TimestampUnwrapper dts;
  std::array<std::byte, kMpegTsAccessUnitProbeBytes> probe{};
  // Idle until a unit start; AwaitingHeader until its PES header is decoded;
  // then Collecting until the next unit start finishes it.
  enum class Phase : std::uint8_t { Idle, AwaitingHeader, Collecting };
  Phase phase{Phase::Idle};
  // The unit's presentation tick, when its PES header carries one.
  std::optional<std::int64_t> ptsTick;
  // The decode tick of the latest header with a timestamp (the PTS when no
  // DTS is present). Not reset per unit: a unit without a timestamp keeps the
  // previous one.
  std::int64_t dtsTick{0};
  std::uint32_t rawBytes{0};
  std::uint32_t probeFilled{0};
  std::uint32_t headerSkipBytes{0};
  std::uint16_t pid{kNullPid};
  MediaCodec codec{MediaCodec::Unknown};
  bool video{false};

  void beginUnit() noexcept {
    rawBytes = 0;
    probeFilled = 0;
    headerSkipBytes = 0;
    phase = Phase::AwaitingHeader;
    ptsTick.reset();
  }

  [[nodiscard]] bool collecting() const noexcept { return phase != Phase::Idle; }

  void discardUnit() noexcept {
    phase = Phase::Idle;
    rawBytes = 0;
    probeFilled = 0;
  }

  // Appends one packet's payload. Only the bounded probe prefix is copied;
  // everything beyond it is counted, never moved.
  void appendPayload(std::span<const std::byte> payload) noexcept {
    if (probeFilled < probe.size()) {
      const std::size_t room = probe.size() - probeFilled;
      const std::size_t take = std::min(room, payload.size());
      std::memcpy(probe.data() + probeFilled, payload.data(), take);
      probeFilled = static_cast<std::uint32_t>(probeFilled + take);
    }
    rawBytes = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(std::numeric_limits<std::uint32_t>::max(),
                                static_cast<std::uint64_t>(rawBytes) +
                                    payload.size()));
  }

  // Attempts to complete the PES header from what the probe holds. Returns
  // false only when the bytes present are positively not a PES header; a
  // still-incomplete header stays AwaitingHeader.
  [[nodiscard]] bool tryHeader() noexcept {
    if (phase != Phase::AwaitingHeader) {
      return true;
    }
    PesHeader header{};
    const std::span<const std::byte> view(probe.data(), probeFilled);
    const PesStatus status = decodePesHeader(view, header);
    if (status == PesStatus::Incomplete) {
      return true;
    }
    if (status != PesStatus::Ok) {
      return false;
    }
    headerSkipBytes = header.headerBytes;
    if (header.hasPts) {
      ptsTick = pts.extend(header.pts);
    }
    if (header.hasDts) {
      dtsTick = dts.extend(header.dts);
    } else if (header.hasPts) {
      // Without an explicit DTS the decode time IS the presentation time; the
      // unwrapper is fed so its epoch tracks the stream even for streams that
      // only ever carry PTS.
      dtsTick = dts.extend(header.pts);
    }
    phase = Phase::Collecting;
    return true;
  }
};

// ---------------------------------------------------------------------------
// Asset state
// ---------------------------------------------------------------------------

struct TrackFacts {
  MediaTrackId id{0};
  std::uint16_t pid{kNullPid};
  std::uint8_t streamType{0};
  MediaCodec codec{MediaCodec::Unknown};
  MediaTrackKind kind{MediaTrackKind::Metadata};
  std::uint32_t sampleRate{0};
  std::uint32_t channels{0};
  std::uint32_t samplesPerFrame{0};
};

struct AssetState {
  std::shared_ptr<SeekableByteReader> reader;
  std::shared_ptr<StableFileReader> localReader;
  std::uint64_t readerSize{0};
  std::filesystem::path path;
  MediaSourceLimits limits;
  MpegTsFraming framing{};
  std::shared_ptr<const MediaSourceDescriptor> descriptor;
  // The program clock at the start of the file. With `endTick`, all that a seek
  // starts from.
  std::int64_t firstClock{0};
  std::int64_t originTick{0};
  std::int64_t endTick{0};
  std::uint16_t programNumber{0};
  std::uint16_t pcrPid{kNullPid};
  TrackFacts video{};
  TrackFacts audio{};
  std::uint8_t frameNumberBits{0};  // of H.264; see VideoCodecConfigurationFacts
  // Exact nominal video frame extent in 90 kHz ticks.
  //
  // Transport Stream states NO per-sample duration: a PES header carries a
  // presentation time and nothing about how long the picture is shown. Every
  // downstream video consumer in this player compares a sample's exact
  // presentation INTERVAL against the timeline and refuses a sample whose
  // duration is absent or non-positive (native_video_consumer.mm), so an
  // interval has to be established at admission rather than left invalid the
  // way the Matroska path leaves the decode timestamp.
  //
  // Two sources, in priority order, and never a guess:
  //   1. MPEG-2 states frame_rate_code in its sequence header, and 13818-2
  //      Table 6-4 divides 90 kHz exactly for every legal code including the
  //      1000/1001 family (90000*1001/30000 = 3003). That is authoritative.
  //   2. Otherwise the smallest positive DECODE-timestamp delta across the
  //      first bounded run of access units. Decode order is monotone by
  //      definition, so for constant-frame-rate content -- which every stream
  //      this player admits is -- the minimum delta IS the frame extent, and
  //      B-picture reordering cannot perturb it the way a PTS delta would.
  // A stream that yields neither is refused by verdict, because publishing a
  // fabricated interval would make every accurate-seek decision downstream
  // wrong by an unknown amount.
  std::uint32_t videoFrameDurationTicks{0};
  // Extended 90 kHz tick of the first video access unit, before rebasing.
  // And of the first audio PES.
  std::int64_t audioOriginTick{0};
  // The StreamMuxConfig proved at preparation for an AAC-LATM audio stream.
  //
  // It is retained and PUBLISHED rather than re-derived because a LOAS frame
  // that reuses the established config carries none of its own, and the frame a
  // generation starts on after a seek is almost never the one that carried it.
  // Re-scanning for a config on every seek would be a second bounded hunt with
  // its own failure mode; handing the platform layer the exact config this
  // demuxer already admitted has neither.
  std::optional<LatmStreamMuxConfig> latmConfig;
  bool hasVideo{false};
  bool hasAudio{false};

  // A recording that is still being written grows; what was there at the open
  // stays, and that is all that is read.
  [[nodiscard]] bool intact() const noexcept {
    return reader->size() == readerSize &&
           (localReader == nullptr || localReader->intact());
  }
};

// The refusal for a walk that stopped.
[[nodiscard]] MediaRefusalClass refusalOf(WalkStatus status) noexcept {
  switch (status) {
    case WalkCancelled:
      return MediaRefusalClass::Cancelled;
    case WalkLimit:
      return MediaRefusalClass::SampleLimit;
    default:
      return MediaRefusalClass::Io;
  }
}
[[nodiscard]] const char* refusalText(WalkStatus status) noexcept {
  return status == WalkLimit
             ? "mpeg-ts access unit exceeds the admitted sample size"
             : "mpeg-ts packet read failed";
}

[[nodiscard]] std::optional<MediaTime> rebasedTime(std::int64_t tick,
                                                   std::int64_t origin) noexcept {
  const __int128 delta = static_cast<__int128>(tick) - origin;
  if (delta < std::numeric_limits<std::int64_t>::min() ||
      delta > std::numeric_limits<std::int64_t>::max()) {
    return std::nullopt;
  }
  return mediaTimeFromTicks(static_cast<std::int64_t>(delta), kTimestampHz);
}

// ---------------------------------------------------------------------------
// avcC synthesis from in-band Annex-B parameter sets
// ---------------------------------------------------------------------------

// Transport Stream carries H.264 as Annex-B with in-band SPS/PPS and no
// out-of-band configuration record, but VideoToolbox wants an avcC and
// length-prefixed NALs. The record is synthesized here so the descriptor can
// be validated by exactly the same inspector the Matroska path uses; the
// sample-side Annex-B to AVCC repack happens in the platform builder.
//
// lengthSizeMinusOne is 3 (four-byte lengths) because inspectAvcC hard-requires
// it, and no extension tail is emitted because the inspector accepts exact
// exhaustion after the PPS array and rejects anything it does not recognise.
[[nodiscard]] bool buildAvcCFromAnnexB(std::span<const std::byte> unit,
                                       std::vector<std::byte>& record) {
  std::array<AnnexBNal, 8> sequenceSets{};
  std::array<AnnexBNal, 8> pictureSets{};
  std::size_t sequenceCount = 0;
  std::size_t pictureCount = 0;

  AnnexBNal nal{};
  std::uint32_t cursor = 0;
  while (nextAnnexBNal(unit, cursor, MediaCodec::H264, nal)) {
    if (nal.size == 0) {
      break;
    }
    if (nal.type == 7 && sequenceCount < sequenceSets.size()) {
      sequenceSets[sequenceCount++] = nal;
    } else if (nal.type == 8 && pictureCount < pictureSets.size()) {
      pictureSets[pictureCount++] = nal;
    }
    const std::uint32_t advance = nal.offset + nal.size;
    if (advance <= cursor || advance >= unit.size()) {
      break;
    }
    cursor = advance;
  }
  if (sequenceCount == 0 || pictureCount == 0) {
    return false;
  }
  const AnnexBNal& sps = sequenceSets[0];
  if (sps.size < 4) {
    return false;
  }
  const std::uint8_t* spsBytes =
      reinterpret_cast<const std::uint8_t*>(unit.data() + sps.offset);

  record.clear();
  record.push_back(std::byte{0x01});
  record.push_back(static_cast<std::byte>(spsBytes[1]));
  record.push_back(static_cast<std::byte>(spsBytes[2]));
  record.push_back(static_cast<std::byte>(spsBytes[3]));
  record.push_back(std::byte{0xFF});  // '111111' + lengthSizeMinusOne = 3
  record.push_back(
      static_cast<std::byte>(0xE0U | static_cast<std::uint8_t>(sequenceCount)));
  for (std::size_t i = 0; i < sequenceCount; ++i) {
    const AnnexBNal& entry = sequenceSets[i];
    if (entry.size > 0xFFFFU) {
      return false;
    }
    record.push_back(static_cast<std::byte>((entry.size >> 8) & 0xFFU));
    record.push_back(static_cast<std::byte>(entry.size & 0xFFU));
    record.insert(record.end(), unit.begin() + entry.offset,
                  unit.begin() + entry.offset + entry.size);
  }
  record.push_back(static_cast<std::byte>(pictureCount));
  for (std::size_t i = 0; i < pictureCount; ++i) {
    const AnnexBNal& entry = pictureSets[i];
    if (entry.size > 0xFFFFU) {
      return false;
    }
    record.push_back(static_cast<std::byte>((entry.size >> 8) & 0xFFU));
    record.push_back(static_cast<std::byte>(entry.size & 0xFFU));
    record.insert(record.end(), unit.begin() + entry.offset,
                  unit.begin() + entry.offset + entry.size);
  }
  return true;
}

// ---------------------------------------------------------------------------
// hvcC synthesis from in-band Annex-B parameter sets
// ---------------------------------------------------------------------------
//
// The HEVC counterpart of buildAvcCFromAnnexB, and a fussier record. avcC
// takes three bytes off the front of the SPS and is done; hvcC states
// twenty-three header bytes before its first array, and the shared inspector
// re-derives every one of them from the parameter sets and compares.
//
//   [0]      configurationVersion = 1.
//   [1..12]  profile_tier_level, COPIED VERBATIM out of the SPS RBSP. See
//            HevcSpsFacts in mpegts_packet.hpp for why this is a copy: the
//            general_constraint_indicator_flags alone are 48 bits of which 43
//            are reserved, and a field-by-field rebuild would have to invent
//            a normalization the source stream never agreed to.
//   [13..14] '1111' + min_spatial_segmentation_idc. Stated as zero, which is
//            the syntax's own "no information" value -- a transport stream
//            carries no such declaration, and guessing one would be a claim
//            about tile geometry this demuxer cannot prove.
//   [15]     '111111' + parallelismType, zero for the same reason.
//   [16]     '111111' + chroma_format_idc, from the SPS.
//   [17..18] '11111' + luma / chroma bit_depth_minus8, from the SPS.
//   [19..20] avgFrameRate, zero = unspecified. The demuxer DOES know a frame
//            extent by this point, but this field is a 16.16-style average in
//            frames per 256 seconds and stating a rounded one would put an
//            approximation into a record that is otherwise exact.
//   [21]     constantFrameRate (0 = unknown) + numTemporalLayers +
//            temporalIdNested + lengthSizeMinusOne = 3.
//   [22]     numOfArrays = 3.
//
// lengthSizeMinusOne is 3 for the same reason as avcC's: four-byte lengths
// are the only width inspectHvcC admits, and the per-sample repack in the
// platform builder writes exactly that.
//
// array_completeness is left ZERO on every array. Zero is the honest value
// here -- the elementary stream really does keep carrying its parameter sets
// in band -- and the inspector accepts it (the Matroska and MP4 forms of a
// stream-copied file can differ by exactly this bit).
[[nodiscard]] bool buildHvcCFromAnnexB(std::span<const std::byte> unit,
                                       std::vector<std::byte>& record) {
  std::array<AnnexBNal, 8> videoSets{};
  std::array<AnnexBNal, 8> sequenceSets{};
  std::array<AnnexBNal, 8> pictureSets{};
  std::size_t videoCount = 0;
  std::size_t sequenceCount = 0;
  std::size_t pictureCount = 0;

  AnnexBNal nal{};
  std::uint32_t cursor = 0;
  while (nextAnnexBNal(unit, cursor, MediaCodec::Hevc, nal)) {
    if (nal.size == 0) {
      break;
    }
    if (nal.type == 32 && videoCount < videoSets.size()) {
      videoSets[videoCount++] = nal;
    } else if (nal.type == 33 && sequenceCount < sequenceSets.size()) {
      sequenceSets[sequenceCount++] = nal;
    } else if (nal.type == 34 && pictureCount < pictureSets.size()) {
      pictureSets[pictureCount++] = nal;
    }
    const std::uint32_t advance = nal.offset + nal.size;
    if (advance <= cursor || advance >= unit.size()) {
      break;
    }
    cursor = advance;
  }
  if (videoCount == 0 || sequenceCount == 0 || pictureCount == 0) {
    return false;
  }

  HevcSpsFacts facts{};
  if (!parseHevcSpsFacts(unit.subspan(sequenceSets[0].offset,
                                      sequenceSets[0].size),
                         facts)) {
    return false;
  }
  // 4:2:0 is the only chroma format the native envelope carries, and the two
  // admitted depths are 8 and 10. Refusing here names the fact; letting a
  // 4:2:2 record through would only move the refusal into the inspector with
  // a less specific message.
  if (facts.chromaFormatIdc != 1 ||
      facts.bitDepthLumaMinusEight != facts.bitDepthChromaMinusEight ||
      (facts.bitDepthLumaMinusEight != 0 &&
       facts.bitDepthLumaMinusEight != 2)) {
    return false;
  }

  record.clear();
  record.push_back(std::byte{0x01});
  for (const std::uint8_t byte : facts.profileTierLevel) {
    record.push_back(static_cast<std::byte>(byte));
  }
  record.push_back(std::byte{0xF0});
  record.push_back(std::byte{0x00});
  record.push_back(std::byte{0xFC});
  record.push_back(static_cast<std::byte>(0xFCU | facts.chromaFormatIdc));
  record.push_back(
      static_cast<std::byte>(0xF8U | facts.bitDepthLumaMinusEight));
  record.push_back(
      static_cast<std::byte>(0xF8U | facts.bitDepthChromaMinusEight));
  record.push_back(std::byte{0x00});
  record.push_back(std::byte{0x00});
  const std::uint8_t temporalLayers =
      static_cast<std::uint8_t>(facts.maxSubLayersMinusOne + 1U);
  record.push_back(static_cast<std::byte>(
      static_cast<std::uint8_t>(temporalLayers << 3U) |
      static_cast<std::uint8_t>(facts.temporalIdNested ? 0x04U : 0x00U) |
      0x03U));
  record.push_back(std::byte{0x03});

  const auto appendArray = [&](std::uint8_t nalType,
                               const std::array<AnnexBNal, 8>& entries,
                               std::size_t count) -> bool {
    record.push_back(static_cast<std::byte>(nalType));
    record.push_back(static_cast<std::byte>((count >> 8) & 0xFFU));
    record.push_back(static_cast<std::byte>(count & 0xFFU));
    for (std::size_t i = 0; i < count; ++i) {
      const AnnexBNal& entry = entries[i];
      if (entry.size == 0 || entry.size > 0xFFFFU) {
        return false;
      }
      record.push_back(static_cast<std::byte>((entry.size >> 8) & 0xFFU));
      record.push_back(static_cast<std::byte>(entry.size & 0xFFU));
      record.insert(record.end(), unit.begin() + entry.offset,
                    unit.begin() + entry.offset + entry.size);
    }
    return true;
  };
  return appendArray(32, videoSets, videoCount) &&
         appendArray(33, sequenceSets, sequenceCount) &&
         appendArray(34, pictureSets, pictureCount);
}

// The transport stream's ONLY colour statement is the SPS VUI, so unlike
// Matroska (Colour element) or MP4 (`colr` box) there is no container source
// to cross-check against and no second vocabulary to reconcile -- the shared
// ISO mapping in media/media_iso_color.hpp is the whole colour path for this
// container.

// A two-byte AudioSpecificConfig recovered from an ADTS header, which is the
// exact form the shared AAC admission already accepts.
[[nodiscard]] bool audioSpecificConfigFromAdts(
    const AdtsHeader& adts, std::array<std::byte, 2>& config) noexcept {
  if (adts.profileObjectType == 0 || adts.profileObjectType > 31 ||
      adts.samplingFrequencyIndex > 12 || adts.channelConfiguration == 0 ||
      adts.channelConfiguration > 7) {
    return false;
  }
  const std::uint16_t packed = static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(adts.profileObjectType) << 11) |
      (static_cast<std::uint16_t>(adts.samplingFrequencyIndex) << 7) |
      (static_cast<std::uint16_t>(adts.channelConfiguration) << 3));
  config[0] = static_cast<std::byte>((packed >> 8) & 0xFFU);
  config[1] = static_cast<std::byte>(packed & 0xFFU);
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Packet walking
// ---------------------------------------------------------------------------

namespace {

// The packet offset at or after `position` that is aligned to the framing.
[[nodiscard]] std::uint64_t alignPacketOffset(const MpegTsFraming& framing,
                                              std::uint64_t position) noexcept {
  if (position <= framing.firstSyncOffset) {
    return framing.firstSyncOffset;
  }
  const std::uint64_t delta = position - framing.firstSyncOffset;
  const std::uint64_t packets =
      (delta + framing.packetStride - 1) / framing.packetStride;
  return framing.firstSyncOffset + packets * framing.packetStride;
}

}  // namespace

// ---------------------------------------------------------------------------
// Prepared asset
// ---------------------------------------------------------------------------

struct MpegTsPreparedAsset::Impl {
  explicit Impl(std::shared_ptr<AssetState> value) noexcept
      : state(std::move(value)) {}
  std::shared_ptr<AssetState> state;
};

MpegTsPreparedAsset::MpegTsPreparedAsset(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
MpegTsPreparedAsset::~MpegTsPreparedAsset() = default;

const std::filesystem::path& MpegTsPreparedAsset::path() const noexcept {
  return impl_->state->path;
}
const std::shared_ptr<const MediaSourceDescriptor>&
MpegTsPreparedAsset::descriptor() const noexcept {
  return impl_->state->descriptor;
}
const MediaSourceLimits& MpegTsPreparedAsset::limits() const noexcept {
  return impl_->state->limits;
}
MpegTsFraming MpegTsPreparedAsset::framing() const noexcept {
  return impl_->state->framing;
}
std::uint16_t MpegTsPreparedAsset::programNumber() const noexcept {
  return impl_->state->programNumber;
}
const LatmStreamMuxConfig*
MpegTsPreparedAsset::latmStreamMuxConfig() const noexcept {
  const AssetState& state = *impl_->state;
  return state.latmConfig ? &*state.latmConfig : nullptr;
}
std::int64_t MpegTsPreparedAsset::originTick() const noexcept {
  return impl_->state->originTick;
}

MediaTime MpegTsPreparedAsset::audioOriginTime() const noexcept {
  const AssetState& state = *impl_->state;
  return state.hasAudio
             ? rebasedTime(state.audioOriginTick, state.originTick)
                   .value_or(MediaTime{})
             : MediaTime{};
}

// ---------------------------------------------------------------------------
// Cursor
// ---------------------------------------------------------------------------

namespace {

// What lost packets did to the pictures. Only asked about after a loss, since
// there are encoders that number their pictures wrongly.
class LossWatch {
 public:
  // False if the picture is better left out.
  [[nodiscard]] bool admits(const Unit& unit, const AssetState& state, bool& referenceMissing) noexcept {
    const MediaCodec codec = state.video.codec;
    referenceMissing = false;
    pending_ |= unit.afterLoss || unit.holed;
    // It was whole but nobody knows when to show it: its PES header was lost.
    if (pending_ && !unit.pts) return false;
    if (codec == MediaCodec::H264 || codec == MediaCodec::Hevc) {
      const PictureRole role = pictureRole(unit.bytes, unit.nals, codec == MediaCodec::Hevc, state.frameNumberBits);
      // A decoder would refuse it, and all up to the next key frame with it.
      if (unit.holed && !role.referred && !unit.keyFrame) return false;
      const std::uint32_t mask = (1U << state.frameNumberBits) - 1U;
      referenceMissing = pending_ && last_ && role.number && *role.number != *last_ &&
                         *role.number != ((*last_ + 1U) & mask) && !(unit.keyFrame && *role.number == 0);
      if (role.referred && role.number) last_ = role.number;
    }
    pending_ = unit.holed;
    return true;
  }

 private:
  bool pending_{false};
  std::optional<std::uint32_t> last_;  // the number of the last one that others may need
};

}  // namespace

struct MpegTsCursor::Impl {
  Impl(std::shared_ptr<const AssetState> asset, const TrackFacts& lane)
      : state(std::move(asset)), track(lane.id), kind(lane.kind),
        // The reader cuts sound at PES packets, whatever its codec.
        reader(*state->reader, state->framing, lane.pid,
               lane.kind == MediaTrackKind::Video ? lane.codec : MediaCodec::Unknown) {}

  std::shared_ptr<const AssetState> state;
  MediaTrackId track;
  MediaTrackKind kind;
  UnitReader reader;
  LossWatch losses;
};

MpegTsCursor::MpegTsCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
MpegTsCursor::~MpegTsCursor() = default;
MpegTsCursor::MpegTsCursor(MpegTsCursor&&) noexcept = default;
MpegTsCursor& MpegTsCursor::operator=(MpegTsCursor&&) noexcept = default;

std::uint32_t MpegTsCursor::continuityGaps() const noexcept {
  return impl_ == nullptr ? 0U : impl_->reader.gaps();
}
std::uint32_t MpegTsCursor::resynchronizations() const noexcept {
  return impl_ == nullptr ? 0U : impl_->reader.resynchronizations();
}

MpegTsCursorReadResult
MpegTsCursor::readNext(CancellationToken cancellation) noexcept {
  if (impl_ == nullptr) {
    return MpegTsCursorFailure{MediaRefusalClass::InvalidRequest,
                               "mpeg-ts cursor is not open"};
  }
  const AssetState& state = *impl_->state;
  try {
    Unit unit;
    MpegTsCompressedSample sample{};
    const bool video = impl_->kind == MediaTrackKind::Video;
    WalkStatus status = impl_->reader.next(unit, cancellation);
    while (!status && video && !impl_->losses.admits(unit, state, sample.referenceMissing)) {
      status = impl_->reader.next(unit, cancellation);
    }
    if (status == WalkCancelled) {
      return MpegTsCursorCancelled{};
    }
    // After the last read, so that nothing is given that was read after a
    // change.
    if (!state.intact()) {
      return MpegTsCursorFailure{MediaRefusalClass::FileChanged,
                                 "mpeg-ts file changed during playback"};
    }
    if (status == WalkEnd) {
      return MpegTsCursorEnd{};
    }
    if (status) {
      return MpegTsCursorFailure{refusalOf(status), refusalText(status)};
    }
    sample.bytes = unit.bytes;
    sample.nals = unit.nals;
    sample.track = impl_->track;
    sample.keyFrame = unit.keyFrame;
    sample.decodableFromCold = unit.cold;
    if (unit.pts) {
      sample.presentationTime =
          rebasedTime(*unit.pts, state.originTick).value_or(MediaTime{});
    }
    sample.decodeTime =
        rebasedTime(unit.dts, state.originTick).value_or(MediaTime{});
    if (impl_->kind == MediaTrackKind::Audio) {
      sample.kind = MediaSampleKind::EncodedAudio;
    } else {
      // The exact nominal frame extent established at admission, reduced
      // against the 90 kHz base so the interval arithmetic downstream stays
      // integral.
      sample.duration =
          mediaTimeFromTicks(
              static_cast<std::int64_t>(state.videoFrameDurationTicks),
              kTimestampHz)
              .value_or(MediaTime{});
    }
    return sample;
  } catch (...) {
    return MpegTsCursorFailure{MediaRefusalClass::Io,
                               "mpeg-ts access unit allocation failed"};
  }
}

namespace {

// decodePesHeader needs the whole header in view, but PES_header_data_length
// may exceed what one TS packet carries. PTS and DTS come first among the
// optional fields, so they decode from the packet that opens the PES; the
// returned headerBytes may then exceed that payload, and the caller skips the
// rest in the packets that follow. Ceiling: an opening payload too short to
// hold the timestamp fields stays Incomplete.
[[nodiscard]] PesStatus decodeOpeningPesHeader(
    std::span<const std::byte> payload, PesHeader& header) noexcept {
  const PesStatus status = decodePesHeader(payload, header);
  if (status != PesStatus::Incomplete || payload.size() < 9) {
    return status;
  }
  std::array<std::byte, 19> prefix{};  // fixed fields + PTS + DTS
  const std::size_t kept = std::min(payload.size(), prefix.size());
  std::copy_n(payload.begin(), kept, prefix.begin());
  const std::size_t total =
      9U + std::to_integer<std::size_t>(payload[8]);
  if (total > std::numeric_limits<decltype(header.headerBytes)>::max()) {
    return PesStatus::Malformed;
  }
  prefix[8] = static_cast<std::byte>(kept - 9U);
  const PesStatus truncated =
      decodePesHeader(std::span<const std::byte>(prefix.data(), kept), header);
  if (truncated != PesStatus::Ok) {
    return kept == prefix.size() ? truncated : PesStatus::Incomplete;
  }
  header.headerBytes = static_cast<decltype(header.headerBytes)>(total);
  return PesStatus::Ok;
}

}  // namespace

// ---------------------------------------------------------------------------
// Generation planning
// ---------------------------------------------------------------------------

namespace {

// The tick that the 33 bits in a file stand for, in the epoch that is nearest
// to `anchor`.
[[nodiscard]] std::int64_t liftNearAnchor(std::uint64_t raw,
                                          std::int64_t anchor) noexcept {
  std::int64_t candidate =
      (anchor / kTimestampModulus) * kTimestampModulus +
      static_cast<std::int64_t>(raw);
  while (candidate - anchor > kTimestampWrapThreshold) {
    candidate -= kTimestampModulus;
  }
  while (anchor - candidate > kTimestampWrapThreshold) {
    candidate += kTimestampModulus;
  }
  return candidate;
}

// A program clock reference: when the bytes there are due, which is up to a
// second before the picture or sound in them is.
struct ClockPoint {
  std::uint64_t offset{0};
  std::int64_t tick{0};
};

// The first one at or after `from`, its 33 bits as they are. End: there is
// none before `end`, or for longer than any stream may go without.
WalkStatus findClock(ReadWindow& window, const MpegTsFraming& framing,
                     std::uint16_t pcrPid, std::uint64_t from, std::uint64_t end,
                     ClockPoint& found) noexcept {
  PacketWalker walker(window, framing);
  end = std::min<std::uint64_t>(end, from + 2 * kMpegTsProbeWindowBytes);
  for (std::uint64_t at = from; at < end;) {
    std::span<const std::byte> packet;
    if (const auto stop = walker.next(at, packet)) {
      return stop;
    }
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) == TsPacketStatus::Ok &&
        header.pid == pcrPid && header.hasPcr) {
      found = {walker.startOf(at), static_cast<std::int64_t>(header.pcrBase)};
      return WalkOk;
    }
  }
  return WalkEnd;
}

// A place that is due not after `tick`, and at most a second before it if the
// clock says so somewhere. The clock grows with the place, mostly evenly, so
// the place is guessed from the clocks on both sides; every third guess is the
// middle, which finds it in a stream that is anything but even. If the clock
// steps back where recordings were joined, one of the places is found.
WalkStatus findPlace(const AssetState& state, ReadWindow& window,
                     std::int64_t tick, std::uint64_t& place) noexcept {
  constexpr std::int64_t kClose{kTimestampHz};
  const std::uint64_t stride = state.framing.packetStride;
  ClockPoint before{state.framing.firstSyncOffset, state.firstClock};
  ClockPoint after{state.readerSize, std::max(state.endTick, tick + 1)};
  for (int guess = 1; guess < 100 && tick - before.tick > kClose &&
                      after.offset - before.offset > kSequentialReadBytes;
       ++guess) {
    const std::uint64_t between = after.offset - before.offset;
    std::uint64_t ahead = between / 2;
    if (guess % 3 != 0) {
      ahead = static_cast<std::uint64_t>(
          static_cast<double>(between) *
          (static_cast<double>(tick - kClose / 2 - before.tick) /
           static_cast<double>(after.tick - before.tick)));
    }
    const std::uint64_t from = alignPacketOffset(
        state.framing,
        before.offset + std::clamp(ahead, stride, between - 2 * stride));
    ClockPoint found;
    const WalkStatus status = findClock(window, state.framing, state.pcrPid,
                                        from, after.offset, found);
    if (status == WalkEnd) {
      after.offset = from;
      continue;
    }
    if (status) {
      return status;
    }
    found.tick = liftNearAnchor(static_cast<std::uint64_t>(found.tick),
                                state.firstClock);
    if (found.tick <= tick) {
      before = found;
    } else {
      after = {from, found.tick};
    }
  }
  place = before.offset;
  return WalkOk;
}

// A unit that playback can start at.
struct Landing {
  std::int64_t tick{0};
  std::uint64_t pesOffset{0};
  std::uint32_t pesSkip{0};
};

// Finds the last such unit that is shown at or before the target.
class LandingSearch {
 public:
  LandingSearch(const AssetState& state, std::int64_t target,
                CancellationToken cancellation)
      : state_(state), target_(target), cancellation_(cancellation),
        window_(*state.reader),
        units_(*state.reader, state.framing, state.video.pid, state.video.codec) {
    window_.watch(cancellation);
  }

  // Starts a second before the target and, as long as there is nothing to
  // start at, goes back twice as far each time. What was read is not read again.
  WalkStatus run(MediaSeekMode mode) {
    std::optional<std::uint64_t> nearest;
    std::uint64_t place = 0;
    for (std::int64_t back = kTimestampHz; !before; back *= 2) {
      const std::uint64_t last = place;
      if (const auto stop = findPlace(
              state_, window_, std::min(target_, state_.endTick) - back, place)) {
        return stop;
      }
      if (nearest && place == last) {
        continue;
      }
      const bool onwards = mode == MediaSeekMode::KeyFrame && !nearest;
      if (!nearest) {
        nearest = place;
      }
      if (const auto stop = read(place, onwards)) {
        return stop;
      }
      if (place <= state_.framing.firstSyncOffset) {
        break;
      }
    }
    if (before || after) {
      return WalkOk;
    }
    seen_ = state_.readerSize;
    return read(*nearest, true);
  }

  std::optional<Landing> before;
  // The first one after the target. Only looked for if a seek to a key frame
  // may be nearer to it, or if there is none before.
  std::optional<Landing> after;

 private:
  // The units that begin at or after `from` and were not seen. Ends with those
  // that are decoded after the target, because no later one can be shown before
  // it; `onwards`, not until one is found after the target.
  WalkStatus read(std::uint64_t from, bool onwards) {
    units_.start(from, std::nullopt, state_.originTick,
                 from + kMpegTsSeekScanBytes);
    const std::uint64_t until = seen_;
    bool first = true;
    int late = 0;
    while (true) {
      Unit unit;
      const WalkStatus status = units_.next(unit, cancellation_);
      if (status == WalkEnd || (!status && unit.pesOffset > until)) {
        return WalkOk;
      }
      if (status) {
        return status;
      }
      if (std::exchange(first, false)) {
        seen_ = unit.pesOffset;
      }
      if (unit.cold && unit.pts) {
        const Landing landing{*unit.pts, unit.pesOffset, unit.pesSkip};
        if (landing.tick > target_) {
          after = landing;
          return WalkOk;
        }
        before = landing;
      }
      // One alone may be a damaged time stamp.
      const std::int64_t past = unit.dts - target_;
      late = past > 0 ? late + 1 : 0;
      if (late > 1 && (!onwards || (before && past > target_ - before->tick))) {
        return WalkOk;
      }
    }
  }

  const AssetState& state_;
  std::int64_t target_;
  CancellationToken cancellation_;
  ReadWindow window_;
  UnitReader units_;
  // The first unit that was seen; all from there to the target were.
  std::uint64_t seen_{std::numeric_limits<std::uint64_t>::max()};
};

}  // namespace

MpegTsPlanOutcome
MpegTsPreparedAsset::planGeneration(MediaTime target, MediaSeekMode mode,
                                    CancellationToken cancellation) const
    noexcept {
  MpegTsPlanOutcome result{};
  try {
    const AssetState& state = *impl_->state;
    if (cancellation.cancelled()) {
      result.status = MediaSourceOpenStatus::Cancelled;
      result.error = MediaRefusalClass::Cancelled;
      return result;
    }
    if (!state.intact()) {
      result.error = MediaRefusalClass::FileChanged;
      result.message = "mpeg-ts file changed before planning";
      return result;
    }
    if (!target.valid() || target.value < 0) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = "seek target must be a valid nonnegative time";
      return result;
    }
    const auto scaled =
        mediaTimeToTicks(target, kTimestampHz, 1, TickRounding::Floor);
    // The bound keeps sums of two times in range.
    if (!scaled || *scaled > std::numeric_limits<std::int64_t>::max() / 4) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = "seek target is outside the 90 kHz timeline";
      return result;
    }
    const std::int64_t targetTick = state.originTick + *scaled;

    // Two windows are more than a worker's stack should hold.
    const auto search =
        std::make_unique<LandingSearch>(state, targetTick, cancellation);
    if (const WalkStatus stop = search->run(mode)) {
      result.error = refusalOf(stop);
      if (stop == WalkCancelled) {
        result.status = MediaSourceOpenStatus::Cancelled;
      } else {
        result.message = refusalText(stop);
      }
      return result;
    }
    // A seek to a key frame takes the nearest in either direction. Any other
    // must not skip what was asked for, so the one after is only for a target
    // that has none before it.
    const std::optional<Landing>& chosen =
        !search->before || (mode == MediaSeekMode::KeyFrame && search->after &&
                            search->after->tick - targetTick <
                                targetTick - search->before->tick)
            ? search->after
            : search->before;
    if (!chosen) {
      result.error = MediaRefusalClass::ScanLimit;
      result.message =
          "no decodable random access point within the bounded seek scan";
      return result;
    }

    MpegTsGenerationPlan plan{};
    plan.requestedTarget = target;
    plan.mode = mode;
    plan.landedTick = chosen->tick;
    // The PES the unit begins in, which carries its time, and where inside.
    plan.videoPacketOffset = chosen->pesOffset;
    plan.videoUnitSkipBytes = chosen->pesSkip;
    // A recording that was begun or cut between two key pictures has sound before
    // its first one, and pictures that nobody can decode. The sound is given from
    // the start of the file then; the picture comes later.
    plan.firstPicture = !search->before;
    plan.audioPacketOffset = plan.firstPicture && mode == MediaSeekMode::Accurate
                                 ? state.framing.firstSyncOffset
                                 : chosen->pesOffset;
    const std::optional<MediaTime> decodeStart =
        rebasedTime(chosen->tick, state.originTick);
    if (!decodeStart) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "seek landed outside the representable timeline";
      return result;
    }
    plan.actualDecodeStart = *decodeStart;
    if (state.hasAudio) {
      plan.audioWindow.decodeStart = *decodeStart;
      plan.audioWindow.presentationStart =
          targetTick <= state.originTick ? *decodeStart : target;
      plan.audioWindow.startsAtStreamOrigin = chosen->tick <= state.originTick;
      if (compareMediaTime(plan.audioWindow.presentationStart,
                           plan.audioWindow.decodeStart) ==
          MediaTimeOrder::Less) {
        plan.audioWindow.presentationStart = plan.audioWindow.decodeStart;
      }
    }

    result.status = MediaSourceOpenStatus::Ready;
    result.error = MediaRefusalClass::None;
    result.plan = plan;
    return result;
  } catch (...) {
    result.error = MediaRefusalClass::Io;
    result.message = "mpeg-ts planning allocation failed";
    return result;
  }
}

std::unique_ptr<MpegTsCursor>
MpegTsPreparedAsset::makeVideoCursor(const MpegTsGenerationPlan& plan) const
    noexcept {
  try {
    const AssetState& state = *impl_->state;
    if (!state.hasVideo) {
      return nullptr;
    }
    auto impl = std::make_unique<MpegTsCursor::Impl>(impl_->state, state.video);
    impl->reader.start(plan.videoPacketOffset, plan.videoUnitSkipBytes,
                       plan.landedTick);
    return std::unique_ptr<MpegTsCursor>(new MpegTsCursor(std::move(impl)));
  } catch (...) {
    return nullptr;
  }
}

std::unique_ptr<MpegTsCursor>
MpegTsPreparedAsset::makeAudioCursor(const MpegTsGenerationPlan& plan) const
    noexcept {
  try {
    const AssetState& state = *impl_->state;
    if (!state.hasAudio) {
      return nullptr;
    }
    auto impl = std::make_unique<MpegTsCursor::Impl>(impl_->state, state.audio);
    impl->reader.start(plan.audioPacketOffset, std::nullopt, plan.landedTick);
    return std::unique_ptr<MpegTsCursor>(new MpegTsCursor(std::move(impl)));
  } catch (...) {
    return nullptr;
  }
}

// ---------------------------------------------------------------------------
// Preparation
// ---------------------------------------------------------------------------

namespace {

struct ProgramScanResult {
  ProgramAssociationTable pat{};
  ProgramMapTable pmt{};
  std::uint8_t pmtCount{0};      // PMTs actually parsed in the bounded scan
  bool hasPat{false};
  bool hasPmt{false};
};

// The selection rule itself lives in mpegts_packet.hpp (ProgramGrade,
// gradeProgram) so it can be tested against a PMT directly rather than only
// through a whole file. What lives here is the SEARCH the rule drives.

// One bounded forward pass that collects the PAT and the best program's PMT.
//
// Deciding between grades means every program's PMT has to be read, so the
// pass runs to the bound unless it finds a Complete program at the FIRST PAT
// entry, which nothing later can beat.
[[nodiscard]] MediaRefusalClass
scanPrograms(ReadWindow& window, const MpegTsFraming& framing,
             CancellationToken cancellation, ProgramScanResult& out) noexcept {
  PacketWalker walker(window, framing);
  SectionAssembler patAssembler;
  std::array<SectionAssembler, kMaximumPrograms> pmtAssemblers{};
  // Grade and PAT index of the best program seen so far, and which PAT entries
  // have already been decided so a repeated PMT (every mux repeats them ~every
  // 100 ms) is not graded twice.
  ProgramGrade bestGrade = ProgramGrade::None;
  std::uint8_t bestIndex = 0;
  std::array<bool, kMaximumPrograms> decided{};
  std::uint64_t position = framing.firstSyncOffset;
  const std::uint64_t limit = std::min<std::uint64_t>(
      window.fileSize(), position + kMpegTsProgramScanBytes);
  std::uint64_t probes = 0;

  while (position < limit) {
    if ((++probes & 0x3FFU) == 0 && cancellation.cancelled()) {
      return MediaRefusalClass::Cancelled;
    }
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(position, packet);
    if (status == WalkEnd) {
      break;
    }
    if (status) {
      return refusalOf(status);
    }
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
        !header.hasPayload || header.payloadSize == 0 ||
        header.transportError) {
      continue;
    }
    const std::span<const std::byte> payload =
        packet.subspan(header.payloadOffset, header.payloadSize);

    if (header.pid == kPatPid) {
      if (patAssembler.feed(payload, header.payloadUnitStart) ==
          SectionStatus::Ready) {
        ProgramAssociationTable table{};
        if (parseProgramAssociationSection(patAssembler.section(),
                                           patAssembler.header(), table) &&
            table.programCount > 0) {
          out.pat = table;
          out.hasPat = true;
        }
      }
      continue;
    }
    if (!out.hasPat) {
      continue;
    }
    for (std::uint8_t i = 0; i < out.pat.programCount; ++i) {
      if (out.pat.programs[i].pmtPid != header.pid) {
        continue;
      }
      if (decided[i]) {
        break;  // this program's PMT is already graded; skip the repeat
      }
      if (pmtAssemblers[i].feed(payload, header.payloadUnitStart) !=
          SectionStatus::Ready) {
        break;
      }
      ProgramMapTable table{};
      if (!parseProgramMapSection(pmtAssemblers[i].section(),
                                  pmtAssemblers[i].header(), table)) {
        break;
      }
      decided[i] = true;
      if (out.pmtCount < kMaximumPrograms) {
        ++out.pmtCount;
      }
      const ProgramGrade grade = gradeProgram(table);
      // PAT order breaks every tie, whichever program's PMT arrives first.
      if (grade > bestGrade || (grade == bestGrade && i < bestIndex)) {
        out.pmt = table;
        out.hasPmt = true;
        bestGrade = grade;
        bestIndex = i;
      }
      // Nothing later in the PAT can beat a Complete program at entry zero, so
      // the common single-program and well-ordered-multiplex cases stop early.
      if (bestGrade == ProgramGrade::Complete && bestIndex == 0) {
        return MediaRefusalClass::None;
      }
      break;
    }
    // Every PAT entry has been graded: no later packet can change the answer.
    if (out.hasPat && out.pmtCount >= out.pat.programCount) {
      break;
    }
  }
  if (!out.hasPat) {
    return MediaRefusalClass::MissingProgramTable;
  }
  if (!out.hasPmt) {
    return MediaRefusalClass::ProgramSelection;
  }
  return MediaRefusalClass::None;
}

// How many consecutive video access units the timing scan observes before it
// is willing to state a frame extent. Eight units is under a third of a second
// at 25 fps and costs nothing against the 4 MiB program scan that already
// bounds this pass, while giving seven deltas to take a minimum over -- enough
// that one dropped or duplicated unit cannot set the answer on its own.
inline constexpr std::uint32_t kMpegTsTimingUnits{8};

// Walks the LOAS frames of one audio PES payload looking for the first that
// carries a StreamMuxConfig. Returns the parse verdict of the frame that
// settled the question so a refusal can be named: a stream whose config states
// a mux shape this route does not carry must say UnsupportedMux, not "no
// config found".
//
// A capture that begins mid-broadcast legitimately opens on frames that reuse a
// config it never saw, so "no config in this PES" is NOT a failure -- the
// caller keeps scanning. Only a config that is present and unusable is.
[[nodiscard]] LatmStatus
findLatmStreamMuxConfig(std::span<const std::byte> payload,
                        LatmStreamMuxConfig& config) noexcept {
  std::size_t offset = 0;
  while (offset + kLoasHeaderBytes <= payload.size()) {
    LatmFrame frame{};
    // No established config: a frame that reuses one reports ConfigUnavailable
    // and is skipped by its own declared length, which is readable from the
    // sync layer alone and needs none of the mux state.
    const LatmStatus status =
        parseLatmFrame(payload.subspan(offset), nullptr, frame);
    if (status == LatmStatus::Ok && frame.configPresent) {
      config = frame.config;
      return LatmStatus::Ok;
    }
    if (status == LatmStatus::UnsupportedMux || status == LatmStatus::Malformed) {
      return status;
    }
    if (status == LatmStatus::Incomplete) {
      return LatmStatus::Incomplete;
    }
    if (status == LatmStatus::NotSynced) {
      ++offset;
      continue;
    }
    // ConfigUnavailable: a well-formed frame that reuses the established
    // config. Its length is known, so step over it exactly.
    if (frame.frameBytes == 0U) {
      return LatmStatus::Malformed;
    }
    offset += frame.frameBytes;
  }
  return LatmStatus::ConfigUnavailable;
}

[[nodiscard]] std::string hexStreamType(std::uint8_t type) {
  std::string text = "0x";
  text += "0123456789ABCDEF"[(type >> 4) & 0x0FU];
  text += "0123456789ABCDEF"[type & 0x0FU];
  return text;
}

struct FirstUnitFacts;
[[nodiscard]] std::string audioRefusalReason(std::uint8_t streamType,
                                             MediaCodec codec,
                                             const FirstUnitFacts& facts);

struct FirstUnitFacts {
  std::vector<std::byte> parameterSets;
  std::array<std::byte, 16> audioHeaderBytes{};
  // The AAC-LATM StreamMuxConfig, when the selected audio stream is one.
  LatmStreamMuxConfig latmConfig{};
  LatmStatus latmStatus{LatmStatus::ConfigUnavailable};
  bool hasLatmConfig{false};
  // Decode timestamps of the first kMpegTsTimingUnits video access units, in
  // emission (decode) order. StreamWalk always populates a decode tick, using
  // the presentation timestamp for streams that carry no explicit DTS.
  std::array<std::int64_t, kMpegTsTimingUnits> videoDecodeTicks{};
  std::int64_t firstVideoPts{0};
  std::int64_t firstAudioPts{0};
  std::uint32_t audioHeaderSize{0};
  std::uint32_t videoDecodeTickCount{0};
  bool hasVideoPts{false};
  bool hasAudioPts{false};
  bool hasParameterSets{false};
  bool hasAudioHeader{false};
};

// Why the selected audio stream was not carried. Every branch names something
// actionable: the framing that could not be read, the mux shape that is not
// carried, or the codec-level admission that refused.
std::string audioRefusalReason(std::uint8_t streamType, MediaCodec codec,
                               const FirstUnitFacts& facts) {
  const std::string type = hexStreamType(streamType);
  if (streamType == static_cast<std::uint8_t>(TsStreamType::LatmAac)) {
    if (!facts.hasLatmConfig) {
      return type + " (AAC-LATM) carried no usable StreamMuxConfig in the "
                    "bounded scan: " +
             latmStatusName(facts.latmStatus);
    }
    return type + " (AAC-LATM) StreamMuxConfig was refused by the shared AAC "
                  "admission";
  }
  if (codec == MediaCodec::Unknown) {
    return type + " has no routing family";
  }
  if (!facts.hasAudioHeader) {
    return type + " carried no readable frame header in the bounded scan";
  }
  return type + " frame header was refused by codec admission";
}

// Smallest positive decode-timestamp delta across the observed run, or zero
// when the run proves nothing. Integer throughout.
[[nodiscard]] std::uint32_t
measuredFrameDurationTicks(const FirstUnitFacts& facts) noexcept {
  std::int64_t best = 0;
  for (std::uint32_t i = 1; i < facts.videoDecodeTickCount; ++i) {
    const std::int64_t delta =
        facts.videoDecodeTicks[i] - facts.videoDecodeTicks[i - 1];
    if (delta > 0 && (best == 0 || delta < best)) {
      best = delta;
    }
  }
  // A frame extent above one second is not a frame rate this player admits and
  // is far more likely to be a timestamp anomaly than a real 1 fps stream.
  if (best <= 0 || best > kTimestampHz) {
    return 0;
  }
  return static_cast<std::uint32_t>(best);
}

// One bounded pass that finds, for each selected stream, the first access unit
// and everything preparation needs from it: the parameter sets that become the
// codec configuration, the first audio frame header, and the first PTS of each.
[[nodiscard]] MediaRefusalClass
scanFirstUnits(ReadWindow& window, const MpegTsFraming& framing,
               std::uint16_t videoPid, MediaCodec videoCodec,
               std::uint16_t audioPid, bool audioIsLatm, bool audioIsAdts,
               CancellationToken cancellation, FirstUnitFacts& facts) {
  PacketWalker walker(window, framing);
  StreamWalk video{};
  video.pid = videoPid;
  video.codec = videoCodec;
  video.video = true;
  StreamWalk audio{};
  audio.pid = audioPid;
  audio.video = false;

  std::uint64_t position = framing.firstSyncOffset;
  const std::uint64_t limit = std::min<std::uint64_t>(
      window.fileSize(), position + kMpegTsProgramScanBytes);
  const std::uint64_t lateLimit = std::min<std::uint64_t>(
      window.fileSize(), position + kMpegTsLateAudioScanBytes);
  std::uint64_t probes = 0;
  const bool wantVideo = videoPid != kNullPid;
  const bool wantAudio = audioPid != kNullPid;
  const auto soundMayFollow = [&] {
    return wantAudio && !facts.hasAudioPts && facts.hasVideoPts &&
           video.ptsTick &&
           *video.ptsTick - facts.firstVideoPts <= kMpegTsLateAudioTicks;
  };

  while (position < limit || (position < lateLimit && soundMayFollow())) {
    if ((++probes & 0x3FFU) == 0 && cancellation.cancelled()) {
      return MediaRefusalClass::Cancelled;
    }
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(position, packet);
    if (status == WalkEnd) {
      break;
    }
    if (status) {
      return refusalOf(status);
    }
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
        !header.hasPayload || header.payloadSize == 0) {
      continue;
    }
    StreamWalk* walk = nullptr;
    if (wantVideo && header.pid == videoPid) {
      walk = &video;
    } else if (wantAudio && header.pid == audioPid) {
      walk = &audio;
    }
    if (walk == nullptr) {
      continue;
    }
    if (header.payloadUnitStart) {
      if (walk->phase == StreamWalk::Phase::Collecting &&
          walk->rawBytes > walk->headerSkipBytes) {
        const std::size_t length = walk->probeFilled > walk->headerSkipBytes
                                       ? walk->probeFilled -
                                             walk->headerSkipBytes
                                       : 0U;
        const std::span<const std::byte> unit(
            walk->probe.data() + walk->headerSkipBytes, length);
        if (walk->video) {
          if (!facts.hasVideoPts && walk->ptsTick) {
            facts.firstVideoPts = *walk->ptsTick;
            facts.hasVideoPts = true;
          }
          if (walk->ptsTick &&
              facts.videoDecodeTickCount < kMpegTsTimingUnits) {
            facts.videoDecodeTicks[facts.videoDecodeTickCount] = walk->dtsTick;
            ++facts.videoDecodeTickCount;
          }
          if (!facts.hasParameterSets) {
            const AccessUnitScan scan = scanAccessUnit(unit, walk->codec);
            if (scan.hasParameterSets && scan.parameterSetSize > 0 &&
                scan.parameterSetOffset + scan.parameterSetSize <=
                    unit.size()) {
              facts.parameterSets.assign(
                  unit.begin() + scan.parameterSetOffset,
                  unit.begin() + scan.parameterSetOffset +
                      scan.parameterSetSize);
              facts.hasParameterSets = true;
            }
          }
        } else {
          if (!facts.hasAudioPts && walk->ptsTick) {
            facts.firstAudioPts = *walk->ptsTick;
            facts.hasAudioPts = true;
          }
          if (!facts.hasAudioHeader && unit.size() >= 4) {
            // A PES need not begin on an ADTS frame. The header that states
            // the format is the first one from which frames chain (to the next
            // header, or past what the probe holds); the bytes before it end a
            // frame that began before the stream did.
            std::size_t first = 0;
            bool headerInView = true;
            if (audioIsAdts) {
              for (; first + 7 <= unit.size(); ++first) {
                AdtsHeader adts{};
                if (!parseAdtsHeader(unit.subspan(first), adts)) {
                  continue;
                }
                const std::size_t next = first + adts.frameBytes;
                AdtsHeader following{};
                if (next + 7 > unit.size() ||
                    (parseAdtsHeader(unit.subspan(next), following) &&
                     following.samplingFrequencyIndex ==
                         adts.samplingFrequencyIndex &&
                     following.channelConfiguration ==
                         adts.channelConfiguration)) {
                  break;
                }
              }
              // No whole header in this PES (it may end inside one): the
              // next PES is asked instead, and if none in the bounded scan
              // has one, the refusal names the stream.
              headerInView = first + 7 <= unit.size();
            }
            if (headerInView) {
              const std::size_t take =
                  std::min<std::size_t>(facts.audioHeaderBytes.size(),
                                        unit.size() - first);
              std::memcpy(facts.audioHeaderBytes.data(), unit.data() + first,
                          take);
              facts.audioHeaderSize = static_cast<std::uint32_t>(take);
              facts.hasAudioHeader = true;
            }
          }
          // LATM's configuration is not in a fixed-size header the way ADTS's
          // is -- it lives in a StreamMuxConfig that a mux emits periodically
          // and omits from every frame in between. ffmpeg's latm muxer writes
          // it once at the head of a short clip; a broadcast capture that
          // begins mid-stream may not reach one for several PES packets. So
          // this keeps looking across access units instead of settling for the
          // first, bounded by the same 4 MiB program scan that bounds the rest.
          if (audioIsLatm && !facts.hasLatmConfig) {
            LatmStreamMuxConfig muxConfig{};
            const LatmStatus latmStatus =
                findLatmStreamMuxConfig(unit, muxConfig);
            facts.latmStatus = latmStatus;
            if (latmStatus == LatmStatus::Ok) {
              facts.latmConfig = muxConfig;
              facts.hasLatmConfig = true;
            } else if (latmStatus == LatmStatus::UnsupportedMux ||
                       latmStatus == LatmStatus::Malformed) {
              // A config that IS present and is not carriable settles the
              // question; scanning on would only find the same one restated.
              return MediaRefusalClass::None;
            }
          }
        }
      }
      walk->beginUnit();
    }
    if (walk->collecting()) {
      walk->appendPayload(
          packet.subspan(header.payloadOffset, header.payloadSize));
      if (!walk->tryHeader()) {
        walk->discardUnit();
      }
    }
    const bool videoDone =
        !wantVideo || (facts.hasVideoPts &&
                       facts.videoDecodeTickCount >= kMpegTsTimingUnits &&
                       (facts.hasParameterSets || videoCodec == MediaCodec::Unknown));
    const bool audioDone =
        !wantAudio || (facts.hasAudioPts && facts.hasAudioHeader &&
                       (!audioIsLatm || facts.hasLatmConfig));
    if (videoDone && audioDone) {
      return MediaRefusalClass::None;
    }
  }
  return MediaRefusalClass::None;
}

// Finds the LAST PCR in the file by probing backwards in bounded windows.
[[nodiscard]] bool probeLastPcr(ReadWindow& window,
                                const MpegTsFraming& framing,
                                std::uint16_t pcrPid,
                                std::uint64_t& pcrBase) noexcept {
  const std::uint64_t size = window.fileSize();
  // Four windows back is 2 MiB, which contains a PCR for anything this player
  // admits; beyond that the file is refused rather than guessed at.
  for (int attempt = 1; attempt <= 4; ++attempt) {
    const std::uint64_t span =
        static_cast<std::uint64_t>(attempt) * kMpegTsProbeWindowBytes;
    const std::uint64_t from = size > span ? size - span : 0;
    PacketWalker walker(window, framing);
    std::uint64_t position = alignPacketOffset(framing, from);
    bool found = false;
    while (position < size) {
      std::span<const std::byte> packet;
      const WalkStatus status = walker.next(position, packet);
      if (status) {
        break;
      }
      TsPacketHeader header{};
      if (decodeTsPacket(packet, header) != TsPacketStatus::Ok) {
        continue;
      }
      if (header.pid == pcrPid && header.hasPcr) {
        pcrBase = header.pcrBase;
        found = true;
      }
    }
    if (found) {
      return true;
    }
    if (from == 0) {
      break;
    }
  }
  return false;
}

// The last PES packet of the sound, and the first packet it is in.
struct LastSound {
  std::int64_t tick{0};
  std::uint64_t packetOffset{0};
  bool found{false};
};

// How long the sound lasts that begins in that PES: all the frames that are
// whole. One PES holds several, so that its time alone is up to a fifth of a
// second before the end. Nothing if the framing is not known.
[[nodiscard]] std::optional<std::int64_t> lastSoundTicks(
    SeekableByteReader& file, const MpegTsFraming& framing, std::uint16_t pid,
    MediaCodec codec, const LatmStreamMuxConfig* latm, const LastSound& sound) {
  if (codec != MediaCodec::Aac && codec != MediaCodec::Ac3 &&
      codec != MediaCodec::Eac3 && codec != MediaCodec::Mp3) {
    return std::nullopt;
  }
  // Unknown: sound comes by the PES, whatever its codec.
  const auto reader =
      std::make_unique<UnitReader>(file, framing, pid, MediaCodec::Unknown);
  reader->start(sound.packetOffset, std::nullopt, sound.tick);
  Unit unit;
  if (const WalkStatus status = reader->next(unit)) {
    // Cut off, or still being written: nobody is given this one.
    return status == WalkEnd ? std::optional<std::int64_t>{0} : std::nullopt;
  }
  const std::span<const std::byte> bytes = unit.bytes;
  struct Frame {
    std::uint32_t bytes{0}, rate{0}, samples{0};
  };
  const auto frameAt = [&](std::size_t at) -> Frame {
    const auto rest = bytes.subspan(at);
    if (latm != nullptr) {
      LatmFrame frame{};
      if (parseLatmFrame(rest, latm, frame) == LatmStatus::Ok) {
        return {frame.frameBytes, latm->sampleRate, codec::kAacLcSamplesPerAccessUnit};
      }
    } else if (codec == MediaCodec::Aac) {
      AdtsHeader frame{};
      if (parseAdtsHeader(rest, frame)) {
        return {frame.frameBytes, frame.sampleRate, codec::kAacLcSamplesPerAccessUnit};
      }
    } else if (codec == MediaCodec::Ac3 || codec == MediaCodec::Eac3) {
      codec::Ac3SyncFrame frame{};
      if (codec::readAc3SyncframeHeader(rest, frame) == codec::Ac3AdmissionError::None) {
        return {frame.frameBytes, frame.sampleRate, frame.samplesPerFrame};
      }
    } else if (codec == MediaCodec::Mp3) {
      codec::MpegAudioFrame frame{};
      if (codec::readMpegAudioFrameHeader(rest, frame) ==
          codec::MpegAudioAdmissionError::None) {
        return {frame.frameBytes, frame.sampleRate, frame.samplesPerFrame};
      }
    }
    return {};
  };
  // The PES may begin within a frame, whose bytes may look like a header. The
  // first real one is followed by another, or by the end, or by less than the
  // header of one that goes on in the next PES.
  constexpr std::size_t kHeader{7};
  std::size_t at = 0;
  for (; at < bytes.size(); ++at) {
    const Frame frame = frameAt(at);
    if (frame.bytes == 0 || frame.rate == 0) {
      continue;
    }
    const std::size_t next = at + frame.bytes;
    if (next <= bytes.size() && (bytes.size() - next < kHeader || frameAt(next).bytes != 0)) {
      break;
    }
  }
  __int128 ticks = 0;
  while (at < bytes.size()) {
    const Frame frame = frameAt(at);
    if (frame.bytes == 0 || frame.rate == 0 || frame.bytes > bytes.size() - at) {
      break;
    }
    at += frame.bytes;
    ticks += static_cast<__int128>(frame.samples) * kTimestampHz * 1024 / frame.rate;
  }
  // Summed in 1/1024 ticks; the next whole one, so that no frame is cut.
  return static_cast<std::int64_t>((ticks + 1023) / 1024);
}

// Highest presentation timestamp carried by either selected elementary stream,
// found by scanning the tail of the file.
//
// This exists because the PROGRAM CLOCK REFERENCE IS NOT THE END OF THE MEDIA.
// A PCR states when a byte should arrive at the decoder, and 13818-1's whole
// buffering model puts the presentation of a picture one end-to-end buffer
// delay AFTER the byte that carried it. Deriving the duration from the last
// PCR therefore under-reports by exactly that delay -- typically 0.7 s to
// 0.9 s, always in the same direction. That is not a rounding error: it
// shortens the scrubber's range by most of a second, makes seeks near the end
// unrepresentable, and truncates real audio whenever the short value happens
// to land on the audio frame grid, which then starves the clock.
//
// Unwrapping cannot use a TimestampUnwrapper here, because a tail scan has not
// seen the stream that established the epoch. The PCR-derived end tick is
// within one buffer delay of the true end, so each raw 33-bit value is lifted
// into the epoch nearest that anchor -- exact integer arithmetic, and correct
// across the 33-bit wrap because a wrap period is 26 h 30 m while the
// ambiguity being resolved is under a second.
[[nodiscard]] bool probeLastPresentationTick(ReadWindow& window,
                                             const MpegTsFraming& framing,
                                             std::uint16_t videoPid,
                                             std::uint16_t audioPid,
                                             std::int64_t anchor,
                                             bool hasSound,
                                             std::int64_t& lastTick,
                                             LastSound& lastSound) noexcept {
  const std::uint64_t size = window.fileSize();
  bool found = false;
  // The same four-window (2 MiB) tail budget probeLastPcr uses, and for the
  // same reason: it is a bounded refusal boundary rather than an unbounded
  // hunt backwards through a file. Sound may end long before the picture. It
  // is looked for through 16 MiB, which is the five seconds that native
  // playback admits at 25 Mbit/s.
  constexpr int kWindows = 4, kSoundWindows = 32;
  std::uint64_t end = size;
  for (int attempt = 1;
       end > 0 && ((attempt <= kWindows && !found) ||
                   (attempt <= kSoundWindows && hasSound && !lastSound.found));
       ++attempt) {
    const std::uint64_t span =
        static_cast<std::uint64_t>(attempt) * kMpegTsProbeWindowBytes;
    const std::uint64_t from = size > span ? size - span : 0;
    PacketWalker walker(window, framing);
    std::uint64_t position = alignPacketOffset(framing, from);
    LastSound sound;
    while (position < end) {
      std::span<const std::byte> packet;
      const WalkStatus status = walker.next(position, packet);
      if (status) {
        break;
      }
      TsPacketHeader header{};
      if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
          !header.hasPayload || !header.payloadUnitStart ||
          header.payloadSize == 0) {
        continue;
      }
      if (header.pid != videoPid && header.pid != audioPid) {
        continue;
      }
      PesHeader pes{};
      if (decodeOpeningPesHeader(packet.subspan(header.payloadOffset,
                                                header.payloadSize),
                                 pes) != PesStatus::Ok ||
          !pes.hasPts) {
        continue;
      }
      const std::int64_t tick = liftNearAnchor(pes.pts, anchor);
      if (header.pid == audioPid) {
        sound = {tick, walker.startOf(position), true};
      }
      if (!found || tick > lastTick) {
        lastTick = tick;
        found = true;
      }
    }
    if (!lastSound.found) {
      lastSound = sound;
    }
    end = from;
  }
  return found;
}

}  // namespace

MpegTsPrepareOutcome prepareMpegTs(std::shared_ptr<SeekableByteReader> reader,
                                   std::filesystem::path path,
                                   const MediaSourceOpenOptions& requested,
                                   CancellationToken cancellation) noexcept {
  MpegTsPrepareOutcome result{};
  try {
    if (reader == nullptr || reader->size() == 0 || path.empty()) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = "mpeg-ts preparation requires a reader and a path";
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

    ReadWindow window(*state->reader);
    window.watch(cancellation);

    // --- framing -----------------------------------------------------------
    {
      const std::size_t probeBytes = static_cast<std::size_t>(
          std::min<std::uint64_t>(kSequentialReadBytes, state->readerSize));
      std::span<const std::byte> probe;
      if (const WalkStatus stop = window.view(0, probeBytes, probe)) {
        result.error = refusalOf(stop);
        if (stop == WalkCancelled) {
          result.status = MediaSourceOpenStatus::Cancelled;
          return result;
        }
        result.message = "could not read the mpeg-ts probe window";
        return result;
      }
      if (!detectMpegTsFraming(probe, state->readerSize, state->framing)) {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error = MediaRefusalClass::NotTransportStream;
        result.message = "no consistent transport stream packet framing";
        return result;
      }
    }

    // --- programs ----------------------------------------------------------
    ProgramScanResult programs{};
    {
      const MediaRefusalClass error =
          scanPrograms(window, state->framing, cancellation, programs);
      if (error == MediaRefusalClass::Cancelled) {
        result.status = MediaSourceOpenStatus::Cancelled;
        result.error = error;
        return result;
      }
      if (error != MediaRefusalClass::None) {
        result.status = error == MediaRefusalClass::Io
                            ? MediaSourceOpenStatus::Failed
                            : MediaSourceOpenStatus::Unsupported;
        result.error = error;
        result.message =
            error == MediaRefusalClass::MissingProgramTable
                ? "no program association table within the bounded scan"
                : "no program carries a video elementary stream";
        return result;
      }
    }
    state->programNumber = programs.pmt.programNumber;
    state->pcrPid = programs.pmt.pcrPid;

    // --- stream selection --------------------------------------------------
    MediaTrackInventory inventory{};
    const ElementaryStream* videoStream = nullptr;
    const ElementaryStream* audioStream = nullptr;
    std::uint8_t rejectedVideoType = 0;
    std::uint8_t rejectedAudioType = 0;
    bool maybeAudio = false;
    for (std::uint8_t i = 0; i < programs.pmt.streamCount; ++i) {
      const ElementaryStream& stream = programs.pmt.streams[i];
      if (stream.kind == MediaTrackKind::Video) {
        if (inventory.video < std::numeric_limits<std::uint8_t>::max()) {
          ++inventory.video;
        }
        if (videoStream == nullptr && stream.codec != MediaCodec::Unknown) {
          videoStream = &stream;
        } else if (videoStream == nullptr && rejectedVideoType == 0) {
          rejectedVideoType = stream.streamType;
        }
      } else if (stream.kind == MediaTrackKind::Audio) {
        if (inventory.audio < std::numeric_limits<std::uint8_t>::max()) {
          ++inventory.audio;
        }
        if (requested.selection.ignoreAudio) {
          continue;
        }
        // The first routable audio stream, unless the caller prefers a PID.
        if (requested.selection.preferredAudio &&
            stream.elementaryPid != *requested.selection.preferredAudio) continue;
        if (stream.codec != MediaCodec::Unknown && audioStream == nullptr) {
          audioStream = &stream;
        } else if (audioStream == nullptr && rejectedAudioType == 0) {
          rejectedAudioType = stream.streamType;
        }
      } else {
        maybeAudio |= stream.maybeAudio;
        if (inventory.metadata < std::numeric_limits<std::uint8_t>::max()) {
          ++inventory.metadata;
        }
      }
    }
    inventory.total = static_cast<std::uint8_t>(
        std::min<int>(255, inventory.video + inventory.audio +
                               inventory.metadata));

    if (videoStream == nullptr) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = rejectedVideoType != 0
                         ? MediaRefusalClass::UnsupportedStreamType
                         : MediaRefusalClass::ProgramSelection;
      // Name the refused type. MPEG-1 video (0x01) and MPEG-4 part 2 (0x10)
      // have no route; that gap must reach the caller by name rather than as
      // a silent skip.
      result.message =
          rejectedVideoType != 0
              ? std::string("mpeg-ts video stream type is not routable: 0x") +
                    "0123456789ABCDEF"[(rejectedVideoType >> 4) & 0x0FU] +
                    "0123456789ABCDEF"[rejectedVideoType & 0x0FU]
              : std::string("selected mpeg-ts program has no video stream");
      return result;
    }
    // Defensive rather than load-bearing: codecForStreamType already yields
    // only these three for a video-kind stream type, and anything else has
    // been refused by name above. It stays so that a future routing append
    // cannot reach the descriptor code below without a matching branch there.
    if (videoStream->codec != MediaCodec::H264 &&
        videoStream->codec != MediaCodec::Hevc &&
        videoStream->codec != MediaCodec::Mpeg2Video) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = MediaRefusalClass::UnsupportedStreamType;
      result.message =
          "mpeg-ts video admission is H.264, HEVC and MPEG-2 only";
      return result;
    }

    state->video.pid = videoStream->elementaryPid;
    state->video.streamType = videoStream->streamType;
    state->video.codec = videoStream->codec;
    state->video.kind = MediaTrackKind::Video;
    state->video.id = videoStream->elementaryPid;
    state->hasVideo = true;
    if (audioStream != nullptr) {
      state->audio.pid = audioStream->elementaryPid;
      state->audio.streamType = audioStream->streamType;
      state->audio.codec = audioStream->codec;
      state->audio.kind = MediaTrackKind::Audio;
      state->audio.id = audioStream->elementaryPid;
      state->hasAudio = true;
    }
    // A present soundtrack requires an admitted selection.
    if (!requested.selection.ignoreAudio && requested.selection.preferredAudio && !audioStream) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = MediaRefusalClass::UnsupportedStreamType;
      result.message = "Requested audio PID is unavailable";
      return result;
    }
    // No sound that is known as such, and a stream that may be some: mpv looks
    // into it. Here the film would play without a sound and without a word.
    if (audioStream == nullptr && maybeAudio && rejectedAudioType == 0 &&
        !requested.selection.ignoreAudio) {
      rejectedAudioType = static_cast<std::uint8_t>(TsStreamType::PrivatePes);
    }
    if (audioStream == nullptr && rejectedAudioType != 0) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = MediaRefusalClass::UnsupportedStreamType;
      result.message = "mpeg-ts audio stream type is not routable: " +
                       hexStreamType(rejectedAudioType);
      return result;
    }

    // --- first access units ------------------------------------------------
    FirstUnitFacts facts{};
    {
      const bool audioIsLatm =
          state->hasAudio &&
          state->audio.streamType ==
              static_cast<std::uint8_t>(TsStreamType::LatmAac);
      const MediaRefusalClass error = scanFirstUnits(
          window, state->framing, state->video.pid, state->video.codec,
          state->hasAudio ? state->audio.pid : kNullPid, audioIsLatm,
          state->hasAudio && state->audio.codec == MediaCodec::Aac &&
              !audioIsLatm,
          cancellation, facts);
      if (error == MediaRefusalClass::Cancelled) {
        result.status = MediaSourceOpenStatus::Cancelled;
        result.error = error;
        return result;
      }
      if (error != MediaRefusalClass::None) {
        result.error = error;
        result.message = "mpeg-ts elementary stream scan failed";
        return result;
      }
    }
    if (!facts.hasVideoPts) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "no video presentation timestamp in the bounded scan";
      return result;
    }
    if (!facts.hasParameterSets) {
      result.status = MediaSourceOpenStatus::Unsupported;
      result.error = MediaRefusalClass::CodecConfiguration;
      result.message =
          state->video.codec == MediaCodec::Mpeg2Video
              ? "no in-band MPEG-2 sequence header in the bounded scan"
          : state->video.codec == MediaCodec::Hevc
              ? "no in-band HEVC VPS/SPS/PPS in the bounded scan"
              : "no in-band H.264 parameter sets in the bounded scan";
      return result;
    }

    // --- video frame extent -------------------------------------------------
    // See AssetState::videoFrameDurationTicks for why this is established here
    // and never left to a downstream guess.
    if (state->video.codec == MediaCodec::Mpeg2Video) {
      const std::optional<Mpeg2SequenceHeader> sequence =
          parseMpeg2SequenceHeader(facts.parameterSets);
      if (sequence) {
        state->videoFrameDurationTicks =
            mpeg2FrameDurationTicks(sequence->frameRateCode);
      }
    }
    if (state->videoFrameDurationTicks == 0) {
      state->videoFrameDurationTicks = measuredFrameDurationTicks(facts);
    }
    if (state->videoFrameDurationTicks == 0) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message =
          "no exact video frame extent could be established from the stream";
      return result;
    }

    // --- timeline ----------------------------------------------------------
    state->audioOriginTick = facts.firstAudioPts;
    const auto originFrom = [&](std::int64_t video, std::int64_t audio) {
      return facts.hasAudioPts ? std::min(video, audio) : video;
    };
    state->originTick = originFrom(facts.firstVideoPts, facts.firstAudioPts);

    ClockPoint firstPcr;
    std::uint64_t lastPcrBase = 0;
    MediaTime duration{};
    std::optional<MediaTime> soundEnd;
    if (state->pcrPid != kNullPid &&
        findClock(window, state->framing, state->pcrPid,
                  state->framing.firstSyncOffset, state->readerSize,
                  firstPcr) == WalkOk &&
        probeLastPcr(window, state->framing, state->pcrPid, lastPcrBase)) {
      TimestampUnwrapper pcrUnwrap;
      const std::int64_t first = pcrUnwrap.extend(
          static_cast<std::uint64_t>(firstPcr.tick));
      const std::int64_t last = pcrUnwrap.extend(lastPcrBase);
      // The index and the tail probe live on the PCR's epoch, and the first
      // PTS of either stream may sit across a 33-bit wrap from the first PCR
      // (a PTS runs up to a buffer delay ahead). Lift the origins onto it so
      // every comparison between the two timelines is a plain integer one.
      const auto lift = [&](std::int64_t tick) {
        return liftNearAnchor(
            static_cast<std::uint64_t>(tick % kTimestampModulus), first);
      };
      state->audioOriginTick = lift(facts.firstAudioPts);
      state->originTick =
          originFrom(lift(facts.firstVideoPts), state->audioOriginTick);
      std::int64_t endTick = last;
      // The last PCR is a floor on the end of the media, never the end itself.
      // Prefer the highest presentation timestamp either selected stream
      // carries, extended by one video frame so the final picture's whole
      // interval is inside the timeline.
      std::int64_t lastPresentation = 0;
      LastSound lastSound;
      if (probeLastPresentationTick(
              window, state->framing, state->video.pid,
              state->hasAudio ? state->audio.pid : kNullPid, last,
              facts.hasAudioPts, lastPresentation, lastSound)) {
        std::int64_t presentationEnd =
            lastPresentation +
            static_cast<std::int64_t>(state->videoFrameDurationTicks);
        if (lastSound.found) {
          const std::optional<std::int64_t> ticks =
              lastSoundTicks(*state->reader, state->framing, state->audio.pid,
                             state->audio.codec,
                             facts.hasLatmConfig ? &facts.latmConfig : nullptr,
                             lastSound);
          presentationEnd = std::max(presentationEnd, lastSound.tick + ticks.value_or(0));
          if (ticks) {
            soundEnd = mediaTimeFromTicks(
                lastSound.tick + *ticks - state->originTick, kTimestampHz);
          }
        }
        if (presentationEnd > endTick) {
          endTick = presentationEnd;
        }
      }
      if (endTick > first) {
        const std::optional<MediaTime> span =
            mediaTimeFromTicks(endTick - state->originTick,
                               kTimestampHz);
        if (span && span->value > 0) {
          duration = *span;
        }
      }
      state->firstClock = first;
      state->endTick = endTick;
    }
    if (cancellation.cancelled()) {
      result.status = MediaSourceOpenStatus::Cancelled;
      result.error = MediaRefusalClass::Cancelled;
      return result;
    }
    if (!duration.valid()) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "could not derive a positive duration from the PCR";
      return result;
    }

    if (!state->intact()) {
      result.error = MediaRefusalClass::FileChanged;
      result.message = "file identity changed during preparation";
      return result;
    }

    // --- descriptor --------------------------------------------------------
    auto descriptor = std::make_shared<MediaSourceDescriptor>();
    descriptor->duration = duration;
    descriptor->program = state->programNumber;
    descriptor->inventory = inventory;

    if (state->video.codec == MediaCodec::Mpeg2Video) {
      // MPEG-2 needs NO decoder configuration record at all: the sequence
      // header is in-band and CMVideoFormatDescriptionCreate takes a null
      // extensions dictionary.
      // `inspectVideoCodecConfiguration` therefore has nothing to inspect, and
      // the geometry gate it would have applied is restated by hand here so
      // MPEG-2 is held to the same admission envelope as every other codec.
      const std::optional<Mpeg2SequenceHeader> sequence =
          parseMpeg2SequenceHeader(facts.parameterSets);
      if (!sequence || sequence->width == 0 || sequence->height == 0) {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error = MediaRefusalClass::CodecConfiguration;
        result.message = "in-band MPEG-2 sequence header has no geometry";
        return result;
      }
      if (!state->limits.codedDimensionsAdmitted(sequence->width,
                                                 sequence->height)) {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error = MediaRefusalClass::CodedDimensionLimit;
        // Both numbers, not just the word "exceeds": the cap is a constant the
        // reader of a stderr capture does not have in front of them.
        result.message = codedDimensionRefusalMessage(sequence->width,
                                                      sequence->height);
        return result;
      }
      MediaTrackDescriptor track{};
      track.id = state->video.id;
      track.kind = MediaTrackKind::Video;
      track.codec = MediaCodec::Mpeg2Video;
      track.timeBase = MediaTime{1, kTimestampHz};
      track.duration = duration;
      // The validator admits a None configuration kind only with an empty
      // configuration vector, which is exactly the truth for MPEG-2.
      track.codecConfigurationKind = MediaCodecConfigurationKind::None;
      track.codecConfiguration.clear();
      MediaVideoFormat format{};
      format.codedWidth = sequence->width;
      format.codedHeight = sequence->height;
      format.displayWidth = sequence->width;
      format.displayHeight = sequence->height;
      format.bitsPerComponent = 8;
      format.progressive = true;
      format.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
      track.video = format;
      descriptor->selectedVideo = track.id;
      descriptor->tracks.push_back(std::move(track));
    } else {
      // H.264 and HEVC share every step from here: both arrive as Annex-B
      // with in-band parameter sets, both have their out-of-band record
      // synthesized from exactly those sets, and both hand that record to the
      // one shared inspector rather than trusting the synthesis.
      const bool hevc = state->video.codec == MediaCodec::Hevc;
      const MediaCodecConfigurationKind configurationKind =
          hevc ? MediaCodecConfigurationKind::HvcC
               : MediaCodecConfigurationKind::AvcC;
      std::vector<std::byte> avcc;
      const bool built = hevc ? buildHvcCFromAnnexB(facts.parameterSets, avcc)
                              : buildAvcCFromAnnexB(facts.parameterSets, avcc);
      if (!built) {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error = MediaRefusalClass::CodecConfiguration;
        result.message =
            hevc ? "could not synthesize an hvcC from in-band VPS/SPS/PPS"
                 : "could not synthesize an avcC from in-band SPS/PPS";
        return result;
      }
      auto codecLimits = VideoCodecConfigurationLimits::from(state->limits);
      // The transport stream has no colour box at all -- no `colr`, no
      // Matroska Colour element -- so the SPS VUI is the ONLY colour
      // statement, and this flag is what lets the shared SPS parser carry a
      // BT.2020/PQ or HLG one through instead of refusing it.
      //
      // The flag's own contract (video_codec_configuration.hpp) is that a
      // route may turn it on only if it also carries the colour description
      // onto the CMVideoFormatDescription it synthesizes. This route does:
      // createVideoFormatDescription (core_media_carriage) writes ColorPrimaries,
      // TransferFunction and YCbCrMatrix extensions from exactly the facts
      // mapped below. Turning this on WITHOUT that would hand VideoToolbox a
      // PQ stream with nothing to attach to the surface, which renders as
      // washed-out SDR -- worse than a named refusal.
      codecLimits.admitHighDynamicRangeColor = true;
      const VideoCodecConfigurationInspection inspection =
          inspectVideoCodecConfiguration(state->video.codec,
                                         configurationKind, avcc, codecLimits);
      if (!inspection.admitted()) {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error =
            inspection.error ==
                    VideoCodecConfigurationError::DimensionLimitExceeded
                ? MediaRefusalClass::CodedDimensionLimit
                : MediaRefusalClass::CodecConfiguration;
        // Name the inspector's own verdict: a byte-correct record can still be
        // refused for a color-description envelope the synthesis has no say
        // in, and "refused" alone does not say which.
        result.message =
            std::string(hevc ? "synthesized hvcC was refused by the shared "
                               "codec inspector: "
                             : "synthesized avcC was refused by the shared "
                               "codec inspector: ") +
            videoCodecConfigurationErrorName(inspection.error);
        return result;
      }
      const VideoCodecConfigurationFacts& codec = *inspection.facts;
      state->frameNumberBits = codec.frameNumberBits;

      MediaTrackDescriptor track{};
      track.id = state->video.id;
      track.kind = MediaTrackKind::Video;
      track.codec = state->video.codec;
      track.timeBase = MediaTime{1, kTimestampHz};
      track.duration = duration;
      track.codecConfigurationKind = configurationKind;
      track.codecConfiguration = std::move(avcc);
      MediaVideoFormat format{};
      format.codedWidth = codec.width;
      format.codedHeight = codec.height;
      format.displayWidth = codec.width;
      format.displayHeight = codec.height;
      format.bitsPerComponent = codec.bitDepth;
      format.progressive = true;
      format.sampleFormat = codec.sampleFormat;
      if (codec.color.colorDescriptionPresent) {
        format.colorPrimaries =
            mediaColorPrimariesFromIso(codec.color.colorPrimaries);
        format.transferFunction =
            mediaTransferFunctionFromIso(codec.color.transferCharacteristics);
        format.matrixCoefficients =
            mediaMatrixCoefficientsFromIso(codec.color.matrixCoefficients);
      }
      track.video = format;
      descriptor->selectedVideo = track.id;
      descriptor->tracks.push_back(std::move(track));
    }

    if (state->hasAudio) {
      MediaTrackDescriptor track{};
      track.id = state->audio.id;
      track.kind = MediaTrackKind::Audio;
      track.codec = state->audio.codec;
      // As long as the file, if the last of the sound was not found.
      track.duration = soundEnd && soundEnd->value > 0 ? *soundEnd : duration;
      MediaAudioFormat format{};
      bool admitted = false;

      const std::span<const std::byte> audioHeader(
          facts.audioHeaderBytes.data(), facts.audioHeaderSize);
      if (state->audio.codec == MediaCodec::Aac) {
        // ONE admission for two framings. ADTS restates the configuration in a
        // fixed header on every frame and the ASC is synthesized from it;
        // LOAS/LATM carries a real AudioSpecificConfig inside its
        // StreamMuxConfig and the ASC is READ, not synthesized. From the ASC
        // onwards -- cookie, sample rate, channel count, the 1024-frame grid,
        // the audio-authoritative clock -- the two are the same stream, which
        // is why LATM needs no MediaCodec value of its own.
        const bool latm = state->audio.streamType ==
                          static_cast<std::uint8_t>(TsStreamType::LatmAac);
        std::array<std::byte, kMaximumLatmAudioSpecificConfigBytes> config{};
        std::size_t configSize = 0;
        bool haveConfig = false;
        if (latm) {
          if (facts.hasLatmConfig) {
            const std::span<const std::byte> asc = facts.latmConfig.config();
            if (!asc.empty() && asc.size() <= config.size()) {
              std::memcpy(config.data(), asc.data(), asc.size());
              configSize = asc.size();
              haveConfig = true;
            }
          }
        } else {
          AdtsHeader adts{};
          std::array<std::byte, 2> adtsConfig{};
          if (facts.hasAudioHeader && parseAdtsHeader(audioHeader, adts) &&
              audioSpecificConfigFromAdts(adts, adtsConfig)) {
            std::memcpy(config.data(), adtsConfig.data(), adtsConfig.size());
            configSize = adtsConfig.size();
            haveConfig = true;
          }
        }
        if (haveConfig) {
          const AacLcAdmission admission = parseAacLcAudioSpecificConfig(
              std::span<const std::byte>(config.data(), configSize));
          if (admission.admitted()) {
            const std::optional<AacLcEsDescriptorCookie> cookie =
                buildAacLcEsDescriptorCookie(*admission.configuration);
            if (cookie) {
              track.timeBase = MediaTime{
                  1, static_cast<std::int32_t>(
                         admission.configuration->sampleRate)};
              track.codecConfigurationKind =
                  MediaCodecConfigurationKind::AudioMagicCookie;
              track.codecConfiguration.assign(cookie->view().begin(),
                                              cookie->view().end());
              format.sampleRate =
                  static_cast<double>(admission.configuration->sampleRate);
              format.channels = admission.configuration->channelCount;
              format.formatTag =
                  mediaCodecFacts(MediaCodec::Aac).coreAudioFormatTag;
              format.framesPerPacket = kAacLcSamplesPerAccessUnit;
              applyChannelLayoutTag(&format,
                                    admission.configuration->channelCount);
              state->audio.sampleRate = admission.configuration->sampleRate;
              state->audio.channels = admission.configuration->channelCount;
              state->audio.samplesPerFrame = kAacLcSamplesPerAccessUnit;
              if (latm) {
                // Retained so the platform layer's per-frame LOAS walk can
                // start on any frame, including one a seek landed on that
                // reuses this config without restating it.
                state->latmConfig = facts.latmConfig;
              }
              admitted = true;
            }
          }
        }
      } else if (state->audio.codec == MediaCodec::Ac3 ||
                 state->audio.codec == MediaCodec::Eac3) {
        // AC-3 and E-AC-3 restate every parameter in each syncframe and take
        // NO magic cookie: AudioConverterNew succeeds with the cookie property
        // never set. This reuses the codec-level header rule, not Matroska's
        // block-level framing: a TS PES carries whole syncframes back to back
        // and the media source splits them itself.
        Ac3SyncFrame frame{};
        if (facts.hasAudioHeader &&
            codec::readAc3SyncframeHeader(audioHeader, frame) ==
                codec::Ac3AdmissionError::None &&
            frame.channels > 0 &&
            frame.channels <= state->limits.maximumAudioChannels &&
            frame.sampleRate > 0) {
          track.timeBase =
              MediaTime{1, static_cast<std::int32_t>(frame.sampleRate)};
          track.codecConfigurationKind = MediaCodecConfigurationKind::None;
          format.sampleRate = static_cast<double>(frame.sampleRate);
          format.channels = frame.channels;
          format.formatTag =
              mediaCodecFacts(state->audio.codec).coreAudioFormatTag;
          // A-52 codes 6 blocks of 256 samples per syncframe. E-AC-3 may code
          // 1, 2, 3 or 6, and the parser READS which: describing a short-block
          // stream as 1536 frames per packet would mis-time the
          // audio-authoritative clock by up to six times. A frame
          // that restates a different count mid-stream is still refused by the
          // per-frame walk in the media source.
          format.framesPerPacket = frame.samplesPerFrame;
          applyChannelLayoutTag(&format, frame.channels);
          state->audio.sampleRate = frame.sampleRate;
          state->audio.channels = frame.channels;
          state->audio.samplesPerFrame = frame.samplesPerFrame;
          // Held to the same channel limit as every other codec on this route
          // (checked above). `channels` counts the LFE channel, so a 5.1
          // stream is six channels, and layouts wider than stereo take the
          // same tag-less path as 5.1 AAC.
          admitted = frame.samplesPerFrame > 0;
        }
      } else if (state->audio.codec == MediaCodec::Mp3) {
        MpegAudioFrame frame{};
        if (facts.hasAudioHeader &&
            codec::readMpegAudioFrameHeader(audioHeader, frame) ==
                codec::MpegAudioAdmissionError::None &&
            frame.channels > 0 && frame.channels <= 2) {
          track.timeBase =
              MediaTime{1, static_cast<std::int32_t>(frame.sampleRate)};
          track.codecConfigurationKind = MediaCodecConfigurationKind::None;
          format.sampleRate = static_cast<double>(frame.sampleRate);
          format.channels = frame.channels;
          format.formatTag =
              frame.layer == 3
                  ? mediaCodecFacts(MediaCodec::Mp3).coreAudioFormatTag
                  : codec::kMpegLayer2FormatTag;
          format.framesPerPacket = frame.samplesPerFrame;
          applyChannelLayoutTag(&format, frame.channels);
          state->audio.sampleRate = frame.sampleRate;
          state->audio.channels = frame.channels;
          state->audio.samplesPerFrame = frame.samplesPerFrame;
          admitted = true;
        }
      }

      if (admitted) {
        track.audio = format;
        descriptor->selectedAudio = track.id;
        descriptor->tracks.push_back(std::move(track));
      } else {
        result.status = MediaSourceOpenStatus::Unsupported;
        result.error = MediaRefusalClass::CodecConfiguration;
        result.message = "mpeg-ts audio configuration refused: " +
                         audioRefusalReason(state->audio.streamType,
                                            state->audio.codec, facts);
        return result;
      }
    }

    std::string descriptorError;
    if (!validateMediaSourceDescriptor(*descriptor, state->limits,
                                       &descriptorError)) {
      result.error = MediaRefusalClass::CodecConfiguration;
      result.message = std::move(descriptorError);
      return result;
    }
    state->descriptor = descriptor;

    auto asset = std::shared_ptr<MpegTsPreparedAsset>(new MpegTsPreparedAsset(
        std::make_unique<MpegTsPreparedAsset::Impl>(state)));

    if (requested.initialPosition) {
      const MpegTsPlanOutcome planned =
          asset->planGeneration(requested.initialPosition->target,
                                requested.initialPosition->mode, cancellation);
      if (planned.status != MediaSourceOpenStatus::Ready) {
        result.status = planned.status;
        result.error = planned.error;
        result.message = planned.message;
        return result;
      }
    }

    result.status = MediaSourceOpenStatus::Ready;
    result.error = MediaRefusalClass::None;
    result.asset = std::move(asset);
    return result;
  } catch (...) {
    result.error = MediaRefusalClass::Io;
    result.message = "mpeg-ts preparation allocation failed";
    return result;
  }
}

MpegTsPrepareOutcome
prepareMpegTsLocalFile(const std::filesystem::path& path,
                       const MediaSourceOpenOptions& options,
                       CancellationToken cancellation) noexcept {
  if (cancellation.cancelled()) {
    return {MediaSourceOpenStatus::Cancelled, MediaRefusalClass::Cancelled, nullptr,
            {}};
  }
  std::shared_ptr<StableFileReader> reader = StableFileReader::open(path);
  if (reader == nullptr) {
    return {MediaSourceOpenStatus::Failed, MediaRefusalClass::Io, nullptr,
            "could not open the local mpeg-ts file"};
  }
  MpegTsPrepareOutcome outcome =
      prepareMpegTs(reader, path, options, cancellation);
  if (outcome.asset) {
    const_cast<AssetState*>(outcome.asset->impl_->state.get())->localReader =
        std::move(reader);
  }
  return outcome;
}

}  // namespace wam::media::mpegts
