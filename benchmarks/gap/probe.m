// Black-box probe, inserted with DYLD_INSERT_LIBRARIES into WAM and into the
// reference programs alike, so both are measured by the same instrument.
// Counters live in the file GAP_PROBE names; gap.py maps it and samples it.
// GAP_PROBE_ALLOC=1 also counts allocations (slow: use a separate run).
// -DGAP_AV adds the media hooks; without it the probe loads no media framework.
#ifdef GAP_AV
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <VideoToolbox/VideoToolbox.h>
#endif
#include <fcntl.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { Allocs, AllocBytes, Reads, ReadBytes, Opens, Stats, Enqueues, FirstEnqueueNs, LastEnqueueNs,
       AudioStarts, AudioStartNs, AudioStops, AudioStopNs, AudioRenders, DecodeCalls, SessionCreates,
       SessionCreateNs, ReaderStarts, ReaderStartNs, AssetCreates, FirstDecodeNs, MainReads, MainReadBytes,
       SmallReads, MainStats, FirstAudioStartNs, DecodesAtFirstEnqueue, LinksStarted, LinksRefused, Slots };
static _Atomic uint64_t local[Slots];
static _Atomic uint64_t* c = local;
static int countAllocs;

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
#define ADD(slot, n) atomic_fetch_add_explicit(&c[slot], (n), memory_order_relaxed)
static void once(int slot) { uint64_t zero = 0; atomic_compare_exchange_strong(&c[slot], &zero, now()); }
#define INTERPOSE(mine, real) __attribute__((used, section("__DATA,__interpose"))) \
  static struct { const void* a; const void* b; } hook_##real = {(const void*)&mine, (const void*)&real}

static void noteRead(ssize_t n) {
  if (n < 0) return;
  ADD(Reads, 1); ADD(ReadBytes, (uint64_t)n);
  if (n <= 64) ADD(SmallReads, 1);
  if (pthread_main_np()) { ADD(MainReads, 1); ADD(MainReadBytes, (uint64_t)n); }
}
static ssize_t my_read(int f, void* b, size_t n) { ssize_t r = read(f, b, n); noteRead(r); return r; }
static ssize_t my_pread(int f, void* b, size_t n, off_t o) { ssize_t r = pread(f, b, n, o); noteRead(r); return r; }
INTERPOSE(my_read, read);
INTERPOSE(my_pread, pread);
static int my_open(const char* p, int flags, ...) {
  va_list v; va_start(v, flags); const int mode = (flags & O_CREAT) ? va_arg(v, int) : 0; va_end(v);
  ADD(Opens, 1); return open(p, flags, mode);
}
INTERPOSE(my_open, open);
static int my_stat(const char* p, struct stat* s) { ADD(Stats, 1); if (pthread_main_np()) ADD(MainStats, 1); return stat(p, s); }
INTERPOSE(my_stat, stat);

// GAP_AWAKE=1: a sleeping display is reported as awake, so Qt takes the same
// path as in front of a person. The display itself is left alone.
#include <CoreGraphics/CoreGraphics.h>
static boolean_t my_asleep(CGDirectDisplayID d) { return getenv("GAP_AWAKE") ? 0 : CGDisplayIsAsleep(d); }
INTERPOSE(my_asleep, CGDisplayIsAsleep);

// A telemetry build runs a display link of its own to time late frames
// (native_late_display_trace.hpp): 120 wake-ups a second that no shipping build
// has. Starting a link from the app's own code is therefore refused; the links of
// Qt and CoreMedia, which every build has, start as usual.
#include <CoreVideo/CVDisplayLink.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
static CVReturn my_linkStart(CVDisplayLinkRef link) {
  Dl_info from;
  if (dladdr(__builtin_return_address(0), &from) && ((const struct mach_header_64*)from.dli_fbase)->filetype == MH_EXECUTE) {
    ADD(LinksRefused, 1);
    return kCVReturnError;
  }
  ADD(LinksStarted, 1);
  return CVDisplayLinkStart(link);
}
INTERPOSE(my_linkStart, CVDisplayLinkStart);

static void* my_malloc(size_t n) { if (countAllocs) { ADD(Allocs, 1); ADD(AllocBytes, n); } return malloc(n); }
static void* my_calloc(size_t m, size_t n) { if (countAllocs) { ADD(Allocs, 1); ADD(AllocBytes, m * n); } return calloc(m, n); }
static void* my_realloc(void* p, size_t n) { if (countAllocs) { ADD(Allocs, 1); ADD(AllocBytes, n); } return realloc(p, n); }
INTERPOSE(my_malloc, malloc);
INTERPOSE(my_calloc, calloc);
INTERPOSE(my_realloc, realloc);

