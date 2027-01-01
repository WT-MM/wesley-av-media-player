#include "media/mpegts_demuxer.hpp"

#include "media/codec/aac.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/media_codec_facts.hpp"
#include "media/media_iso_color.hpp"
#include "media/video_codec_configuration.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <mutex>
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
// Local file reader
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Windowed sequential reader
// ---------------------------------------------------------------------------

// One 64 KiB workspace, reused for the life of the walk. Reset counts, never
// free capacity: this object is a member of every scan and cursor, and no
// packet read allocates.
class ReadWindow {
 public:
  explicit ReadWindow(SeekableByteReader& reader) noexcept
      : reader_(&reader), fileSize_(reader.size()) {}

  [[nodiscard]] std::uint64_t fileSize() const noexcept { return fileSize_; }

  // Returns exactly `length` bytes at `offset`, or an empty span. The window
  // is refilled at `offset` when the request straddles or misses it, so a
  // packet crossing the window edge costs one refill, never a partial read.
  [[nodiscard]] std::span<const std::byte> at(std::uint64_t offset,
                                              std::size_t length) noexcept {
    if (length == 0) {
      return {};
    }
    if (length > storage_.size() || offset > fileSize_ ||
        length > fileSize_ - offset) {
      return {};
    }
    if (!(offset >= windowOffset_ && windowSize_ >= length &&
          offset - windowOffset_ <= windowSize_ - length)) {
      const std::uint64_t available = fileSize_ - offset;
      const std::size_t want = static_cast<std::size_t>(
          std::min<std::uint64_t>(storage_.size(), available));
      if (!reader_->readAt(offset, std::span<std::byte>(storage_.data(),
                                                        want))) {
        windowSize_ = 0;
        return {};
      }
      windowOffset_ = offset;
      windowSize_ = want;
      ++refills_;
    }
    return std::span<const std::byte>(
        storage_.data() + (offset - windowOffset_), length);
  }

  [[nodiscard]] std::uint64_t refills() const noexcept { return refills_; }

 private:
  SeekableByteReader* reader_{nullptr};
  std::uint64_t fileSize_{0};
  std::uint64_t windowOffset_{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t refills_{0};
  std::size_t windowSize_{0};
  std::array<std::byte, kMpegTsReadWindowBytes> storage_{};
};

// ---------------------------------------------------------------------------
// Access-unit assembly for one elementary stream
// ---------------------------------------------------------------------------

// The exact 90 kHz timeline value of a raw 33-bit timestamp, extended past
// rollover and rebased on the stream origin.
struct StreamWalk {
  TimestampUnwrapper pts;
  TimestampUnwrapper dts;
  ContinuityTracker continuity;
  // The previous payload of this PID, to confirm a repeated counter is a
  // true duplicate.
  std::array<std::byte, 184> lastPayload{};
  std::uint8_t lastPayloadSize{0};
  std::array<std::byte, kMpegTsAccessUnitProbeBytes> probe{};
  std::uint64_t firstPacketOffset{0};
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
  std::uint32_t packetCount{0};
  std::uint16_t pid{kNullPid};
  MediaCodec codec{MediaCodec::Unknown};
  bool video{false};
  bool randomAccess{false};
  // Sticky across units, deliberately: it is a property of the STREAM's
  // prologue size, not of any one access unit, and the only consumer is a
  // refusal message that wants to know whether the scan ever ran out of probe
  // before reaching a picture. Never cleared: beginUnit leaves it alone and
  // finishUnit only ever sets it.
  bool probeEndedBeforeSlice{false};

  // ---- Access-unit mode (H.264 and HEVC) ---------------------------------
  //
  // 13818-1 does not require a PES packet to hold one whole access unit, and
  // some segmenters cut PES packets at fixed sizes, so a picture can begin in
  // the middle of one PES and end in the middle of the next. In this mode a
  // unit is one ACCESS UNIT, cut where H.264 7.4.1.2.3 / HEVC 7.4.2.4.4 say
  // one begins, wherever the PES boundaries fall; a stream with one access
  // unit per PES produces exactly the samples the PES mode would.
  //
  // Timing follows 13818-1 2.4.3.7: a PES timestamp belongs to the FIRST
  // access unit that commences in that PES. Any later unit commencing in the
  // same PES has no timestamp of its own and is published untimed, which
  // every consumer refuses.
  bool splitsAccessUnits{false};
  // Elementary-stream bytes seen so far (PES payload only, headers excluded).
  std::uint64_t esPosition{0};
  std::uint64_t unitStartEs{0};
  // Where the walk takes up the stream. `anchorSkip` set: the first PES's
  // payload holds this many bytes before an access unit that begins exactly
  // there (a plan computed it). Unset: if the first PES payload opens with a
  // start code it begins a unit (the one-unit-per-PES layout); otherwise the
  // bytes before the first boundary are the tail of an unseen unit.
  std::optional<std::uint32_t> anchorSkip;
  bool synced{false};
  // Synced, but the first PES's ES bytes are not yet in view (its header is
  // longer than the packet that opened it).
  bool opening{false};
  // Bytes of the current PES header still to skip in the following packets.
  std::uint32_t pesHeaderRemaining{0};
  std::uint64_t anchorEs{0};
  bool awaitingAnchor{false};
  // A unit whose start was found by guessing what came before it is dropped
  // unless it opens with an access unit delimiter; the boundaries after it are
  // exact because the walk then knows where the previous unit began.
  bool unitTrusted{true};
  bool seenVcl{false};
  // The latest PES header's timing, until an access unit claims it.
  struct PendingPes {
    std::optional<std::int64_t> ptsTick;
    std::optional<std::int64_t> dtsTick;
    std::uint64_t packetOffset{0};
    std::uint64_t esStart{0};
    bool randomAccess{false};
    bool claimed{true};
  } pes, previousPes;
  // Same, for the unit under construction: which PES it commenced in.
  std::uint64_t unitPesPacketOffset{0};
  std::uint32_t unitPesSkip{0};
  // Start-code scanner. `zeros` counts the run of zero bytes before the
  // current byte; after a start code, up to three bytes are collected to
  // classify the NAL unit.
  std::uint32_t zeros{0};
  std::uint64_t startCodeEs{0};
  std::array<std::uint8_t, 3> nal{};
  std::uint8_t nalFilled{0};
  bool inNalHeader{false};
  // The last eight ES bytes, so a unit's probe can start at bytes the scanner
  // consumed before it knew a unit began there (start code and NAL header).
  std::array<std::byte, 8> recent{};
  // Recent packets of this PID: where each one's ES bytes sit, so a cut that
  // falls a few bytes back (a start code straddling packets) maps to a packet.
  struct PacketSpan {
    std::uint64_t packetOffset{0};
    std::uint64_t esStart{0};
    std::uint32_t esLength{0};
    std::uint32_t payloadSkip{0};  // PES header bytes before the ES bytes
  };
  std::array<PacketSpan, 8> spans{};
  std::uint32_t spanCount{0};
  // A second unit finished by the same packet, which every caller takes
  // before it feeds the next one. It happens when the first unit's successor
  // began with a start code straddling the PES boundary -- so that successor
  // commenced in, and owns the timestamp of, the PREVIOUS PES -- and is short
  // enough that the next boundary falls in the same TS packet.
  std::optional<MpegTsCompressedSample> held;

  void beginUnit(std::uint64_t offset) noexcept {
    firstPacketOffset = offset;
    rawBytes = 0;
    probeFilled = 0;
    headerSkipBytes = 0;
    packetCount = 0;
    phase = Phase::AwaitingHeader;
    ptsTick.reset();
    randomAccess = false;
  }

  [[nodiscard]] bool collecting() const noexcept { return phase != Phase::Idle; }

  void discardUnit() noexcept {
    phase = Phase::Idle;
    rawBytes = 0;
    probeFilled = 0;
  }

  // Appends one packet's payload. Only the bounded probe prefix is copied;
  // everything beyond it is counted, never moved. This is the single place the
  // demuxer touches payload bytes, and it touches at most
  // kMpegTsAccessUnitProbeBytes per unit.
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
    ++packetCount;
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
  // The sparse PCR index (see "--- index ---" in prepare). Only its first
  // probe is taken at prepare; planGeneration extends it, in probe order and
  // under indexMutex, just far enough to bracket its target (extendIndex).
  // Reserved to its final capacity up front, so appending never moves the
  // entries a concurrent planner is reading; existing entries never change.
  mutable std::mutex indexMutex;
  mutable std::vector<MpegTsIndexEntry> index;
  mutable TimestampUnwrapper indexUnwrap;
  mutable std::size_t indexProbesDone{0};
  std::size_t indexProbeCount{0};
  std::int64_t originTick{0};
  std::int64_t endTick{0};
  std::uint16_t programNumber{0};
  std::uint16_t pcrPid{kNullPid};
  TrackFacts video{};
  TrackFacts audio{};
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
  std::int64_t videoOriginTick{0};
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

