#import "include/WAMKit/WAMKitObjC.h"
#include "media/environment_truth.hpp"
#include "platform/macos/native_playback_owner.hpp"
#include "platform/macos/native_open_preflight.hpp"
#include "platform/macos/native_layer_host_view.hpp"
#include "platform/macos/native_layer_video_output.hpp"
#include "platform/macos/native_test_seams.hpp"
#include "platform/macos/native_embedding_support.hpp"
#include "platform/macos/native_surface_budget.hpp"
#include "platform/macos/libavformat_aac_timing.hpp"
#include "media/matroska_ebml.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/media_container_probe.hpp"
#include "media/mp4_subtitles.hpp"
#include "media/live_caption_feed.hpp"
#include "media/mpegts_packet.hpp"
#include "media/libavformat_cursor.hpp"
#include "media/subtitle_bitmap.hpp"
#include "wam_thumbnail_frame.hpp"
#include "platform/macos/native_http_reader.hpp"
#import <AVFoundation/AVFoundation.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <fstream>
#include <sstream>
#include <unistd.h>

#if defined(WAMKIT_ENABLE_TEST_SUPPORT) && !defined(WAM_NATIVE_TEST_SEAMS)
#error "WAMKit test support needs the native test seams compiled in"
#endif

using namespace wam::macos;
namespace media = wam::media;
namespace protocol = media::native_playback;
namespace router = media::playback_router;

@interface WAMPresentationView ()
- (instancetype)initPrivate;
@end
@implementation WAMPresentationView
- (instancetype)initPrivate { return [super initWithFrame:NSMakeRect(0,0,480,270)]; }
@end

