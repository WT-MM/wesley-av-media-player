// The native route's audio track inventory: every audio track of a local
// file, with the number the backend the router picks for it takes as
// MediaTrackSelection::preferredAudio. Read beside playback with the same
// readers the native sources use (AVFoundation, the PAT/PMT parser, the
// libavformat cursor), so listing never touches the playback graph. The backend
// choice restates routed_media_source.mm's, as WAMKit's track listing does.
// Matroska is not listed here: readFileTracks has read its head already.
#include "qt/audio_tracks.hpp"

#include "media/libavformat_cursor.hpp"
#include "media/codec/ac3.hpp"
#include "media/codec/mpeg_audio.hpp"
#include "media/media_container_probe.hpp"
#include "media/mpegts_packet.hpp"
#include "platform/macos/avfoundation_media_support.hpp"

#import <AVFoundation/AVFoundation.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>

namespace wam::qt {
namespace {

using media::MediaSourceBackendKind;

MediaSourceBackendKind backendFor(const std::filesystem::path &path,
                                  media::CancellationToken token) {
  std::array<std::byte, 1024> bytes{};
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  const ssize_t count = fd < 0 ? -1 : ::pread(fd, bytes.data(), bytes.size(), 0);
  if (fd >= 0)
    ::close(fd);
  const auto kind = media::containerBackendForBytes(
      std::span<const std::byte>(bytes).first(count > 0 ? std::size_t(count) : 0), path);
  // routed_media_source.mm sends an MP4 that needs its exact demux timeline
  // to libavformat instead of AVFoundation.
  if (kind == MediaSourceBackendKind::AVFoundation &&
      media::LibavformatCursor::requiresExactDemuxTimeline(path, token))
    return MediaSourceBackendKind::Libavformat;
  return kind;
}

std::vector<AudioTrackInfo> avfoundationTracks(const std::filesystem::path &path) {
  std::vector<AudioTrackInfo> result;
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    for (AVAssetTrack *track in [asset tracksWithMediaType:AVMediaTypeAudio]) {
      if (result.size() == media::kMaximumAudioTracks)
        break;
      AudioTrackInfo info;
      // The id AVFoundationMediaSource matches preferredAudio against.
      info.number = macos::stableTrackId(track, 0);
      if (info.number == 0)
        continue;
      info.stream = "i:" + std::to_string(info.number);
      if (track.languageCode)
        info.language = track.languageCode.UTF8String;
      for (AVMetadataItem *item in [AVMetadataItem
               metadataItemsFromArray:track.commonMetadata
                 filteredByIdentifier:AVMetadataCommonIdentifierTitle])
        if (item.stringValue) {
          info.title = item.stringValue.UTF8String;
          break;
        }
      if (track.formatDescriptions.count > 0) {
        const auto format = (__bridge CMAudioFormatDescriptionRef)track.formatDescriptions[0];
        const FourCharCode subtype = CMFormatDescriptionGetMediaSubType(format);
        for (int shift = 24; shift >= 0; shift -= 8)
          info.codec.push_back(char((subtype >> shift) & 0x7F));
        if (const AudioStreamBasicDescription *asbd =
                CMAudioFormatDescriptionGetStreamBasicDescription(format))
          info.channels = asbd->mChannelsPerFrame;
      }
      info.defaultFlag = track.enabled;
      result.push_back(std::move(info));
    }
    // FFmpeg has no number for what a sound file holds.
    if (result.size() == 1 && asset.tracks.count == 1)
      result.front().stream = "a:0";
#pragma clang diagnostic pop
  }
  return result;
}

const char *tsCodecName(media::MediaCodec codec) {
  switch (codec) {
  case media::MediaCodec::Aac: return "aac";
  case media::MediaCodec::Mp3: return "mp3";
  case media::MediaCodec::Ac3: return "ac3";
  case media::MediaCodec::Eac3: return "eac3";
  case media::MediaCodec::Opus: return "opus";
  default: return "";
  }
}

// The audio streams of the program the MPEG-TS demuxer chooses, from the PAT
// and PMTs in the first few megabytes. Ids are elementary PIDs.
std::vector<AudioTrackInfo> transportStreamTracks(const std::filesystem::path &path,
                                                  media::CancellationToken token) {
  namespace ts = media::mpegts;
  const auto reader = media::StableFileReader::open(path);
  if (!reader)
    return {};
  constexpr std::size_t kProbeBytes = 8u << 20;
  std::vector<std::byte> bytes(std::size_t(std::min<std::uint64_t>(reader->size(), kProbeBytes)));
  if (bytes.empty() || !reader->readAt(0, bytes))
    return {};
  ts::MpegTsFraming framing;
  if (!ts::detectMpegTsFraming(bytes, reader->size(), framing))
    return {};
  ts::SectionAssembler pat;
  std::optional<ts::ProgramAssociationTable> programs;
  std::vector<std::pair<std::uint16_t, ts::SectionAssembler>> pmts;
  std::vector<std::pair<std::uint16_t, ts::ProgramMapTable>> parsed;
  for (std::size_t at = framing.firstSyncOffset;
       at + ts::kTsPacketBytes <= bytes.size(); at += framing.packetStride) {
    if (token.cancelled())
      return {};
    const auto packet = std::span<const std::byte>(bytes).subspan(at, ts::kTsPacketBytes);
    ts::TsPacketHeader header;
    if (ts::decodeTsPacket(packet, header) != ts::TsPacketStatus::Ok || !header.hasPayload)
      continue;
    const auto payload = packet.subspan(header.payloadOffset, header.payloadSize);
    if (header.pid == ts::kPatPid && !programs) {
      if (pat.feed(payload, header.payloadUnitStart) == ts::SectionStatus::Ready) {
        ts::ProgramAssociationTable table;
        if (ts::parseProgramAssociationSection(pat.section(), pat.header(), table)) {
          programs = table;
          for (std::uint8_t i = 0; i < table.programCount; ++i)
            pmts.emplace_back(table.programs[i].pmtPid, ts::SectionAssembler{});
        }
      }
      continue;
    }
    for (auto &[pid, assembler] : pmts) {
      if (pid != header.pid ||
          std::any_of(parsed.begin(), parsed.end(), [&](const auto &p) { return p.first == pid; }))
        continue;
      if (assembler.feed(payload, header.payloadUnitStart) == ts::SectionStatus::Ready &&
          assembler.header().tableId == ts::kTableIdPmt) {
        ts::ProgramMapTable table;
        if (ts::parseProgramMapSection(assembler.section(), assembler.header(), table))
          parsed.emplace_back(pid, table);
      }
    }
    if (programs && parsed.size() == pmts.size())
      break;
  }
  if (!programs)
    return {};
  // The demuxer's rule: the first program graded Complete, else VideoOnly.
  const ts::ProgramMapTable *chosen = nullptr;
  int program = 0;
  for (const auto grade : {ts::ProgramGrade::Complete, ts::ProgramGrade::VideoOnly}) {
    for (std::uint8_t i = 0; i < programs->programCount && chosen == nullptr; ++i)
      for (const auto &[pid, table] : parsed)
        if (pid == programs->programs[i].pmtPid && ts::gradeProgram(table) == grade) {
          chosen = &table;
          program = i;
          break;
        }
    if (chosen != nullptr)
      break;
  }
  std::vector<AudioTrackInfo> result;
  if (chosen == nullptr)
    return result;
  for (std::uint8_t i = 0; i < chosen->streamCount && result.size() < media::kMaximumAudioTracks; ++i) {
    const auto &stream = chosen->streams[i];
    if (stream.kind != media::MediaTrackKind::Audio || stream.codec == media::MediaCodec::Unknown)
      continue;
    AudioTrackInfo info;
    info.number = stream.elementaryPid;
    info.stream = "i:" + std::to_string(info.number);
    info.program = program;
    info.language = std::string(stream.language.data(),
                                ::strnlen(stream.language.data(), stream.language.size()));
    info.codec = tsCodecName(stream.codec);
    // MPEG-TS has no default disposition in its PMT.
    result.push_back(std::move(info));
  }
  // The PMT names the languages and codecs. Read a PES start for each
  // listed PID to get its channel count without needing a decoder.
  std::size_t missing = result.size();
  for (std::size_t at = framing.firstSyncOffset; missing &&
       at + ts::kTsPacketBytes <= bytes.size(); at += framing.packetStride) {
    if (token.cancelled()) return {};
    const auto packet = std::span<const std::byte>(bytes).subspan(at, ts::kTsPacketBytes);
    ts::TsPacketHeader header;
    if (ts::decodeTsPacket(packet, header) != ts::TsPacketStatus::Ok || !header.payloadUnitStart ||
        !header.hasPayload) continue;
    const auto track = std::find_if(result.begin(), result.end(), [&](const AudioTrackInfo &entry) {
      return entry.number == header.pid && !entry.channels;
    });
    if (track == result.end()) continue;
    const auto payload = packet.subspan(header.payloadOffset, header.payloadSize);
    ts::PesHeader pes;
    if (ts::decodePesHeader(payload, pes) != ts::PesStatus::Ok) continue;
    const auto frame = payload.subspan(pes.headerBytes);
    ts::AdtsHeader adts;
    media::codec::Ac3SyncFrame ac3;
    media::codec::MpegAudioFrame mpeg;
    if (track->codec == "aac" && ts::parseAdtsHeader(frame, adts))
      track->channels = adts.channelConfiguration == 7 ? 8 : adts.channelConfiguration;
    else if ((track->codec == "ac3" || track->codec == "eac3") &&
             media::codec::readAc3SyncframeHeader(frame, ac3) == media::codec::Ac3AdmissionError::None)
      track->channels = ac3.channels;
    else if (track->codec == "mp3" &&
             media::codec::readMpegAudioFrameHeader(frame, mpeg) == media::codec::MpegAudioAdmissionError::None)
      track->channels = mpeg.channels;
    if (track->channels) --missing;
  }
  return result;
}

std::vector<AudioTrackInfo> libavformatTracks(const std::filesystem::path &path,
                                              media::CancellationToken token) {
  std::vector<AudioTrackInfo> result;
  media::LibavformatCursor cursor;
  std::string error;
  if (!cursor.open(path, token, error))
    return result;
  for (unsigned i = 0; i < cursor.streamCount() && result.size() < media::kMaximumAudioTracks; ++i) {
    const auto stream = cursor.stream(i);
    if (!stream.audio)
      continue;
    AudioTrackInfo info;
    info.number = cursor.trackNumber(i);
    info.stream = std::to_string(i);
    info.language = cursor.streamTag(i, "language");
    info.title = cursor.streamTag(i, "title");
    if (const char *codec = cursor.codecName(i))
      info.codec = codec;
    info.channels = std::min(stream.channels, 64u);
    info.defaultFlag = stream.defaultTrack;
    result.push_back(std::move(info));
  }
  return result;
}

} // namespace

std::vector<AudioTrackInfo> probeNativeAudioTracks(const std::filesystem::path &path,
                                                   media::CancellationToken token) {
  switch (backendFor(path, token)) {
  case MediaSourceBackendKind::AVFoundation: return avfoundationTracks(path);
  case MediaSourceBackendKind::Matroska: return {};
  case MediaSourceBackendKind::MpegTs: return transportStreamTracks(path, token);
  case MediaSourceBackendKind::Libavformat: return libavformatTracks(path, token);
  }
  return {};
}

} // namespace wam::qt
