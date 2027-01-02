#include "platform/macos/routed_media_source.hpp"
#include "platform/macos/libavformat_media_source.hpp"
#include <cstdio>
#include <set>
#include <string>
#include "support/expect.hpp"
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <thread>
#include <unistd.h>

// Counts what the source reads: this definition is the one its static library
// is linked to.
static std::atomic<std::uint64_t> bytesRead,reads;
// Or keeps waiting every thread but the test's own, as a slow disk would.
static std::atomic<bool> diskIsSlow{false};
static thread_local bool isTest=false;
extern "C" ssize_t pread(int fd,void* data,size_t size,off_t offset) {
  static const auto real=reinterpret_cast<ssize_t(*)(int,void*,size_t,off_t)>(dlsym(RTLD_NEXT,"pread"));
  while(!isTest && diskIsSlow.load())std::this_thread::sleep_for(std::chrono::milliseconds(1));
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
  std::printf("played %llu bytes, read %llu\n",played,bytesRead.load());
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
  std::printf("%llu reads to open %llu fragments\n",reads.load(),fragments);
  EXPECT(reads<2*fragments);
  return failures==0?0:1;
}

// An FLV opens once its start is known. The rest is read on behind it.
namespace {
using namespace wam::media;
double secondsOf(MediaTime time) {return double(time.value)/time.timescale;}
struct Played {std::size_t samples{};double last{};std::string error;};
Played playUntil(MediaSource& source,MediaGeneration generation,double end) {
  Played played;
  while(played.last<end) {
    auto read=source.readNext(generation);
    if(auto* sample=std::get_if<MediaSample>(&read)) {
      ++played.samples;
      played.last=std::max(played.last,secondsOf(sample->presentationTime));
    } else if(auto* failure=std::get_if<MediaSourceFailure>(&read)) {played.error=failure->error;break;}
    else if(!std::holds_alternative<MediaEndOfStream>(read))break;
  }
  return played;
}
std::unique_ptr<MediaSource> openedFlv(const std::filesystem::path& path,MediaSourceOpenOutcome& opened) {
  auto source=wam::macos::createRoutedMediaSource();
  REQUIRE(source->armOperation(1));
  opened=source->openLocalFile(path,{},1);
  REQUIRE(opened.status==MediaSourceOpenStatus::Ready);
  return source;
}
// Where a preview of `target` begins while nothing past the start can be read,
// or nothing if it has to wait; and then once it can.
std::pair<std::optional<double>,double> previewStart(const std::filesystem::path& path,MediaTime target) {
  using namespace std::chrono_literals;
  diskIsSlow=true;
  MediaSourceOpenOutcome opened;
  auto source=openedFlv(path,opened);
  auto preview=wam::macos::createLibavformatPreviewSource({path,opened.descriptor,{},opened.preparedContext});
  const auto begin=[&](std::uint64_t epoch){isTest=true;const auto begun=preview->begin({epoch,target});
    EXPECT(begun.status==wam::macos::NativePreviewStatus::Ready);
    const auto read=preview->readNext(epoch);
    const auto* first=std::get_if<MediaSample>(&read);
    EXPECT(first && first->presentationTime==begun.actualDecodeStart);
    return secondsOf(begun.actualDecodeStart);};
  auto early=std::async(std::launch::async,begin,1);
  const bool waited=early.wait_for(300ms)==std::future_status::timeout;
  diskIsSlow=false;
  const double first=early.get();
  // Once the scan is past the target the list is not asked.
  REQUIRE(source->armOperation(2));
  EXPECT(source->seek({2,target,MediaSeekMode::Accurate}).accepted);
  return {waited ? std::nullopt : std::optional(first),begin(2)};
}
int flvOpensBeforeItIsRead(const std::filesystem::path& path) {
  using namespace std::chrono_literals;
  isTest=true;
  MediaSourceOpenOutcome opened;
  const MediaTime late{5,1};
  Played whole;
  {
    auto source=openedFlv(path,opened);
    whole=playUntil(*source,1,1e9);
    EXPECT(whole.error.empty());
    EXPECT(std::abs(secondsOf(opened.descriptor->duration)-whole.last)<0.05);
  }
  diskIsSlow=true;
  {
    // It opens, and plays what it knows, while the rest cannot be read at all.
    auto source=openedFlv(path,opened);
    EXPECT(playUntil(*source,1,1.5).error.empty());
    auto preview=wam::macos::createLibavformatPreviewSource({path,opened.descriptor,{},opened.preparedContext});
    REQUIRE(preview);
    EXPECT(preview->begin({1,{1,1}}).status==wam::macos::NativePreviewStatus::Ready);
    EXPECT(std::holds_alternative<MediaSample>(preview->readNext(1)));
    auto peeked=std::async(std::launch::async,[&]{isTest=true;return preview->begin({2,late}).status;});
    EXPECT(peeked.wait_for(50ms)==std::future_status::timeout);
    preview->requestCancel(2);
    EXPECT(peeked.get()==wam::macos::NativePreviewStatus::Cancelled);
    // A seek past that waits for the scan to get there, and then lands.
    REQUIRE(source->armOperation(2));
    auto sought=std::async(std::launch::async,[&]{isTest=true;return source->seek({2,late,MediaSeekMode::Accurate});});
    EXPECT(sought.wait_for(100ms)==std::future_status::timeout);
    diskIsSlow=false;
    const auto landed=sought.get();
    EXPECT(landed.accepted && secondsOf(landed.actualDecodeStart)<=5);
    const auto rest=playUntil(*source,2,1e9);
    EXPECT(rest.error.empty() && rest.last==whole.last);
  }
  diskIsSlow=true;
  {
    // A cancelled seek does not wait, nor does a source that is closed.
    auto source=openedFlv(path,opened);
    REQUIRE(source->armOperation(2));
    auto sought=std::async(std::launch::async,[&]{isTest=true;return source->seek({2,late,MediaSeekMode::Accurate});});
    EXPECT(sought.wait_for(50ms)==std::future_status::timeout);
    source->requestCancel(2);
    EXPECT(sought.wait_for(1s)==std::future_status::ready);
    EXPECT(!sought.get().accepted);
    const auto before=std::chrono::steady_clock::now();
    source.reset();
    opened={};
    EXPECT(std::chrono::steady_clock::now()-before<500ms);
  }
  diskIsSlow=false;
  // What is wrong far into the file ends playback there, and not before.
  std::ifstream file(path,std::ios::binary);
  std::vector<char> bytes{std::istreambuf_iterator<char>(file),{}};
  const auto number=[&](std::size_t at){return std::size_t(std::uint8_t(bytes[at]))<<16|std::size_t(std::uint8_t(bytes[at+1]))<<8|std::uint8_t(bytes[at+2]);};
  for(std::size_t at=13;at+15<=bytes.size();at+=number(at+1)+15)
    if(number(at+4)>=4000) {bytes[at+11+number(at+1)]^=1;break;}
  const auto broken=path.parent_path()/("broken-"+std::to_string(getpid())+".flv");
  std::ofstream(broken,std::ios::binary).write(bytes.data(),std::streamsize(bytes.size()));
  {
    auto source=openedFlv(broken,opened);
    const auto played=playUntil(*source,1,1e9);
    std::printf("ends at %.2f s with %s\n",played.last,played.error.c_str());
    EXPECT(!played.error.empty() && played.last>3.5 && played.last<4.1);
  }
  std::filesystem::remove(broken);
  // A recorder that went on after a break starts its times over. Nothing that the
  // end or the start says is true of such a file, so it must not play on until the
  // break is there. The length the first part was given tells it at the open; if
  // it has none, the scan does within moments.
  std::ifstream first(path,std::ios::binary);
  bytes.assign(std::istreambuf_iterator<char>(first),{});
  std::vector<std::size_t> tags;
  for(std::size_t at=13;at+15<=bytes.size();at+=number(at+1)+15)tags.push_back(at);
  const std::string key{"duration"};
  auto named=std::search(bytes.begin(),bytes.end(),key.begin(),key.end());
  REQUIRE(named!=bytes.end());
  const auto half=std::ptrdiff_t(tags[tags.size()/2]),begin=std::ptrdiff_t(tags[1]);
  const auto lengthAt=named+std::ptrdiff_t(key.size())+1;  // a type, then eight bytes
  for(const bool longFirst:{true,false}) for(const bool knowsItsLength:{true,false}) {
    *named=knowsItsLength?'d':'x';
    const auto length=std::bit_cast<std::uint64_t>(double(number(tags[longFirst?tags.size()-1:tags.size()/2]+4))/1000);
    for(int i=0;i<8;++i)lengthAt[i]=char(length>>(56-8*i));
    std::vector<char> twice(bytes.begin(),longFirst?bytes.end():bytes.begin()+half);
    twice.insert(twice.end(),bytes.begin()+begin,longFirst?bytes.begin()+half:bytes.end());
    const auto restarted=path.parent_path()/("restarted-"+std::to_string(getpid())+".flv");
    std::ofstream(restarted,std::ios::binary).write(twice.data(),std::streamsize(twice.size()));
    diskIsSlow=!knowsItsLength;  // or the scan is through before the open is
    auto source=wam::macos::createRoutedMediaSource();
    REQUIRE(source->armOperation(1));
    opened=source->openLocalFile(restarted,{},1);
    const bool ready=opened.status==MediaSourceOpenStatus::Ready;
    EXPECT(ready!=knowsItsLength);
    diskIsSlow=false;
    Played played;
    if(ready) {
      // As fast as it is watched, or nearly.
      while(played.error.empty() && played.last<3) {
        played=playUntil(*source,1,played.last+0.01);
        std::this_thread::sleep_for(10ms);
      }
      EXPECT(!played.error.empty());
      REQUIRE(source->armOperation(2));
      EXPECT(!source->seek({2,{1,1},MediaSeekMode::Accurate}).accepted);
    }
    std::printf("%s part first, %s: %s %s\n",longFirst?"long":"short",knowsItsLength?"with a length":"without one",
                ready?("failed after "+std::to_string(played.last)+" s").c_str():"refused",opened.error.c_str());
    std::filesystem::remove(restarted);
  }
  // The file's own list of key pictures spares a preview the wait, if it is right.
  const auto listed=path.parent_path()/"dense-listed.flv";
  {
    // The sound ends where its last packet does, not where a stamp in
    // milliseconds says.
    auto source=openedFlv(listed,opened);
    for(const auto& track:opened.descriptor->tracks)
      if(track.audio)EXPECT(track.duration.timescale==48000 && track.duration.value%1024==0);
  }
  const MediaTime later{17,2};  // past what libavformat reads at the open
  const auto [stated,scanned]=previewStart(listed,later);
  EXPECT(stated && *stated==scanned && scanned>7.4 && scanned<=8.5);
  // libavformat drops a list that is wrong from the start. One that an edit
  // further on left behind is for the preview to notice.
  const auto stale=path.parent_path()/("stale-"+std::to_string(getpid())+".flv");
  std::ifstream list(listed,std::ios::binary);
  bytes.assign(std::istreambuf_iterator<char>(list),{});
  std::size_t edit=13;
  while(edit+15<=bytes.size() && number(edit+4)<6000)edit+=number(edit+1)+15;
  const char empty[]{18,0,0,0,0,0,0,0,0,0,0,0,0,0,11};
  bytes.insert(bytes.begin()+std::ptrdiff_t(edit),std::begin(empty),std::end(empty));
  std::ofstream(stale,std::ios::binary).write(bytes.data(),std::streamsize(bytes.size()));
  const auto [misled,right]=previewStart(stale,later);
  std::printf("previews begin at %.3f s, with a stale list at %.3f s (%s)\n",scanned,right,misled ? "at once" : "after the scan");
  EXPECT(!misled && right==scanned);
  std::filesystem::remove(stale);
  return failures==0?0:1;
}
}

int main(int argc,char** argv) {
  using namespace wam::media;
  if(argc==3 && std::string(argv[2])=="flv-open")return flvOpensBeforeItIsRead(argv[1]);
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