namespace {
// Public ABI codes keyed by the producer's refusal name; anything else is
// WAM_REASON_NATIVE_DETAIL.
struct ReasonName { wam_refusal_t code; const char* name; };
constexpr ReasonName names[] = {
 {WAM_REASON_NONE, "None"},
 {WAM_REASON_UNSUPPORTED_SOURCE_SCHEME, "UnsupportedSourceScheme"},
 {WAM_REASON_SOURCE_ACCESS_DENIED, "SourceAccessDenied"},
 {WAM_REASON_UNSUPPORTED_CONTAINER, "UnsupportedContainer"},
 {WAM_REASON_DECODER_STAGE_NOT_BUILT, "DecoderStageNotBuilt"},
 {WAM_REASON_DECODER_UNAVAILABLE, "DecoderUnavailable"},
 {WAM_REASON_PRESENTATION_REQUIRES_MACOS14, "PresentationRequiresMacOS14"},
 {WAM_REASON_PRESENTATION_UNAVAILABLE, "PresentationUnavailable"},
 {WAM_REASON_INVALID_TIME, "InvalidTime"},
 {WAM_REASON_TIME_OVERFLOW, "TimeOverflow"},
 {WAM_REASON_SEEK_OUT_OF_RANGE, "SeekOutOfRange"},
 {WAM_REASON_SEEK_STALLED, "SeekStalled"},
 {WAM_REASON_RATE_UNSUPPORTED, "RateUnsupported"},
 {WAM_REASON_INVALID_VOLUME, "InvalidVolume"},
 {WAM_REASON_SESSION_BUDGET_EXCEEDED, "SessionBudgetExceeded"},
 {WAM_REASON_RETIREMENT_CAPACITY_UNAVAILABLE, "RetirementCapacityUnavailable"},
 {WAM_REASON_AUDIO_OUTPUT_UNAVAILABLE, "AudioOutputUnavailable"},
 {WAM_REASON_INTERNAL_PROTOCOL_VIOLATION, "InternalProtocolViolation"},
 {WAM_REASON_HE_AAC_SBR_DECODER_DELAY_UNPROVEN, "HeAacSbrDecoderDelayUnproven"},
 {WAM_REASON_TRACK_UNAVAILABLE, "TrackUnavailable"},
 {WAM_REASON_FRAME_UNAVAILABLE, "FrameUnavailable"},
 {WAM_REASON_NETWORK_UNAVAILABLE, "NetworkUnavailable"},
 {WAM_REASON_NETWORK_TIMEOUT, "NetworkTimeout"},
 {WAM_REASON_HTTP_STATUS, "HttpStatus"},
 {WAM_REASON_RANGE_REQUESTS_UNSUPPORTED, "RangeRequestsUnsupported"},
 {WAM_REASON_RESOURCE_CHANGED, "ResourceChanged"},
 {WAM_REASON_RESOURCE_TRUNCATED, "ResourceTruncated"},
 {WAM_REASON_REDIRECT_REFUSED, "RedirectRefused"},
 {WAM_REASON_NETWORK_RESPONSE_INVALID, "NetworkResponseInvalid"},
 {WAM_REASON_TLS_CERTIFICATE_REFUSED, "TlsCertificateRefused"}};
wam_time_t timeValue(media::MediaTime value) { return {value.value,value.timescale,0}; }
media::MediaTime timeValue(wam_time_t value) { return {value.value,value.timescale}; }
wam_error_t errorValue(const char* name, const char* detail = "") {
  wam_error_t result{}; result.struct_size = sizeof(result); result.code = WAM_REASON_NATIVE_DETAIL;
  for (const auto& reason : names) if (!std::strcmp(reason.name,name)) result.code=reason.code;
  std::snprintf(result.name,sizeof(result.name),"%s",name);
  std::snprintf(result.detail,sizeof(result.detail),"%s",detail);
  const auto symbolic=[](const char* start,std::size_t length){
    if(!length || length>=128 || start[0]<'A' || start[0]>'Z')return false;
    for(std::size_t i=0;i<length;++i)if(!((start[i]>='A'&&start[i]<='Z')||(start[i]>='a'&&start[i]<='z')||(start[i]>='0'&&start[i]<='9')||start[i]=='_'))return false;
    return true;
  };
  for(const char* colon=std::strchr(detail,':');colon && result.related_count<8;colon=std::strchr(colon+1,':')){
    const char* begin=colon;while(begin>detail && begin[-1]!=' ' && begin[-1]!=';' && begin[-1]!=':')--begin;
    const auto length=static_cast<std::size_t>(colon-begin);
    if(symbolic(begin,length) && !(std::strlen(name)==length && !std::memcmp(begin,name,length))){
      bool duplicate=false;for(unsigned i=0;i<result.related_count;++i)if(std::strlen(result.related_names[i])==length && !std::memcmp(begin,result.related_names[i],length))duplicate=true;
      if(!duplicate)std::memcpy(result.related_names[result.related_count++],begin,length);
    }
  }
  return result;
}

// ---- Tracks, subtitles and frames: read beside playback, never through it ----
// Listing and cue loading use their own bounded file passes (the same
// src/media readers the WAM app's subtitle lane uses), so they cannot perturb
// the playback graph. Track ids are the container identities the native
// sources take as MediaTrackSelection::preferredAudio.
namespace subs = media::subtitles;
// The backend the router will choose, so listed ids are the ones that
// backend takes as its preferred audio track: MP4 track_ID (AVFoundation),
// TrackNumber (Matroska), elementary PID (MPEG-TS), stream index + 1
// (libavformat).
enum class Container { AVFoundation, Matroska, MpegTs, Libavformat };
// A network source (reader set) is routed exactly as routed_media_source.mm
// routes one: Matroska and MPEG-TS to their demuxers, everything else to
// libavformat.
Container containerOf(const std::string& path,const std::shared_ptr<media::SeekableByteReader>& reader=nullptr){
  std::array<std::byte,1024> bytes{};
  ssize_t count=-1;
  if(reader){
    const auto size=std::min<std::uint64_t>(bytes.size(),reader->size());
    if(reader->readAt(0,std::span(bytes).first(std::size_t(size))))count=ssize_t(size);
  }else{
    const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC);
    count=fd<0 ? -1 : ::pread(fd,bytes.data(),bytes.size(),0);
    if(fd>=0)::close(fd);
  }
  switch(media::containerBackendForBytes(std::span<const std::byte>(bytes).first(count>0?std::size_t(count):0),path)){
  case media::MediaSourceBackendKind::AVFoundation:
    if(reader)return Container::Libavformat;
    // Same test routed_media_source.mm applies before choosing AVFoundation.
    return media::LibavformatCursor::requiresExactDemuxTimeline(path,{})?Container::Libavformat:Container::AVFoundation;
  case media::MediaSourceBackendKind::Matroska: return Container::Matroska;
  case media::MediaSourceBackendKind::MpegTs: return Container::MpegTs;
  case media::MediaSourceBackendKind::Libavformat: return Container::Libavformat;
  }
  return Container::Libavformat;
}
void copyText(char* destination,std::size_t size,std::string_view text){
  // Truncate on a UTF-8 boundary.
  std::size_t length=std::min(text.size(),size-1);
  while(length>0 && length<text.size() && (static_cast<unsigned char>(text[length])&0xC0)==0x80)--length;
  std::memcpy(destination,text.data(),length);destination[length]=0;
}
struct TrackSource {
  wam_track_t track{};
  Container container{Container::Libavformat};
  subs::TextCodec text{subs::TextCodec::Unknown};
  subs::BitmapCodec bitmap{subs::BitmapCodec::Unknown};
};
TrackSource trackValue(wam_track_kind_t kind,std::uint64_t id,std::uint64_t item,std::string_view language,
                       std::string_view label,std::string_view codec,bool isDefault,bool forced){
  TrackSource source;auto& t=source.track;t.struct_size=sizeof(t);t.kind=kind;t.id=id;t.item=item;
  t.default_track=isDefault;t.forced=forced;
  copyText(t.language,sizeof(t.language),language.empty()?"und":language);
  copyText(t.label,sizeof(t.label),label);copyText(t.codec,sizeof(t.codec),codec);
  return source;
}
std::string_view textCodecName(subs::TextCodec codec){
  switch(codec){case subs::TextCodec::SubRip:return "S_TEXT/UTF8";case subs::TextCodec::Ass:return "S_TEXT/ASS";
  case subs::TextCodec::Ssa:return "S_TEXT/SSA";case subs::TextCodec::WebVtt:return "S_TEXT/WEBVTT";default:return "";}
}
// Matroska audio TrackEntries, header only (no Cluster is entered).
class AudioTrackVisitor final : public media::matroska::Visitor {
public:
  explicit AudioTrackVisitor(media::SeekableByteReader& reader):reader_(reader){}
  media::matroska::VisitorAction onTrackEntry(const media::matroska::TrackEntry& entry) noexcept override{
    if(entry.type!=2)return media::matroska::VisitorAction::Continue;
    try{
      std::string name;
      if(entry.name && entry.name->size>0 && entry.name->size<4096){
        name.resize(std::size_t(entry.name->size));
        if(!reader_.readAt(entry.name->offset,std::as_writable_bytes(std::span<char>(name))))name.clear();
        while(!name.empty() && name.back()==0)name.pop_back();
      }
      const auto codec=entry.codecId.view();const auto language=entry.language.view();
      tracks.push_back(trackValue(WAM_TRACK_AUDIO,entry.number,item,std::string_view(language.data(),language.size()),
                                  name,std::string_view(codec.data(),codec.size()),entry.defaultTrack,entry.forced));
      tracks.back().container=Container::Matroska;
    }catch(...){return media::matroska::VisitorAction::Stop;}
    return media::matroska::VisitorAction::Continue;
  }
  media::matroska::VisitorAction onCluster(const media::matroska::Cluster&) noexcept override{return media::matroska::VisitorAction::Stop;}
  std::vector<TrackSource> tracks;std::uint64_t item{0};
private:
  media::SeekableByteReader& reader_;
};
std::string_view tsCodecName(media::MediaCodec codec){
  switch(codec){case media::MediaCodec::Aac:return "aac";case media::MediaCodec::Mp3:return "mp3";
  case media::MediaCodec::Ac3:return "ac3";case media::MediaCodec::Eac3:return "eac3";case media::MediaCodec::Opus:return "opus";
  default:return "";}
}
// MPEG-TS audio streams of the program the demuxer would choose, from the
// repo's own PAT/PMT parser over the first few megabytes.
std::shared_ptr<media::SeekableByteReader> sourceFor(const std::string& path,const std::shared_ptr<media::SeekableByteReader>& reader){
  if(reader)return reader;
  return media::StableFileReader::open(path);
}
std::vector<TrackSource> probeTransportStream(const std::string& path,std::uint64_t item,const std::shared_ptr<media::SeekableByteReader>& network){
  namespace ts=media::mpegts;
  std::vector<TrackSource> result;
  auto reader=sourceFor(path,network);
  if(!reader)return result;
  constexpr std::size_t kProbeBytes=8u<<20;
  std::vector<std::byte> bytes(std::size_t(std::min<std::uint64_t>(reader->size(),kProbeBytes)));
  if(bytes.empty() || !reader->readAt(0,bytes))return result;
  ts::MpegTsFraming framing;
  if(!ts::detectMpegTsFraming(bytes,reader->size(),framing))return result;
  const std::size_t prefix=framing.timestampedPackets?4:0;
  ts::SectionAssembler pat;std::optional<ts::ProgramAssociationTable> programs;
  std::vector<std::pair<std::uint16_t,ts::SectionAssembler>> pmts;
  std::vector<std::pair<std::uint16_t,ts::ProgramMapTable>> parsed;
  for(std::size_t at=framing.firstSyncOffset;at+prefix+ts::kTsPacketBytes<=bytes.size();at+=framing.packetStride){
    const auto packet=std::span<const std::byte>(bytes).subspan(at+prefix,ts::kTsPacketBytes);
    ts::TsPacketHeader header;
    if(ts::decodeTsPacket(packet,header)!=ts::TsPacketStatus::Ok || !header.hasPayload)continue;
    const auto payload=packet.subspan(header.payloadOffset,header.payloadSize);
    if(header.pid==ts::kPatPid && !programs){
      if(pat.feed(payload,header.payloadUnitStart)==ts::SectionStatus::Ready){
        ts::ProgramAssociationTable table;
        if(ts::parseProgramAssociationSection(pat.section(),pat.header(),table)){
          programs=table;
          for(std::uint8_t i=0;i<table.programCount;++i)pmts.emplace_back(table.programs[i].pmtPid,ts::SectionAssembler{});
        }
      }
      continue;
    }
    for(auto& [pid,assembler]:pmts){
      if(pid!=header.pid || std::any_of(parsed.begin(),parsed.end(),[&](const auto& p){return p.first==pid;}))continue;
      if(assembler.feed(payload,header.payloadUnitStart)==ts::SectionStatus::Ready && assembler.header().tableId==ts::kTableIdPmt){
        ts::ProgramMapTable table;
        if(ts::parseProgramMapSection(assembler.section(),assembler.header(),table))parsed.emplace_back(pid,table);
      }
    }
    if(programs && parsed.size()==pmts.size())break;
  }
  if(!programs)return result;
  // The demuxer's rule: the first program graded Complete, else VideoOnly.
  const ts::ProgramMapTable* chosen=nullptr;
  for(auto grade:{ts::ProgramGrade::Complete,ts::ProgramGrade::VideoOnly}){
    for(std::uint8_t i=0;i<programs->programCount && !chosen;++i)
      for(const auto& [pid,table]:parsed)
        if(pid==programs->programs[i].pmtPid && ts::gradeProgram(table)==grade){chosen=&table;break;}
    if(chosen)break;
  }
  if(!chosen)return result;
  bool first=true;
  for(std::uint8_t i=0;i<chosen->streamCount;++i){
    const auto& stream=chosen->streams[i];
    if(stream.kind!=media::MediaTrackKind::Audio || stream.codec==media::MediaCodec::Unknown)continue;
    char label[32];std::snprintf(label,sizeof(label),"PID 0x%04X",stream.elementaryPid);
    result.push_back(trackValue(WAM_TRACK_AUDIO,stream.elementaryPid,item,stream.language.data(),label,tsCodecName(stream.codec),first,false));
    result.back().container=Container::MpegTs;first=false;
  }
  return result;
}
// Audio streams as the libavformat stage reports them.
std::vector<TrackSource> probeLibavformat(const std::string& path,std::uint64_t item,const std::shared_ptr<media::SeekableByteReader>& network){
  std::vector<TrackSource> result;
  media::LibavformatCursor cursor;std::string error;
  if(!cursor.open(path,network,media::CancellationToken{},error))return result;
  for(unsigned i=0;i<cursor.streamCount();++i){
    const auto stream=cursor.stream(i);
    if(!stream.audio)continue;
    result.push_back(trackValue(WAM_TRACK_AUDIO,i+1,item,cursor.streamTag(i,"language"),cursor.streamTag(i,"title"),
                                cursor.codecName(i),stream.defaultTrack,false));
  }
  return result;
}
std::vector<TrackSource> probeTracks(const std::string& path,std::uint64_t item,const std::shared_ptr<media::SeekableByteReader>& network=nullptr){
  std::vector<TrackSource> result;
  const auto container=containerOf(path,network);
  if(container==Container::AVFoundation){
    @autoreleasepool{
      AVURLAsset* asset=[AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(path.c_str())] options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      for(AVAssetTrack* track in [asset tracksWithMediaType:AVMediaTypeAudio]){
        std::string label;
        for(AVMetadataItem* item in [AVMetadataItem metadataItemsFromArray:track.commonMetadata filteredByIdentifier:AVMetadataCommonIdentifierTitle])
          if(item.stringValue){label=item.stringValue.UTF8String;break;}
        std::string codec;
        if(track.formatDescriptions.count){
          const FourCharCode subtype=CMFormatDescriptionGetMediaSubType((__bridge CMFormatDescriptionRef)track.formatDescriptions[0]);
          for(int shift=24;shift>=0;shift-=8)codec.push_back(char((subtype>>shift)&0xFF));
        }
        result.push_back(trackValue(WAM_TRACK_AUDIO,std::uint64_t(track.trackID),item,track.languageCode?track.languageCode.UTF8String:"",
                                    label,codec,track.enabled,false));
        result.back().container=container;
      }
#pragma clang diagnostic pop
    }
    for(const auto& info:media::mp4::inspectMp4SubtitleTracks(path).tracks){
      if(info.kind!=media::mp4::SubtitleTrackKind::Tx3gText)continue;
      result.push_back(trackValue(WAM_TRACK_SUBTITLE,info.trackId,item,info.language,info.name,"tx3g",info.enabled,false));
      result.back().container=container;
    }
  }else if(container==Container::MpegTs){
    result=probeTransportStream(path,item,network);
  }else if(container==Container::Libavformat){
    result=probeLibavformat(path,item,network);
    // MP4 routed through libavformat (exact timeline, or a network source)
    // still carries its tx3g tracks in moov; the MP4 cue reader handles them.
    const auto inventory=network?media::mp4::inspectMp4SubtitleTracks(*network):media::mp4::inspectMp4SubtitleTracks(path);
    for(const auto& info:inventory.tracks){
      if(info.kind!=media::mp4::SubtitleTrackKind::Tx3gText)continue;
      result.push_back(trackValue(WAM_TRACK_SUBTITLE,info.trackId,item,info.language,info.name,"tx3g",info.enabled,false));
      result.back().container=Container::AVFoundation;  // read by the MP4 cue reader
    }
  }else if(container==Container::Matroska){
    auto reader=sourceFor(path,network);
    if(reader){
      AudioTrackVisitor visitor(*reader);visitor.item=item;
      media::matroska::ParseOptions options;options.visitClusterBlocks=false;options.scanClusterMetadata=false;
      if(media::matroska::parseDocument(*reader,visitor,options).ok())result=std::move(visitor.tracks);
    }
    const auto inventory=reader?media::matroska::inspectMatroskaSubtitleTracks(*reader):media::matroska::SubtitleTrackInventory{};
    for(const auto& info:inventory.tracks){
      const bool bitmap=subs::isBitmapCodec(info.bitmapCodec);
      result.push_back(trackValue(WAM_TRACK_SUBTITLE,info.number,item,info.language,info.name,
                                  bitmap?subs::bitmapCodecName(info.bitmapCodec):textCodecName(info.codec),info.defaultFlag,info.forcedFlag));
      auto& source=result.back();source.container=container;source.text=info.codec;source.bitmap=info.bitmapCodec;source.track.bitmap=bitmap;
    }
  }
  return result;
}
struct SubtitleLoad { std::vector<subs::Cue> text; subs::BitmapSubtitleContent bitmap; bool ok{false}; std::string error; };
SubtitleLoad loadSubtitles(const std::string& path,const TrackSource& source,const std::shared_ptr<media::SeekableByteReader>& network){
  SubtitleLoad result;
  if(network && source.container==Container::Matroska){
    if(source.track.bitmap){
      auto load=media::matroska::loadMatroskaBitmapSubtitleTrack(*network,source.track.id,source.bitmap);
      result.ok=load.ok;result.error=load.error;result.bitmap=std::move(load.content);
    }else{
      auto load=media::matroska::loadMatroskaSubtitleTrack(*network,source.track.id,source.text);
      result.ok=load.ok;result.error=load.error;result.text=std::move(load.cues);
    }
  }else if(network && source.container==Container::AVFoundation){
    auto load=media::mp4::loadMp4SubtitleTrack(*network,std::uint32_t(source.track.id));
    result.ok=load.ok;result.error=load.error;result.text=std::move(load.cues);
  }else if(network){
    result.error="no cue reader for this network source's subtitles";
  }else if(source.container==Container::AVFoundation){
    auto load=media::mp4::loadMp4SubtitleTrack(path,std::uint32_t(source.track.id));
    result.ok=load.ok;result.error=load.error;result.text=std::move(load.cues);
  }else if(source.track.bitmap){
    auto load=media::matroska::loadMatroskaBitmapSubtitleTrack(path,source.track.id,source.bitmap);
    result.ok=load.ok;result.error=load.error;result.bitmap=std::move(load.content);
  }else{
    auto load=media::matroska::loadMatroskaSubtitleTrack(path,source.track.id,source.text);
    result.ok=load.ok;result.error=load.error;result.text=std::move(load.cues);
  }
  auto byStart=[](const auto& a,const auto& b){return a.startNanoseconds<b.startNanoseconds;};
  std::stable_sort(result.text.begin(),result.text.end(),byStart);
  std::stable_sort(result.bitmap.cues.begin(),result.bitmap.cues.end(),byStart);
  return result;
}
// Indices of the cues covering t. Cues are sorted by start; overlap is rare,
// so only a bounded window before the last starter is scanned (ceiling: more
// than 64 simultaneously-started-earlier overlapping cues are not all shown).
template<class Cues> std::vector<std::size_t> covering(const Cues& cues,std::int64_t t){
  std::vector<std::size_t> result;
  auto end=std::upper_bound(cues.begin(),cues.end(),t,[](std::int64_t value,const auto& cue){return value<cue.startNanoseconds;});
  for(std::size_t i=std::size_t(end-cues.begin()),scanned=0;i>0 && scanned<64;--i,++scanned)
    if(cues[i-1].covers(t))result.insert(result.begin(),i-1);
  return result;
}
wam_time_t nanoseconds(std::int64_t value){return {value,1000000000,0};}
// The id of the live closed-caption track: beyond any container track id.
constexpr std::uint64_t kClosedCaptionsTrack=0xCC6080000000ULL;
wam_subtitle_t emptySubtitle(std::uint64_t serial){wam_subtitle_t value{};value.struct_size=sizeof(value);value.serial=serial;return value;}
enum class Operation { Open, Pause, Seek, Volume, Mute, Rate, Stop, Close, SelectAudio, SelectSubtitle };
struct Command {
  Operation operation{}; std::uint64_t id{0}; wam_time_t time{};
  float gain{1}; std::uint32_t value{0}, flag{0}; std::array<char,4096> path{};
  std::uint64_t item{0}, track{0}; bool reopen{false};
  // A network open: `path` holds the http(s) URL.
  bool network{false}; double timeoutSeconds{0}; std::uint64_t maximumBufferBytes{0};
  std::array<char,4096> credentialHeader{};
};
class Engine final : public NativePlaybackOwner, public std::enable_shared_from_this<Engine> {
public:
  WAMPresentationView* __strong view;
  std::shared_ptr<NativeLayerHostView> layer;
  wam_event_callback_t callback{nullptr}; void* context{nullptr};
  wam_snapshot_t snapshot{};
  // Live until Close is submitted; Closing until its stop completes, or until
  // the close deadline publishes PLAYER_CLOSED with retirement still pending
  // (Quarantined); Closed once nothing is left to retire. Main thread only.
  enum class Lifecycle : std::uint8_t { Live, Closing, Quarantined, Closed };
  Lifecycle lifecycle{Lifecycle::Live};
  bool disposed{false}, metricsEnabled{false};
  unsigned outstanding{0};
  std::uint64_t nextRequest{0};
  // The current item's tracks and what its selected subtitle shows. Main only.
  std::vector<TrackSource> tracks;
  wam_subtitle_t subtitle=emptySubtitle(0);
  std::vector<std::uint32_t> subtitlePixels;
  // The current item's network source, when it is one.
  std::shared_ptr<wam::macos::HttpReader> network;
  std::string testTrustAnchor;  // test-support seam only
  // CEA-608 closed captions read from H.264 SEI as pictures present, on any
  // route; listed as a subtitle track once the first caption byte is seen.
  std::shared_ptr<media::captions::LiveCaptionFeed> captions=std::make_shared<media::captions::LiveCaptionFeed>();
  bool captionsListed{false}, captionsShown{false};
  std::string captionText;
  std::vector<std::shared_ptr<wam::macos::HttpReader>> retiredReaders;
  void cancelRetiredReaders(){for(auto& reader:retiredReaders)reader->cancel();retiredReaders.clear();}
  Engine() {
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
    const auto hex=[](const char* value,std::size_t count){if(!value||std::strlen(value)!=count)return false;for(std::size_t i=0;i<count;++i)if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))return false;return true;};
    const char* run=std::getenv("WAM_NATIVE_BENCHMARK_RUN_ID");
    if(wam::wamEnvironmentTruth("WAM_NATIVE_BENCHMARK_TELEMETRY") && wam::wamEnvironmentTruth("WAM_TEST_MUTED") &&
       run && [[NSUUID alloc] initWithUUIDString:@(run)] &&
       hex(std::getenv("WAM_NATIVE_BENCHMARK_ASSET_SHA256"),64) &&
       hex(std::getenv("WAM_NATIVE_BENCHMARK_CANDIDATE_ID"),64)){
      NativeEmbeddingSupport::setTestMuted(true);
      // HTTPS tests: a throwaway CA, trusted by this player's network reads only.
      if(const char* anchor=std::getenv("WAM_TEST_TRUSTED_CERTIFICATE")){
        std::ifstream file(anchor);std::stringstream text;text<<file.rdbuf();testTrustAnchor=text.str();
      }
      const char* stall=std::getenv("WAM_TEST_RETIRE_STALL");
      if(stall && !std::strcmp(stall,"1"))NativeRetirement::setTestPaused(true);
    }
