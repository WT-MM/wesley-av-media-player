// A test double by interposing: after HANG_AFTER seconds one thing the native
// engine waits for stops. HANG=read: a read of the film never comes back (a
// drive that is gone), error: it fails (a drive that was pulled out), slow: it
// comes back after 15 s (one that slept). HANG=video: decoded pictures are never handed out.
// HANG=audio: the output no longer asks for sound.
#include <AudioToolbox/AudioToolbox.h>
#include <VideoToolbox/VideoToolbox.h>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <string>
#define INTERPOSE(mine, theirs) __attribute__((used)) static struct { const void* a; const void* b; } i_##theirs __attribute__((section("__DATA,__interpose"))) = {(const void*)mine, (const void*)theirs};
static std::atomic<long long> first{0};
static long long now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static bool over(const char* what) {
  static const char* hang = std::getenv("HANG"); static const double after = std::getenv("HANG_AFTER") ? std::atof(std::getenv("HANG_AFTER")) : 5;
  if (!hang || std::strcmp(hang, what) != 0) return false;
  long long zero = 0; first.compare_exchange_strong(zero, now());
  if (now() - first < after * 1000) return false;
  static std::atomic<bool> said{false}; if (!said.exchange(true)) std::fprintf(stderr, "{\"record\":\"hang\",\"what\":\"%s\"}\n", what);
  return true;
}
static ssize_t myPread(int fd, void* to, size_t n, off_t at) {
  char path[1024];
  if (fcntl(fd, F_GETPATH, path) == 0 && std::string(path).find("/film.") != std::string::npos) {
    if (over("read")) for (;;) usleep(100000);
    if (over("error")) return errno = EIO, -1;
    if (over("slow")) while (now() - first < 21000) usleep(100000);  // back after 15 s
  }
  return pread(fd, to, n, at);
}
INTERPOSE(myPread, pread)
struct Out { VTDecompressionOutputCallback call; void* data; };
static void pictures(void* mine, void* frame, OSStatus s, VTDecodeInfoFlags f, CVImageBufferRef image, CMTime t, CMTime d) {
  auto* out = static_cast<Out*>(mine); if (!over("video")) out->call(out->data, frame, s, f, image, t, d);
}
static OSStatus myCreate(CFAllocatorRef a, CMVideoFormatDescriptionRef v, CFDictionaryRef s, CFDictionaryRef i, const VTDecompressionOutputCallbackRecord* r, VTDecompressionSessionRef* out) {
  if (!r || !r->decompressionOutputCallback) return VTDecompressionSessionCreate(a, v, s, i, r, out);
  VTDecompressionOutputCallbackRecord mine{pictures, new Out{r->decompressionOutputCallback, r->decompressionOutputRefCon}};
  return VTDecompressionSessionCreate(a, v, s, i, &mine, out);
}
INTERPOSE(myCreate, VTDecompressionSessionCreate)
struct In { AURenderCallback call; void* data; };
static OSStatus sound(void* mine, AudioUnitRenderActionFlags* f, const AudioTimeStamp* t, UInt32 bus, UInt32 n, AudioBufferList* to) {
  auto* in = static_cast<In*>(mine); if (!over("audio")) return in->call(in->data, f, t, bus, n, to);
  for (UInt32 i = 0; to && i < to->mNumberBuffers; ++i) std::memset(to->mBuffers[i].mData, 0, to->mBuffers[i].mDataByteSize);
  *f |= kAudioUnitRenderAction_OutputIsSilence; return noErr;
}
static OSStatus mySet(AudioUnit u, AudioUnitPropertyID id, AudioUnitScope s, AudioUnitElement e, const void* data, UInt32 size) {
  AudioComponentDescription d{}; AudioComponentGetDescription(AudioComponentInstanceGetComponent(u), &d);
  if (id != kAudioUnitProperty_SetRenderCallback || !data || d.componentType != kAudioUnitType_Output) return AudioUnitSetProperty(u, id, s, e, data, size);
  const auto* given = static_cast<const AURenderCallbackStruct*>(data); if (!given->inputProc) return AudioUnitSetProperty(u, id, s, e, data, size);
  AURenderCallbackStruct mine{sound, new In{given->inputProc, given->inputProcRefCon}};
  return AudioUnitSetProperty(u, id, s, e, &mine, sizeof mine);
}
INTERPOSE(mySet, AudioUnitSetProperty)

// mpv's part of WAM refuses to start while this is set. What was loaded stays.
__attribute__((constructor)) static void hide() { unsetenv("DYLD_INSERT_LIBRARIES"); }
