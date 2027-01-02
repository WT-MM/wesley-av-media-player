#include "platform/macos/libavformat_aac_timing.hpp"

#if defined(WAM_ENABLE_AVFORMAT_STAGE) || defined(WAM_ENABLE_AVCODEC_STAGE)
#include "media/avcodec/aac_sbr_probe.hpp"
#define WAM_INSTALL_AAC_SBR_DETECTOR() ::wam::media::avcodec::installAacSbrDetector()
#else
#define WAM_INSTALL_AAC_SBR_DETECTOR() static_cast<void>(0)
#endif
#include "media/software_color_qualification.hpp"
#include "media/audio_codec_timing.hpp"
#include "media/aac_packet_timeline.hpp"
#include "media/media_codec_facts.hpp"
#include "platform/macos/libavformat_media_source.hpp"
#include "media/libavformat_cursor.hpp"
#include "media/native_late_frame_trace.hpp"
#include "media/codec/opus.hpp"
#include "media/codec/aac.hpp"
#include "media/codec/wma.hpp"
#include "media/media_iso_color.hpp"
#include "media/video_codec_configuration.hpp"
#include "platform/macos/core_media_codec_facts.hpp"
#include "platform/macos/core_media_source_support.hpp"
#include "platform/macos/core_media_carriage.hpp"
#include "platform/macos/native_custom_source_core.hpp"
#include "platform/macos/native_preview_source_core.hpp"
#include "platform/macos/native_audio_sample_rates.hpp"
#include "platform/macos/wma_decoder_library.hpp"
#include "platform/macos/software_wmv3_decoder.hpp"
extern "C" {
#include <libavcodec/codec_id.h>
}
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <numeric>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace wam::macos {
namespace {
using namespace media;
// What the scan of a file's packets finds. Most files are scanned before they
// open and this never changes again. An FLV is scanned on in a thread of its
// own, which shares nothing else with the source: both may go in any order.
struct Index {
  static constexpr std::size_t kMaximumRaps = 65536;
  std::vector<MediaTime> raps;
  // AAC's piecewise grid, or WMA v2's superframe-count timeline.
  std::shared_ptr<AacPacketTimeline> packetTimeline;
  // A file whose tables the scan could read.
  std::unique_ptr<LibavformatCursor::Fragments> fragments;
  // Where the file says its key pictures are, for previews past the scan.
  std::unique_ptr<const LibavformatCursor::Fragments> stated;

  // Guards the above and what follows, until `complete`.
  std::mutex mutex;
  std::condition_variable grown;
  std::atomic<bool> complete{true}, abandoned{false};
  MediaTime picture{0, 1}, sound{0, 1};  // when the last of each decodes
  bool hasPicture{}, hasSound{};
  std::string fault;                     // what ended the scan before the file's end
  bool startsOver{};                     // and is wrong with all of it, not from there on

  Index() { raps.reserve(kMaximumRaps); }

  bool addRap(MediaTime time, std::string &error) {
    if (raps.size() == kMaximumRaps) {
      error = "LibavformatRapIndexLimit";
      return false;
    }
    if (!raps.empty() && compareMediaTime(time, raps.back()) != MediaTimeOrder::Greater) {
      error = "LibavformatNonmonotonicRapIndex";
      return false;
    }
    raps.push_back(time);
    return true;
  }
  // Whether all that decodes up to `time` is known, and what follows it.
  [[nodiscard]] bool covers(MediaTime time) const noexcept {
    return (!hasPicture || compareMediaTime(picture, time) == MediaTimeOrder::Greater) &&
           (!hasSound || compareMediaTime(sound, time) == MediaTimeOrder::Greater);
  }
  // Far enough to know the packet after the one at `time`, which says how
  // long that one lasts. The caller holds the lock, or the scan is complete.
  [[nodiscard]] bool knows(MediaTime time) const noexcept {
    const auto past = addMediaTime(time, {1, 4});
    return complete.load(std::memory_order_relaxed) || (past && covers(*past));
  }
  // Waits for the scan to get past `time`. The lock keeps it from changing
  // anything while the caller looks; empty, with the reason, if it cannot.
  [[nodiscard]] std::optional<std::unique_lock<std::mutex>>
  reach(MediaTime time, CancellationToken cancellation, std::string &error) {
    if (complete.load(std::memory_order_acquire)) return std::unique_lock<std::mutex>{};
    std::unique_lock lock(mutex);
    while (startsOver || !knows(time)) {
      if (!fault.empty()) {
        error = fault;
        return std::nullopt;
      }
      if (cancellation.cancelled()) {
        error = "LibavformatCancelled";
        return std::nullopt;
      }
      // Nothing signals a cancellation.
      grown.wait_for(lock, std::chrono::milliseconds(10));
    }
    return lock;
  }
};
class Context final : public MediaSourcePreparedContext {
public:
  Context(const std::filesystem::path &path,
          const MediaSourceOpenOptions &options,
          std::shared_ptr<const MediaSourceDescriptor> descriptor)
      : MediaSourcePreparedContext(MediaSourceBackendKind::Libavformat, path,
                                   options, std::move(descriptor)) {}
  ~Context() override { index->abandoned = true; }
  const std::shared_ptr<Index> index = std::make_shared<Index>();
  unsigned selectedStream{};
  FileIdentity identity{};
  bool audioOnly{};
  std::optional<unsigned> audioStream;
  std::uint32_t audioPacketFrames{};
  MediaTime audioQuantum{};
  MediaTime audioOrigin{};
  MediaTime audioDemuxOrigin{};
  MediaTime audioMediaStart{0,1};
  // ASF states presentation times only; see NextPacketDuration.
  bool videoDurationFromNextPacket{};
  MediaTime videoEnd{};
  // Whether this file is still the one that was scanned.
  bool describes(const FileIdentity &now) const noexcept {
    return now == identity || (index->fragments && now.grownFrom(identity));
  }
  // Opens `cursor` for one of this file's streams.
  bool openCursor(LibavformatCursor &cursor, unsigned stream, CancellationToken cancellation,
                  std::string &error) const {
    if (index->fragments ? !cursor.open(localPath(), cancellation, *index->fragments, stream, error)
                  : !cursor.open(localPath(), cancellation, error))
      return false;
    cursor.keepOnly(stream);
    return true;
  }
};
// ASF stamps each packet with its presentation time and states no duration
// (the one libavformat reports is its own frame-rate estimate, absent on the
// first packets), so a video packet lasts exactly until the next one, and the
// last one until the stream end the file header states. Peeking at the next
// packet invalidates the cursor's buffer, so the current payload is copied
// first.
struct NextPacketDuration {
  std::vector<std::byte> payload;
  std::optional<LibavformatCursor::Packet> next;
  bool take(LibavformatCursor::Packet &out) {
    if (!next)
      return false;
    out = *next;
    next.reset();
    return true;
  }
  bool apply(LibavformatCursor &cursor, unsigned stream, MediaTime end,
             LibavformatCursor::Packet &packet, std::string &error) {
    payload.assign(packet.bytes.begin(), packet.bytes.end());
    packet.bytes = payload;
    MediaTime until = end;
    for (unsigned skipped = 0;; ++skipped) {
      LibavformatCursor::Packet peeked;
      const auto rc = skipped == 4096 ? LibavformatCursor::Read::Failed
                                      : cursor.read(peeked, error);
      if (rc == LibavformatCursor::Read::End)
        break;
      if (rc != LibavformatCursor::Read::Packet) {
        if (error.empty())
          error = "LibavformatInterleaveLimit";
        return false;
      }
      if (peeked.stream != stream)
        continue;
      until = peeked.pts;
      next = peeked;
      break;
    }
    const auto duration = subtractMediaTime(until, packet.pts);
    if (!duration || duration->value <= 0) {
      error = "LibavformatNonmonotonicVideoTimeline";
      return false;
    }
    packet.duration = *duration;
    return true;
  }
};
// At most kPayloadLeases samples may be leased at once; a slot is reusable
// only when the reader holds its sole reference.
class PacketReader {
public:
  static constexpr std::size_t kPayloadLeases = 32;
  LibavformatCursor cursor;
  std::unique_ptr<LibavformatCursor> audioCursor;
  std::array<std::shared_ptr<CoreMediaSampleStorage>, kPayloadLeases> pool{};
  CMFormatDescriptionRef format{}, audioFormat{};
  ~PacketReader() {
    if (format)
      CFRelease(format);
    if (audioFormat) CFRelease(audioFormat);
  }
  bool initialize(const MediaTrackDescriptor &track, std::string &error) {
    auto& description=track.audio?audioFormat:format;
    description = track.audio ? createAudioFormatDescription(track)
                              : createVideoFormatDescription(track);
    if (!description) {
      error = "LibavformatVideoFormatDescription";
      return false;
    }
    return true;
  }
  bool materialize(const LibavformatCursor::Packet &packet,
                   MediaGeneration generation, MediaTime target,
                   const Context &context, const MediaTrackDescriptor &track,
                   MediaSample &out, std::string &error) {
    const auto decodeOnly =
        track.audio ? std::optional<bool>(false)
                    : accurateVideoDecodeOnly(packet.pts, packet.duration,
                                              target, &error);
    if (!decodeOnly || packet.corrupt) {
      if (packet.corrupt)
        error = "LibavformatDamagedVideoPacket";
      return false;
    }
    // Retire every sample whose lease has come back, so a free slot never
    // keeps its last CMSampleBuffer alive.
    for (auto &slot : pool)
      if (slot.use_count() == 1)
        slot.reset();
    auto free = std::find(pool.begin(), pool.end(), nullptr);
    if (free == pool.end()) {
      error = "LibavformatPayloadLeaseLimit";
      return false;
    }
    const std::size_t size = packet.bytes.size();
    CMBlockBufferRef block{};
    std::span<std::byte> destination;
    if (!allocateSampleBlock(size, "libavformat", &block, &destination, &error))
      return false;
    std::copy(packet.bytes.begin(), packet.bytes.end(), destination.begin());
    const bool timelined = track.codec == MediaCodec::Aac || track.codec == MediaCodec::Wma2;
    const MediaTime duration =
        track.audio && !timelined
            ? MediaTime{track.audio->framesPerPacket,
                        static_cast<std::int32_t>(track.audio->sampleRate)}
            : packet.duration;
    CompressedSampleShape shape;
    shape.timing = {
        CMTimeMake(duration.value, duration.timescale),
        CMTimeMake(packet.pts.value, packet.pts.timescale),
        packet.dts.valid() ? CMTimeMake(packet.dts.value, packet.dts.timescale)
                           : kCMTimeInvalid};
    shape.sizes = &size;
    const AudioStreamPacketDescription description{
        0, static_cast<UInt32>(duration.value), static_cast<UInt32>(size)};
    if (track.codec == MediaCodec::Wma2)
      shape.packets = &description;
    if (!track.audio)
      shape.videoKeyFrame = packet.key;
    ScopedSampleBuffer owned;
    if (!buildCompressedSampleBuffer(block, track.audio ? audioFormat : format,
                                     shape, "libavformat", &owned, &error))
      return false;
    if (track.audio) {
      const auto floor=audioFrameAtOrAfter(target,static_cast<std::uint32_t>(track.audio->sampleRate));
      const auto frame=exactAudioFrameIndex(packet.pts,static_cast<std::uint32_t>(track.audio->sampleRate));
      const auto floorFrame=floor ? exactAudioFrameIndex(*floor,static_cast<std::uint32_t>(track.audio->sampleRate)) : std::nullopt;
      if (floorFrame && frame && *floorFrame-*frame>=audioPrimingFrames(track.codec,track.audio->framesPerPacket))
        static_cast<void>(statedImmediatePlayoutFrame(owned.get()));
    }
    *free = leaseSampleBuffer(std::move(owned), size);
    out.generation = generation;
    out.track = track.id;
    out.kind = track.audio ? MediaSampleKind::EncodedAudio
                           : MediaSampleKind::EncodedVideo;
    out.presentationTime = packet.pts;
    // CoreMedia states no decode time for a buffer built from packet
    // descriptions.
    out.decodeTime = shape.packets ? MediaTime{} : packet.dts;
    out.duration = duration;
    out.keyFrame = packet.key;
    out.decodeOnly = *decodeOnly;
    out.aacPiecewiseTimeline = track.codec == MediaCodec::Aac;
    out.payload = MediaPayloadLease(*free);
    return validateMediaSample(out, *context.descriptor(), context.limits(),
                               &error);
  }
};
bool audioDescriptor(const LibavformatCursor::Stream& stream, MediaTrackDescriptor& track,
                     std::uint32_t& frames, MediaTime& origin, bool flvHeader, std::string& error) {
  if(stream.codecId!=AV_CODEC_ID_AAC && stream.codecId!=AV_CODEC_ID_WMAV2 &&
     (stream.rate!=48000 || !stream.channels || stream.channels>2)) {
    error="LibavformatAudioFormatUnqualified";return false;
  }
  MediaAudioFormat format;
  format.sampleRate=stream.rate;format.channels=stream.channels;
  applyChannelLayoutTag(&format,stream.channels);
  track.kind=MediaTrackKind::Audio;track.timeBase={1,static_cast<std::int32_t>(stream.rate)};
  track.codecConfigurationKind=MediaCodecConfigurationKind::AudioMagicCookie;
  if(stream.codecId==AV_CODEC_ID_OPUS) {
    const auto opus=codec::parseOpusIdentificationHeader(stream.extradata);
    if(!opus.admitted() || opus.configuration->channelCount!=stream.channels ||
       !codec::opusHeadTrimFrames(*opus.configuration)) {
      error="LibavformatOpusConfigurationUnqualified";return false;
    }
    track.codec=MediaCodec::Opus;format.formatTag=kAudioFormatOpus;
    track.codecConfiguration.assign(stream.extradata.begin(),stream.extradata.end());
    origin={-opus.configuration->preSkipFrames,48000};frames=0;
  } else if(stream.codecId==AV_CODEC_ID_AAC) {
    const auto asc=codec::parseAacLcAudioSpecificConfig(stream.extradata);
    if(!asc.admitted() || (!flvHeader && (asc.configuration->sampleRate!=stream.rate || asc.configuration->channelCount!=stream.channels))) {
      error="LibavformatAacConfigurationUnqualified";
      if (codec::aacSbrSignaled(stream.extradata)) error=codec::kHeAacDecoderDelayRefusal;
      if (stream.extradata.size() >= 2) {
        const auto index=static_cast<std::uint8_t>(((std::to_integer<unsigned>(stream.extradata[0])&7)<<1) |
                         (std::to_integer<unsigned>(stream.extradata[1])>>7));
        const auto rate=codec::aacSampleRateForIndex(index);
        if (rate && rate*2==stream.rate) error=codec::kHeAacDecoderDelayRefusal;
      }
      return false;
    }
    const auto cookie=codec::buildAacLcEsDescriptorCookie(*asc.configuration);
    if(!cookie) {error="LibavformatAacConfigurationUnqualified";return false;}
    track.codec=MediaCodec::Aac;format.formatTag=kAudioFormatMPEG4AAC;
    // FLV's legacy SoundRate/SoundType fields are not AAC configuration.
    // The ASC is authoritative for AAC's rate and channel arrangement.
    format.sampleRate=asc.configuration->sampleRate;
    track.timeBase={1,static_cast<std::int32_t>(asc.configuration->sampleRate)};
    format.channels=asc.configuration->channelCount;
    applyChannelLayoutTag(&format,format.channels);
    track.codecConfiguration.assign(cookie->view().begin(),cookie->view().end());
    origin={0,static_cast<std::int32_t>(asc.configuration->sampleRate)};frames=codec::kAacLcSamplesPerAccessUnit;format.framesPerPacket=frames;
  } else if(stream.codecId==AV_CODEC_ID_WMAV2) {
    if(!stream.channels || stream.channels>2 || !nativeAudioSampleRateSupported(stream.rate) ||
       !stream.blockAlign || stream.blockAlign>0xffff || stream.bitRate<=0 || stream.bitRate%8 ||
       stream.bitRate/8>UINT32_MAX || stream.extradata.size()>0xffff) {
      error="LibavformatAudioFormatUnqualified";return false;
    }
    track.codec=MediaCodec::Wma2;format.formatTag=0;
    track.codecConfigurationKind=MediaCodecConfigurationKind::CodecPrivate;
    track.codecConfiguration=codec::buildWmaWaveFormat({static_cast<std::uint16_t>(stream.channels),stream.rate,
        static_cast<std::uint32_t>(stream.bitRate/8),static_cast<std::uint16_t>(stream.blockAlign),stream.extradata});
    format.bytesPerPacket=stream.blockAlign;format.variableFramesPerPacket=true;
    origin={0,static_cast<std::int32_t>(stream.rate)};frames=0;
  } else {error="LibavformatAudioTimingUnproven";return false;}
  track.audio=format;return true;
}
bool audioPacket(LibavformatCursor::Packet& packet, const MediaTrackDescriptor& track,
                 MediaTime origin, MediaTime demuxOrigin, MediaTime quantum, std::uint64_t ordinal, std::uint32_t& frames,
                 bool& tail, std::string& error, std::optional<AacPacketTimeline::Packet> proof = {}) {
  if(track.codec==MediaCodec::Opus && (packet.bytes.empty() || (std::to_integer<unsigned>(packet.bytes.front())>>3)<16)) {
    error="LibavformatOpusModeUnqualified";return false;
  }
  const auto parsed=track.codec==MediaCodec::Opus?codec::opusPacketFrameCount(packet.bytes)
                                               :std::optional<std::uint32_t>(track.audio->framesPerPacket);
  if(!parsed || !*parsed || !packet.pts.valid() || packet.corrupt || tail ||
     ordinal>std::uint64_t(INT64_MAX)/(*parsed)) {error="LibavformatAudioPacketGrid";return false;}
  if(!frames)frames=*parsed;
  if(*parsed!=frames) {error="LibavformatAudioPacketGrid";return false;}
  const __int128 expectedWide=__int128(origin.value)+__int128(ordinal)*frames;
  const __int128 demuxWide=__int128(demuxOrigin.value)+__int128(ordinal)*frames;
  if (expectedWide<INT64_MIN || expectedWide>INT64_MAX ||
      demuxWide<INT64_MIN || demuxWide>INT64_MAX) {
    error="LibavformatAudioPacketGridOverflow";return false;
  }
  const auto expected=static_cast<std::int64_t>(expectedWide);
  // AAC is on grid when the shared piecewise timeline (quarter-access-unit
  // bound) proved the packet; Opus must lie within one container tick.
  const auto rate = static_cast<std::int32_t>(track.audio->sampleRate);
  const __int128 observed=__int128(packet.pts.value)*rate;
  const __int128 exact=demuxWide*packet.pts.timescale;
  const auto residual=observed-exact;
  const auto bound=__int128(rate)*packet.pts.timescale*quantum.value;
  // The first packet is where its stamp says, to the nearest frame.
  if(!ordinal && track.codec==MediaCodec::Aac &&
     (2*residual>packet.pts.timescale || 2*residual<-__int128(packet.pts.timescale))) {
    error="LibavformatAudioTimingUnproven: aac";return false;
  }
  const bool onGrid = track.codec == MediaCodec::Aac || track.codec == MediaCodec::Wma2
      ? proof.has_value()
      : quantum.valid() && quantum.value>0 && residual*quantum.timescale>=-bound && residual*quantum.timescale<=bound;
  if (!onGrid && track.codec==MediaCodec::Aac) {
    error="AacPacketTimelineDiscontinuity: packet residual exceeds 256 samples";return false;
  }
  if(!onGrid ||
     (packet.skipStart && (ordinal || demuxOrigin.value>=0 || packet.skipStart!=std::uint64_t(-demuxOrigin.value))) ||
     packet.skipEnd>=frames) {error="LibavformatAudioPacketGrid";return false;}
  tail=packet.skipEnd!=0;
  const __int128 presentation = proof ? __int128(proof->start)+origin.value-demuxOrigin.value : expected;
  if (presentation < INT64_MIN || presentation > INT64_MAX) {
    error="LibavformatAudioPacketGridOverflow";return false;
  }
  packet.pts=packet.dts={static_cast<std::int64_t>(presentation),rate};
  packet.duration={proof ? std::min<std::int64_t>(proof->duration, packet.skipEnd ? frames-packet.skipEnd : INT64_MAX) : frames-packet.skipEnd,rate};
  return true;
}
// What every packet has to be, in an open's scan and in one that goes on after it.
bool admissible(const LibavformatCursor::Packet &packet, bool audio, bool untimed,
                const MediaSourceLimits &limits, std::string &error) {
  if (!packet.pts.valid() || (!audio && packet.pts.value < 0) ||
      (!audio && !untimed && (!packet.duration.valid() || packet.duration.value <= 0)) ||
      packet.corrupt) {
    error = "LibavformatExactVideoTimelineUnavailable";
    return false;
  }
  if (packet.size > (audio ? limits.maximumAudioSampleBytes : limits.maximumVideoSampleBytes)) {
    error = "LibavformatSampleLimit";
    return false;
  }
  return true;
}
bool appendAac(AacPacketTimeline &timeline, const LibavformatCursor::Packet &packet, std::string &error) {
  // Some containers omit packet duration; their fixed AAC extent is known from
  // the ASC. Explicit short durations (MOV) are used as stated.
  const auto duration = packet.duration.valid() && packet.duration.value > 0 ? packet.duration :
      MediaTime{codec::kAacLcSamplesPerAccessUnit,static_cast<std::int32_t>(timeline.rate())};
  if (timeline.append(packet.pts,duration)) return true;
  error="AacPacketTimelineDiscontinuity: unrepresentable piecewise grid";
  return false;
}
// An FLV's scan from where the open left it to the end of the file, by the
// rules of the open. What breaks them ends playback when it gets there; times
// that start over end it at once, for then the length is wrong as well.
struct FurtherScan {
  std::shared_ptr<Index> index;
  LibavformatCursor cursor;
  MediaTime end{};
  std::optional<unsigned> video, audio;
  MediaTrackDescriptor audioTrack;
  MediaTime audioOrigin{}, audioQuantum{};
  std::uint64_t audioPackets{};
  std::uint32_t audioFrames{};
  bool audioTail{};
  MediaSourceLimits limits{};

  void run() noexcept {
    std::string error;
    bool ended = false;
    std::size_t scanned = 0;
    try {
      std::array<LibavformatCursor::Packet, 64> packets;
      while (!ended && error.empty() && !index->abandoned) {
        std::size_t count = 0;
        for (; count < packets.size() && !ended && error.empty(); ++count) {
          const auto read = cursor.read(packets[count], error);
          if (read == LibavformatCursor::Read::Packet) continue;
          ended = read == LibavformatCursor::Read::End;
          if (!ended && error.empty()) error = "LibavformatCancelled";
          break;
        }
        std::lock_guard lock(index->mutex);
        for (std::size_t i = 0; i < count; ++i)
          if (std::string fault; !add(packets[i], fault)) {
            error = fault;
            break;
          }
        if ((scanned += count) > kMaximumAudioIndexScanPackets && error.empty())
          error = "LibavformatIndexScanLimit";
        cursor.addFragments(*index->fragments);
        index->fault = error;
        index->startsOver = error == LibavformatCursor::kTimesStartOver;
        if (ended && error.empty()) index->complete.store(true, std::memory_order_release);
        index->grown.notify_all();
      }
    } catch (...) {
      std::lock_guard lock(index->mutex);
      index->fault = "LibavformatAllocation";  // short enough to need none
      index->grown.notify_all();
    }
  }

private:
  bool add(LibavformatCursor::Packet &packet, std::string &error) {
    const bool isAudio = audio && packet.stream == *audio;
    if (!admissible(packet, isAudio, false, limits, error)) return false;
    // No tag is later than the last, or the last is not of this recording.
    if (compareMediaTime(isAudio ? packet.pts : packet.dts, end) == MediaTimeOrder::Greater) {
      error = LibavformatCursor::kTimesStartOver;
      return false;
    }
    if (!isAudio) {
      index->picture = packet.dts;
      return !packet.key || index->addRap(packet.pts, error);
    }
    index->sound = packet.pts;
    return appendAac(*index->packetTimeline, packet, error) &&
           audioPacket(packet, audioTrack, audioOrigin, audioOrigin, audioQuantum, audioPackets++,
                       audioFrames, audioTail, error, index->packetTimeline->back());
  }
};
// WMV3 from ASF: the BITMAPINFOHEADER extradata is the STRUCT_C sequence
// header, and Simple/Main profile is progressive 4:2:0 8-bit video range with
// no colour syntax. A stream whose header enables a tool the WMV3 library does
// not implement (B pictures among them) is refused here, so it falls back.
bool wmv3VideoDescriptor(const LibavformatCursor::Stream &stream,
                         const MediaSourceLimits &limits,
                         MediaTrackDescriptor &track, std::string &error) {
  if (stream.extradata.size() < 4 ||
      stream.extradata.size() > limits.maximumCodecConfigurationBytes ||
      !SoftwareWmv3Decoder::supportsSequence(stream.extradata)) {
    error = "LibavformatWmv3SequenceNotAdmitted";
    return false;
  }
  // The decoder states no colour, so a container colour or range statement
  // could not be honoured.
  if (stream.rangeSpecified || stream.primaries != 2 || stream.transfer != 2 ||
      stream.matrix != 2) {
    error = "LibavformatWmv3ColorUnsupported";
    return false;
  }
  track.codec = MediaCodec::Wmv3;
  track.codecConfigurationKind = MediaCodecConfigurationKind::CodecPrivate;
  track.codecConfiguration.assign(stream.extradata.begin(), stream.extradata.end());
  track.timeBase = stream.timeBase;
  MediaVideoFormat video;
  video.codedWidth = video.displayWidth = stream.width;
  video.codedHeight = video.displayHeight = stream.height;
  video.bitsPerComponent = 8;
  video.sampleFormat = MediaVideoSampleFormat::Yuv420EightBit;
  video.fullRangeVideo = false;
  track.video = video;
  return true;
}
bool videoDescriptor(const LibavformatCursor::Stream &stream,
                     const MediaSourceLimits &limits,
                     MediaTrackDescriptor &track, std::string &error) {
  if (stream.unsupportedMetadata) {
    error = "LibavformatPresentationMetadataUnsupported";
    return false;
  }
  track.kind = MediaTrackKind::Video;
  if (stream.codecId == AV_CODEC_ID_WMV3)
    return wmv3VideoDescriptor(stream, limits, track, error);
  if (stream.codecId == AV_CODEC_ID_H264) {
    track.codec = MediaCodec::H264;
    track.codecConfigurationKind = MediaCodecConfigurationKind::AvcC;
  } else if (stream.codecId == AV_CODEC_ID_HEVC) {
    track.codec = MediaCodec::Hevc;
    track.codecConfigurationKind = MediaCodecConfigurationKind::HvcC;
  } else if (stream.codecId == AV_CODEC_ID_MPEG4) {
    track.codec = MediaCodec::Mpeg4Visual;
    track.codecConfigurationKind = MediaCodecConfigurationKind::CodecPrivate;
  } else {
    error = "LibavformatVideoCodecNotAdmitted";
    return false;
  }
  if (stream.extradata.size() > limits.maximumCodecConfigurationBytes) {
    error = "LibavformatConfigurationLimit";
    return false;
  }
  auto config = VideoCodecConfigurationLimits::from(limits);
  config.admitHighDynamicRangeColor = true;
  config.admitSoftwareProfiles = true;
  const auto inspected =
      track.codec == MediaCodec::Mpeg4Visual
          ? inspectMpeg4VisualHeaders(stream.extradata, config)
          : inspectVideoCodecConfiguration(track.codec,
                                           track.codecConfigurationKind,
                                           stream.extradata, config);
  if (!inspected.admitted()) {
    error = "LibavformatVideoConfigurationNotAdmitted";
    return false;
  }
  const auto &facts = *inspected.facts;
  if (const char* refusal = softwareContainerColorRefusal(track.codec, stream.fullRange, facts.profile)) {
    error = refusal;
    return false;
  }
  if (facts.width != stream.width || facts.height != stream.height) {
    error = "LibavformatVideoDimensionsDisagree";
    return false;
  }
  if (track.codec == MediaCodec::Mpeg4Visual) {
    track.codecConfiguration.resize(kMpeg4VisualEsdsOverheadBytes +
                                    stream.extradata.size());
    std::size_t written{};
    if (!buildMpeg4VisualEsds(stream.extradata, track.codecConfiguration,
                              &written, config) ||
        written != track.codecConfiguration.size()) {
      error = "LibavformatEsdsConfiguration";
      return false;
    }
  } else
    track.codecConfiguration.assign(stream.extradata.begin(),
                                    stream.extradata.end());
  track.timeBase = stream.timeBase;
  MediaVideoFormat video;
  video.codedWidth = video.displayWidth = facts.width;
  video.codedHeight = video.displayHeight = facts.height;
  video.bitsPerComponent = facts.bitDepth;
  video.sampleFormat = facts.sampleFormat;
  video.fullRangeVideo = stream.rangeSpecified ? stream.fullRange : facts.color.fullRange;
  if (facts.color.colorDescriptionPresent) {
    video.colorPrimaries =
        mediaColorPrimariesFromIso(facts.color.colorPrimaries);
    video.transferFunction =
        mediaTransferFunctionFromIso(facts.color.transferCharacteristics);
    video.matrixCoefficients =
        mediaMatrixCoefficientsFromIso(facts.color.matrixCoefficients);
  }
  if (stream.primaries != 2)
    video.colorPrimaries = mediaColorPrimariesFromIso(stream.primaries);
  if (stream.transfer != 2)
    video.transferFunction = mediaTransferFunctionFromIso(stream.transfer);
  if (stream.matrix != 2)
    video.matrixCoefficients = mediaMatrixCoefficientsFromIso(stream.matrix);
  track.video = video;
  return true;
}
// The caller holds the index's lock, from reach(target).
MediaTime preceding(const Index &index, MediaTime target) {
  auto it =
      std::upper_bound(index.raps.begin(), index.raps.end(), target,
                       [](MediaTime a, MediaTime b) {
                         return compareMediaTime(a, b) == MediaTimeOrder::Less;
                       });
  return it == index.raps.begin() ? index.raps.front() : *--it;
}
// The scan's own WMA v2 decoder: it proves the stream configuration and reads
// each payload's superframe count, from which the packet timeline is built.
struct WmaScan {
  const WmaDecoderLibrary* library{};
  wam_wma_decoder* decoder{};
  std::size_t blockAlign{};
  bool reservoir{};
  std::int64_t frameLength{}, leadFrames{}, stated{};
  __int128 minimumResidual{}, maximumResidual{};
  WmaScan() = default;
  WmaScan(const WmaScan&) = delete;
  WmaScan& operator=(const WmaScan&) = delete;
  ~WmaScan() { if (decoder) library->destroy(decoder); }
};
struct LibavformatSourceTraits {
  static constexpr const char* kName = "libavformat";
  using AssetContext = Context;
};
using Clock = std::chrono::steady_clock;
double milliseconds(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration<double,std::milli>(to-from).count();
}
struct OpenTelemetry {
  bool enabled{};
  Clock::time_point begun, cursorOpened, scanStarted, scanFinished;
  double readMs{}, witnessMs{};
  std::size_t packets{};
  std::uint64_t bytes{};
};
} // namespace
struct LibavformatMediaSource::Impl final
    : NativeSourceCore<Impl, LibavformatSourceTraits> {
  std::unique_ptr<PacketReader> reader;
  std::optional<LibavformatCursor::Packet> videoPending,audioPending;
  NextPacketDuration videoDuration;
  MediaTime target{}, decodeStart{}, audioDecodeStart{}, windowStart{};
  MediaAudioGenerationWindow audioWindow{};
  bool audioStartsAtOrigin{true};
  bool audioTail{};
  std::uint64_t audioOrdinal{};
  CancellationToken cancellation() const noexcept {
    return {this, [](const void *value) noexcept {
              return static_cast<const Impl *>(value)->isCancelled();
            }};
  }
  void retireActive() noexcept {
    videoPending.reset();
    videoDuration.next.reset();
    audioPending.reset();
  }
  void resetSourceFacts() noexcept { reader.reset(); }
  const MediaTrackDescriptor* packetTrack(unsigned stream) const {
    const auto& context = assetContext;
    for(const auto& track:context->descriptor()->tracks)if(track.id==stream+1)return &track;
    return nullptr;
  }
  bool normalize(LibavformatCursor::Packet& packet,std::string& error) {
    const auto known=assetContext->index->reach(packet.pts,cancellation(),error);
    return known && normalizeKnown(packet,error);
  }
  // The caller holds the index's lock.
  bool normalizeKnown(LibavformatCursor::Packet& packet,std::string& error) {
    const auto& context = assetContext;
    const auto& index=*context->index;
    const auto* track=packetTrack(packet.stream);
    if(!track || !track->audio)return true;
    auto frames=context->audioPacketFrames;
    std::optional<AacPacketTimeline::Packet> proof;
    if (index.packetTimeline) {
      if (index.packetTimeline->find(packet.pts) != audioOrdinal) {
        error="LibavformatAudioPacketSequenceChanged";return false;
      }
      proof = index.packetTimeline->packet(audioOrdinal);
    }
    return audioPacket(packet,*track,context->audioOrigin,context->audioDemuxOrigin,context->audioQuantum,audioOrdinal++,frames,audioTail,error,proof);
  }
  // Indexes the file once at cold open: the descriptor, the video RAP index and
  // the AAC piecewise timeline. An FLV only as far as `position` and a little
  // further, if its end tells how long it is; a thread does the rest.
  std::shared_ptr<Context> scan(const std::filesystem::path &path,
                                const MediaSourceOpenOptions &options,
                                std::string &error, MediaRefusalClass &refusal,
                                OpenTelemetry &t, bool tables, MediaTime position) {
  if (!reader->cursor.open(path, cancellation(), error, &refusal, tables))
    return nullptr;
  t.cursorOpened = Clock::now();
  auto descriptor = std::make_shared<MediaSourceDescriptor>();
  std::optional<unsigned> video, audio;
  const auto count = reader->cursor.streamCount();
  if (count > options.limits.maximumTracks) {
    error = "LibavformatTrackLimit";
    return nullptr;
  }
  for (unsigned i = 0; i < count; ++i) {
    const auto stream = reader->cursor.stream(i);
    ++descriptor->inventory.total;
    if (stream.video && !stream.attached) {
      ++descriptor->inventory.video;
      if (!video || options.selection.preferredVideo == i + 1)
        video = i;
    } else if (stream.audio) {
      ++descriptor->inventory.audio;
      if (options.selection.preferredAudio) {
        if (options.selection.preferredAudio == i + 1) audio = i;
      } else if (!audio || (stream.defaultTrack && !reader->cursor.stream(*audio).defaultTrack)) {
        audio = i;
      }
    } else
      ++descriptor->inventory.metadata;
  }
  if (options.selection.preferredAudio && !audio) {
    error = "Requested audio track is unavailable";
    return nullptr;
  }
  if(audio) {
    const auto codec=reader->cursor.stream(*audio).codecId;
    const std::string_view container=reader->cursor.formatName();
    const bool opus=codec==AV_CODEC_ID_OPUS && (!video ||
        (reader->cursor.stream(*video).codecId==AV_CODEC_ID_HEVC && container.find("matroska")!=std::string_view::npos));
    const bool aac=codec==AV_CODEC_ID_AAC &&
        (container.find("mov")!=std::string_view::npos ||
         (container=="flv" && video && reader->cursor.stream(*video).codecId==AV_CODEC_ID_H264) ||
         container.find("matroska")!=std::string_view::npos);
    const bool wma=codec==AV_CODEC_ID_WMAV2 && container=="asf";
    if(!opus && !aac && !wma) {
      error="LibavformatAudioTimingUnproven: ";error+=reader->cursor.codecName(*audio);return nullptr;
    }
  }
  if (!video && !audio) {
    error = "LibavformatNoAdmittedVideoTrack";
    return nullptr;
  }
  const bool audioOnly = !video;
  if (audioOnly && options.selection.requireVideo) {
    error = "LibavformatRequiredVideoTrackMissing";
    return nullptr;
  }
  if (!audio && options.selection.requireAudio) {
    error = "LibavformatRequiredAudioTrackMissing";
    return nullptr;
  }
  if (audioOnly)
    video = audio;
  if (options.selection.preferredVideo &&
      *options.selection.preferredVideo != *video + 1) {
    error = "LibavformatSelectedTrackUnavailable";
    return nullptr;
  }
  MediaTrackDescriptor track;
  track.id = *video + 1;
  const auto stream = reader->cursor.stream(*video);
  MediaTrackDescriptor audioTrack;
  MediaTime audioOrigin{};
  std::uint32_t audioFrames{};
  if(audio) {
    audioTrack.id=*audio+1;
    if(!audioDescriptor(reader->cursor.stream(*audio),audioTrack,audioFrames,audioOrigin,std::string_view(reader->cursor.formatName())=="flv",error)) {
      error+=": ";error+=reader->cursor.codecName(*audio);return nullptr;
    }
    descriptor->selectedAudio=audioTrack.id;
  }
  std::optional<WmaScan> wma;
  if(audio && audioTrack.codec==MediaCodec::Wma2) {
    const auto format=*codec::parseWmaWaveFormat(audioTrack.codecConfiguration);
    wma.emplace();
    wma->library=wmaDecoderLibrary();
    if(!wma->library) {error="WmaDecoderUnavailable";return nullptr;}
    const wam_wma_config config{format.channels,static_cast<int>(format.sampleRate),
        std::int64_t(format.averageBytesPerSecond)*8,format.blockAlign,
        reinterpret_cast<const std::uint8_t*>(format.codecData.data()),static_cast<int>(format.codecData.size())};
    wma->decoder=wma->library->create(&config);
    if(!wma->decoder) {error="LibavformatAudioFormatUnqualified: wmav2";return nullptr;}
    // Measured: a decode begun after a seek never matches the continuous one.
    if(wma->library->usesNoiseCoding(wma->decoder)) {
      error="LibavformatAudioTimingUnproven: wmav2 noise coding";return nullptr;
    }
    wma->blockAlign=format.blockAlign;
    wma->reservoir=codec::wmaUsesBitReservoir(format.codecData);
    wma->frameLength=wma->library->frameLength(wma->decoder);
    wma->leadFrames=wma->frameLength*codec::wmaResetLeadFrames(wma->reservoir);
    audioFrames=static_cast<std::uint32_t>(wma->frameLength)*codec::kWmaMaximumFramesPerPayload;
    audioTrack.audio->framesPerPacket=audioFrames;
  }
  if(audioOnly)track=audioTrack;
  else if(!videoDescriptor(stream,options.limits,track,error))return nullptr;
  if(!audioOnly)descriptor->selectedVideo=track.id;
  auto context=std::make_shared<Context>(path,options,descriptor);
  auto& index=*context->index;
  index.hasPicture=!audioOnly;index.hasSound=audio.has_value();
  context->selectedStream=*video;context->identity=reader->cursor.identity();
  context->audioOnly=audioOnly;context->audioStream=audio;
  context->audioOrigin=audioOrigin;
  context->audioDemuxOrigin=audioOrigin;
  if(audio)context->audioQuantum=reader->cursor.stream(*audio).timeBase;
  if(audioOnly)index.raps.push_back({0,1});
  context->videoDurationFromNextPacket = !audioOnly && std::string_view(reader->cursor.formatName()) == "asf";
  std::optional<MediaTime> lastVideo;
  LibavformatCursor::Packet packet;
  MediaTime end{0, 1}, audioEnd{0,1},videoEnd{0,1};
  std::uint64_t& bytes = t.bytes;
  std::uint64_t audioPackets{};
  codec::AacImplicitSbrCheck aacSbrCheck;
  if (audio && audioTrack.codec == MediaCodec::Aac)
    aacSbrCheck.reset(reader->cursor.stream(*audio).extradata,
                      static_cast<std::uint32_t>(audioTrack.audio->sampleRate));
  bool audioTail = false;
  std::optional<MediaTime> aacProvedEnd;
  std::optional<LibavformatAacEdit> aacEditEnd;
  const bool flv = std::string_view(reader->cursor.formatName()) == "flv";
  // An edit list says itself how long a movie shows nothing, and its times are
  // exact; any other container's may be milliseconds.
  const bool edited = std::string_view(reader->cursor.formatName()).find("mov") != std::string_view::npos;
  const auto enough = flv ? addMediaTime(position, {2, 1}) : std::nullopt;
  MediaTime pictureEnd{}, lastSound{};
  bool toEnd = true, endsAsked = false;
  t.scanStarted = Clock::now();
  reader->cursor.beginScan(*video, audio);
  for (std::size_t packets = 0;; ++packets) {
    if (packets == kMaximumAudioIndexScanPackets || bytes > 16ULL * 1024 * 1024 * 1024) {
      error = "LibavformatIndexScanLimit";
      return nullptr;
    }
    const auto readStarted = t.enabled ? Clock::now() : Clock::time_point{};
    const auto rc = reader->cursor.read(packet, error);
    if (t.enabled) t.readMs += milliseconds(readStarted,Clock::now());
    t.packets = packets;
    if (rc == LibavformatCursor::Read::End)
      break;
    if (rc != LibavformatCursor::Read::Packet)
      return nullptr;
    bytes += packet.bytes.size();
    const bool isAudio=audio && packet.stream==*audio;
    if(packet.stream!=*video && !isAudio)continue;
    if (enough && !endsAsked && index.covers(*enough) && !aacSbrCheck.pending()) {
      endsAsked = true;
      toEnd = !reader->cursor.readEnds(pictureEnd, lastSound);
    }
    const bool nextPacketDuration = !isAudio && context->videoDurationFromNextPacket;
    if (!admissible(packet, isAudio, nextPacketDuration, options.limits, error)) return nullptr;
    (isAudio ? index.sound : index.picture) = isAudio ? packet.pts : packet.dts;
    if (nextPacketDuration) {
      if (lastVideo && compareMediaTime(packet.pts, *lastVideo) != MediaTimeOrder::Greater) {
        error = "LibavformatNonmonotonicVideoTimeline";
        return nullptr;
      }
      lastVideo = packet.pts;
      packet.duration = {0, packet.pts.timescale};
    }
    if(isAudio) {
      if (audioTrack.codec == MediaCodec::Aac && (!audioPackets || aacSbrCheck.pending())) {
        if (!reader->cursor.load(packet, error)) return nullptr;
        if (const char* refusal = aacSbrCheck.add(packet.bytes)) {
          error = refusal; return nullptr;
        }
      }
      if (!audioPackets && audioTrack.codec == MediaCodec::Aac) {
        const auto witnessStarted = Clock::now();
        const auto rate = static_cast<std::uint32_t>(audioTrack.audio->sampleRate);
        const auto origin = packet.pts.value > 0 ? nearestAudioFrameIndex(packet.pts, rate)
                                                 : exactAudioFrameIndex(packet.pts, rate);
        if (!origin || (*origin < 0 && packet.skipStart != std::uint64_t(-*origin)) ||
            (*origin >= 0 && packet.skipStart)) {
          error="LibavformatAudioPrimingUnproven: aac";return nullptr;
        }
        audioOrigin = {*origin,static_cast<std::int32_t>(rate)};
        context->audioOrigin = context->audioDemuxOrigin = audioOrigin;
        context->audioMediaStart = audioOrigin.value > 0 ? audioOrigin : MediaTime{0,1};
        // Fragmented Apple MOV can add an extra encoder edit; it is proved by
        // an independent byte-and-output-timing witness instead of guessed.
        const std::string_view container = reader->cursor.formatName();
        if (container.find("mov") != std::string_view::npos) {
          aacEditEnd = inspectLibavformatAacEdit(path,reader->cursor.stream(*audio).containerTrackId);
          if (!aacEditEnd) {error="LibavformatAudioTimingUnproven: aac";return nullptr;}
          context->audioMediaStart = *audioFrameAtOrAfter(aacEditEnd->start,rate);
          if (compareMediaTime(audioOrigin,context->audioMediaStart)==MediaTimeOrder::Greater) {
            error="LibavformatAudioPrimingUnproven: origin after media start";return nullptr;
          }
        }
        if (rate == 48000 && (*origin == -64 || *origin == -2112)) {
          const auto proof = proveLibavformatAacTiming(path,
              reader->cursor.stream(*audio).containerTrackId, packet);
          if (!proof) {error="LibavformatAudioTimingUnproven: aac";return nullptr;}
          audioOrigin = proof->origin;
          aacProvedEnd = proof->end;
          context->audioOrigin = audioOrigin;
          context->audioDemuxOrigin = proof->demuxOrigin;
        }
        t.witnessMs += milliseconds(witnessStarted,Clock::now());
      }
      if (wma) {
        // Packet k presents at the origin less the reset lead plus every frame
        // the earlier superframes stated; ASF's millisecond send times only
        // corroborate it.
        const auto rate=static_cast<std::int32_t>(audioTrack.audio->sampleRate);
        if (!audioPackets) {
          const auto first=exactAudioFrameIndex(packet.pts,static_cast<std::uint32_t>(rate));
          if (!first || *first<0 || packet.skipStart || *first>INT64_MAX/2) {
            error="LibavformatAudioPrimingUnproven: wmav2";return nullptr;
          }
          audioOrigin={*first-wma->leadFrames,rate};
          context->audioOrigin=context->audioDemuxOrigin=audioOrigin;
          context->audioMediaStart=*first>0 ? MediaTime{*first,rate} : MediaTime{0,1};
          index.packetTimeline=std::make_shared<AacPacketTimeline>(static_cast<std::uint32_t>(rate));
        }
        const int frames=wma->library->superframeFrames(wma->decoder,
            reinterpret_cast<const std::uint8_t*>(packet.bytes.data()),static_cast<int>(packet.bytes.size()));
        // A reservoir payload stating one frame only completes its
        // predecessor's; restarting a decode there is unproven.
        if (packet.bytes.size()!=wma->blockAlign || frames<(wma->reservoir ? 2 : 1) || packet.skipEnd ||
            !context->audioQuantum.valid() || context->audioQuantum.timescale%packet.pts.timescale) {
          error="LibavformatAudioTimingUnproven: wmav2 payload";return nullptr;
        }
        const std::int64_t start=audioOrigin.value+wma->stated;
        if (!index.packetTimeline->appendExtent(packet.pts,start,frames*wma->frameLength)) {
          error="LibavformatAudioTimingUnproven: wmav2 packet order";return nullptr;
        }
        wma->stated+=frames*wma->frameLength;
        // In frames, scaled by the stream time base's timescale.
        const auto scale=context->audioQuantum.timescale;
        const __int128 residual=__int128(packet.pts.value)*(scale/packet.pts.timescale)*rate-__int128(start)*scale;
        if (audioPackets==1 || (audioPackets>1 && residual<wma->minimumResidual)) wma->minimumResidual=residual;
        if (audioPackets==1 || (audioPackets>1 && residual>wma->maximumResidual)) wma->maximumResidual=residual;
      }
      if (audioTrack.codec == MediaCodec::Aac) {
        if (!index.packetTimeline) index.packetTimeline = std::make_shared<AacPacketTimeline>(
            static_cast<std::uint32_t>(audioTrack.audio->sampleRate), !edited);
        if (!appendAac(*index.packetTimeline, packet, error)) return nullptr;
      }
      if(!audioPacket(packet,audioTrack,audioOrigin,context->audioDemuxOrigin,context->audioQuantum,audioPackets++,audioFrames,audioTail,error,
          index.packetTimeline ? std::optional(index.packetTimeline->back()) : std::nullopt))return nullptr;
      audioTrack.audio->framesPerPacket=audioFrames;
    }
    const auto packetEnd = media::addMediaTime(packet.pts, packet.duration);
    if (!packetEnd) {
      error = "LibavformatVideoTimelineUnrepresentable";
      return nullptr;
    }
    if (compareMediaTime(*packetEnd, end) == MediaTimeOrder::Greater)
      end = *packetEnd;
    if(isAudio)audioEnd=*packetEnd;
    else if(compareMediaTime(*packetEnd,videoEnd)==MediaTimeOrder::Greater)videoEnd=*packetEnd;
    if (packet.key && !isAudio && !index.addRap(packet.pts, error)) return nullptr;
    if (!toEnd) break;
  }
  t.scanFinished = Clock::now();
  if (toEnd && audio && audioTrack.codec==MediaCodec::Aac && index.packetTimeline && !index.packetTimeline->finish(edited)) {
    error="AacPacketTailTrimUnproven";return nullptr;
  }
  if (index.raps.empty()) {
    error = "LibavformatStreamOriginRapMissing";
    return nullptr;
  }
  if (!edited && !startsNearZero(audioOnly ? std::nullopt : std::optional(index.raps.front()),
                                 audio ? std::optional(context->audioMediaStart) : std::nullopt)) {
    error = "LibavformatTimelineStartsLate: neither picture nor sound in the first half second";
    return nullptr;
  }
  if (!toEnd) {
    // The last packet's stamp is within a millisecond of its place on the grid.
    if (audio) {
      const auto rate=static_cast<std::uint32_t>(audioTrack.audio->sampleRate);
      const auto last=audioFrameAtOrAfter(lastSound,rate);
      const auto after=last ? addMediaTime(*last,{audioFrames,static_cast<std::int32_t>(rate)}) : std::nullopt;
      if (!after) {error="LibavformatAudioEndUnrepresentable";return nullptr;}
      audioEnd=*after;
    }
    videoEnd=audioOnly ? audioEnd : pictureEnd;
    end=audio && compareMediaTime(audioEnd,videoEnd)==MediaTimeOrder::Greater ? audioEnd : videoEnd;
  }
  if (audio) {
    const auto rate=static_cast<std::uint32_t>(audioTrack.audio->sampleRate);
    const auto frame=exactAudioFrameIndex(audioEnd,rate);
    if (!frame) {error="LibavformatAudioEndUnrepresentable";return nullptr;}
    audioEnd={*frame,static_cast<std::int32_t>(rate)};
    if (!toEnd) {
      // Without a gap in the sound it ends a whole number of packets on.
      const auto begin=context->audioOrigin.value;
      const auto whole=begin+(*frame-begin+audioFrames/2)/audioFrames*audioFrames;
      if (std::abs(whole-*frame)<=rate/1000+1) audioEnd.value=whole;
      if (compareMediaTime(audioEnd,end)==MediaTimeOrder::Greater) end=audioEnd;
    }
  }
  if (wma) {
    if (!index.packetTimeline) {error="LibavformatAudioTimingUnproven: wmav2 payload";return nullptr;}
    // Every payload but the first must sit within one frame of the same
    // offset from its ASF time, or a count was misread.
    if (wma->maximumResidual-wma->minimumResidual>=__int128(wma->frameLength)*context->audioQuantum.timescale) {
      error="LibavformatAudioTimingUnproven: wmav2 superframe counts disagree with packet times";return nullptr;
    }
    // The final payload also states the decoder's end-of-stream overlap frame.
    const auto last=index.packetTimeline->back();
    if (last.start+last.duration>INT64_MAX-wma->frameLength) {error="LibavformatAudioEndUnrepresentable";return nullptr;}
    index.packetTimeline->extendLast(wma->frameLength);
    // The largest payload is the packet grid the shared seek preroll (two
    // packets) is measured in. That always covers the reset lead: a reservoir
    // payload states at least two frames, and the final payload with its
    // overlap frame at least two.
    std::int64_t largest=0;
    for (std::size_t i=0;i<index.packetTimeline->size();++i) largest=std::max(largest,index.packetTimeline->packet(i).duration);
    audioFrames=static_cast<std::uint32_t>(largest);
    audioTrack.audio->framesPerPacket=audioFrames;
  }
  if (toEnd && index.packetTimeline) {
    const auto last = index.packetTimeline->back();
    const MediaTime provedEnd{last.start+last.duration+context->audioOrigin.value-context->audioDemuxOrigin.value,
                             context->audioOrigin.timescale};
    if (wma || compareMediaTime(provedEnd,audioEnd)==MediaTimeOrder::Less) audioEnd=provedEnd;
    if (compareMediaTime(audioEnd,end)==MediaTimeOrder::Greater) end=audioEnd;
  }
  if (aacEditEnd && !aacProvedEnd) {
    const auto rate = static_cast<std::uint32_t>(audioTrack.audio->sampleRate);
    const auto declared = audioFrameAtOrAfter(aacEditEnd->end,rate);
    const auto frame=declared ? exactAudioFrameIndex(*declared,rate) : std::nullopt;
    if (!frame || *frame > audioEnd.value + kAacPacketGridResidualFrames) {
      error="LibavformatAudioTimingUnproven: aac edit extends beyond packet end";return nullptr;
    }
  }
  if (aacProvedEnd && compareMediaTime(audioEnd,*aacProvedEnd)!=MediaTimeOrder::Equal) {
    error="LibavformatAudioTimingUnproven: aac endpoint " + std::to_string(audioEnd.value) + "/" + std::to_string(audioEnd.timescale) + " tail=" + std::to_string(index.packetTimeline->back().start) + "+" + std::to_string(index.packetTimeline->back().duration) + " shift=" + std::to_string(context->audioOrigin.value-context->audioDemuxOrigin.value) + " versus " + std::to_string(aacProvedEnd->value) + "/" + std::to_string(aacProvedEnd->timescale);return nullptr;
  }
  if (context->videoDurationFromNextPacket) {
    const auto& videoStream = reader->cursor.stream(*video);
    const auto streamEnd = videoStream.duration.valid() && videoStream.start.valid()
        ? addMediaTime(videoStream.start, videoStream.duration) : std::nullopt;
    if (!lastVideo || !streamEnd || compareMediaTime(*streamEnd, *lastVideo) != MediaTimeOrder::Greater) {
      error = "LibavformatVideoTailUnproven";
      return nullptr;
    }
    videoEnd = context->videoEnd = *streamEnd;
    if (compareMediaTime(videoEnd, end) == MediaTimeOrder::Greater) end = videoEnd;
  }
  context->audioPacketFrames=audioFrames;
  descriptor->duration=end;
  if(!audioOnly) { track.duration=videoEnd;descriptor->tracks.push_back(std::move(track)); }
  if(audio) { audioTrack.duration=audioEnd;descriptor->tracks.push_back(std::move(audioTrack)); }
  if(!validateMediaSourceDescriptor(*descriptor,options.limits,&error))return nullptr;
  for(const auto& selected:descriptor->tracks)if(!reader->initialize(selected,error))return nullptr;
  std::unique_ptr<FurtherScan> further;
  if (toEnd) index.fragments = reader->cursor.takeFragments();
  else {
    index.fragments = reader->cursor.fragmentsSoFar();
    index.stated = reader->cursor.statedKeyPictures();
    further = std::make_unique<FurtherScan>(FurtherScan{context->index, std::move(reader->cursor), end,
        audioOnly ? std::nullopt : video, audio, audioTrack, audioOrigin, context->audioQuantum,
        audioPackets, audioFrames, audioTail, options.limits});
    further->cursor.continueAlone({context->index.get(), [](const void* index) noexcept {
      return static_cast<const Index*>(index)->abandoned.load();
    }});
  }
  // Done with libavformat, if the tables were enough.
  if(!index.fragments)reader->cursor.keepOnly(*video);
  else if(!context->openCursor(reader->cursor,*video,cancellation(),error) ||
          !context->describes(reader->cursor.identity()))return nullptr;
  if(audio && !audioOnly) {
    reader->audioCursor=std::make_unique<LibavformatCursor>();
    if(!context->openCursor(*reader->audioCursor,*audio,cancellation(),error) ||
       !context->describes(reader->audioCursor->identity()))return nullptr;
  }
  if(further) {
    index.complete=false;
    // Nobody waits for it: a read from a dead network drive may never return.
    std::thread([scan=std::move(further)] { scan->run(); }).detach();
  }
    return context;
  }
  // Positions the audio lane a bounded preroll before the target rather than
  // at the stream origin, so seek cost does not grow with the target time.
  // The caller holds the index's lock, from reach(target).
  bool seekAudio(std::string& error) {
    const auto& context = assetContext;
    const auto& index=*context->index;
    auto& cursor=context->audioOnly ? reader->cursor : *reader->audioCursor;
    const auto* track=packetTrack(*context->audioStream);
    const auto rate=static_cast<std::uint32_t>(context->audioOrigin.timescale);
    const auto floor=audioFrameAtOrAfter(target,rate);
    const auto frame=floor ? exactAudioFrameIndex(*floor,rate) : std::nullopt;
    if(!track || !frame) {error="LibavformatAudioSeekTarget";return false;}
    const std::int64_t packetFrames=context->audioPacketFrames;
    const auto preroll=audioPrimingFrames(track->codec,packetFrames);
    const auto demuxOrigin=context->audioDemuxOrigin;
    const auto demuxFrame=*frame-context->audioOrigin.value+demuxOrigin.value;
    // Backs off twice the preroll, so a container seek landing up to one
    // preroll late still leaves the whole preroll ahead of the target.
    MediaTime seekTime=demuxOrigin;
    if(index.packetTimeline) {
      // An elapsed-time backoff alone can land inside declared silence,
      // with no decoder warm-up at all. Require actual packets too.
      const auto targetIndex=index.packetTimeline->indexAtFrame(demuxFrame);
      const auto from=std::min(targetIndex > kAacSeekBackoffPackets ? targetIndex-kAacSeekBackoffPackets : 0,
          index.packetTimeline->indexAtFrame(demuxFrame-2*preroll));
      seekTime=index.packetTimeline->seekStamp(from);
    } else if(demuxFrame-2*preroll>demuxOrigin.value) {
      const auto ordinal=(demuxFrame-2*preroll-demuxOrigin.value)/packetFrames;
      seekTime={demuxOrigin.value+ordinal*packetFrames,demuxOrigin.timescale};
    }
    // A landing that is not the first packet yet does not begin after the
    // audio media start is neither an origin generation nor a primed one;
    // it restarts from the origin.
    for(bool retry=false;;retry=true) {
      if(!cursor.seek(*context->audioStream,retry ? demuxOrigin : seekTime,error))return false;
      LibavformatCursor::Packet packet;
      for(unsigned skipped=0;;++skipped) {
        if(skipped==4096 || cursor.read(packet,error)!=LibavformatCursor::Read::Packet) {
          error="LibavformatAudioSeekHeadUnavailable";return false;
        }
        if(packet.stream==*context->audioStream)break;
      }
      if(index.packetTimeline) {
        const auto found=index.packetTimeline->find(packet.pts);
        if (!found) {error="LibavformatAudioSeekOrdinal";return false;}
        audioOrdinal=*found;
      } else {
        // The nearest ordinal on the constant grid; normalize then holds the
        // packet to within one container tick of it.
        const __int128 offset=packet.pts.valid() ?
            __int128(packet.pts.value)*rate-__int128(demuxOrigin.value)*packet.pts.timescale : -1;
        const __int128 unit=__int128(packetFrames)*packet.pts.timescale;
        if(!packet.pts.valid() || offset<-unit/2) {error="LibavformatAudioSeekOrdinal";return false;}
        audioOrdinal=static_cast<std::uint64_t>((offset+unit/2)/unit);
      }
      audioStartsAtOrigin=audioOrdinal==0;
      if(!normalizeKnown(packet,error))return false;
      audioDecodeStart=packet.pts;
      if(!audioStartsAtOrigin && !retry &&
         compareMediaTime(audioDecodeStart,context->audioMediaStart)!=MediaTimeOrder::Greater)continue;
      if(!audioStartsAtOrigin && *frame-audioDecodeStart.value < preroll) {
        error="LibavformatAudioSeekPrerollUnproven";return false;
      }
      audioPending=packet;
      return true;
    }
  }
  bool start(MediaTime requested, MediaSeekMode mode, std::string &error) {
    const auto& context = assetContext;
    target=requested;audioTail=false;audioOrdinal=0;
    auto known=context->index->reach(target,cancellation(),error);
    if(!known)return false;
    decodeStart=preceding(*context->index,target);
    if(mode==MediaSeekMode::KeyFrame && compareMediaTime(decodeStart,target)!=MediaTimeOrder::Greater)target=decodeStart;
    audioDecodeStart=context->audioOrigin;audioStartsAtOrigin=true;
    if(windowAfterSound())audioLane.end();
    else if(context->audioStream && !seekAudio(error))return false;
    if(!context->audioOnly && !reader->cursor.seek(context->selectedStream,decodeStart,error))return false;
    known.reset();
    if(context->audioOnly)return stage(true,true,&error) && stage(false,true,&error) && stateWindow(error);
    videoDuration.next.reset();
    LibavformatCursor::Packet packet;
    for(unsigned skipped=0;skipped<4096;++skipped) {
      if(reader->cursor.read(packet,error)!=LibavformatCursor::Read::Packet) {
        if(error.empty())error="LibavformatNoSeekHead";return false;
      }
      if(packet.stream!=context->selectedStream)continue;
      const auto* track=packetTrack(packet.stream);if(!track)continue;
      // selectedStream is the video stream: audio-only files returned above.
      if(!track->video || !packet.key || compareMediaTime(packet.pts,decodeStart)!=MediaTimeOrder::Equal)continue;
      if(!normalize(packet,error))return false;
      videoPending=packet;
      return stageAdmissionHeads(&error) && stateWindow(error);
    }
    error="LibavformatInterleaveLimit";return false;
  }
  // The generation's reported decode start and audio window, shared by open
  // and seek.
  bool stateWindow(std::string& error) {
    const auto& context = assetContext;
    const auto start=timelineWindowDecodeStart(decodeStart,target,context->index->raps.front());
    if(!start) {error="LibavformatDecodeStartOutsideWindow";return false;}
    windowStart=*start;
    audioWindow=windowAfterSound().value_or(MediaAudioGenerationWindow{});
    if(!context->audioStream || audioWindow.decodeStart.valid())return true;
    const auto presentationStart=audioFrameAtOrAfter(
        compareMediaTime(target,context->audioMediaStart)==MediaTimeOrder::Less ? context->audioMediaStart : target,
        context->audioOrigin.timescale);
    if(!presentationStart) {error="LibavformatAudioWindowUnrepresentable";return false;}
    audioWindow={audioDecodeStart,*presentationStart,audioStartsAtOrigin,context->audioMediaStart};
    return true;
  }

  // One lane head: the positioned packet when begin left one, else the next
  // packet of the lane's stream, materialized as one CoreMedia sample.
  [[nodiscard]] bool stage(bool video, bool admission, std::string* error) {
    const std::optional<MediaTrackId> selected =
        video ? descriptor->selectedVideo : descriptor->selectedAudio;
    if (!selected) {
      lane(video).end();
      return true;
    }
    auto& pending = video ? videoPending : audioPending;
    std::string message;
    const bool nextPacketDuration = video && assetContext->videoDurationFromNextPacket;
    if (!pending && nextPacketDuration) {
      LibavformatCursor::Packet next;
      if (videoDuration.take(next)) pending = next;
    }
    if (!pending) {
      auto& cursor = video || assetContext->audioOnly ? reader->cursor : *reader->audioCursor;
      const unsigned stream = *selected - 1;
      for (unsigned skipped = 0;; ++skipped) {
        if (skipped == 4096) {
          assignError(error, "LibavformatInterleaveLimit");
          return false;
        }
        LibavformatCursor::Packet packet;
        const auto rc = cursor.read(packet, message);
        if (rc == LibavformatCursor::Read::End) {
          lane(video).end();
          if (admission) {
            assignNamed(error, "selected ", " output has no admission sample");
            return false;
          }
          return true;
        }
        if (rc != LibavformatCursor::Read::Packet) {
          if (error != nullptr) *error = std::move(message);
          return false;
        }
        if (packet.stream != stream) continue;
        if (!normalize(packet, message)) {
          if (error != nullptr) *error = std::move(message);
          return false;
        }
        pending = std::move(packet);
        break;
      }
    }
    if (nextPacketDuration &&
        !videoDuration.apply(reader->cursor, *selected - 1, assetContext->videoEnd, *pending, message)) {
      if (error != nullptr) *error = std::move(message);
      return false;
    }
    const auto* track = packetTrack(pending->stream);
    MediaSample sample;
    if (track == nullptr ||
        !reader->materialize(*pending, generation, target, *assetContext, *track,
                             sample, message)) {
      if (error != nullptr) *error = std::move(message);
      return false;
    }
    if (video) this->markNeverShown(sample, target);
    pending.reset();
    const std::size_t bytes = sample.payload.byteSize();
    const MediaTime order =
        sample.decodeTime.valid() ? sample.decodeTime : sample.presentationTime;
    stageHead(video, StagedSample{*selected, order, std::move(sample), bytes});
    return true;
  }
  [[nodiscard]] GenerationStart begin(
      const std::filesystem::path& requestedPath,
      const MediaSourceOpenOptions& requestedOptions,
      MediaGeneration requestedGeneration,
      const std::optional<MediaTime>& requestedTarget,
      MediaSeekMode mode, const std::shared_ptr<const Context>& existingContext) {
    GenerationStart started;
    OpenTelemetry t;
    t.enabled = existingContext == nullptr && media::late_trace::enabled;
    t.begun = Clock::now();
    if (!resetForGeneration(requestedOptions, requestedGeneration,
                            requestedTarget, mode)) {
      started.status = MediaSourceOpenStatus::Cancelled;
      return started;
    }
    started.status = MediaSourceOpenStatus::Unsupported;
    const auto fail = [&] {
      if (isCancelled())
        started.status = MediaSourceOpenStatus::Cancelled;
      reader.reset();
      withdrawFailedOperation();
      return started;
    };
    std::shared_ptr<const Context> context = existingContext;
    if (context == nullptr) {
      for (const bool tables : {true, false}) {
        reader = std::make_unique<PacketReader>();
        context = scan(requestedPath, requestedOptions, started.error,
                       started.refusal, t, tables, requestedTarget.value_or(MediaTime{0, 1}));
        if (context != nullptr || !reader->cursor.needsLibavformat()) break;
        started.error.clear();
        t.bytes = 0;
      }
      if (context == nullptr) return fail();
    } else if (reader == nullptr) {
      started.error = "LibavformatReaderUnavailable";
      return fail();
    }
    assetContext = context;
    descriptor = context->descriptor();
    const MediaTime position = requestedTarget.value_or(MediaTime{0, 1});
    if (!position.valid() || position.value < 0 ||
        compareMediaTime(position, descriptor->duration) == MediaTimeOrder::Greater) {
      started.error = "LibavformatInitialTargetOutsideDuration";
      return fail();
    }
    if (!start(position, mode, started.error) || isCancelled())
      return fail();
    started.status = MediaSourceOpenStatus::Ready;
    started.actualDecodeStart = windowStart;
    started.descriptor = descriptor;
    started.context = context;
    started.audioWindow = audioWindow;
    publishOpen();
    if (t.enabled) std::fprintf(stderr,
        "WAM: libavformat open packets=%zu bytes=%llu cursor_ms=%.3f metadata_ms=%.3f scan_ms=%.3f read_ms=%.3f witness_ms=%.3f generation_ms=%.3f total_ms=%.3f\n",
        t.packets,static_cast<unsigned long long>(t.bytes),milliseconds(t.begun,t.cursorOpened),milliseconds(t.cursorOpened,t.scanStarted),
        milliseconds(t.scanStarted,t.scanFinished),t.readMs,t.witnessMs,milliseconds(t.scanFinished,Clock::now()),milliseconds(t.begun,Clock::now()));
    return started;
  }
};
LibavformatMediaSource::LibavformatMediaSource()
    : impl_(std::make_unique<Impl>()) {
  WAM_INSTALL_AAC_SBR_DETECTOR();
}
LibavformatMediaSource::~LibavformatMediaSource() { close(); }
bool LibavformatMediaSource::armOperation(MediaGeneration generation) noexcept {
  return impl_->arm(generation);
}
MediaSourceOpenOutcome
LibavformatMediaSource::openLocalFile(const std::filesystem::path &path,
                                      const MediaSourceOpenOptions &options,
                                      MediaGeneration generation) {
  return impl_->openLocalFile(path, options, generation);
}
MediaSourceSeekOutcome
LibavformatMediaSource::seek(const MediaSourceSeekRequest &request) {
  return impl_->seek(request);
}
MediaSourceReadResult
LibavformatMediaSource::readNext(MediaGeneration expected) {
  return impl_->readNext(expected);
}
void LibavformatMediaSource::requestCancel(
    MediaGeneration generation) noexcept {
  impl_->requestCancel(generation);
}
void LibavformatMediaSource::close() noexcept { impl_->close(); }
MediaSourceStats LibavformatMediaSource::stats() const noexcept {
  return impl_->stats();
}
} // namespace wam::macos