#endif
    snapshot.struct_size=sizeof(snapshot); snapshot.requested_paused=1;
    view=[[WAMPresentationView alloc] initPrivate];
    std::string error;
    layer=NativeLayerHostView::createDetached(480,270,&error);
    if (!layer) throw std::runtime_error(error.empty()?"PresentationUnavailable":error);
    NSView* child=(__bridge NSView*)layer->view(); child.frame=view.bounds;
    child.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable; [view addSubview:child];
    preflight=std::make_unique<NativeOpenPreflight>([this](NativeOpenPreflightResult result){ opened(std::move(result)); });
  }
  ~Engine() override { if (timer) dispatch_source_cancel(timer); }
  wam_status_t submit(Command command, wam_request_id_t* request, wam_error_t* error) {
    if (lifecycle != Lifecycle::Live || disposed) return WAM_CLOSED;
    if (outstanding>=32 || nextRequest==UINT64_MAX) return WAM_BACKPRESSURE;
    command.id=++nextRequest; ++outstanding; if(request)*request=command.id;
    if(command.operation==Operation::Close) lifecycle=Lifecycle::Closing;
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
    if(command.operation==Operation::Seek && NativeEmbeddingSupport::testMuted()) {
      const char* recovery=std::getenv("WAM_TEST_DEVICE_RECOVERY_SEEK");
      if(recovery && !std::strcmp(recovery,"1")) nativeAudioDeviceRecoverySeekTestGate().store(true);
    }
#endif
    auto self=shared_from_this();
    dispatch_async(dispatch_get_main_queue(), ^{ self->perform(command); });
    if(error) *error={};
    return WAM_OK;
  }
  void dispose() {
    disposed=true; callback=nullptr; context=nullptr; preflight->stop();
    enableMetrics(false);
    abandonNativeSession();
    if(network)network->cancel();
    cancelRetiredReaders();
  }
  void enableMetrics(bool enabled) {
    metricsEnabled=enabled;
    setNativeMetricsEnabled(enabled);
    if(timer){dispatch_source_cancel(timer);timer=nullptr;}
    if(!enabled || disposed)return;
    timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
    std::weak_ptr<Engine> weak=shared_from_this();
    dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,0),250*NSEC_PER_MSEC,25*NSEC_PER_MSEC);
    dispatch_source_set_event_handler(timer, ^{ if(auto self=weak.lock()){self->sample();self->event(WAM_EVENT_METRICS);} });
    dispatch_resume(timer);
  }
  void sample() {
    snapshot.retiring=retirementPending(); snapshot.generation=routeSnapshot().generation.value;
    // While an open is pending the session still sampled is the one being
    // replaced; its position and clock do not describe the new item.
    if(hasNativeSession() && metricsEnabled && !opening){
      const auto metrics=nativeMetrics(); snapshot.session_epoch=metrics.sessionEpoch;
      snapshot.drawn_frames=metrics.drawnFrames; snapshot.audio_rendered_frames=metrics.audioRenderedFrames;
      snapshot.display_seconds=metrics.mediaSeconds; snapshot.clock_rate=metrics.clockRate;
      snapshot.clock_valid=metrics.clockValid;
    }
  }