  [[nodiscard]] bool unchanged() const noexcept {
    return reader != nullptr && reader->size() == readerSize &&
           (localReader == nullptr || localReader->unchanged());
  }
};

// Takes index probes, in order, until the newest entry's tick exceeds
// `untilTick` or every probe is done. Requires indexMutex. Returns false with
// `result` filled on cancellation or the entry cap.
template <typename Result>
bool extendIndex(const AssetState& state, std::int64_t untilTick,
                 CancellationToken cancellation, Result& result) noexcept;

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
// Packet walking shared by every scan, the cursor and the gather
// ---------------------------------------------------------------------------

namespace {

enum class WalkStatus : std::uint8_t {
  Ok,
  End,
  Resynchronized,
  Io,
};

// Advances to the next transport packet, resynchronizing across corruption.
// `offset` is in/out: on Ok it names the packet returned and is advanced past
// it. Resynchronization is reported, never silent — a caller that must not
// tolerate loss can refuse on the verdict.
class PacketWalker {
 public:
  PacketWalker(ReadWindow& window, MpegTsFraming framing) noexcept
      : window_(&window), framing_(framing) {}

  [[nodiscard]] WalkStatus next(std::uint64_t& offset,
                                std::span<const std::byte>& packet) noexcept {
    if (offset >= window_->fileSize()) {
      return WalkStatus::End;
    }
    std::span<const std::byte> bytes = window_->at(offset, kTsPacketBytes);
    if (!bytes.empty() && bytes[0] == kSyncByte) {
      packet = bytes;
      offset += framing_.packetStride;
      return WalkStatus::Ok;
    }
    if (bytes.empty()) {
      // Either a short tail or a read failure; a tail shorter than one packet
      // is the end of usable data, not an error.
      return offset + kTsPacketBytes > window_->fileSize() ? WalkStatus::End
                                                           : WalkStatus::Io;
    }
    return resynchronize(offset, packet);
  }

  [[nodiscard]] std::uint32_t resynchronizations() const noexcept {
    return resynchronizations_;
  }

 private:
  // Byte-wise search for a position whose sync byte repeats at the stride.
  // Bounded by one read window per attempt and by kResyncWindowPackets total,
  // so corruption costs a bounded scan and never an unbounded hunt.
  [[nodiscard]] WalkStatus resynchronize(std::uint64_t& offset,
                                         std::span<const std::byte>& packet) noexcept {
    static constexpr std::uint64_t kResyncSpanBytes{4U * 1024U * 1024U};
    const std::uint64_t limit = std::min<std::uint64_t>(
        window_->fileSize(), offset + kResyncSpanBytes);
    for (std::uint64_t candidate = offset; candidate + kTsPacketBytes <= limit;
         ++candidate) {
      const std::span<const std::byte> head = window_->at(candidate, 1);
      if (head.empty()) {
        return WalkStatus::Io;
      }
      if (head[0] != kSyncByte) {
        continue;
      }
      // Confirm with the next packet's sync byte where one exists.
      const std::uint64_t follower = candidate + framing_.packetStride;
      if (follower + 1 <= window_->fileSize()) {
        const std::span<const std::byte> nextHead = window_->at(follower, 1);
        if (nextHead.empty() || nextHead[0] != kSyncByte) {
          continue;
        }
      }
      const std::span<const std::byte> bytes =
          window_->at(candidate, kTsPacketBytes);
      if (bytes.empty()) {
        return WalkStatus::Io;
      }
      ++resynchronizations_;
      packet = bytes;
      offset = candidate + framing_.packetStride;
      return WalkStatus::Resynchronized;
    }
    offset = limit;
    return WalkStatus::End;
  }

