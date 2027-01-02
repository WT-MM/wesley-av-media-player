#include "caption_service.hpp"
#include "wamkit/include/WAMKit/WAMCaption.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include "support/expect.hpp"
#include "support/process_wait.hpp"
#ifdef __APPLE__
#include "support/idle_sleep.hpp"
#endif
#include <stdexcept>
#include <thread>
#include <csignal>
#include <iterator>
#include <sys/resource.h>
#include <unistd.h>
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
std::atomic<int> capability{3}, installs{0}, mode{0};
std::atomic<bool> query_fails{false};
std::string asked_for;  // The language of the last query.
// A service that stops answering, to a cancel as well, until it thaws: 1 when
// it is queried, 2 as it is prepared, 3 before the first line, 4 halfway, 5 when
// it has said all.
std::atomic<int> stuck{0}, blocked{0}, sessions{0};
// One that takes until it thaws to finish, should it be asked again or not.
std::atomic<bool> slow_to_finish{false};
std::atomic<bool> thaw{false};
struct Session { wam_caption_callback_v1 cb; void* ctx; std::thread worker; std::atomic<bool> cancelled{false}; std::atomic<int> asked_to_finish{0}; };
void emit(Session* s,uint64_t g,int kind,const char* text="",int flags=0) { s->cb(s->ctx,g,kind,0,1,0.5,flags,text); }
void join(Session* s) { if(s->worker.joinable()) s->worker.join(); }
void block() { ++blocked; while(!thaw) std::this_thread::sleep_for(2ms); --blocked; }
void write(const fs::path& p,const char* s) {std::ofstream(p)<<s;}
}
extern "C" {
void* wam_caption_create_v1(wam_caption_callback_v1 cb,void* c) {++sessions;return new Session{cb,c};}
void wam_caption_query_v1(void* p,uint64_t g,const char* language) {
 asked_for=language;
 auto s=static_cast<Session*>(p); join(s); s->cancelled=false;
 if(stuck==1) s->worker=std::thread([=]{block();emit(s,g,WAM_CAPTION_CAPABILITIES,"en_US",3);});
 else if(query_fails) emit(s,g,WAM_CAPTION_ERROR,"query failed");
 else emit(s,g,WAM_CAPTION_CAPABILITIES,"en_US",capability);
}
void wam_caption_prepare_v1(void* p,uint64_t g,int32_t consent) {
 auto s=static_cast<Session*>(p); join(s); s->cancelled=false;
 s->worker=std::thread([=] {
   if(stuck==2) {block();emit(s,g,WAM_CAPTION_PREPARED);return;}
   if(consent) ++installs;
   emit(s,g,WAM_CAPTION_PROGRESS,"Downloading language");
   if(mode==2) while(!s->cancelled) std::this_thread::sleep_for(2ms);
   if(s->cancelled) emit(s,g,WAM_CAPTION_CANCELLED);
   else if(mode==1) emit(s,g,WAM_CAPTION_ERROR,"installation failed");
   else emit(s,g,WAM_CAPTION_PREPARED);
 });
}
void wam_caption_start_v1(void* p,uint64_t g,const char*) {
 auto s=static_cast<Session*>(p); join(s);
 s->worker=std::thread([=] {
   const auto late=[=]{block();emit(s,g,WAM_CAPTION_SEGMENT,"late text",1);emit(s,g,WAM_CAPTION_COMPLETED);};
   if(stuck==3) return late();
   emit(s,g-1,WAM_CAPTION_SEGMENT,"stale request",1);
   emit(s,g,WAM_CAPTION_SEGMENT,"vola");
   emit(s,g,WAM_CAPTION_SEGMENT,"Final Apple text",1);
   if(stuck==4) return late();
   if(mode==4) for(int i=1;i<=600;++i)
     s->cb(s->ctx,g,WAM_CAPTION_SEGMENT,i,i+1,0,1,"bounded final");
   if(stuck==5) return late();
   if(mode==3) while(!s->cancelled) std::this_thread::sleep_for(2ms);
   emit(s,g,s->cancelled ? WAM_CAPTION_CANCELLED : WAM_CAPTION_COMPLETED);
 });
}
void wam_caption_cancel_v1(void* p) {static_cast<Session*>(p)->cancelled=true;}
void wam_caption_finish_v1(void* p,uint64_t g) {
 auto s=static_cast<Session*>(p);s->cancelled=true;
 if(slow_to_finish && s->asked_to_finish++==0) std::thread([=]{block();join(s);emit(s,g,WAM_CAPTION_FINISHED);}).detach();
 else if(blocked) std::thread([=]{join(s);emit(s,g,WAM_CAPTION_FINISHED);}).detach();
 else {join(s);emit(s,g,WAM_CAPTION_FINISHED);}
}
void wam_caption_release_v1(void* p) {auto s=static_cast<Session*>(p);join(s);delete s;--sessions;}
}
int main(int argc,char**argv) {
 if(fs::path(argv[0]).filename()=="fake-ffmpeg") {write(argv[argc-1],"PCM"); return 0;}
 if(fs::path(argv[0]).filename()=="fake-whisper") {
   if(std::string(argv[argc-1])=="-dl") {std::cerr<<"whisper_full_with_state: auto-detected language: es (p = 0.98)\n"; return 0;}
   // Neither works nor ends, or works for long and prints nothing.
   const auto home=fs::absolute(argv[0]).parent_path();
   if(fs::exists(home/"whisper-sleeps")) {write(home/"whisper-began","");for(;;) pause();}
   if(fs::exists(home/"whisper-works")) for(int i=1;i<=3;++i) {
     for(const auto from=std::clock();std::clock()-from<2*CLOCKS_PER_SEC;) {}
     write(home/("whisper-worked-"+std::to_string(i)),"");
     while(!fs::exists(home/("whisper-goes-on-"+std::to_string(i)))) std::this_thread::sleep_for(5ms);
   }
   for(int i=1;i+1<argc;++i) if(std::string(argv[i])=="-of") {write(std::string(argv[i+1])+".srt","1\n00:00:00,000 --> 00:00:01,000\nWhisper\n"); return 0;}
   return 1;
 }
 const auto root=fs::temp_directory_path()/("wam-caption-flow-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 try {
 fs::create_directories(root);
 for(auto name:{"fake-ffmpeg","fake-whisper"}) fs::copy_file(fs::absolute(argv[0]),root/name);
 write(root/"input.wav","media");write(root/"model.bin","model");
 wam::CaptionRequest request;request.input=root/"input.wav";request.output_srt=root/"output.srt";
 request.tools={root/"fake-ffmpeg",root/"fake-whisper",root/"model.bin"};
 request.options.language="en";
 auto run=[&](wam::CaptionService& service,int response,bool cancel=false) {
   expect(service.start(request),"start refused");
   expect(!service.start(request),"concurrent request admitted");
   const auto deadline=std::chrono::steady_clock::now()+30s;
   while(service.running() && std::chrono::steady_clock::now()<deadline) {
     const auto status=service.status();
     if(status.needsDownloadConsent()) service.respondToDownload(response>0);
     if(cancel && status.message.starts_with("Downloading language")) service.cancel();
     std::this_thread::sleep_for(2ms);
   }
   if(service.running()) service.cancel();
   service.wait(); return service.status();
 };
 {
   wam::CaptionService service;
   auto s=run(service,0);expect(s.succeeded() && s.engine==wam::CaptionEngine::Apple,"ready Apple selection failed");
   expect(installs==0,"ready asset downloaded");expect(s.segments.size()==1 && s.segments[0].text=="Final Apple text","revision or generation isolation failed");
 }
 {
   // The service keeps its Apple session warm between runs; a query that
   // fails must not be answered with the previous run's capabilities.
   wam::CaptionService service;
   expect(run(service,0).engine==wam::CaptionEngine::Apple,"ready Apple selection failed");
   query_fails=true;
   expect(run(service,0).engine==wam::CaptionEngine::Whisper,"failed query reused stale Apple capabilities");
   query_fails=false;
 }
 {
   // Speech nobody named is listened to first, and then goes to the engine
   // that knows it.
   request.options.language="auto";
   wam::CaptionService service;auto s=run(service,0);
   expect(s.succeeded() && s.engine==wam::CaptionEngine::Apple && asked_for=="es","Apple Speech was not asked about what was heard: "+asked_for);
   expect(s.language=="es" && s.language_detected,"the language heard is reported");
   request.options.language="en";
 }
 mode=4;
 {wam::CaptionService service; auto s=run(service,0);
  expect(s.succeeded() && s.segments.size()==512 && s.segments.front().start==89 &&
        s.segments.back().start==600,"live snapshot must retain only latest 512 segments");}
 {
   // A full disk that only rejects the last buffered block (a file-size limit
   // stands in for it) must not replace the good captions already there.
   const auto contents=[&]{std::ifstream in(request.output_srt);return std::string(std::istreambuf_iterator<char>(in),{});};
   const auto good=contents();
   std::signal(SIGXFSZ,SIG_IGN);
   rlimit unlimited{};getrlimit(RLIMIT_FSIZE,&unlimited);
   rlimit full=unlimited;full.rlim_cur=good.size()-1;setrlimit(RLIMIT_FSIZE,&full);
   wam::CaptionService service;const auto s=run(service,0);
   setrlimit(RLIMIT_FSIZE,&unlimited);
   expect(!s.succeeded() && s.error.find("free space")!=std::string::npos,"a cut-off Apple Speech SRT must fail");
   expect(contents()==good,"a cut-off Apple Speech SRT replaced good captions");
 }
 mode=0;
 capability=0;
 {wam::CaptionService service;expect(run(service,0).engine==wam::CaptionEngine::Whisper,"unavailable must degrade");}
 capability=5;
 {
   wam::CaptionService service;expect(run(service,-1).succeeded(),"decline fallback failed");
   expect(installs==0,"declined download started");
   expect(run(service,1).engine==wam::CaptionEngine::Whisper,"decline must be asked once per service");
 }
 {
   // Cancelling at the question is not an answer to it.
   wam::CaptionService service;expect(service.start(request),"start refused");
   const auto deadline=std::chrono::steady_clock::now()+3s;
   while(!service.status().needsDownloadConsent() && std::chrono::steady_clock::now()<deadline) std::this_thread::sleep_for(2ms);
#ifdef __APPLE__
   expect(!preventsIdleSleep(),"a question left unanswered must not keep the Mac awake");
#endif
   service.cancel();service.wait();expect(service.status().cancelled(),"cancel at the question failed");
   expect(run(service,1).engine==wam::CaptionEngine::Apple,"a cancelled question must be asked again");
   installs=0;
 }
 {wam::CaptionService service;expect(run(service,1).engine==wam::CaptionEngine::Apple,"consented prepare failed");expect(installs==1,"install not explicitly consented");}
 mode=1;
 {wam::CaptionService service;auto s=run(service,1);expect(s.succeeded() && s.engine==wam::CaptionEngine::Whisper,"install failure fallback failed");}
 mode=2;
 {wam::CaptionService service;write(request.output_srt,"keep old output");auto s=run(service,1,true);expect(s.cancelled(),"download cancellation failed");std::string old;std::ifstream(request.output_srt)>>old;expect(old=="keep","cancel overwrote output");}
 mode=0;capability=3;thaw=false;
 const auto later=[](auto time) {
   wam::detail::captionWatchdogClockSkewMs+=std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
   std::this_thread::sleep_for(100ms);  // Every wait looks again within 20 ms.
 };
 const auto soon=[](auto done) {return waitUntil(done,30s);};
 // The job has asked just before, or is about to: it takes its time from there.
 const auto silent_now=[&](auto there) {const bool reached=soon(there);std::this_thread::sleep_for(300ms);return reached;};
 const auto saved=[&]{std::ifstream in(request.output_srt);return std::string(std::istreambuf_iterator<char>(in),{});};
 for(const int where:{1,2,3,4,5}) {
   // It is given the time a slow one needs, and then Whisper does the job.
   const std::string what="a service stuck at "+std::to_string(where);
   write(request.output_srt,"keep old output");
   stuck=where;blocked=0;thaw=false;
   wam::CaptionService service;
   expect(service.start(request),"start refused");
   expect(silent_now([&]{return blocked==1;}),what+" was not reached");
   later(wam::kCaptionPatience-5s);
   expect(blocked==1 && service.running() && service.status().error.empty(),what+" was given up too soon");
   bool told=false;
   std::thread watcher([&]{while(!service.finished()) told|=service.status().message.find("Whisper starts from the beginning")!=std::string::npos;});
   later(6s);later(wam::kCancelPatience);
   const bool finished=soon([&]{return service.finished();});
   expect(finished,what+" holds the job for ever");
   if(!finished) {thaw=true;service.cancel();}
   watcher.join();
   const auto ended=service.status();
   expect(ended.succeeded() && ended.engine==wam::CaptionEngine::Whisper && saved().find("Whisper")!=std::string::npos,what+" costs the captions: "+ended.error);
   expect(told==(where>2),what+" says what goes on");
   // Another job runs while the old call is still stuck, with Whisper as long as
   // that is so, and its late answer changes nothing.
   stuck=0;
   expect(run(service,0).engine==wam::CaptionEngine::Whisper && service.succeeded(),what+" keeps the next job from starting");
   const auto next=service.status();
   thaw=true;
   expect(soon([&]{return blocked==0;}),what+" never thawed");
   std::this_thread::sleep_for(50ms);
   const auto after=service.status();
   expect(after.stage==next.stage && after.message==next.message && after.segments.size()==next.segments.size() && saved().find("late")==std::string::npos,
          what+" answers late, and is heard");
   expect(soon([&]{return sessions==0;}),what+" is not let go when it thaws");
   expect(run(service,0).engine==wam::CaptionEngine::Apple && service.succeeded(),what+" ends Apple Speech for good");
 }
 {
   // Without a Whisper to take over, the job says so and keeps what was there.
   stuck=4;thaw=false;
   auto lone=request;lone.tools.model=root/"gone.bin";
   write(request.output_srt,"keep old output");
   wam::CaptionService service;
   expect(service.start(lone) && silent_now([&]{return blocked==1;}),"the service was not reached");
   later(wam::kCaptionPatience+1s);later(wam::kCancelPatience);
   expect(soon([&]{return service.finished();}) && saved()=="keep old output" &&
          service.status().error=="Apple Speech stopped answering, and Whisper cannot take over. The caption model is missing or damaged. Reinstall WAM to restore it.",
          "without Whisper it ends with: "+service.status().error);
   stuck=0;thaw=true;
   expect(soon([&]{return blocked==0;}),"never thawed");
 }
 {
   // Nor does a stuck service hold up a cancel, or the window that closes.
   stuck=4;thaw=false;
   wam::CaptionService service;
   expect(service.start(request) && silent_now([&]{return blocked==1;}),"the service was not reached");
   service.cancel();later(wam::kCancelPatience+1s);
   expect(soon([&]{return service.finished();}) && service.status().cancelled(),"a cancel waits for a stuck service");
   stuck=0;thaw=true;
   expect(soon([&]{return blocked==0;}),"never thawed");
 }
 expect(soon([&]{return sessions==0;}),"a service that thaws is let go: "+std::to_string(sessions));
 request.options.prefer_apple=false;
 for(const bool gpu:{false,true}) {
   request.options.use_gpu=gpu;request.options.gpu_watchdog_ms=30000;
   write(request.output_srt,"keep old output");
   write(root/"whisper-sleeps","");
   wam::CaptionService service;
   expect(service.start(request) && soon([&]{return fs::exists(root/"whisper-began");}),"Whisper did not start");
   if(gpu) {fs::remove(root/"whisper-began");later(31s);expect(soon([&]{return fs::exists(root/"whisper-began");}),"no second run on the CPU");}
   later(wam::kCaptionPatience-5s);
   expect(service.running(),"Whisper was given up too soon");
   later(6s);
   expect(soon([&]{return service.finished();}),"a Whisper that does nothing holds the job for ever");
   expect(service.status().error.starts_with("Whisper stopped working") && saved()=="keep old output","Whisper ends with: "+service.status().error);
   fs::remove(root/"whisper-sleeps");fs::remove(root/"whisper-began");
   expect(run(service,0).succeeded(),"the next job runs");
 }
 {
   // One that works for long without a word, as on a slow computer, goes on.
   request.options.use_gpu=false;
   write(root/"whisper-works","");
   wam::CaptionService service;
   expect(service.start(request),"start refused");
   for(const std::string round:{"1","2","3"}) {
     expect(soon([&]{return fs::exists(root/("whisper-worked-"+round));}),"Whisper did not work");
     later(wam::kCaptionPatience-5s);
     write(root/("whisper-goes-on-"+round),"");
   }
   expect(soon([&]{return service.finished();}) && service.succeeded(),"a Whisper at work was stopped: "+service.status().error);
   fs::remove(root/"whisper-works");
 }
 {
   // Apple's translation: after a first answer nothing more. It is asked again,
   // as that helps now and then, and then the captions are saved without it.
   struct Silent final : wam::Translator {
     std::atomic<int> answers{1}, asked{0}, waiting{0};
     Readiness readiness(const std::string&,const std::string&,const wam::detail::CancellationFlag&) override {return Readiness::Ready;}
     std::string identify(const std::string&) override {return "es";}
     Result translate(const std::vector<std::string>& texts,const std::string&,const std::string&,const wam::detail::CancellationFlag& stop) override {
       ++asked;
       if(answers-->0) return {std::vector<std::string>(texts.size(),"Hallo."),{}};
       ++waiting; while(!stop.requested()) std::this_thread::sleep_for(2ms); --waiting;
       return {};
     }
   };
   auto silent=std::make_shared<Silent>();
   wam::CaptionRequest subtitles;
   subtitles.translator=silent;subtitles.translate_to="de";subtitles.options.language="es";
   subtitles.subtitles=[](const wam::detail::CancellationFlag&) {
     std::vector<wam::media::subtitles::Cue> cues;
     for(int i=0;i<30;++i) cues.push_back({i*5'000'000'000,i*5'000'000'000+1'000'000'000,"Hola número "+std::to_string(i)+"."});
     return cues;
   };
   int shown=0; bool complete=false;
   subtitles.translated=[&](auto cues,const wam::CaptionTranslation& made) {
     shown=static_cast<int>(std::count_if(cues.begin(),cues.end(),[](const auto& cue){return cue.text=="Hallo.";}));complete=made.complete;
   };
   wam::CaptionService service;
   expect(service.start(subtitles) && silent_now([&]{return silent->waiting==1;}),"the translator was not reached");
   later(wam::kCaptionPatience-5s);
   expect(silent->asked==2 && service.running(),"a translation was given up too soon");
   later(6s);expect(silent_now([&]{return silent->asked==3 && silent->waiting==1;}),"a silent translator is asked again");
   later(wam::kCaptionPatience+1s);
   expect(soon([&]{return service.finished();}),"a silent translator holds the job for ever");
   expect(service.status().error=="The subtitles could not be translated: Apple Translation stopped answering. Please try again in a moment.","translation ends with: "+service.status().error);
   expect(shown==4 && !complete,"what was translated so far was shown: "+std::to_string(shown));
   // Silent once only, all is translated.
   silent->answers=1;silent->asked=0;
   expect(service.start(subtitles) && silent_now([&]{return silent->waiting==1;}),"the next job does not start");
   silent->answers=100;later(wam::kCaptionPatience+1s);
   expect(soon([&]{return service.finished();}) && service.succeeded() && complete && shown==30,"a second answer is not taken");
 }
 request.options.prefer_apple=true;
 for(const bool thaws:{true,false}) {
   // All is well but the end of the session: it takes longer than anybody waits.
   // Closing leaves it behind; it is released after its one answer, or never.
   slow_to_finish=true;thaw=false;
   auto service=std::make_unique<wam::CaptionService>();
   expect(run(*service,0).engine==wam::CaptionEngine::Apple && service->succeeded(),"a slow end is no matter for the captions");
   std::thread time([&]{silent_now([&]{return blocked==1;});later(wam::kCancelPatience+1s);});
   service.reset();
   time.join();
   expect(blocked==1 && sessions==1,"the session was not left behind");
   slow_to_finish=false;
   {wam::CaptionService service;expect(run(service,0).engine==wam::CaptionEngine::Whisper && service.succeeded(),"the next window has no captions");}
   if(!thaws) break;  // It stays like this until the process ends.
   thaw=true;
   expect(soon([&]{return blocked==0 && sessions==0;}),"it is not released when it answers at last");
   {wam::CaptionService service;expect(run(service,0).engine==wam::CaptionEngine::Apple && service.succeeded(),"and Apple Speech is back");}
 }
 wam::detail::captionWatchdogClockSkewMs=0;
 fs::remove_all(root);std::cout<<"caption consent, fallback, generation and cancellation checks passed\n";return failures==0?0:1;
 } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';fs::remove_all(root);return 1;}
}