#ifdef GAP_AV
static OSStatus my_AudioOutputUnitStart(AudioUnit u) {
  once(FirstAudioStartNs);
  const uint64_t t = now(); OSStatus r = AudioOutputUnitStart(u); ADD(AudioStarts, 1); ADD(AudioStartNs, now() - t); return r;
}
static OSStatus my_AudioOutputUnitStop(AudioUnit u) {
  const uint64_t t = now(); OSStatus r = AudioOutputUnitStop(u); ADD(AudioStops, 1); ADD(AudioStopNs, now() - t); return r;
}
INTERPOSE(my_AudioOutputUnitStart, AudioOutputUnitStart);
INTERPOSE(my_AudioOutputUnitStop, AudioOutputUnitStop);

static OSStatus my_VTCreate(CFAllocatorRef a, CMVideoFormatDescriptionRef f, CFDictionaryRef s, CFDictionaryRef d,
                            const VTDecompressionOutputCallbackRecord* cb, VTDecompressionSessionRef* out) {
  const uint64_t t = now();
  OSStatus r = VTDecompressionSessionCreate(a, f, s, d, cb, out);
  ADD(SessionCreates, 1); ADD(SessionCreateNs, now() - t);
  return r;
}
INTERPOSE(my_VTCreate, VTDecompressionSessionCreate);
static OSStatus my_VTDecode(VTDecompressionSessionRef s, CMSampleBufferRef b, VTDecodeFrameFlags f, void* r, VTDecodeInfoFlags* i) {
  once(FirstDecodeNs); ADD(DecodeCalls, 1); return VTDecompressionSessionDecodeFrame(s, b, f, r, i);
}
INTERPOSE(my_VTDecode, VTDecompressionSessionDecodeFrame);

static void swizzle(Class cls, SEL sel, id (^make)(IMP)) {
  Method m = class_getInstanceMethod(cls, sel);
  if (!m) return;
  IMP old = method_getImplementation(m);
  IMP imp = imp_implementationWithBlock(make(old));
  if (!class_addMethod(cls, sel, imp, method_getTypeEncoding(m))) method_setImplementation(m, imp);
}
static void hookEnqueue(Class cls) {
  swizzle(cls, @selector(enqueueSampleBuffer:), ^id(IMP old) {
    return ^(id self, CMSampleBufferRef b) {
      ((void (*)(id, SEL, CMSampleBufferRef))old)(self, @selector(enqueueSampleBuffer:), b);
      if (!atomic_load(&c[FirstEnqueueNs])) { once(FirstEnqueueNs); atomic_store(&c[DecodesAtFirstEnqueue], atomic_load(&c[DecodeCalls])); }
      atomic_store(&c[LastEnqueueNs], now()); ADD(Enqueues, 1);
    };
  });
}
#endif
__attribute__((constructor)) static void start(void) {
  const char* path = getenv("GAP_PROBE");
  if (!path) return;
  unsetenv("DYLD_INSERT_LIBRARIES");  // never into child processes
  const int f = open(path, O_RDWR | O_CREAT, 0600);
  if (f < 0 || ftruncate(f, sizeof local)) return;
  void* p = mmap(NULL, sizeof local, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
  close(f);
  if (p == MAP_FAILED) return;
  for (int i = 0; i < Slots; ++i) atomic_store(&((_Atomic uint64_t*)p)[i], atomic_load(&local[i]));
  c = p;
  countAllocs = getenv("GAP_PROBE_ALLOC") != NULL;
#ifdef GAP_AV
  if (@available(macOS 14.0, *)) hookEnqueue([AVSampleBufferVideoRenderer class]);
  hookEnqueue([AVSampleBufferDisplayLayer class]);
  swizzle([AVAssetReader class], @selector(startReading), ^id(IMP old) {
    return ^BOOL(id self) {
      const uint64_t t = now();
      BOOL r = ((BOOL (*)(id, SEL))old)(self, @selector(startReading));
      ADD(ReaderStarts, 1); ADD(ReaderStartNs, now() - t); return r;
    };
  });
  swizzle([AVURLAsset class], @selector(initWithURL:options:), ^id(IMP old) {
    return ^id(id self, NSURL* u, NSDictionary* o) {
      ADD(AssetCreates, 1);
      return ((id (*)(id, SEL, NSURL*, NSDictionary*))old)(self, @selector(initWithURL:options:), u, o);
    };
  });
#endif
}