  ReadWindow* window_{nullptr};
  MpegTsFraming framing_{};
  std::uint32_t resynchronizations_{0};
};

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
std::span<const MpegTsIndexEntry> MpegTsPreparedAsset::index() const noexcept {
  // The complete index: whatever planning has not taken yet is taken now.
  const AssetState& state = *impl_->state;
  std::scoped_lock lock(state.indexMutex);
  MpegTsPlanOutcome ignored{};
  static_cast<void>(extendIndex(state, std::numeric_limits<std::int64_t>::max(),
                                CancellationToken{}, ignored));
  return {state.index.data(), state.index.size()};
}
std::int64_t MpegTsPreparedAsset::originTick() const noexcept {
  return impl_->state->originTick;
}

MediaTime MpegTsPreparedAsset::videoOriginTime() const noexcept {
  const AssetState& state = *impl_->state;
  const std::optional<MediaTime> time =
      rebasedTime(state.videoOriginTick, state.originTick);
  return time.value_or(MediaTime{});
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

struct MpegTsCursor::Impl {
  std::shared_ptr<const AssetState> state;
  std::unique_ptr<ReadWindow> window;
  std::optional<PacketWalker> walker;
  StreamWalk walk;
  std::uint64_t position{0};
  std::uint32_t continuityGaps{0};
  bool ended{false};
};

MpegTsCursor::MpegTsCursor(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
MpegTsCursor::~MpegTsCursor() = default;
MpegTsCursor::MpegTsCursor(MpegTsCursor&&) noexcept = default;
MpegTsCursor& MpegTsCursor::operator=(MpegTsCursor&&) noexcept = default;

std::uint32_t MpegTsCursor::continuityGaps() const noexcept {
  return impl_ == nullptr ? 0U : impl_->continuityGaps;
}
std::uint32_t MpegTsCursor::resynchronizations() const noexcept {
  if (impl_ == nullptr || !impl_->walker) {
    return 0;
  }
  return impl_->walker->resynchronizations();
}

namespace {

// Completes the access unit the walk holds and turns it into a sample.
[[nodiscard]] std::optional<MpegTsCompressedSample>
finishUnit(const AssetState& state, StreamWalk& walk, MediaTrackId track,
           std::uint64_t scanEnd) noexcept {
  // In access-unit mode `rawBytes` and the probe hold the unit alone and
  // `headerSkipBytes` locates its first byte inside its first packet; in PES
  // mode both still include the PES header.
  const std::uint32_t probeStart =
      walk.splitsAccessUnits ? 0U : walk.headerSkipBytes;
  if (walk.phase != StreamWalk::Phase::Collecting ||
      walk.rawBytes <= probeStart) {
    walk.discardUnit();
    return std::nullopt;
  }
  MpegTsCompressedSample sample{};
  sample.firstPacketOffset = walk.firstPacketOffset;
  sample.packetScanEnd = scanEnd;
  sample.payloadBytes = walk.rawBytes - probeStart;
  sample.headerSkipBytes = walk.headerSkipBytes;
  sample.pesPacketOffset = walk.splitsAccessUnits ? walk.unitPesPacketOffset
                                                  : walk.firstPacketOffset;
  sample.pesPayloadSkip = walk.splitsAccessUnits ? walk.unitPesSkip : 0U;
  sample.track = track;
  sample.pid = walk.pid;
  sample.kind = walk.video ? MediaSampleKind::EncodedVideo
                           : MediaSampleKind::EncodedAudio;

  if (walk.ptsTick) {
    const std::optional<MediaTime> presentation =
        rebasedTime(*walk.ptsTick, state.originTick);
    if (!presentation) {
      walk.discardUnit();
      return std::nullopt;
    }
    sample.presentationTime = *presentation;
  }
  const std::optional<MediaTime> decode =
      rebasedTime(walk.dtsTick, state.originTick);
  if (decode) {
    sample.decodeTime = *decode;
  }

  if (walk.video) {
    // The exact nominal frame extent established at admission, reduced against
    // the 90 kHz base so the interval arithmetic downstream stays integral.
    if (state.videoFrameDurationTicks > 0) {
      const std::optional<MediaTime> extent = mediaTimeFromTicks(
          static_cast<std::int64_t>(state.videoFrameDurationTicks),
          kTimestampHz);
      if (extent) {
        sample.duration = *extent;
      }
    }
    const std::size_t probeLength =
        walk.probeFilled > probeStart
            ? static_cast<std::size_t>(walk.probeFilled - probeStart)
            : 0U;
    const std::span<const std::byte> unit(walk.probe.data() + probeStart,
                                          probeLength);
    const AccessUnitScan scan = scanAccessUnit(unit, walk.codec);
    // random_access_indicator is the mux's own claim; the bitstream scan is
    // the proof. A sample is a keyframe when either says so, but only the
    // bitstream can say it is decodable from a cold decoder.
    sample.keyFrame = scan.keyFrame || walk.randomAccess;
    sample.decodableFromCold = scan.decodableFromCold;
    // Record, do not act. The predicate stays bitstream-only; this only lets
    // a caller that finds NO random access point say whether it was looking
    // at whole pictures or at truncated prologues.
    if (!scan.sliceInProbe) {
      walk.probeEndedBeforeSlice = true;
    }
  } else {
    sample.keyFrame = true;
    sample.decodableFromCold = true;
  }
  walk.discardUnit();
  return sample;
}

enum class FeedStatus : std::uint8_t { None, Unit, Failed };

[[nodiscard]] bool h264StartsUnit(StreamWalk& walk, bool unitOpen,
                                  bool& known) noexcept {
  const std::uint8_t type = walk.nal[0] & 0x1FU;
  if (type >= 1 && type <= 5) {
    if (walk.nalFilled < 2) {
      known = false;
      return false;
    }
    // first_mb_in_slice is ue(v); the value 0 is the single bit '1'.
    const bool firstSlice = (walk.nal[1] & 0x80U) != 0;
    const bool starts = walk.seenVcl && firstSlice;
    walk.seenVcl = true;
    return starts;
  }
  if (type == 9) {  // access unit delimiter: always first in its unit
    walk.seenVcl = false;
    return unitOpen;
  }
  if (type == 6 || type == 7 || type == 8 || (type >= 14 && type <= 18)) {
    const bool starts = walk.seenVcl;
    walk.seenVcl = false;
    return starts;
  }
  return false;
}

[[nodiscard]] bool hevcStartsUnit(StreamWalk& walk, bool unitOpen,
                                  bool& known) noexcept {
  if (walk.nalFilled < 2) {
    known = false;
    return false;
  }
  const std::uint8_t type = (walk.nal[0] >> 1) & 0x3FU;
  if (type < 32) {
    if (walk.nalFilled < 3) {
      known = false;
      return false;
    }
    const bool firstSlice = (walk.nal[2] & 0x80U) != 0;
    const bool starts = walk.seenVcl && firstSlice;
    walk.seenVcl = true;
    return starts;
  }
  if (type == 35) {
    walk.seenVcl = false;
    return unitOpen;
  }
  if ((type >= 32 && type <= 34) || type == 39 || (type >= 41 && type <= 44) ||
      (type >= 48 && type <= 55)) {
    const bool starts = walk.seenVcl;
    walk.seenVcl = false;
    return starts;
  }
  return false;
}

// Opens a unit whose first byte is ES byte `startEs`, which the scanner has
// already consumed up to `throughEs` (inclusive).
[[nodiscard]] bool openAccessUnit(StreamWalk& walk, std::uint64_t startEs,
                                  std::uint64_t throughEs) noexcept {
  const StreamWalk::PacketSpan* home = nullptr;
  for (std::uint32_t i = 0; i < walk.spanCount; ++i) {
    const StreamWalk::PacketSpan& span = walk.spans[i];
    if (startEs >= span.esStart && startEs < span.esStart + span.esLength) {
      home = &span;
      break;
    }
  }
  if (home == nullptr || throughEs + 1 < startEs ||
      throughEs + 1 - startEs > walk.recent.size()) {
    return false;
  }
  walk.phase = StreamWalk::Phase::Collecting;
  walk.firstPacketOffset = home->packetOffset;
  walk.headerSkipBytes = home->payloadSkip +
                         static_cast<std::uint32_t>(startEs - home->esStart);
  walk.unitStartEs = startEs;
  walk.packetCount = 1;
  walk.probeFilled = 0;
  for (std::uint64_t at = startEs; at <= throughEs; ++at) {
    walk.probe[walk.probeFilled++] = walk.recent[at % walk.recent.size()];
  }
  walk.rawBytes = walk.probeFilled;
  // The PES the unit's first byte lies in: the current one, or -- when a
  // start code straddles a PES boundary -- the one before it.
  StreamWalk::PendingPes& homePes =
      startEs >= walk.pes.esStart ? walk.pes : walk.previousPes;
  if (startEs < homePes.esStart) {
    return false;
  }
  walk.unitPesPacketOffset = homePes.packetOffset;
  walk.unitPesSkip = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(std::numeric_limits<std::uint32_t>::max(),
                              startEs - homePes.esStart));
  if (!homePes.claimed) {
    homePes.claimed = true;
    walk.ptsTick = homePes.ptsTick;
    if (homePes.dtsTick) {
      walk.dtsTick = *homePes.dtsTick;
    }
    walk.randomAccess = homePes.randomAccess;
  } else {
    walk.ptsTick.reset();
    walk.randomAccess = false;
  }
  return true;
}

// Appends ES bytes to the open unit (probe prefix copied, the rest counted).
void appendAccessUnitBytes(StreamWalk& walk,
                           std::span<const std::byte> bytes) noexcept {
  if (walk.phase != StreamWalk::Phase::Collecting || bytes.empty()) {
    return;
  }
  if (walk.probeFilled < walk.probe.size()) {
    const std::size_t take =
        std::min(walk.probe.size() - walk.probeFilled, bytes.size());
    std::memcpy(walk.probe.data() + walk.probeFilled, bytes.data(), take);
    walk.probeFilled = static_cast<std::uint32_t>(walk.probeFilled + take);
  }
  walk.rawBytes = static_cast<std::uint32_t>(std::min<std::uint64_t>(
      std::numeric_limits<std::uint32_t>::max(),
      static_cast<std::uint64_t>(walk.rawBytes) + bytes.size()));
}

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

// One PID packet in access-unit mode. At most one unit completes per packet:
// a second boundary inside the same packet is a second unit commencing in the
// same PES, which has no timestamp of its own (13818-1 2.4.3.7).
[[nodiscard]] FeedStatus feedAccessUnitPacket(
    const AssetState& state, StreamWalk& walk, std::uint64_t packetOffset,
    const TsPacketHeader& header, std::span<const std::byte> packet,
    std::optional<MpegTsCompressedSample>& out, MpegTsCursorFailure& failure) {
  std::span<const std::byte> payload =
      packet.subspan(header.payloadOffset, header.payloadSize);
  std::uint32_t payloadSkip = walk.pesHeaderRemaining;
  if (header.payloadUnitStart) {
    PesHeader pesHeader{};
    if (decodeOpeningPesHeader(payload, pesHeader) != PesStatus::Ok) {
      // Unlocatable ES bytes: drop what is open and take the stream up again
      // at the next PES as if the walk had just started.
      walk.discardUnit();
      walk.synced = false;
      walk.anchorSkip.reset();
      walk.pesHeaderRemaining = 0;
      return FeedStatus::None;
    }
    payloadSkip = pesHeader.headerBytes;
    walk.previousPes = walk.pes;
    walk.pes = StreamWalk::PendingPes{};
    if (pesHeader.hasPts) {
      walk.pes.ptsTick = walk.pts.extend(pesHeader.pts);
    }
    if (pesHeader.hasDts) {
      walk.pes.dtsTick = walk.dts.extend(pesHeader.dts);
    } else if (pesHeader.hasPts) {
      walk.pes.dtsTick = walk.dts.extend(pesHeader.pts);
    }
    walk.pes.packetOffset = packetOffset;
    walk.pes.esStart = walk.esPosition;
    walk.pes.randomAccess = header.randomAccess;
    walk.pes.claimed = false;
    if (!walk.synced) {
      walk.synced = true;
      walk.zeros = 0;
      walk.inNalHeader = false;
      walk.discardUnit();
      walk.opening = true;
    }
  }
  if (!walk.synced) {
    return FeedStatus::None;
  }
  // A PES header longer than this packet's payload continues into the next.
  walk.pesHeaderRemaining =
      payloadSkip > payload.size()
          ? payloadSkip - static_cast<std::uint32_t>(payload.size())
          : 0U;
  payloadSkip = std::min(payloadSkip,
                         static_cast<std::uint32_t>(payload.size()));
  if (walk.opening && walk.pesHeaderRemaining == 0) {
    walk.opening = false;
    const std::span<const std::byte> es = payload.subspan(payloadSkip);
    const auto byteAt = [&](std::size_t i) {
      return std::to_integer<std::uint8_t>(es[i]);
    };
    const bool opensWithStartCode =
        (es.size() >= 3 && byteAt(0) == 0 && byteAt(1) == 0 &&
         byteAt(2) == 1) ||
        (es.size() >= 4 && byteAt(0) == 0 && byteAt(1) == 0 &&
         byteAt(2) == 0 && byteAt(3) == 1);
    walk.awaitingAnchor = false;
    if (walk.anchorSkip) {
      walk.awaitingAnchor = true;
      walk.anchorEs = walk.esPosition + *walk.anchorSkip;
      walk.anchorSkip.reset();
    } else if (opensWithStartCode) {
      walk.awaitingAnchor = true;
      walk.anchorEs = walk.esPosition;
    } else {
      // The bytes before the first boundary finish a unit this walk never
      // saw begin; assume it held a picture so its successor's prefix
      // NAL units are recognized, and distrust the first cut.
      walk.seenVcl = true;
      walk.unitTrusted = false;
    }
  }
  const std::span<const std::byte> es = payload.subspan(payloadSkip);
  if (walk.spanCount < walk.spans.size()) {
    ++walk.spanCount;
  }
  std::move_backward(walk.spans.begin(),
                     walk.spans.begin() + walk.spanCount - 1,
                     walk.spans.begin() + walk.spanCount);
  walk.spans[0] = StreamWalk::PacketSpan{
      packetOffset, walk.esPosition, static_cast<std::uint32_t>(es.size()),
      payloadSkip};
  if (walk.phase == StreamWalk::Phase::Collecting) {
    if (walk.packetCount >= kMaximumMpegTsAccessUnitPackets) {
      failure = {MediaRefusalClass::SampleLimit,
                 "mpeg-ts access unit spans more packets than the cap admits"};
      return FeedStatus::Failed;
    }
    ++walk.packetCount;
  }

  std::size_t segment = 0;  // first byte of `es` not yet given to a unit
  std::size_t i = 0;
  // The ES position of es[i] is base + i.
  const std::uint64_t base = walk.esPosition;
  while (i < es.size()) {
    if (walk.awaitingAnchor && base + i == walk.anchorEs) {
      walk.awaitingAnchor = false;
      walk.zeros = 0;
      walk.inNalHeader = false;
      walk.seenVcl = false;
      walk.unitTrusted = true;
      walk.recent[(base + i) % walk.recent.size()] = es[i];
      if (!openAccessUnit(walk, base + i, base + i)) {
        failure = {MediaRefusalClass::InvalidContainer,
                   "mpeg-ts access unit start is not addressable"};
        return FeedStatus::Failed;
      }
      segment = i + 1;
      // The anchor byte itself still feeds the start-code scanner below.
    }
    // Fast path: outside a start code and a NAL header nothing but a zero
    // byte can matter.
    if (walk.zeros == 0 && !walk.inNalHeader && !walk.awaitingAnchor) {
      const void* zero = std::memchr(es.data() + i, 0, es.size() - i);
      const std::size_t next =
          zero == nullptr
              ? es.size()
              : static_cast<std::size_t>(static_cast<const std::byte*>(zero) -
                                         es.data());
      // Keep the lookback current for the bytes skipped over.
      const std::size_t keep = std::min<std::size_t>(next - i, 8);
      for (std::size_t k = next - keep; k < next; ++k) {
        walk.recent[(base + k) % walk.recent.size()] = es[k];
      }
      i = next;
      if (i == es.size()) {
        break;
      }
    }
    const auto value = std::to_integer<std::uint8_t>(es[i]);
    walk.recent[(base + i) % walk.recent.size()] = es[i];
    if (walk.inNalHeader) {
      walk.nal[walk.nalFilled++] = value;
      bool known = true;
      // A delimiter starts a unit unless it is the first byte of the open
      // one.
      const bool unitOpen = walk.phase != StreamWalk::Phase::Collecting ||
                            walk.startCodeEs > walk.unitStartEs;
      const bool starts =
          walk.codec == MediaCodec::Hevc
              ? hevcStartsUnit(walk, unitOpen, known)
              : h264StartsUnit(walk, unitOpen, known);
      if (known || walk.nalFilled == walk.nal.size()) {
        walk.inNalHeader = false;
      }
      if (known && starts && !walk.awaitingAnchor) {
        // The old unit ends where the start code begins.
        const bool wasOpen = walk.phase == StreamWalk::Phase::Collecting;
        if (wasOpen) {
          appendAccessUnitBytes(walk, es.subspan(segment, i + 1 - segment));
          const std::uint64_t length = walk.startCodeEs - walk.unitStartEs;
          walk.rawBytes = static_cast<std::uint32_t>(
              std::min<std::uint64_t>(walk.rawBytes, length));
          walk.probeFilled = static_cast<std::uint32_t>(
              std::min<std::uint64_t>(walk.probeFilled, length));
          const bool trusted = walk.unitTrusted;
          std::optional<MpegTsCompressedSample> finished =
              finishUnit(state, walk, walk.pid, packetOffset);
          if (finished && trusted) {
            if (!out) {
              out = finished;
            } else if (!walk.held && finished->presentationTime.valid()) {
              walk.held = finished;
            } else {
              failure = {MediaRefusalClass::InvalidTimeline,
                         "mpeg-ts video access unit has no attributable "
                         "timestamp"};
              return FeedStatus::Failed;
            }
          }
        }
        // Only the first cut after a guessed start is in doubt.
        walk.unitTrusted = wasOpen || walk.unitTrusted ||
                           (walk.codec == MediaCodec::Hevc
                                ? ((walk.nal[0] >> 1) & 0x3FU) == 35
                                : (walk.nal[0] & 0x1FU) == 9);
        if (!openAccessUnit(walk, walk.startCodeEs, base + i)) {
          failure = {MediaRefusalClass::InvalidContainer,
                   "mpeg-ts access unit start is not addressable"};
          return FeedStatus::Failed;
        }
        segment = i + 1;
      }
      walk.zeros = 0;
    } else if (value == 0) {
      ++walk.zeros;
    } else {
      if (value == 1 && walk.zeros >= 2) {
        // A three-byte start code, widened to four by a zero_byte -- except
        // when the start code opens a PES: a unit that begins at a PES
        // boundary begins exactly there.
        std::uint64_t start = base + i - 2;
        if (walk.zeros >= 3 && start != walk.pes.esStart) {
          --start;
        }
        walk.startCodeEs = start;
        walk.inNalHeader = true;
        walk.nalFilled = 0;
      }
      walk.zeros = 0;
    }
    ++i;
  }
  appendAccessUnitBytes(walk, es.subspan(std::min(segment, es.size())));
  walk.esPosition += es.size();
  return out ? FeedStatus::Unit : FeedStatus::None;
}

// One packet of the walk's PID: a unit-start packet completes the previous
// unit in PES mode; access-unit mode cuts wherever a unit begins.
[[nodiscard]] FeedStatus feedPacket(
    const AssetState& state, StreamWalk& walk, std::uint64_t packetOffset,
    const TsPacketHeader& header, std::span<const std::byte> packet,
    std::optional<MpegTsCompressedSample>& out, MpegTsCursorFailure& failure) {
  out.reset();
  if (walk.splitsAccessUnits) {
    return feedAccessUnitPacket(state, walk, packetOffset, header, packet, out,
                                failure);
  }
  // random_access_indicator is honoured ONLY on a payload-unit start, and
  // this is not a nicety. 13818-1 2.4.3.4 says the indicator means the
  // current or a SUBSEQUENT packet of this PID begins a random access point,
  // so ffmpeg sets it on the last packet before a keyframe's PES as well as
  // on the PES packet itself. Applying it to whichever unit is under
  // construction would mark the access unit BEFORE every keyframe as a
  // keyframe too (about 2n-1 keyframes instead of n). Restricting it to the
  // unit-start packet makes the count exact.
  if (header.payloadUnitStart) {
    if (walk.collecting()) {
      out = finishUnit(state, walk, walk.pid, packetOffset);
    }
    walk.beginUnit(packetOffset);
    walk.randomAccess = header.randomAccess;
    walk.appendPayload(
        packet.subspan(header.payloadOffset, header.payloadSize));
    if (!walk.tryHeader()) {
      walk.discardUnit();
    }
    return out ? FeedStatus::Unit : FeedStatus::None;
  }
  if (!walk.collecting()) {
    return FeedStatus::None;  // payload before the first unit start
  }
  if (walk.packetCount >= kMaximumMpegTsAccessUnitPackets) {
    failure = {MediaRefusalClass::SampleLimit,
               "mpeg-ts access unit spans more packets than the cap admits"};
    return FeedStatus::Failed;
  }
  walk.appendPayload(packet.subspan(header.payloadOffset, header.payloadSize));
  if (!walk.tryHeader()) {
    walk.discardUnit();
  }
  return FeedStatus::None;
}

// The unit still open when the stream ends.
[[nodiscard]] std::optional<MpegTsCompressedSample> finishTail(
    const AssetState& state, StreamWalk& walk, std::uint64_t scanEnd) noexcept {
  if (walk.splitsAccessUnits && !walk.unitTrusted) {
    walk.discardUnit();
    return std::nullopt;
  }
  return finishUnit(state, walk, walk.pid, scanEnd);
}

[[nodiscard]] bool splitsAccessUnits(MediaCodec codec) noexcept {
  return codec == MediaCodec::H264 || codec == MediaCodec::Hevc;
}

}  // namespace

MpegTsCursorReadResult
MpegTsCursor::readNext(CancellationToken cancellation) noexcept {
  if (impl_ == nullptr) {
    return MpegTsCursorFailure{MediaRefusalClass::InvalidRequest,
                               "mpeg-ts cursor is not open"};
  }
  if (impl_->ended) {
    return MpegTsCursorEnd{};
  }
  if (cancellation.cancelled()) {
    return MpegTsCursorCancelled{};
  }
  const AssetState& state = *impl_->state;
  if (!state.unchanged()) {
    return MpegTsCursorFailure{MediaRefusalClass::FileChanged,
                               "mpeg-ts file changed during playback"};
  }

  StreamWalk& walk = impl_->walk;
  PacketWalker& walker = *impl_->walker;
  std::uint64_t probes = 0;

  while (true) {
    if (walk.held) {
      MpegTsCompressedSample held = std::move(*walk.held);
      walk.held.reset();
      if (held.payloadBytes > kMaximumMpegTsAccessUnitBytes) {
        return MpegTsCursorFailure{
            MediaRefusalClass::SampleLimit,
            "mpeg-ts access unit exceeds the admitted sample size"};
      }
      held.track = walk.pid;
      return held;
    }
    // A cancellation probe every 1,024 packets bounds the latency of a stop
    // request to ~192 KiB of walking without paying a function call per packet.
    if ((++probes & 0x3FFU) == 0 && cancellation.cancelled()) {
      return MpegTsCursorCancelled{};
    }
    const std::uint64_t packetOffset = impl_->position;
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(impl_->position, packet);
    if (status == WalkStatus::Io) {
      return MpegTsCursorFailure{MediaRefusalClass::Io,
                                 "mpeg-ts packet read failed"};
    }
    if (status == WalkStatus::End) {
      impl_->ended = true;
      const std::optional<MpegTsCompressedSample> tail =
          finishTail(state, walk, impl_->position);
      if (tail) {
        return *tail;
      }
      return MpegTsCursorEnd{};
    }

    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok) {
      continue;
    }
    if (header.pid != walk.pid) {
      continue;
    }
    if (header.transportError) {
      continue;
    }
    const ContinuityVerdict verdict = walk.continuity.observe(header);
    const std::span<const std::byte> payloadBytes =
        header.hasPayload
            ? packet.subspan(header.payloadOffset, header.payloadSize)
            : std::span<const std::byte>{};
    // A repeated counter is a duplicate only when the packet repeats the
    // previous one (13818-1 2.4.3.3). Concatenated segments restart their
    // counters, and a restart that happens to repeat the last value is new
    // data -- dropping it would merge two PES packets.
    const bool duplicate =
        verdict == ContinuityVerdict::Duplicate &&
        payloadBytes.size() == walk.lastPayloadSize &&
        std::equal(payloadBytes.begin(), payloadBytes.end(),
                   walk.lastPayload.begin());
    if (duplicate) {
      continue;
    }
    if (verdict == ContinuityVerdict::Gap ||
        verdict == ContinuityVerdict::Duplicate) {
      ++impl_->continuityGaps;
    }
    if (!payloadBytes.empty()) {
      std::copy(payloadBytes.begin(), payloadBytes.end(),
                walk.lastPayload.begin());
      walk.lastPayloadSize = static_cast<std::uint8_t>(payloadBytes.size());
    }
    if (verdict == ContinuityVerdict::Discontinuous) {
      walk.pts.resynchronize();
      walk.dts.resynchronize();
    }
    if (!header.hasPayload || header.payloadSize == 0) {
      continue;
    }

    std::optional<MpegTsCompressedSample> completed;
    MpegTsCursorFailure failure;
    const FeedStatus fed = feedPacket(state, walk, packetOffset, header,
                                      packet, completed, failure);
    if (fed == FeedStatus::Failed) {
      return failure;
    }
    if (fed == FeedStatus::Unit) {
      if (completed->payloadBytes > kMaximumMpegTsAccessUnitBytes) {
        return MpegTsCursorFailure{
            MediaRefusalClass::SampleLimit,
            "mpeg-ts access unit exceeds the admitted sample size"};
      }
      completed->track = walk.pid;
      return *completed;
    }
  }
}

// ---------------------------------------------------------------------------
// Payload gather
// ---------------------------------------------------------------------------

bool MpegTsPreparedAsset::copyAccessUnit(const MpegTsCompressedSample& sample,
                                         std::span<std::byte> destination,
                                         CancellationToken cancellation,
                                         MediaRefusalClass* error) const
    noexcept {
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
  if (destination.size() != sample.payloadBytes) {
    if (error != nullptr) {
      *error = MediaRefusalClass::InvalidRequest;
    }
    return false;
  }
  if (destination.empty()) {
    return !cancellation.cancelled();
  }

  try {
    ReadWindow window(*state.reader);
    PacketWalker walker(window, state.framing);
    std::uint64_t position = sample.firstPacketOffset;
    std::size_t written = 0;
    std::uint32_t skipRemaining = sample.headerSkipBytes;
    const bool crossesPes = sample.kind == MediaSampleKind::EncodedVideo &&
                            splitsAccessUnits(state.video.codec);
    std::uint32_t packets = 0;
    bool first = true;

    while (written < destination.size()) {
      if (cancellation.cancelled()) {
        if (error != nullptr) {
          *error = MediaRefusalClass::Cancelled;
        }
        return false;
      }
      if (++packets > kMaximumMpegTsAccessUnitPackets) {
        if (error != nullptr) {
          *error = MediaRefusalClass::SampleLimit;
        }
        return false;
      }
      const std::uint64_t packetOffset = position;
      std::span<const std::byte> packet;
      const WalkStatus status = walker.next(position, packet);
      if (status == WalkStatus::End) {
        break;
      }
      if (status == WalkStatus::Io) {
        if (error != nullptr) {
          *error = state.reader->size() == state.readerSize
                       ? MediaRefusalClass::Io
                       : MediaRefusalClass::FileChanged;
        }
        return false;
      }
      TsPacketHeader header{};
      if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
          header.pid != sample.pid || !header.hasPayload ||
          header.payloadSize == 0) {
        continue;
      }
      std::span<const std::byte> payload =
          packet.subspan(header.payloadOffset, header.payloadSize);
      // A payload-unit start after the first packet is the NEXT PES. A unit
      // that is a whole PES stops there even if the recorded byte count
      // disagrees, because the packet stream is the authority; an H.264/HEVC
      // access unit may continue into it, past its header.
      if (header.payloadUnitStart && !first &&
          packetOffset != sample.firstPacketOffset) {
        if (!crossesPes) {
          break;
        }
        PesHeader pesHeader{};
        if (decodeOpeningPesHeader(payload, pesHeader) != PesStatus::Ok) {
          break;
        }
        // A header longer than this payload ends in a later packet; the skip
        // below carries the rest.
        const std::size_t headerHere =
            std::min<std::size_t>(pesHeader.headerBytes, payload.size());
        skipRemaining = static_cast<std::uint32_t>(pesHeader.headerBytes -
                                                   headerHere);
        payload = payload.subspan(headerHere);
        if (payload.empty()) {
          continue;
        }
      }
      first = false;
      if (skipRemaining > 0) {
        const std::uint32_t drop = static_cast<std::uint32_t>(
            std::min<std::size_t>(skipRemaining, payload.size()));
        payload = payload.subspan(drop);
        skipRemaining -= drop;
        if (payload.empty()) {
          continue;
        }
      }
      const std::size_t take =
          std::min(payload.size(), destination.size() - written);
      std::memcpy(destination.data() + written, payload.data(), take);
      written += take;
    }

    if (written != destination.size()) {
      if (error != nullptr) {
        *error = MediaRefusalClass::Io;
      }
      return false;
    }
    if (!state.unchanged()) {
      if (error != nullptr) {
        *error = MediaRefusalClass::FileChanged;
      }
      return false;
    }
    if (cancellation.cancelled()) {
      if (error != nullptr) {
        *error = MediaRefusalClass::Cancelled;
      }
      return false;
    }
    return true;
  } catch (...) {
    if (error != nullptr) {
      *error = MediaRefusalClass::Io;
    }
    return false;
  }
}

// ---------------------------------------------------------------------------
// Generation planning
// ---------------------------------------------------------------------------

namespace {

// A walk that starts mid-stream (a cursor, or a seek's refine scan) has not
// seen the timestamp wraps before its start. Seed both unwrappers with where
// the start sits on the origin walk's timeline: the stream origin plus the PCR
// time elapsed since the first index entry.
void seedWalkEpoch(StreamWalk& walk, const AssetState& state,
                   std::int64_t startTick) noexcept {
  // Prepare publishes only nonempty indices. Another planner may be
  // extending the vector as this cursor starts.
  std::scoped_lock lock(state.indexMutex);
  const std::int64_t first = state.index.front().tick;
  const std::int64_t expected = state.originTick + (startTick - first);
  walk.pts.seedNear(expected);
  walk.dts.seedNear(expected);
}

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
    if (!state.unchanged()) {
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
    if (!scaled) {
      result.error = MediaRefusalClass::InvalidRequest;
      result.message = "seek target is outside the 90 kHz timeline";
      return result;
    }
    const std::int64_t targetTick = state.originTick + *scaled;
    std::span<const MpegTsIndexEntry> entries;
    {
      std::scoped_lock lock(state.indexMutex);
      if (!extendIndex(state, targetTick, cancellation, result)) {
        return result;
      }
      entries = state.index;
    }
    if (entries.empty()) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "mpeg-ts index is empty";
      return result;
    }