namespace wam::macos {
namespace {
class Preview final : public NativePreviewSource {
public:
  Preview(std::shared_ptr<const Context> context,
          const MediaTrackDescriptor &track)
      : context_(std::move(context)), track_(track) {}
  ~Preview() override { close(); }
  NativePreviewBeginOutcome
  begin(NativePreviewRequest request) noexcept override {
    NativePreviewBeginOutcome out;
    out.epoch = request.epoch;
    if (!epochs_.admits(request.epoch) ||
        !exactNonnegativeTimeWithinDuration(request.target,
                                            context_->descriptor()->duration)) {
      out.error = "preview request is stale or invalid";
      return out;
    }
    epochs_.announce(request.epoch);
    retireActive(false);
    facts_.target = request.target;
    facts_.actualDecodeStart = {};
    if (epochs_.cancelled(request.epoch)) {
      out.status = NativePreviewStatus::Cancelled;
      retireActive();
      return out;
    }
    epochs_.beginning(request.epoch);
    try {
      reader_ = std::make_unique<PacketReader>();
      ++facts_.backend.readersCreated;
      const CancellationToken cancellation{this, [](const void *value) noexcept {
                                             return static_cast<const Preview *>(value)
                                                 ->epochs_.activeCancelled();
                                           }};
      const bool stated = beginAtStated(request.target, cancellation, out.actualDecodeStart);
      std::optional<std::unique_lock<std::mutex>> known;
      if (!stated) known = context_->index->reach(request.target, cancellation, out.error);
      if (!stated && !known) {
        out.status = epochs_.cancelled(request.epoch) ? NativePreviewStatus::Cancelled
                                                      : NativePreviewStatus::Failed;
        retireActive();
        return out;
      }
      if ((!stated && !context_->openCursor(reader_->cursor, context_->selectedStream,
                                            cancellation, out.error)) ||
          !reader_->initialize(track_, out.error)) {
        out.status = NativePreviewStatus::Unsupported;
        retireActive();
        return out;
      }
      if (!context_->describes(reader_->cursor.identity())) {
        out.status = NativePreviewStatus::Failed;
        out.error = "LibavformatFileChanged";
        retireActive();
        return out;
      }
      if (!stated) out.actualDecodeStart = preceding(*context_->index, request.target);
      if (!reader_->cursor.seek(context_->selectedStream, out.actualDecodeStart,
                                out.error)) {
        out.status = NativePreviewStatus::Failed;
        retireActive();
        return out;
      }
      if (epochs_.cancelled(request.epoch)) {
        out.status = NativePreviewStatus::Cancelled;
        retireActive();
        return out;
      }
      facts_.actualDecodeStart = out.actualDecodeStart;
      ++facts_.backend.readersStarted;
      epochs_.opened();
      out.status = NativePreviewStatus::Ready;
      return out;
    } catch (...) {
      out.status = NativePreviewStatus::Failed;
      out.error = "LibavformatPreviewAllocation";
      retireActive();
      return out;
    }
  }
  bool advanceTarget(std::uint64_t epoch, MediaTime target) noexcept override {
    if (!epochs_.retargetable(epoch) ||
        !exactNonnegativeTimeWithinDuration(target,
                                            context_->descriptor()->duration))
      return false;
    const auto order = compareMediaTime(facts_.target, target);
    if (!order || *order == MediaTimeOrder::Greater)
      return false;
    facts_.target = target;
    ++facts_.forwardRetargets;
    return true;
  }
  NativePreviewReadResult readNext(std::uint64_t epoch) noexcept override {
    if (!epochs_.reading(epoch))
      return NativePreviewCancelled{epoch};
    if (epochs_.cancelled(epoch)) {
      retireActive();
      return NativePreviewCancelled{epoch};
    }
    if (epochs_.phase() == NativePreviewEpochs::Phase::AtEnd)
      return NativePreviewEndOfStream{epoch};
    std::string error;
    LibavformatCursor::Packet packet;
    for (unsigned skipped = 0; skipped < 4096; ++skipped) {
      const auto rc = duration_.take(packet) ? LibavformatCursor::Read::Packet
                                             : reader_->cursor.read(packet, error);
      if (rc == LibavformatCursor::Read::End) {
        epochs_.reachedEnd();
        return NativePreviewEndOfStream{epoch};
      }
      if (rc == LibavformatCursor::Read::Cancelled) {
        retireActive();
        return NativePreviewCancelled{epoch};
      }
      if (rc != LibavformatCursor::Read::Packet) {
        retireActive();
        return NativePreviewFailure{epoch, std::move(error)};
      }
      if (packet.stream != context_->selectedStream)
        continue;
      if (context_->videoDurationFromNextPacket &&
          !duration_.apply(reader_->cursor, context_->selectedStream,
                           context_->videoEnd, packet, error)) {
        retireActive();
        return NativePreviewFailure{epoch, std::move(error)};
      }
      MediaSample sample;
      if (!reader_->materialize(packet, epoch, facts_.target, *context_,
                                track_, sample, error)) {
        retireActive();
        return NativePreviewFailure{epoch, std::move(error)};
      }
      ++facts_.samplesRead;
      facts_.peakStagedSampleBuffers = 1;
      memory_.peakStagedCompressedBytes =
          std::max(memory_.peakStagedCompressedBytes,
                   std::uint64_t(packet.bytes.size()));
      return sample;
    }
    retireActive();
    return NativePreviewFailure{epoch, "LibavformatPreviewInterleaveLimit"};
  }
  void requestCancel(std::uint64_t epoch) noexcept override {
    epochs_.requestCancel(epoch);
  }
  void close() noexcept override {
    retireActive();
    facts_.target = {};
    facts_.actualDecodeStart = {};
  }
  NativePreviewSourceFacts facts() const noexcept override {
    auto result = facts_;
    epochs_.publish(result);
    return result;
  }
  NativePreviewSourceMemoryFacts memoryFacts() const noexcept override {
    return memory_;
  }

private:
  // Past what the scan knows, the file's own list will do for a preview, if it
  // goes on past the target, a key picture really is where it says, and that is
  // near. libavformat's entries for what it read at the open end before that.
  bool beginAtStated(MediaTime target, CancellationToken cancellation, MediaTime &start) {
    const auto &index = *context_->index;
    if (!index.stated) return false;
    const auto &lane = index.stated->lanes.front();
    if (compareMediaTime({lane.starts.back().decodeTime, static_cast<std::int32_t>(lane.track.timescale)},
                         target) != MediaTimeOrder::Greater)
      return false;
    {
      std::lock_guard lock(context_->index->mutex);
      if (index.knows(target)) return false;
    }
    auto &cursor = reader_->cursor;
    const auto stream = context_->selectedStream;
    std::string unused;
    LibavformatCursor::Packet packet;
    if (!cursor.open(context_->localPath(), cancellation, *index.stated, stream, unused) ||
        !cursor.seek(stream, target, unused) ||
        cursor.read(packet, unused) != LibavformatCursor::Read::Packet || !packet.key)
      return false;
    const auto latest = addMediaTime(packet.pts, {10, 1});
    if (compareMediaTime(packet.pts, target) == MediaTimeOrder::Greater || !latest ||
        compareMediaTime(*latest, target) == MediaTimeOrder::Less)
      return false;
    start = packet.pts;
    return cursor.seek(stream, start, unused);
  }
  void retireActive(bool withdrawOperation = true) noexcept {
    duration_.next.reset();
    reader_.reset();
    epochs_.retire(withdrawOperation);
  }
  std::shared_ptr<const Context> context_;
  // Borrowed from the descriptor the context retains for this source's life.
  const MediaTrackDescriptor &track_;
  std::unique_ptr<PacketReader> reader_;
  NextPacketDuration duration_;
  NativePreviewEpochs epochs_;
  NativePreviewSourceFacts facts_{};
  NativePreviewSourceMemoryFacts memory_{};
};
} // namespace
std::unique_ptr<NativePreviewSource>
createLibavformatPreviewSource(NativePreviewBinding binding) noexcept {
  try {
    auto context =
        std::dynamic_pointer_cast<const Context>(binding.assetContext);
    const MediaTrackDescriptor *track = previewableVideoTrack(binding);
    if (!context || !track ||
        !context->matchesPreviewBinding(binding.localPath, binding.descriptor))
      return {};
    return std::make_unique<Preview>(std::move(context), *track);
  } catch (...) {
    return {};
  }
}
} // namespace wam::macos