private:
  std::unique_ptr<NativeOpenPreflight> preflight;
  std::optional<NativeOpenPreflightResult> source;
  std::optional<Command> opening, seeking, pausing, stopping;
  std::optional<NativeMediaSessionInitialPosition> initial;
  wam_error_t refusal{};
  float gain{1}; bool muted{false};
  std::string currentPath; std::uint64_t item{0};
  bool tracksReady{false}, prepared{false};
  std::optional<media::MediaTrackId> preferredAudio;
  std::optional<Command> subtitling;
  std::uint64_t subtitleGeneration{0}, subtitleTrack{0};
  SubtitleLoad cues; std::vector<std::size_t> shown;
  double position{0};
  dispatch_source_t timer{nullptr};
  std::array<wam_event_t,128> events{}; unsigned eventCount{0}; bool deliveryQueued{false};
  void event(wam_event_kind_t kind, std::uint64_t request=0, wam_result_t result=WAM_COMPLETED,
             const protocol::CommitReady* ready=nullptr) {
    wam_event_t event{}; event.struct_size=sizeof(event);event.kind=kind;event.request_id=request;
    event.result=result;event.snapshot=snapshot;event.error=refusal;
    if(ready){event.requested_target=timeValue(ready->target);event.audio_presentation_start=timeValue(ready->audioPresentationStart);
      event.decode_start=timeValue(ready->actualDecodeStart);event.video_start=timeValue(ready->videoStart);
      event.video_duration=timeValue(ready->videoDuration);event.audio_absent=ready->audioLaneAbsent;event.video_absent=ready->videoDraw.videoLaneAbsent;}
    if(kind==WAM_EVENT_METRICS || kind==WAM_EVENT_STATE || kind==WAM_EVENT_TRACKS || kind==WAM_EVENT_SUBTITLE || kind==WAM_EVENT_NETWORK){
      for(unsigned i=0;i<eventCount;++i)if(events[i].kind==kind){events[i]=event;return;}
    }
    assert(eventCount<events.size());
    events[eventCount++]=event;
    if(deliveryQueued)return;
    deliveryQueued=true;auto self=shared_from_this();
    dispatch_async(dispatch_get_main_queue(), ^{ self->deliver(); });
  }
  void deliver() {
    deliveryQueued=false;
    const auto count=eventCount; auto batch=events;eventCount=0;
    for(unsigned i=0;i<count;++i){
      if(batch[i].kind==WAM_EVENT_RESULT){assert(outstanding);--outstanding;}
      if(callback && !disposed)callback(context,&batch[i]);
    }
  }
  void state(wam_state_t value){snapshot.state=value;event(WAM_EVENT_STATE);}
  void finish(std::optional<Command>& pending,wam_result_t result,const protocol::CommitReady* ready=nullptr){
    if(!pending)return;const auto id=pending->id;pending.reset();event(WAM_EVENT_RESULT,id,result,ready);
  }
  void reject(const char* name,const char* detail="") {refusal=errorValue(name,detail);state(WAM_FAILED);event(WAM_EVENT_REFUSAL);}
  void perform(Command command) {
    if(disposed){event(WAM_EVENT_RESULT,command.id,WAM_CANCELLED);return;}
    switch(command.operation){
    case Operation::Open:
      finish(opening,WAM_SUPERSEDED);finish(seeking,WAM_CANCELLED);finish(pausing,WAM_CANCELLED);
      opening=command;refusal={};snapshot.first_pts={};snapshot.duration={};snapshot.drawn_frames=0;
      prepared=false;if(!command.reopen)beginItem(command);
      position=double(command.time.value)/double(command.time.timescale);
      // The previous item's position and clock must not describe this one.
      snapshot.display_seconds=position;snapshot.clock_valid=0;snapshot.clock_rate=0;
      snapshot.requested_paused=command.flag;state(WAM_PREPARING);
      initial=NativeMediaSession::preflightInitialPosition(timeValue(command.time));
      if(!initial){reject("InvalidTime");finish(opening,WAM_RESULT_FAILED);return;}
      if(command.network){openNetwork(command);return;}
      if(command.reopen && network){admitNetwork(command.id);return;}
      if(!preflight->enqueue({{command.id},command.path.data(),0.0,bool(command.flag),true})){
        reject("SourceAccessDenied");finish(opening,WAM_RESULT_FAILED);
      }
      return;
    case Operation::Pause:
      finish(pausing,WAM_SUPERSEDED);pausing=command;snapshot.requested_paused=command.value;
      if(!nativeOwnsTransport()){finish(pausing,WAM_RESULT_FAILED);return;}
      execute(routeSetPaused(bool(command.value)));return;
    case Operation::Seek:
      finish(seeking,WAM_SUPERSEDED);seeking=command;
      if(commitSeek(timeValue(command.time),command.id,command.id,bool(snapshot.requested_paused))!=SeekDisposition::NativeHandled){
        refusal=errorValue("SeekOutOfRange");finish(seeking,WAM_RESULT_FAILED);
      }else{state(WAM_SEEKING);captions->resetForSeek();}
      return;
    case Operation::Volume: gain=command.gain; if(nativeOwnsTransport())static_cast<void>(setGain(gain));break;
    case Operation::Mute: muted=command.value; if(nativeOwnsTransport())static_cast<void>(setMuted(muted));break;
    case Operation::Rate:
      execute(routeSetPreservePitch(command.flag));execute(routeSetRate(protocol::PlaybackRateRatio{command.value,protocol::kNativeRateGrid}.toDouble()));break;
    case Operation::SelectAudio: selectAudio(command); return;
    case Operation::SelectSubtitle: selectSubtitle(command); return;
    case Operation::Stop: case Operation::Close:
      endItem();
      preflight->cancel();finish(opening,WAM_CANCELLED);finish(seeking,WAM_CANCELLED);finish(pausing,WAM_CANCELLED);
      finish(stopping,WAM_SUPERSEDED);stopping=command;state(WAM_STOPPING);
      if(!deferOwnerCommand([this]{execute(routeStop());cancelRetiredReaders();pruneSourceRecords();})){
        execute(routeStop());cancelRetiredReaders();pruneSourceRecords();
      }
      if(command.operation==Operation::Close){
        std::weak_ptr<Engine> weak=shared_from_this();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,int64_t(media::kNativeStallDeadlineMilliseconds)*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
          if(auto self=weak.lock();self && self->stopping && self->stopping->id==command.id){
            self->lifecycle=Lifecycle::Quarantined;
            self->snapshot.retiring=1;self->state(WAM_PLAYER_CLOSED);self->finish(self->stopping,WAM_QUARANTINED);
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
            NativeRetirement::setTestPaused(false);
#endif
          }
        });
      }
      return;
    }
    event(WAM_EVENT_RESULT,command.id);
  }
  void opened(NativeOpenPreflightResult result){
    if(disposed || !opening || result.sourceKey.value!=opening->id)return;
    source=std::move(result);
    if(source->route!=router::Route::NativeEligibleLocal){
      reject(source->sourceClass==NativeSourceClass::Network?"UnsupportedSourceScheme":"SourceAccessDenied");
      finish(opening,WAM_RESULT_FAILED);return;
    }
    const auto command=[this]{
      if(!opening || !source)return;
      execute(routeOpen({source->sourceKey,router::Route::NativeEligibleLocal,initial->seconds(),bool(snapshot.requested_paused)}));
      cancelRetiredReaders();
    };
    if(!deferOwnerCommand(command))command();
  }
  static NativeMediaSessionPresentation presentation(void* context,NativeTrackedVideoOutputWakeSeam wake,std::string* error) noexcept{
    auto* self=static_cast<Engine*>(context);
    auto output=NativeLayerVideoOutput::createTracked(self->layer->displayLayer(),wake,error);
    if(!output && error){try{*error="PresentationUnavailable: "+*error;}catch(...){error->clear();}}
    return {std::move(output),self->layer};
  }
  std::optional<Preparation> preparationFor(protocol::SourceKey key) override{
    if(!source || !initial || source->sourceKey!=key)return {};
    return Preparation{source->absoluteLocalPath,*initial,{this,presentation},captions,gain,muted,false,preferredAudio,network};
  }
  std::optional<router::Transition> beginFallbackCreate(const router::Action& action) override{
    networkRefusal();
    if(!refusal.name[0])refusal=errorValue("UnsupportedContainer");
    state(WAM_FAILED);event(WAM_EVENT_REFUSAL);finish(opening,WAM_RESULT_FAILED);finish(seeking,WAM_RESULT_FAILED);finish(pausing,WAM_RESULT_FAILED);
    return routeFallbackFailed({action.fallback.stamp});
  }
  bool beginFallbackOpen(const router::Action&) override{return false;}
  bool beginFallbackStop(const router::Action&) override{return false;}
  std::optional<router::Transition> applyFallbackRunState(const router::Action&) override{return {};}
  void pruneSourceRecords() override{
    if(retirementPending())return;
    if(routeSnapshot().state==router::State::Idle && stopping){
      const bool closing=stopping->operation==Operation::Close;
      snapshot.retiring=0;state(closing?WAM_PLAYER_CLOSED:WAM_EMPTY);
      finish(stopping,WAM_COMPLETED);
      if(lifecycle!=Lifecycle::Live)enableMetrics(false);
      if(closing)lifecycle=Lifecycle::Closed;
      return;
    }
    switch(lifecycle){
    case Lifecycle::Live: case Lifecycle::Closing: case Lifecycle::Closed: return;
    case Lifecycle::Quarantined:
      snapshot.retiring=0;state(WAM_PLAYER_CLOSED);enableMetrics(false);lifecycle=Lifecycle::Closed;return;
    }
  }
  void maybeCompleteFallbackStop() override{}
  void sessionCleared() noexcept override{}
  void publishDiagnostic(const NativeMediaSessionDiagnostic& diagnostic) override{
    refusal=errorValue(diagnostic.name.data(),diagnostic.detail.data());
  }
  void surfaceNativeError(NativeOwnerError code,const char* detail) override{
    if(!refusal.name[0])refusal=errorValue(nativeOwnerErrorName(code),detail);
  }
  void ownerError(const char* message) override{surfaceNativeError(NativeOwnerError::InternalProtocolViolation,message);}
  void ownerNotice(const char*) override{}
  void seekProgress(std::uint64_t) override{}
  void commitFailed(std::uint64_t,std::uint64_t request) override{if(seeking && seeking->id==request)finish(seeking,WAM_RESULT_FAILED);}
  void publishLifecycle(const NativeMediaSessionFact& fact,bool) override{
    std::visit([this](const auto& item){using T=std::decay_t<decltype(item)>;
      if constexpr(std::is_same_v<T,protocol::Prepared>){
        snapshot.first_pts={};snapshot.drawn_frames=0;snapshot.audio_rendered_frames=0;
        snapshot.session_epoch=0;snapshot.clock_valid=0;
        snapshot.generation=routeSnapshot().generation.value;
        if(hasNativeSession()){auto descriptor=nativeDescriptor();if(descriptor)snapshot.duration=timeValue(descriptor->duration);}
        state(WAM_READY);prepared=true;completeOpen();
      }else if constexpr(std::is_same_v<T,protocol::Ended>)state(WAM_ENDED);
      else if constexpr(std::is_same_v<T,protocol::Failed>){
        state(WAM_FAILED);
        if(networkRefusal())event(WAM_EVENT_REFUSAL);
      }
    },fact);
  }
  void publishRunState(const NativeMediaSessionRunStateApplied& value) override{
    snapshot.generation=value.command.generation.value;state(value.command.paused?WAM_PAUSED:WAM_PLAYING);
    if(pausing && bool(pausing->value)==value.command.paused)finish(pausing,WAM_COMPLETED);
  }
  void publishAudioClock(const protocol::AudioClockProof& proof) override{
    if(opening)return;  // the session being replaced
    snapshot.display_seconds=proof.positionSeconds;snapshot.clock_rate=proof.rate;snapshot.clock_valid=1;
    position=proof.positionSeconds;showSubtitle();
  }
  // The same two position observations the WAM app's subtitle overlay uses.
  void publishVideoDraw(const protocol::VideoDrawProof& proof,bool) override{
    if(opening)return;
    position=proof.frameStartSeconds;
    if(!captionsListed && item && tracksReady && captions->sawCaptions()){
      captionsListed=true;
      auto source=trackValue(WAM_TRACK_SUBTITLE,kClosedCaptionsTrack,item,"und","Closed Captions","CEA-608",false,false);
      tracks.push_back(source);event(WAM_EVENT_TRACKS);
    }
    showSubtitle();
  }
  void publishExactDraw(const NativeMediaSessionExactDraw& draw) override{
    if(snapshot.first_pts.timescale)return;snapshot.first_pts=timeValue(draw.start);event(WAM_EVENT_FIRST_FRAME);
  }
  void publishPreviewPresented(const protocol::PreviewPresented&) override{}
  void publishPreviewFailed(const protocol::PreviewFailed&) override{}
  void publishCommitReady(const protocol::CommitReady& ready) override{
    if(seeking && seeking->id==ready.request.value)finish(seeking,WAM_COMPLETED,&ready);
    if(const auto seconds=media::mediaTimeSeconds(ready.target)){position=*seconds;showSubtitle();}
  }
  // ---- Network sources ----
  // A network failure is the cause of whatever read failure followed it.
  bool networkRefusal(){
    const auto failure=network?network->failure():std::nullopt;
    if(failure)refusal=errorValue(failure->name.c_str(),failure->detail.c_str());
    return failure.has_value();
  }
  void openNetwork(const Command& command){
    wam::macos::HttpReaderOptions options;
    if(command.timeoutSeconds>0)options.timeoutSeconds=command.timeoutSeconds;
    if(command.maximumBufferBytes)options.maximumBufferBytes=command.maximumBufferBytes;
    if(const char* colon=std::strchr(command.credentialHeader.data(),':')){
      options.credentialHeaderName.assign(command.credentialHeader.data(),colon);
      options.credentialHeaderValue=colon+1;
      while(!options.credentialHeaderValue.empty() && options.credentialHeaderValue.front()==' ')options.credentialHeaderValue.erase(0,1);
    }
    options.testTrustAnchorPem=testTrustAnchor;
    std::weak_ptr<Engine> weak=shared_from_this();
    auto reader=wam::macos::HttpReader::create(command.path.data(),options,[weak]{
      dispatch_async(dispatch_get_main_queue(),^{if(auto self=weak.lock())self->event(WAM_EVENT_NETWORK);});
    });
    if(!reader){reject("UnsupportedSourceScheme");finish(opening,WAM_RESULT_FAILED);return;}
    network=reader;currentPath="/wamkit-network/"+reader->name();
    auto self=shared_from_this();const auto id=command.id;const auto listed=item;const auto hint=currentPath;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
      const bool ok=reader->probe();
      auto list=std::make_shared<std::vector<TrackSource>>(ok?probeTracks(hint,listed,reader):std::vector<TrackSource>{});
      dispatch_async(dispatch_get_main_queue(),^{
        if(self->disposed || self->network!=reader || !self->opening || self->opening->id!=id)return;
        self->event(WAM_EVENT_NETWORK);
        if(!ok){
          const auto failure=reader->failure();
          self->reject(failure?failure->name.c_str():"NetworkUnavailable",failure?failure->detail.c_str():"");
          self->finish(self->opening,WAM_RESULT_FAILED);return;
        }
        self->tracks=std::move(*list);self->tracksReady=true;self->event(WAM_EVENT_TRACKS);
        self->admitNetwork(id);
      });
    });
  }
  // The network source is admitted like a local file the preflight cleared.
  void admitNetwork(std::uint64_t id){
    NativeOpenPreflightResult result;
    result.requestId=id;result.sourceKey={id};result.source=currentPath;result.canonicalSource=currentPath;
    result.absoluteLocalPath=currentPath;result.sourceClass=NativeSourceClass::FastLocal;
    result.route=router::Route::NativeEligibleLocal;result.initialPositionSeconds=initial->seconds();
    result.paused=bool(snapshot.requested_paused);result.initialPosition=*initial;
    opened(std::move(result));
  }