    // Binary search: the last index entry at or before the target. The ticks
    // are already unwrapped, so this is a plain integer compare even across a
    // 33-bit rollover boundary.
    std::size_t low = 0;
    std::size_t high = entries.size();
    while (low < high) {
      const std::size_t mid = low + (high - low) / 2;
      if (entries[mid].tick <= targetTick) {
        low = mid + 1;
      } else {
        high = mid;
      }
    }
    const std::size_t landedIndex = low == 0 ? 0 : low - 1;
    const MpegTsIndexEntry landed = entries[landedIndex];

    MpegTsGenerationPlan plan{};
    plan.requestedTarget = target;
    plan.mode = mode;
    plan.landedTick = landed.tick;

    // Refine forward from the bracket to the first video access unit that is
    // decodable from a cold decoder. Transport Stream has no index, so this is
    // where seek accuracy actually comes from — and the scan is bounded, so a
    // stream with no random access point in range is refused, not chased.
    std::uint64_t videoStart = landed.packetOffset;
    std::int64_t videoStartTick = landed.tick;
    std::uint32_t refinePackets = 0;
    if (state.hasVideo) {
      // BOUNDED BACKOFF, and it is the whole seek algorithm.
      //
      // The bisection lands on a PCR index point at or before the target, but
      // the last random access point can be EARLIER than that index point:
      // index points are spaced by BYTES and keyframes by TIME, so any stream
      // whose GOP is longer than the index spacing routinely puts the two on
      // opposite sides. A forward-only scan from the landed point then either
      // refuses an entirely seekable file (a one-keyframe stream comes back
      // ScanLimit for every seek past the first index spacing) or, worse,
      // silently lands AFTER the target and skips the frame the user asked
      // for.
      //
      // So the scan tracks the two candidates separately — the last cold
      // random access point at or before the target, and the first one after
      // it — and steps back until it has the former.
      //
      // THE BACKOFF IS MEASURED IN TIME, NOT IN INDEX ENTRIES. Index entries
      // are spaced by BYTES, so how far a fixed number of them reach depends on
      // the bitrate: two muxes of the same clip with the same GOP but ~0.5 s
      // and ~0.4 s of media per entry put the preceding keyframe inside a
      // fixed sixteen-entry reach for one and short of it for the other. The
      // seek then takes the first-after candidate and the plan starts AFTER
      // its own accurate target -- a bitrate-dependent seek failure with
      // nothing to do with the codec.
      //
      // Each round doubles how far back in MEDIA TIME it starts: the
      // landed entry, then 1 s, 2 s, 4 s before the target, and so on. Each
      // round's forward scan stops as soon as it passes the target, so a
      // round's cost is proportional to its own reach and the whole sequence
      // costs at most twice the final one. Reaching entry zero means the
      // stream genuinely has no random access point at or before the target,
      // and the first-after candidate is then used so the seek still lands
      // rather than being refused.
      constexpr std::size_t kMaximumBackoffRounds{24};
      std::optional<MpegTsCompressedSample> atOrBefore;
      std::optional<MpegTsCompressedSample> firstAfter;
      std::int64_t atOrBeforeTick = 0;
      std::int64_t firstAfterTick = 0;
      bool probeEndedBeforeSlice = false;
      std::int64_t backoffTicks = 0;
      std::size_t previousStartIndex = landedIndex + 1;

      for (std::size_t round = 0;
           round < kMaximumBackoffRounds && !atOrBefore; ++round) {
        std::size_t startIndex = landedIndex;
        if (round != 0) {
          backoffTicks = backoffTicks == 0
                             ? kTimestampHz
                             : std::min<std::int64_t>(
                                   backoffTicks * 2,
                                   std::numeric_limits<std::int64_t>::max() / 4);
          const std::int64_t floorTick = targetTick - backoffTicks;
          while (startIndex > 0 && entries[startIndex].tick > floorTick) {
            --startIndex;
          }
        }
        // A round that would rescan exactly what the previous one already did
        // buys nothing; skip straight to the next, wider reach.
        if (startIndex == previousStartIndex) {
          if (startIndex == 0) {
            break;
          }
          continue;
        }
        previousStartIndex = startIndex;
        ReadWindow window(*state.reader);
        PacketWalker walker(window, state.framing);
        StreamWalk walk{};
        walk.pid = state.video.pid;
        walk.codec = state.video.codec;
        walk.video = true;
        walk.splitsAccessUnits = splitsAccessUnits(state.video.codec);
        seedWalkEpoch(walk, state, entries[startIndex].tick);
        std::uint64_t position = alignPacketOffset(
            state.framing, entries[startIndex].packetOffset);
        const std::uint64_t scanLimit = std::min<std::uint64_t>(
            state.readerSize, position + kMpegTsSeekScanBytes);

        // Returns true once nothing later in this round can improve on the
        // candidates.
        const auto consider = [&](const MpegTsCompressedSample& unit) {
          const auto unitTicks = mediaTimeToTicks(
              unit.presentationTime, kTimestampHz, 1, TickRounding::Floor);
          if (!unit.decodableFromCold || !unitTicks) {
            return false;
          }
          const std::int64_t unitTick = state.originTick + *unitTicks;
          if (unitTick <= targetTick) {
            atOrBefore = unit;
            atOrBeforeTick = unitTick;
            return false;
          }
          if (!firstAfter || unitTick < firstAfterTick) {
            firstAfter = unit;
            firstAfterTick = unitTick;
          }
          return true;  // nothing later is a better at-or-before candidate
        };
        bool passedTarget = false;
        bool reachedEnd = false;
        while (position < scanLimit) {
          if ((++refinePackets & 0x3FFU) == 0 && cancellation.cancelled()) {
            result.status = MediaSourceOpenStatus::Cancelled;
            result.error = MediaRefusalClass::Cancelled;
            return result;
          }
          const std::uint64_t packetOffset = position;
          std::span<const std::byte> packet;
          const WalkStatus status = walker.next(position, packet);
          if (status == WalkStatus::End) {
            reachedEnd = true;
            break;
          }
          if (status == WalkStatus::Io) {
            result.error = MediaRefusalClass::Io;
            result.message = "mpeg-ts seek scan read failed";
            return result;
          }
          TsPacketHeader header{};
          if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
              header.pid != walk.pid || !header.hasPayload ||
              header.payloadSize == 0) {
            continue;
          }
          std::optional<MpegTsCompressedSample> unit;
          MpegTsCursorFailure failure;
          const FeedStatus fed = feedPacket(state, walk, packetOffset, header,
                                            packet, unit, failure);
          if (fed == FeedStatus::Failed) {
            result.error = failure.error;
            result.message = std::move(failure.message);
            return result;
          }
          if (fed == FeedStatus::Unit && consider(*unit)) {
            passedTarget = true;
            break;
          }
          // A packet can finish a second, separately timed unit (held by the
          // walk); it follows the first in decode order.
          if (walk.held) {
            const MpegTsCompressedSample held = std::move(*walk.held);
            walk.held.reset();
            if (consider(held)) {
              passedTarget = true;
              break;
            }
          }
        }
        // A unit completes only when its successor begins, so the file's last
        // access unit is still open at end of stream; finish it like the
        // cursor does, or the final keyframe is never a landing point.
        if (!passedTarget && (reachedEnd || position >= state.readerSize)) {
          if (const std::optional<MpegTsCompressedSample> tail =
                  finishTail(state, walk, position)) {
            (void)consider(*tail);
          }
        }
        probeEndedBeforeSlice =
            probeEndedBeforeSlice || walk.probeEndedBeforeSlice;
        if (startIndex == 0) {
          break;  // nothing earlier to back off to
        }
      }

