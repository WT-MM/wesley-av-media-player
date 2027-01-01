#include "platform/macos/routed_media_source.hpp"
#include "platform/macos/libavformat_media_source.hpp"
#include <cstdio>
#include <set>
#include <string>
#include "support/expect.hpp"
#include <dlfcn.h>
#include <filesystem>
#include <unistd.h>

// Counts what the source reads: this definition is the one its static library
// is linked to.
static std::uint64_t bytesRead,reads;
extern "C" ssize_t pread(int fd,void* data,size_t size,off_t offset) {
  static const auto real=reinterpret_cast<ssize_t(*)(int,void*,size_t,off_t)>(dlsym(RTLD_NEXT,"pread"));
  const auto got=real(fd,data,size,offset);
  if(got>0)bytesRead+=static_cast<std::uint64_t>(got);
  ++reads;
  return got;
}

// Each of the two cursors reads its own stream and skips the other's packets.
static int playbackReadsEachStreamOnce(const char* path) {
  using namespace wam::media;
  auto source=wam::macos::createRoutedMediaSource();
  REQUIRE(source->armOperation(1));
  REQUIRE(source->openLocalFile(path,{},1).status==MediaSourceOpenStatus::Ready);
  bytesRead=0;
  std::uint64_t played{};
  for(;;) {
    auto read=source->readNext(1);
    if(auto* sample=std::get_if<MediaSample>(&read))played+=sample->payload.byteSize();
    else if(std::holds_alternative<MediaSourceExhausted>(read))break;
    else REQUIRE(std::holds_alternative<MediaEndOfStream>(read));
  }
  std::printf("played %llu bytes, read %llu\n",played,bytesRead);
  EXPECT(played>4*1024*1024 && bytesRead<played+played/4);
  return failures==0?0:1;
}

// Opening looks at every box of the file, but does not ask for each.
static int openReadsManyBoxesAtOnce(const char* path,std::uint64_t fragments) {
  using namespace wam::media;
  auto source=wam::macos::createRoutedMediaSource();
  REQUIRE(source->armOperation(1));
  reads=0;
  REQUIRE(source->openLocalFile(path,{},1).status==MediaSourceOpenStatus::Ready);
  std::printf("%llu reads to open %llu fragments\n",reads,fragments);
  EXPECT(reads<2*fragments);
  return failures==0?0:1;
}

int main(int argc,char** argv) {
  using namespace wam::media;
  if(argc==4 && std::string(argv[2])=="open-reads")return openReadsManyBoxesAtOnce(argv[1],std::stoull(argv[3]));
  if(argc==3 && std::string(argv[2])=="reads")return playbackReadsEachStreamOnce(argv[1]);
  REQUIRE(argc==2 || argc==4);
  const unsigned wantVideo=argc==4?std::stoul(argv[2]):48,wantAudio=argc==4?std::stoul(argv[3]):90;
  auto source=wam::macos::createRoutedMediaSource();
  MediaSourceOpenOptions options;
  REQUIRE(source->armOperation(1));
  auto opened=source->openLocalFile(argv[1],options,1);
  if(!opened.error.empty())std::fprintf(stderr,"%s\n",opened.error.c_str());
  REQUIRE(opened.status==MediaSourceOpenStatus::Ready);
  REQUIRE(opened.preparedContext->backendKind()==MediaSourceBackendKind::Libavformat);
  EXPECT(!source->supportsAudioTrackRetry());
  REQUIRE(opened.descriptor->selectedAudio && opened.descriptor->selectedVideo);
  std::set<MediaTrackId> ended;unsigned video{},audio{};
  for(;;) {
    auto read=source->readNext(1);
    if(auto* sample=std::get_if<MediaSample>(&read)) {
      EXPECT(!ended.contains(sample->track));
      EXPECT(validateMediaSample(*sample,*opened.descriptor,options.limits));
      if(sample->kind==MediaSampleKind::EncodedAudio)++audio;else ++video;
    } else if(auto* eos=std::get_if<MediaEndOfStream>(&read))EXPECT(ended.insert(eos->track).second);
    else if(std::holds_alternative<MediaSourceExhausted>(read))break;
    else REQUIRE(false);
  }
  EXPECT(video==wantVideo && audio==wantAudio && ended.size()==2);
  for(unsigned epoch=2;epoch<6;++epoch) {
    const MediaTime target=epoch%2?MediaTime{1,7}:MediaTime{1,1};
    EXPECT(source->armOperation(epoch));
    auto seek=source->seek({epoch,target,MediaSeekMode::Accurate});
    EXPECT(seek.accepted);
    EXPECT(compareMediaTime(seek.actualDecodeStart,target)!=MediaTimeOrder::Greater);
    EXPECT(std::holds_alternative<MediaSample>(source->readNext(epoch)));
  }
  // A cancelled generation withdraws the source, as on every native route.
  source->requestCancel(5);
  EXPECT(std::holds_alternative<MediaSourceCancelled>(source->readNext(5)));
  source->close();EXPECT(source->stats().stagedPayloadBytes==0);
  REQUIRE(source->armOperation(6));
  REQUIRE(source->openLocalFile(argv[1], options, 6).status == MediaSourceOpenStatus::Ready);
  REQUIRE(source->armOperation(7));
  // An unarmed call cannot take the open reader or the replacement's arm.
  EXPECT(source->openLocalFile({}, options, 8).status != MediaSourceOpenStatus::Ready);
  EXPECT(source->stats().open);
  // A failed replacement must release the old reader and its staged heads.
  const auto refused = source->openLocalFile({}, options, 7);
  REQUIRE(refused.status != MediaSourceOpenStatus::Ready);
  EXPECT(!source->stats().open && source->stats().stagedPayloadBytes == 0);
  EXPECT(std::holds_alternative<MediaSourceFailure>(source->readNext(6)));
  EXPECT(!source->armOperation(7));
  REQUIRE(source->armOperation(8));
  EXPECT(source->openLocalFile(argv[1], options, 8).status == MediaSourceOpenStatus::Ready);
  std::printf("routed mixed: video=%u audio=%u EOS=2; exact seeks, cancellation, zero staged payload\n",video,audio);
  return failures == 0 ? 0 : 1;
}