public:
  wam::macos::HttpReaderStatus networkStatus() const{return network?network->status():wam::macos::HttpReaderStatus{};}
private:
  // ---- Tracks and subtitles ----
  void beginItem(const Command& command){
    endItem();item=command.id;currentPath=command.path.data();preferredAudio.reset();
    captions->clear();captionsListed=false;
    if(command.network)return;  // listed by openNetwork once the source is probed
    auto self=shared_from_this();const auto path=currentPath;const auto listed=item;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
      auto result=std::make_shared<std::vector<TrackSource>>(probeTracks(path,listed));
      dispatch_async(dispatch_get_main_queue(),^{
        if(self->disposed || self->item!=listed)return;
        self->tracks=std::move(*result);self->tracksReady=true;self->markAudio();
        self->event(WAM_EVENT_TRACKS);self->completeOpen();
      });
    });
  }
  void endItem(){
    clearSubtitles();
    // The old session may still be reading: cancelling now would fail it as
    // if the network had, so its reader is cancelled once the owner has been
    // told to replace or stop it (cancelRetiredReaders).
    if(network){retiredReaders.push_back(std::move(network));network.reset();event(WAM_EVENT_NETWORK);}
    if(item || !tracks.empty()){item=0;tracks.clear();tracksReady=false;event(WAM_EVENT_TRACKS);}
  }
  void markAudio(){
    const auto descriptor=nativeDescriptor();
    const auto selected=descriptor?descriptor->selectedAudio:std::nullopt;
    for(auto& source:tracks)if(source.track.kind==WAM_TRACK_AUDIO)source.track.selected=selected && source.track.id==*selected;
  }
  // An open completes once it is prepared and its tracks are listed; a track
  // reopen also proves the session selected the requested track.
  void completeOpen(){
    if(!opening || !prepared || !tracksReady)return;
    markAudio();event(WAM_EVENT_TRACKS);
    if(opening->reopen && opening->track){
      const bool applied=std::any_of(tracks.begin(),tracks.end(),[&](const TrackSource& s){return s.track.kind==WAM_TRACK_AUDIO && s.track.id==opening->track && s.track.selected;});
      if(!applied){refusal=errorValue("TrackUnavailable","the native source did not admit the requested audio track");finish(opening,WAM_RESULT_FAILED);return;}
    }
    finish(opening,WAM_COMPLETED);
  }
  const TrackSource* findTrack(wam_track_kind_t kind,std::uint64_t id) const{
    for(const auto& source:tracks)if(source.track.kind==kind && source.track.id==id)return &source;
    return nullptr;
  }
  void failSelection(const Command& command,const char* detail){
    refusal=errorValue("TrackUnavailable",detail);event(WAM_EVENT_RESULT,command.id,WAM_RESULT_FAILED);
  }
  void selectAudio(const Command& command){
    if(!item || command.item!=item || !tracksReady)return failSelection(command,"no listed item with that identity");
    if(command.track && !findTrack(WAM_TRACK_AUDIO,command.track))return failSelection(command,"no audio track with that id");
    Command open=command;open.operation=Operation::Open;open.reopen=true;open.flag=snapshot.requested_paused;
    copyText(open.path.data(),open.path.size(),currentPath);
    open.time={std::int64_t(std::max(0.0,position)*90000),90000,0};
    if(command.track)preferredAudio=media::MediaTrackId(command.track);else preferredAudio.reset();
    perform(open);
  }
  void selectSubtitle(const Command& command){
    if(!item || command.item!=item || !tracksReady)return failSelection(command,"no listed item with that identity");
    const TrackSource* source=command.track?findTrack(WAM_TRACK_SUBTITLE,command.track):nullptr;
    if(command.track && !source)return failSelection(command,"no subtitle track with that id");
    clearSubtitles();
    for(auto& t:tracks)if(t.track.kind==WAM_TRACK_SUBTITLE)t.track.selected=t.track.id==command.track;
    event(WAM_EVENT_TRACKS);
    if(!source){event(WAM_EVENT_RESULT,command.id);return;}
    if(source->track.id==kClosedCaptionsTrack){
      subtitleTrack=kClosedCaptionsTrack;captionsShown=true;captionText.clear();
      event(WAM_EVENT_RESULT,command.id);showSubtitle();return;
    }
    subtitling=command;
    auto self=shared_from_this();const auto path=currentPath;const auto copy=*source;const auto generation=subtitleGeneration;
    std::shared_ptr<media::SeekableByteReader> reader=network;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
      auto load=std::make_shared<SubtitleLoad>(loadSubtitles(path,copy,reader));
      dispatch_async(dispatch_get_main_queue(),^{
        if(self->disposed || generation!=self->subtitleGeneration || !self->subtitling)return;
        if(!load->ok && load->text.empty() && load->bitmap.cues.empty()){
          self->refusal=errorValue("TrackUnavailable",load->error.c_str());self->finish(self->subtitling,WAM_RESULT_FAILED);return;
        }
        self->cues=std::move(*load);self->subtitleTrack=copy.track.id;
        self->finish(self->subtitling,WAM_COMPLETED);self->showSubtitle();
      });
    });
  }
  void clearSubtitles(){
    ++subtitleGeneration;finish(subtitling,WAM_CANCELLED);cues={};subtitleTrack=0;shown.clear();subtitlePixels.clear();
    captionsShown=false;captionText.clear();
    for(auto& t:tracks)if(t.track.kind==WAM_TRACK_SUBTITLE)t.track.selected=0;
    if(subtitle.visible){const auto serial=subtitle.serial;subtitle=emptySubtitle(serial+1);event(WAM_EVENT_SUBTITLE);}
  }
  // Recomputes only when the set of covering cues turns over.
  void showSubtitle(){
    if(!subtitleTrack)return;
    const auto t=std::int64_t(std::max(0.0,position)*1e9);
    if(captionsShown){
      auto text=captions->textAt(t);
      if(text==captionText)return;
      captionText=std::move(text);
      const auto serial=subtitle.serial;subtitle=emptySubtitle(serial+1);subtitlePixels.clear();
      subtitle.track=subtitleTrack;subtitle.visible=!captionText.empty();
      if(subtitle.visible){copyText(subtitle.text,sizeof(subtitle.text),captionText);subtitle.start=nanoseconds(t);}
      event(WAM_EVENT_SUBTITLE);return;
    }
    const bool bitmap=!cues.bitmap.cues.empty();
    auto now=bitmap?covering(cues.bitmap.cues,t):covering(cues.text,t);
    if(now==shown)return;
    shown=std::move(now);
    const auto serial=subtitle.serial;subtitle=emptySubtitle(serial+1);subtitlePixels.clear();
    subtitle.track=subtitleTrack;subtitle.visible=!shown.empty();subtitle.bitmap=bitmap;
    if(shown.empty()){event(WAM_EVENT_SUBTITLE);return;}
    std::int64_t start=INT64_MAX,end=INT64_MIN;
    if(!bitmap){
      std::string text;
      for(auto i:shown){const auto& cue=cues.text[i];start=std::min(start,cue.startNanoseconds);end=std::max(end,cue.endNanoseconds);
        if(!text.empty())text+='\n';text+=cue.text;}
      copyText(subtitle.text,sizeof(subtitle.text),text);subtitle.text_truncated=text.size()>=sizeof(subtitle.text);
    }else{
      std::int32_t left=INT32_MAX,top=INT32_MAX,right=INT32_MIN,bottom=INT32_MIN;
      for(auto i:shown){const auto& cue=cues.bitmap.cues[i];start=std::min(start,cue.startNanoseconds);end=std::max(end,cue.endNanoseconds);
        left=std::min(left,cue.x);top=std::min(top,cue.y);right=std::max(right,cue.x+std::int32_t(cue.image.width));bottom=std::max(bottom,cue.y+std::int32_t(cue.image.height));}
      subtitle.canvas_width=cues.bitmap.canvasWidth;subtitle.canvas_height=cues.bitmap.canvasHeight;
      subtitle.x=left;subtitle.y=top;subtitle.width=std::uint32_t(right-left);subtitle.height=std::uint32_t(bottom-top);
      subtitlePixels.assign(std::size_t(subtitle.width)*subtitle.height,0);
      std::vector<std::uint32_t> expanded;
      for(auto i:shown){const auto& cue=cues.bitmap.cues[i];
        if(!subs::expandToBgra(cue.image,&expanded))continue;
        for(std::uint32_t row=0;row<cue.image.height;++row)for(std::uint32_t column=0;column<cue.image.width;++column){
          const auto pixel=expanded[std::size_t(row)*cue.image.width+column];
          if(pixel>>24)subtitlePixels[std::size_t(cue.y-top+std::int32_t(row))*subtitle.width+std::size_t(cue.x-left+std::int32_t(column))]=pixel;
        }}
    }
    subtitle.start=nanoseconds(start);subtitle.end=nanoseconds(end);
    event(WAM_EVENT_SUBTITLE);
  }
};
}
struct wam_player { std::shared_ptr<Engine> engine; unsigned references{1}; };
namespace {
wam_status_t valid(wam_player_t player){if(![NSThread isMainThread])return WAM_WRONG_THREAD;return player?WAM_OK:WAM_INVALID_ARGUMENT;}
wam_status_t failure(wam_error_t* error,const char* name){if(error)*error=errorValue(name);return WAM_INVALID_ARGUMENT;}
wam_status_t submit(wam_player_t player,Command command,wam_request_id_t* request,wam_error_t* error){
  const auto status=valid(player);if(status)return status;
  try{return player->engine->submit(command,request,error);}catch(...){return failure(error,"InternalProtocolViolation");}
}
}
extern "C" {
uint32_t wam_abi_version(void){return 1;}
wam_status_t wam_copy_capabilities(wam_capabilities_t* capabilities){
  if(!capabilities || capabilities->struct_size<sizeof(*capabilities))return WAM_INVALID_ARGUMENT;
  *capabilities={};capabilities->struct_size=sizeof(*capabilities);capabilities->abi_version=1;
#if defined(WAM_ENABLE_AVFORMAT_STAGE)
  capabilities->avformat_stage=1;
#endif
#if defined(WAM_ENABLE_AVCODEC_STAGE)
  capabilities->avcodec_stage=1;
#endif
#if defined(WAM_ENABLE_SOFTWARE_VP8)
  capabilities->software_vp8=1;
#endif
  capabilities->maximum_sessions=NativeEmbeddingSupport::maximumWindows;capabilities->charged_sessions=NativeRetirement::charged();
  capabilities->maximum_session_surfaces=kNativeSurfaceBudgetMaximumSurfaces;
  capabilities->maximum_session_surface_bytes=kNativeSurfaceBudgetMaximumBytes;
  capabilities->maximum_process_surfaces=kNativeSurfaceBudgetProcessMaximumSurfaces;
  capabilities->maximum_process_surface_bytes=kNativeSurfaceBudgetProcessMaximumBytes;
  return WAM_OK;
}
const char* wam_refusal_name(wam_refusal_t code){for(const auto& reason:names)if(reason.code==code)return reason.name;return "NativeDetail";}
wam_status_t wam_player_create(wam_player_t* result,wam_error_t* error){
  if(![NSThread isMainThread])return WAM_WRONG_THREAD;if(!result)return WAM_INVALID_ARGUMENT;*result=nullptr;
  if(@available(macOS 14.0,*)){}else{if(error)*error=errorValue("PresentationRequiresMacOS14");return WAM_REFUSED;}
  try{auto engine=std::make_shared<Engine>();*result=new wam_player{std::move(engine)};if(error)*error={};return WAM_OK;}
  catch(const std::exception& exception){if(error)*error=errorValue("PresentationUnavailable",exception.what());return WAM_REFUSED;}
  catch(...){return failure(error,"InternalProtocolViolation");}
}
wam_status_t wam_player_retain(wam_player_t player){auto status=valid(player);if(status)return status;if(player->references==UINT_MAX)return WAM_BACKPRESSURE;++player->references;return WAM_OK;}
wam_status_t wam_player_release(wam_player_t player){auto status=valid(player);if(status)return status;if(!--player->references){player->engine->dispose();delete player;}return WAM_OK;}
wam_status_t wam_player_observe(wam_player_t player,wam_event_callback_t callback,void* context){auto status=valid(player);if(status)return status;player->engine->callback=callback;player->engine->context=context;return WAM_OK;}
wam_status_t wam_player_open_file(wam_player_t player,const char* path,wam_time_t time,uint32_t paused,wam_request_id_t* request,wam_error_t* error){
  if(auto status=valid(player))return status;
  if(!path || path[0]!='/' || strnlen(path,4096)>=4096 || paused>1)return failure(error,"UnsupportedSourceScheme");
  if(time.reserved || !media::canonicalNonnegativeTime(timeValue(time)))return failure(error,"InvalidTime");
  Command command;command.operation=Operation::Open;command.time=time;command.flag=paused;std::strcpy(command.path.data(),path);return submit(player,command,request,error);
}
wam_status_t wam_player_set_paused(wam_player_t player,uint32_t paused,wam_request_id_t* request,wam_error_t* error){if(paused>1)return failure(error,"InternalProtocolViolation");Command command;command.operation=Operation::Pause;command.value=paused;return submit(player,command,request,error);}
wam_status_t wam_player_seek(wam_player_t player,wam_time_t time,wam_request_id_t* request,wam_error_t* error){if(time.reserved || !media::canonicalNonnegativeTime(timeValue(time)))return failure(error,"InvalidTime");Command command;command.operation=Operation::Seek;command.time=time;return submit(player,command,request,error);}
wam_status_t wam_player_set_volume(wam_player_t player,float gain,wam_request_id_t* request,wam_error_t* error){if(!std::isfinite(gain)||gain<0||gain>4)return failure(error,"InvalidVolume");Command command;command.operation=Operation::Volume;command.gain=gain;return submit(player,command,request,error);}
wam_status_t wam_player_set_muted(wam_player_t player,uint32_t muted,wam_request_id_t* request,wam_error_t* error){if(muted>1)return failure(error,"InternalProtocolViolation");Command command;command.operation=Operation::Mute;command.value=muted;return submit(player,command,request,error);}
// The C ABI states rates in 64ths; the native grid must stay that fine.
static_assert(protocol::kNativeRateGrid==64);
wam_status_t wam_player_set_rate(wam_player_t player,uint32_t units,uint32_t pitch,wam_request_id_t* request,wam_error_t* error){if(!protocol::PlaybackRateRatio{units,protocol::kNativeRateGrid}.valid()||pitch>1)return failure(error,"RateUnsupported");Command command;command.operation=Operation::Rate;command.value=units;command.flag=pitch;return submit(player,command,request,error);}
wam_status_t wam_player_stop(wam_player_t player,wam_request_id_t* request,wam_error_t* error){Command command;command.operation=Operation::Stop;return submit(player,command,request,error);}
wam_status_t wam_player_close(wam_player_t player,wam_request_id_t* request,wam_error_t* error){Command command;command.operation=Operation::Close;return submit(player,command,request,error);}
wam_status_t wam_player_copy_snapshot(wam_player_t player,wam_snapshot_t* snapshot){if(auto status=valid(player))return status;if(!snapshot || snapshot->struct_size<sizeof(*snapshot))return WAM_INVALID_ARGUMENT;*snapshot=player->engine->snapshot;return WAM_OK;}
wam_status_t wam_player_set_metrics_enabled(wam_player_t player,uint32_t enabled){if(auto status=valid(player))return status;if(enabled>1)return WAM_INVALID_ARGUMENT;player->engine->enableMetrics(enabled);return WAM_OK;}
void* wam_player_presentation_view(wam_player_t player){return valid(player)?nullptr:(__bridge void*)player->engine->view;}
wam_status_t wam_player_open_url(wam_player_t player,const char* url,wam_time_t time,uint32_t paused,const wam_network_options_t* options,wam_request_id_t* request,wam_error_t* error){
  if(auto status=valid(player))return status;
  const auto length=url?strnlen(url,4096):4096;
  if(length>=4096 || paused>1 || !(strncasecmp(url,"http://",7)==0 || strncasecmp(url,"https://",8)==0))
    return failure(error,"UnsupportedSourceScheme");
  if(options && options->struct_size<sizeof(*options))return failure(error,"InternalProtocolViolation");
  if(time.reserved || !media::canonicalNonnegativeTime(timeValue(time)))return failure(error,"InvalidTime");
  Command command;command.operation=Operation::Open;command.network=true;command.time=time;command.flag=paused;
  std::memcpy(command.path.data(),url,length);command.path[length]=0;
  if(options){
    command.timeoutSeconds=options->timeout_ms/1000.0;command.maximumBufferBytes=options->maximum_buffer_bytes;
    if(const char* header=options->credential_header){
      // "Name: value" with a token-character name; no CR/LF anywhere.
      const auto size=strnlen(header,4096);const char* colon=std::strchr(header,':');
      bool ok=size<4096 && colon && colon>header && !std::strpbrk(header,"\r\n");
      for(const char* c=header;ok && c<colon;++c)ok=std::isalnum(static_cast<unsigned char>(*c)) || std::strchr("!#$%&'*+-.^_`|~",*c);
      if(!ok)return failure(error,"InternalProtocolViolation");
      std::memcpy(command.credentialHeader.data(),header,size);
    }
  }
  return submit(player,command,request,error);
}
wam_status_t wam_player_copy_network_status(wam_player_t player,wam_network_status_t* status){
  if(auto result=valid(player))return result;if(!status || status->struct_size<sizeof(*status))return WAM_INVALID_ARGUMENT;
  const auto value=player->engine->networkStatus();
  *status={};status->struct_size=sizeof(*status);status->buffering=value.buffering;status->content_length=value.contentLength;
  status->buffered_bytes=value.residentBytes;status->downloaded_bytes=value.fetchedBytes;status->requests=value.requests;
  status->last_http_status=value.lastStatus;
  return WAM_OK;
}
wam_status_t wam_player_copy_tracks(wam_player_t player,wam_track_t* tracks,uint32_t capacity,uint32_t* count){
  if(auto status=valid(player))return status;if(!count || (capacity && !tracks))return WAM_INVALID_ARGUMENT;
  const auto& listed=player->engine->tracks;*count=uint32_t(listed.size());
  for(uint32_t i=0;i<capacity && i<listed.size();++i)tracks[i]=listed[i].track;
  return WAM_OK;
}
wam_status_t wam_player_select_track(wam_player_t player,wam_track_kind_t kind,uint64_t item,uint64_t id,wam_request_id_t* request,wam_error_t* error){
  if(kind!=WAM_TRACK_AUDIO && kind!=WAM_TRACK_SUBTITLE)return failure(error,"TrackUnavailable");
  Command command;command.operation=kind==WAM_TRACK_AUDIO?Operation::SelectAudio:Operation::SelectSubtitle;command.item=item;command.track=id;
  return submit(player,command,request,error);
}
wam_status_t wam_player_copy_subtitle(wam_player_t player,wam_subtitle_t* subtitle){
  if(auto status=valid(player))return status;if(!subtitle || subtitle->struct_size<sizeof(*subtitle))return WAM_INVALID_ARGUMENT;
  *subtitle=player->engine->subtitle;return WAM_OK;
}
wam_status_t wam_player_copy_subtitle_bitmap(wam_player_t player,uint32_t* bgra,size_t capacity){
  if(auto status=valid(player))return status;
  const auto& engine=*player->engine;const auto& pixels=engine.subtitlePixels;
  if(!bgra || !engine.subtitle.visible || !engine.subtitle.bitmap || pixels.empty() || capacity<pixels.size())return WAM_INVALID_ARGUMENT;
  std::memcpy(bgra,pixels.data(),pixels.size()*sizeof(uint32_t));return WAM_OK;
}
bool isHttpUrl(const char* text){return text && (strncasecmp(text,"http://",7)==0 || strncasecmp(text,"https://",8)==0);}
// The HTTPS test seam outside a player (frame capture), gated like the rest.
std::string testTrustAnchorFromEnvironment(){
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
  if(wam::wamEnvironmentTruth("WAM_NATIVE_BENCHMARK_TELEMETRY") && wam::wamEnvironmentTruth("WAM_TEST_MUTED"))
    if(const char* anchor=std::getenv("WAM_TEST_TRUSTED_CERTIFICATE")){
      std::ifstream file(anchor);std::stringstream text;text<<file.rdbuf();return text.str();
    }
#endif
  return {};
}
wam_status_t wam_copy_frame_image(const char* path,wam_time_t at,uint32_t flags,void** image,wam_frame_info_t* info,wam_error_t* error){
  if(!image || !info || info->struct_size<sizeof(*info))return WAM_INVALID_ARGUMENT;
  *image=nullptr;
  if(!path || (path[0]!='/' && !isHttpUrl(path)) || strnlen(path,4096)>=4096)return failure(error,"UnsupportedSourceScheme");
  if(at.reserved || !media::canonicalNonnegativeTime(timeValue(at)))return failure(error,"InvalidTime");
  const auto refuse=[&](const std::string& detail){if(error)*error=errorValue("FrameUnavailable",detail.c_str());return WAM_REFUSED;};
  *info={};info->struct_size=sizeof(*info);
  std::string file(path);
  std::shared_ptr<wam::macos::HttpReader> network;
  if(isHttpUrl(path)){
    // A network file: the same validated Range reader as playback.
    wam::macos::HttpReaderOptions options;options.testTrustAnchorPem=testTrustAnchorFromEnvironment();
    network=wam::macos::HttpReader::create(path,options,{});
    if(!network)return failure(error,"UnsupportedSourceScheme");
    if(!network->probe()){
      const auto why=network->failure();
      if(error)*error=errorValue(why?why->name.c_str():"NetworkUnavailable",why?why->detail.c_str():"");
      return WAM_REFUSED;
    }
    file="/wamkit-network/"+network->name();
  }
  if(flags & ~uint32_t(WAM_FRAME_KEYFRAME))return failure(error,"FrameUnavailable");
  const bool keyframe=flags & WAM_FRAME_KEYFRAME;
  const auto container=containerOf(file,network);
  if(container==Container::Matroska || container==Container::MpegTs){
    // The QuickLook extension's bounded pipeline: the keyframe, or forward
    // from it to the frame presented at `at`.
    wam::quicklook::ThumbnailFrame frame;std::string detail;
    if(!wam::quicklook::copyKeyframeImageAt(file,timeValue(at),&frame,&detail,!keyframe,network))return refuse(detail);
    *image=frame.image;info->width=uint32_t(CGImageGetWidth(frame.image));info->height=uint32_t(CGImageGetHeight(frame.image));
    info->display_width=frame.displaySize.width;info->display_height=frame.displaySize.height;
    info->exact=frame.exact;if(frame.presentationTime.valid())info->actual=timeValue(frame.presentationTime);
    if(error)*error={};return WAM_OK;
  }
  @autoreleasepool{
    id keepAlive=nil;
    AVURLAsset* asset=network?wam::macos::readerBackedAsset(network,&keepAlive)
        :[AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(path)] options:@{AVURLAssetPreferPreciseDurationAndTimingKey:@YES}];
    AVAssetImageGenerator* generator=[AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
    generator.appliesPreferredTrackTransform=YES;
    if(!keyframe){generator.requestedTimeToleranceBefore=kCMTimeZero;generator.requestedTimeToleranceAfter=kCMTimeZero;}
    else{generator.requestedTimeToleranceBefore=kCMTimePositiveInfinity;generator.requestedTimeToleranceAfter=kCMTimeZero;}
    generator.maximumSize=CGSizeMake(3840,2160);
    NSError* failure=nil;CMTime actual=kCMTimeInvalid;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CGImageRef frame=[generator copyCGImageAtTime:CMTimeMake(at.value,at.timescale) actualTime:&actual error:&failure];
#pragma clang diagnostic pop
    if(!frame)return refuse(failure?failure.localizedDescription.UTF8String:"no frame at that time");
    *image=frame;info->exact=!keyframe && CMTIME_IS_NUMERIC(actual);
    if(CMTIME_IS_NUMERIC(actual))info->actual={actual.value,actual.timescale,0};
    info->width=uint32_t(CGImageGetWidth(frame));info->height=uint32_t(CGImageGetHeight(frame));
    info->display_width=info->width;info->display_height=info->height;
  }
  if(error)*error={};return WAM_OK;
}
}