      // KeyFrame mode asks for the nearest random access point in either
      // direction; Accurate mode must never skip the requested frame and so
      // only ever accepts the at-or-before candidate when one exists.
      const MpegTsCompressedSample* chosen = nullptr;
      if (mode == MediaSeekMode::KeyFrame && atOrBefore && firstAfter) {
        chosen = (targetTick - atOrBeforeTick) <= (firstAfterTick - targetTick)
                     ? &*atOrBefore
                     : &*firstAfter;
        videoStartTick =
            chosen == &*atOrBefore ? atOrBeforeTick : firstAfterTick;
      } else if (atOrBefore) {
        chosen = &*atOrBefore;
        videoStartTick = atOrBeforeTick;
      } else if (firstAfter) {
        chosen = &*firstAfter;
        videoStartTick = firstAfterTick;
      }
      if (chosen == nullptr) {
        result.error = MediaRefusalClass::ScanLimit;
        // Two different facts wear the same refusal, and telling them apart
        // from a stderr capture is the difference between "this stream has a
        // long GOP" and "this stream's per-picture prologue is larger than the
        // probe, so the scan never saw a picture at all". The second is what
        // an HDR HEVC SEI prologue produces.
        result.message =
            probeEndedBeforeSlice
                ? "no decodable random access point within the bounded seek "
                  "scan; the access-unit probe ended before any slice NAL, so "
                  "the picture prologue exceeds the probe"
                : "no decodable random access point within the bounded seek "
                  "scan";
        return result;
      }
      // The PES the unit commenced in, which carries its timestamp, and
      // where inside that PES the unit begins.
      videoStart = chosen->pesPacketOffset;
      plan.videoUnitSkipBytes = chosen->pesPayloadSkip;
    }