static NSError* wamError(NSInteger code,wam_status_t status,const wam_error_t& value){
  return [NSError errorWithDomain:@"WAMKitErrorDomain" code:code userInfo:@{NSLocalizedDescriptionKey:@(value.name),
    WAMKitStatusKey:@(status),WAMKitRefusalCodeKey:@(value.code),WAMKitRefusalNameKey:@(value.name)}];
}
@implementation WAMPlayer { wam_player_t _handle; }
- (instancetype)initWithError:(NSError**)error {
  self=[super init];if(self){wam_error_t failure{};if(wam_player_create(&_handle,&failure)!=WAM_OK){
    if(error)*error=wamError(failure.code,WAM_REFUSED,failure);return nil;}
    wam_player_observe(_handle,[](void* context,const wam_event_t* event){WAMPlayer* player=(__bridge WAMPlayer*)context;if(player.eventHandler)player.eventHandler(event);},(__bridge void*)self);
  }return self;
}
- (void)dealloc { if(_handle)wam_player_release(_handle); }
- (WAMPresentationView*)presentationView {return (__bridge WAMPresentationView*)wam_player_presentation_view(_handle);}
- (BOOL)result:(wam_status_t)status errorValue:(wam_error_t)value error:(NSError**)error {
  if(status==WAM_OK)return YES;if(error)*error=wamError(status,status,value);return NO;
}
- (BOOL)openFileURL:(NSURL*)url initialPosition:(wam_time_t)position paused:(BOOL)paused error:(NSError**)error {
  wam_error_t value{};const auto status=wam_player_open_file(_handle,url.isFileURL?url.path.fileSystemRepresentation:nullptr,position,paused,nullptr,&value);return [self result:status errorValue:value error:error];
}
- (BOOL)setPaused:(BOOL)paused error:(NSError**)error {wam_error_t value{};const auto status=wam_player_set_paused(_handle,paused,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)seekToTime:(wam_time_t)time error:(NSError**)error {wam_error_t value{};const auto status=wam_player_seek(_handle,time,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)closeWithError:(NSError**)error {wam_error_t value{};const auto status=wam_player_close(_handle,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)setVolume:(float)gain error:(NSError**)error {wam_error_t value{};const auto status=wam_player_set_volume(_handle,gain,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)setMuted:(BOOL)muted error:(NSError**)error {wam_error_t value{};const auto status=wam_player_set_muted(_handle,muted,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)setRateUnitsPer64:(uint32_t)units preservePitch:(BOOL)pitch error:(NSError**)error {wam_error_t value{};const auto status=wam_player_set_rate(_handle,units,pitch,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)stopWithError:(NSError**)error {wam_error_t value{};const auto status=wam_player_stop(_handle,nullptr,&value);return [self result:status errorValue:value error:error];}
- (BOOL)setMetricsEnabled:(BOOL)enabled error:(NSError**)error {wam_error_t value{};const auto status=wam_player_set_metrics_enabled(_handle,enabled);return [self result:status errorValue:value error:error];}
- (wam_snapshot_t)snapshot {wam_snapshot_t value{};value.struct_size=sizeof(value);wam_player_copy_snapshot(_handle,&value);return value;}
@end