    plan.videoPacketOffset = videoStart;
    plan.audioPacketOffset = videoStart;
    const std::optional<MediaTime> decodeStart =
        rebasedTime(videoStartTick, state.originTick);
    if (!decodeStart) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "seek landed outside the representable timeline";
      return result;
    }
    plan.actualDecodeStart = *decodeStart;
    if (state.hasAudio) {
      plan.audioWindow.decodeStart = *decodeStart;
      plan.audioWindow.presentationStart =
          landedIndex == 0 && targetTick <= state.originTick ? *decodeStart
                                                             : target;
      plan.audioWindow.startsAtStreamOrigin = videoStartTick <= state.originTick;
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
    auto impl = std::make_unique<MpegTsCursor::Impl>();
    impl->state = impl_->state;
    impl->window = std::make_unique<ReadWindow>(*state.reader);
    impl->walker.emplace(*impl->window, state.framing);
    impl->walk.pid = state.video.pid;
    impl->walk.codec = state.video.codec;
    impl->walk.video = true;
    impl->walk.splitsAccessUnits = splitsAccessUnits(state.video.codec);
    impl->walk.anchorSkip = plan.videoUnitSkipBytes;
    seedWalkEpoch(impl->walk, state, plan.landedTick);
    impl->position =
        alignPacketOffset(state.framing, plan.videoPacketOffset);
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
    auto impl = std::make_unique<MpegTsCursor::Impl>();
    impl->state = impl_->state;
    impl->window = std::make_unique<ReadWindow>(*state.reader);
    impl->walker.emplace(*impl->window, state.framing);
    impl->walk.pid = state.audio.pid;
    impl->walk.codec = state.audio.codec;
    impl->walk.video = false;
    seedWalkEpoch(impl->walk, state, plan.landedTick);
    impl->position =
        alignPacketOffset(state.framing, plan.audioPacketOffset);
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
    if (status == WalkStatus::End) {
      break;
    }
    if (status == WalkStatus::Io) {
      return MediaRefusalClass::Io;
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
      // Strictly greater, so PAT order breaks every tie: an equally-graded
      // program later in the PAT never displaces one already chosen.
      if (grade > bestGrade) {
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
    const std::uint64_t packetOffset = position;
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(position, packet);
    if (status == WalkStatus::End) {
      break;
    }
    if (status == WalkStatus::Io) {
      return MediaRefusalClass::Io;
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
      walk->beginUnit(packetOffset);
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

// Finds the first PCR at or after `from` on `pcrPid`, within one bounded probe
// window. Returns false when the window holds none, which is reported rather
// than interpolated.
[[nodiscard]] bool probePcr(ReadWindow& window, const MpegTsFraming& framing,
                            std::uint16_t pcrPid, std::uint64_t from,
                            std::uint64_t& packetOffset,
                            std::uint64_t& pcrBase) noexcept {
  PacketWalker walker(window, framing);
  std::uint64_t position = alignPacketOffset(framing, from);
  const std::uint64_t limit = std::min<std::uint64_t>(
      window.fileSize(), position + kMpegTsProbeWindowBytes);
  while (position < limit) {
    const std::uint64_t offset = position;
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(position, packet);
    if (status == WalkStatus::End || status == WalkStatus::Io) {
      return false;
    }
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok) {
      continue;
    }
    if (header.pid != pcrPid || !header.hasPcr) {
      continue;
    }
    packetOffset = offset;
    pcrBase = header.pcrBase;
    return true;
  }
  return false;
}

template <typename Result>
bool extendIndex(const AssetState& state, std::int64_t untilTick,
                 CancellationToken cancellation, Result& result) noexcept {
  if (state.indexProbesDone >= state.indexProbeCount ||
      (!state.index.empty() && state.index.back().tick > untilTick)) {
    return true;
  }
  ReadWindow window(*state.reader);
  const std::uint64_t span = state.readerSize;
  const std::size_t probes = state.indexProbeCount;
  while (state.indexProbesDone < probes) {
    if (cancellation.cancelled()) {
      result.status = MediaSourceOpenStatus::Cancelled;
      result.error = MediaRefusalClass::Cancelled;
      return false;
    }
    const std::size_t i = state.indexProbesDone++;
    const std::uint64_t from = state.framing.firstSyncOffset + (span / probes) * i;
    std::uint64_t offset = 0;
    std::uint64_t base = 0;
    if (!probePcr(window, state.framing, state.pcrPid, from, offset, base)) {
      continue;
    }
    const std::int64_t tick = state.indexUnwrap.extend(base);
    if (!state.index.empty() && (offset <= state.index.back().packetOffset ||
                                 tick <= state.index.back().tick)) {
      continue;  // not strictly increasing: drop rather than corrupt
    }
    if (state.index.size() >= kMaximumMpegTsIndexEntries) {
      result.error = MediaRefusalClass::IndexLimit;
      result.message = "mpeg-ts index exceeded its hard entry cap";
      return false;
    }
    MpegTsIndexEntry entry{};
    entry.packetOffset = offset;
    entry.tick = tick;
    entry.flags = MpegTsIndexEntry::kFlagFromPcr;
    state.index.push_back(entry);
    if (state.index.size() == 1 && tick > state.originTick) {
      // The first index entry must not sort after the stream origin, or a
      // seek to zero has nothing to bisect against.
      MpegTsIndexEntry origin{};
      origin.packetOffset = state.framing.firstSyncOffset;
      origin.tick = state.originTick;
      origin.flags = MpegTsIndexEntry::kFlagFromPcr;
      state.index.insert(state.index.begin(), origin);
    }
    if (tick > untilTick) break;
  }
  return true;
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
      if (status == WalkStatus::End || status == WalkStatus::Io) {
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

// The last PES packet of the sound, and the first packet it is in.
struct LastSound {
  std::int64_t tick{0};
  std::uint64_t packetOffset{0};
  bool found{false};
};

// How long the sound lasts that begins in that PES: all the frames that are
// whole. One PES holds several, so that its time alone is up to a fifth of a
// second before the end. Zero if the framing is not known.
[[nodiscard]] std::int64_t lastSoundTicks(
    ReadWindow& window, const MpegTsFraming& framing, std::uint16_t pid,
    MediaCodec codec, const LatmStreamMuxConfig* latm,
    std::uint64_t packetOffset) {
  constexpr std::size_t kMaximumPesBytes{65'536U + 6U};
  std::vector<std::byte> bytes;
  PacketWalker walker(window, framing);
  std::uint64_t position = packetOffset;
  std::size_t skip = 0;
  std::optional<std::uint8_t> counter;
  while (bytes.size() < kMaximumPesBytes) {
    std::span<const std::byte> packet;
    const WalkStatus status = walker.next(position, packet);
    if (status == WalkStatus::End || status == WalkStatus::Io) {
      break;
    }
    TsPacketHeader header{};
    if (decodeTsPacket(packet, header) != TsPacketStatus::Ok ||
        header.pid != pid || !header.hasPayload ||
        counter == header.continuityCounter) {  // the packet before once more
      continue;
    }
    const auto payload = packet.subspan(header.payloadOffset, header.payloadSize);
    if (header.payloadUnitStart) {
      PesHeader pes{};
      if (counter || decodeOpeningPesHeader(payload, pes) != PesStatus::Ok) {
        break;
      }
      skip = pes.headerBytes;
    }
    counter = header.continuityCounter;
    const std::size_t taken = std::min(skip, payload.size());
    skip -= taken;
    bytes.insert(bytes.end(), payload.begin() + static_cast<std::ptrdiff_t>(taken),
                 payload.end());
  }
  struct Frame {
    std::uint32_t bytes{0}, rate{0}, samples{0};
  };
  const auto frameAt = [&](std::size_t at) -> Frame {
    const auto rest = std::span<const std::byte>(bytes).subspan(at);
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
  // first real one is followed by another, or by the end.
  std::size_t at = 0;
  for (; at < bytes.size(); ++at) {
    const Frame frame = frameAt(at);
    if (frame.bytes == 0 || frame.rate == 0) {
      continue;
    }
    const std::size_t next = at + frame.bytes;
    if (next == bytes.size() || (next < bytes.size() && frameAt(next).bytes != 0)) {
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

[[nodiscard]] bool probeLastPresentationTick(ReadWindow& window,
                                             const MpegTsFraming& framing,
                                             std::uint16_t videoPid,
                                             std::uint16_t audioPid,
                                             std::int64_t anchor,
                                             std::int64_t& lastTick,
                                             LastSound& lastSound) noexcept {
  const std::uint64_t size = window.fileSize();
  bool found = false;
  // The same four-window (2 MiB) tail budget probeLastPcr uses, and for the
  // same reason: it is a bounded refusal boundary rather than an unbounded
  // hunt backwards through a file.
  for (int attempt = 1; attempt <= 4 && !found; ++attempt) {
    const std::uint64_t span =
        static_cast<std::uint64_t>(attempt) * kMpegTsProbeWindowBytes;
    const std::uint64_t from = size > span ? size - span : 0;
    PacketWalker walker(window, framing);
    std::uint64_t position = alignPacketOffset(framing, from);
    while (position < size) {
      const std::uint64_t packetOffset = position;
      std::span<const std::byte> packet;
      const WalkStatus status = walker.next(position, packet);
      if (status == WalkStatus::End || status == WalkStatus::Io) {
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
        lastSound = {tick, packetOffset, true};
      }
      if (!found || tick > lastTick) {
        lastTick = tick;
        found = true;
      }
    }
    if (from == 0) {
      break;
    }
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

    // --- framing -----------------------------------------------------------
    {
      const std::size_t probeBytes = static_cast<std::size_t>(
          std::min<std::uint64_t>(kMpegTsReadWindowBytes, state->readerSize));
      const std::span<const std::byte> probe = window.at(0, probeBytes);
      if (probe.empty()) {
        result.error = MediaRefusalClass::Io;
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
    state->videoOriginTick = facts.firstVideoPts;
    state->audioOriginTick = facts.firstAudioPts;
    const auto originFrom = [&](std::int64_t video, std::int64_t audio) {
      return facts.hasAudioPts ? std::min(video, audio) : video;
    };
    state->originTick = originFrom(facts.firstVideoPts, facts.firstAudioPts);

    std::uint64_t firstPcrBase = 0;
    std::uint64_t lastPcrBase = 0;
    std::uint64_t pcrOffset = 0;
    MediaTime duration{};
    if (state->pcrPid != kNullPid &&
        probePcr(window, state->framing, state->pcrPid,
                 state->framing.firstSyncOffset, pcrOffset, firstPcrBase) &&
        probeLastPcr(window, state->framing, state->pcrPid, lastPcrBase)) {
      TimestampUnwrapper pcrUnwrap;
      const std::int64_t first = pcrUnwrap.extend(firstPcrBase);
      const std::int64_t last = pcrUnwrap.extend(lastPcrBase);
      // The index and the tail probe live on the PCR's epoch, and the first
      // PTS of either stream may sit across a 33-bit wrap from the first PCR
      // (a PTS runs up to a buffer delay ahead). Lift the origins onto it so
      // every comparison between the two timelines is a plain integer one.
      const auto lift = [&](std::int64_t tick) {
        return liftNearAnchor(
            static_cast<std::uint64_t>(tick % kTimestampModulus), first);
      };
      state->videoOriginTick = lift(facts.firstVideoPts);
      state->audioOriginTick = lift(facts.firstAudioPts);
      state->originTick =
          originFrom(state->videoOriginTick, state->audioOriginTick);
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
              lastPresentation, lastSound)) {
        std::int64_t presentationEnd =
            lastPresentation +
            static_cast<std::int64_t>(state->videoFrameDurationTicks);
        if (lastSound.found) {
          presentationEnd = std::max(
              presentationEnd,
              lastSound.tick +
                  lastSoundTicks(window, state->framing, state->audio.pid,
                                 state->audio.codec,
                                 facts.hasLatmConfig ? &facts.latmConfig : nullptr,
                                 lastSound.packetOffset));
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
      state->endTick = endTick;
    }
    if (!duration.valid()) {
      result.error = MediaRefusalClass::InvalidTimeline;
      result.message = "could not derive a positive duration from the PCR";
      return result;
    }

    // --- index -------------------------------------------------------------
    // A sparse PCR index, built rather than read. Probe points are evenly
    // spaced by byte position; each probe is one bounded read that finds the
    // next PCR after that position. The result is monotone in both byte offset
    // and (unwrapped) tick, which is exactly what the bisection needs.
    //
    // Only probe 0 is taken here; the rest are taken by the first plans that
    // need them (extendIndex), in the same order with the same filter, so
    // every plan sees exactly the entries an eager build would have given it
    // up to its target -- and the bisection and its backoff never look past
    // the first entry after the target. Probe 0 is the duration probe above
    // (same offset, same PID), so "no PCR for the index" cannot newly pass.
    {
      const std::uint64_t span = state->readerSize;
      state->indexProbeCount =
          static_cast<std::size_t>(std::min<std::uint64_t>(
              kMpegTsIndexProbeCount,
              std::max<std::uint64_t>(1, span / kMpegTsProbeWindowBytes + 1)));
      state->index.reserve(state->indexProbeCount + 1);
      std::scoped_lock lock(state->indexMutex);
      if (!extendIndex(*state, std::numeric_limits<std::int64_t>::min(),
                       cancellation, result)) {
        return result;
      }
      if (state->index.empty()) {
        result.error = MediaRefusalClass::InvalidTimeline;
        result.message = "no program clock reference found for the index";
        return result;
      }
    }

    if (!state->unchanged()) {
      result.error = MediaRefusalClass::FileChanged;
      result.message = "file identity changed during preparation";
      return result;
    }

    // --- descriptor --------------------------------------------------------
    auto descriptor = std::make_shared<MediaSourceDescriptor>();
    descriptor->duration = duration;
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
      track.duration = duration;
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
