// The least a player needs on this Mac: AppKit window, AVAssetReader,
// AVSampleBufferDisplayLayer. Without a file it is the bare empty window.
//   ref_player [file] [--open-after=ms] [--quit-after=ms] [--seek=s,s,...]
//              [--gap=ms] [--vt] [--paused] [--noaudio] [--controls] [--loops=n]
// Default: compressed samples go straight to the layer, which decodes them.
// --vt: a VTDecompressionSession decodes, each picture is enqueued when due
// (WAM's design). Seeks always decode with VideoToolbox from the sync sample.
// Prints the event lines gap.py reads. Muted, never activated, parked.
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <time.h>

static void event(const char* name, double extra) {
  printf("{\"record\":\"event\",\"event\":\"%s\",\"monotonic_ns\":%llu,\"value\":%.6f}\n", name,
         clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), extra);
  fflush(stdout);
}
static NSString* opt(NSString* name) {
  for (NSString* a in NSProcessInfo.processInfo.arguments)
    if ([a hasPrefix:[name stringByAppendingString:@"="]]) return [a substringFromIndex:name.length + 1];
  return nil;
}
static BOOL flag(NSString* name) { return [NSProcessInfo.processInfo.arguments containsObject:name]; }

@interface Player : NSObject
@end
@implementation Player {
  AVURLAsset* asset_;
  AVAssetTrack *video_, *audio_;
  AVAssetReader* reader_;
  AVAssetReaderTrackOutput *videoOut_, *audioOut_;
  AVSampleBufferDisplayLayer* layer_;
  AVSampleBufferAudioRenderer* sound_;
  AVSampleBufferRenderSynchronizer* sync_;
  VTDecompressionSessionRef session_;
  dispatch_queue_t queue_, soundQueue_;
  NSMutableArray* due_;  // decoded pictures in presentation order (--vt)
  dispatch_source_t tick_;
  double seekTarget_;
  BOOL shown_;
}
- (instancetype)initWithLayer:(AVSampleBufferDisplayLayer*)layer {
  self = [super init];
  layer_ = layer;
  queue_ = dispatch_queue_create("video", DISPATCH_QUEUE_SERIAL);
  soundQueue_ = dispatch_queue_create("audio", DISPATCH_QUEUE_SERIAL);
  due_ = [NSMutableArray array];
  return self;
}
static CMSampleBufferRef wrap(CVPixelBufferRef pixels, CMTime pts, CMTime duration, BOOL now) {
  CMVideoFormatDescriptionRef format = NULL;
  CMSampleBufferRef sample = NULL;
  CMVideoFormatDescriptionCreateForImageBuffer(NULL, pixels, &format);
  CMSampleTimingInfo timing = {duration, pts, kCMTimeInvalid};
  CMSampleBufferCreateReadyWithImageBuffer(NULL, pixels, format, &timing, &sample);
  CFRelease(format);
  if (now) {
    CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(sample, true), 0);
    CFDictionarySetValue(d, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
  }
  return sample;
}
static void decoded(void* me, void* frame, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef pixels, CMTime pts, CMTime duration) {
  Player* self = (__bridge Player*)me;
  if (status != noErr || pixels == NULL) return;
  if (!self->shown_ || (self->seekTarget_ >= 0 && CMTimeGetSeconds(CMTimeAdd(pts, duration)) > self->seekTarget_ + 1e-6)) {
    self->seekTarget_ = -1;
    CMSampleBufferRef sample = wrap(pixels, pts, duration, YES);
    [self->layer_.sampleBufferRenderer enqueueSampleBuffer:sample];
    CFRelease(sample);
    if (!self->shown_) { self->shown_ = YES; event("first_frame_drawn", CMTimeGetSeconds(pts)); }
    else event("commit_frame_drawn", CMTimeGetSeconds(pts));
    return;
  }
  if (frame == NULL) return;  // seek preroll
  CMSampleBufferRef sample = wrap(pixels, pts, duration, YES);
  @synchronized(self->due_) {
    NSUInteger at = self->due_.count;
    while (at > 0 && CMTimeCompare(CMSampleBufferGetPresentationTimeStamp((__bridge CMSampleBufferRef)self->due_[at - 1]), pts) > 0) --at;
    [self->due_ insertObject:(__bridge_transfer id)sample atIndex:at];
  }
}
- (void)makeSession:(CMFormatDescriptionRef)format {
  VTDecompressionOutputCallbackRecord callback = {decoded, (__bridge void*)self};
  VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}}, &callback, &session_);
}
- (void)open:(NSString*)path {
  event("open_requested", 0);
  asset_ = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
  dispatch_async(queue_, ^{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    self->video_ = [self->asset_ tracksWithMediaType:AVMediaTypeVideo].firstObject;
    self->audio_ = flag(@"--noaudio") ? nil : [self->asset_ tracksWithMediaType:AVMediaTypeAudio].firstObject;
#pragma clang diagnostic pop
    self->reader_ = [AVAssetReader assetReaderWithAsset:self->asset_ error:nil];
    self->videoOut_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:self->video_ outputSettings:nil];
    self->videoOut_.alwaysCopiesSampleData = NO;
    [self->reader_ addOutput:self->videoOut_];
    if (self->audio_) {
      self->audioOut_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:self->audio_ outputSettings:nil];
      self->audioOut_.alwaysCopiesSampleData = NO;
      [self->reader_ addOutput:self->audioOut_];
    }
    [self->reader_ startReading];
    [self play];
  });
}
- (void)play {
  seekTarget_ = -1;
  sync_ = [AVSampleBufferRenderSynchronizer new];
  if (audio_) {
    sound_ = [AVSampleBufferAudioRenderer new];
    sound_.muted = YES;
    [sync_ addRenderer:sound_];
    [sound_ requestMediaDataWhenReadyOnQueue:soundQueue_ usingBlock:^{
      while (self->sound_.readyForMoreMediaData) {
        CMSampleBufferRef s = [self->audioOut_ copyNextSampleBuffer];
        if (!s) { [self->sound_ stopRequestingMediaData]; break; }
        [self->sound_ enqueueSampleBuffer:s];
        CFRelease(s);
      }
    }];
  }
  if (flag(@"--vt") || opt(@"--seek")) { [self playDecoded]; return; }
  [sync_ addRenderer:layer_.sampleBufferRenderer];
  __block BOOL first = YES;
  [layer_.sampleBufferRenderer requestMediaDataWhenReadyOnQueue:queue_ usingBlock:^{
    while (self->layer_.sampleBufferRenderer.readyForMoreMediaData) {
      CMSampleBufferRef s = [self->videoOut_ copyNextSampleBuffer];
      if (!s) { [self->layer_.sampleBufferRenderer stopRequestingMediaData]; break; }
      [self->layer_.sampleBufferRenderer enqueueSampleBuffer:s];
      CFRelease(s);
      if (first) {
        first = NO;
        if (!flag(@"--paused")) [self->sync_ setRate:1 time:kCMTimeZero];
        [self waitForPicture];
      }
    }
  }];
}
- (void)waitForPicture {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
    while (!self->layer_.readyForDisplay) usleep(300);
    event("first_frame_drawn", 0);
  });
}
- (void)playDecoded {
  CMSampleBufferRef s = [videoOut_ copyNextSampleBuffer];
  while (s && !CMSampleBufferGetFormatDescription(s)) { CFRelease(s); s = [videoOut_ copyNextSampleBuffer]; }
  [self makeSession:CMSampleBufferGetFormatDescription(s)];
  const double rate = video_.nominalFrameRate;
  while (s && due_.count < 4) {
    VTDecompressionSessionDecodeFrame(session_, s, kVTDecodeFrame_EnableAsynchronousDecompression, (void*)1, NULL);
    CFRelease(s);
    s = [videoOut_ copyNextSampleBuffer];
  }
  if (s) CFRelease(s);
  if (opt(@"--seek")) { [self seeks]; return; }
  if (!flag(@"--paused")) [sync_ setRate:1 time:kCMTimeZero];
  tick_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, queue_);
  dispatch_source_set_timer(tick_, DISPATCH_TIME_NOW, (uint64_t)(1e9 / rate), 0);
  dispatch_source_set_event_handler(tick_, ^{
    const CMTime now = self->sync_.currentTime;
    CMSampleBufferRef show = NULL;
    NSUInteger waiting;
    @synchronized(self->due_) {
      while (self->due_.count && CMTimeCompare(CMSampleBufferGetPresentationTimeStamp((__bridge CMSampleBufferRef)self->due_[0]), now) <= 0) {
        if (show) CFRelease(show);
        show = (CMSampleBufferRef)CFRetain((__bridge CFTypeRef)self->due_[0]);
        [self->due_ removeObjectAtIndex:0];
      }
      waiting = self->due_.count;
    }
    if (show) { [self->layer_.sampleBufferRenderer enqueueSampleBuffer:show]; CFRelease(show); }
    for (; waiting < 5; ++waiting) {
      CMSampleBufferRef next = [self->videoOut_ copyNextSampleBuffer];
      if (!next) break;
      VTDecompressionSessionDecodeFrame(self->session_, next, kVTDecodeFrame_EnableAsynchronousDecompression, (void*)1, NULL);
      CFRelease(next);
    }
  });
  if (!flag(@"--paused")) dispatch_resume(tick_);
}
// One exact seek: cursor to the sync sample, decode up to the target.
- (void)seekTo:(double)seconds generator:(AVSampleBufferGenerator*)generator {
  event("commit_seek_submitted", seconds);
  AVSampleCursor* target = [video_ makeSampleCursorWithPresentationTimeStamp:CMTimeMakeWithSeconds(seconds, 90000)];
  AVSampleCursor* at = [target copy];
  while (!at.currentSampleSyncInfo.sampleIsFullSync && [at stepInDecodeOrderByCount:-1] == -1) {}
  const CMTime wanted = target.presentationTimeStamp;
  seekTarget_ = seconds;
  int frames = 0;
  const CMTime last = target.decodeTimeStamp;
  for (; CMTimeCompare(at.decodeTimeStamp, last) <= 0; ++frames) {
    AVSampleBufferRequest* request = [[AVSampleBufferRequest alloc] initWithStartCursor:at];
    CMSampleBufferRef s = [generator createSampleBufferForRequest:request error:nil];
    if (!s) break;
    const BOOL wantedFrame = CMTimeCompare(at.presentationTimeStamp, wanted) == 0;
    VTDecompressionSessionDecodeFrame(session_, s, kVTDecodeFrame_EnableAsynchronousDecompression | (wantedFrame ? 0 : kVTDecodeFrame_DoNotOutputFrame), NULL, NULL);
    CFRelease(s);
    if ([at stepInDecodeOrderByCount:1] != 1) break;
  }
  VTDecompressionSessionFinishDelayedFrames(session_);
  VTDecompressionSessionWaitForAsynchronousFrames(session_);
  event("seek_frames_decoded", frames);
}
- (void)seeks {
  VTDecompressionSessionWaitForAsynchronousFrames(session_);
  AVSampleBufferGenerator* generator = [[AVSampleBufferGenerator alloc] initWithAsset:asset_ timebase:NULL];
  const int gap = opt(@"--gap") ? opt(@"--gap").intValue : 300;
  for (NSString* t in [opt(@"--seek") componentsSeparatedByString:@","]) {
    usleep(gap * 1000);
    [self seekTo:t.doubleValue generator:generator];
  }
}
@end

@interface Delegate : NSObject <NSApplicationDelegate>
@end
@implementation Delegate {
  NSWindow* window_;
  Player* player_;
}
- (void)applicationDidFinishLaunching:(NSNotification*)n {
  const NSRect screen = NSScreen.screens[0].frame;
  window_ = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMaxX(screen) - 22, 37, 480, 270)
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                                          backing:NSBackingStoreBuffered defer:NO];
  window_.releasedWhenClosed = NO;
  window_.title = @"ref";
  AVSampleBufferDisplayLayer* layer = nil;
  NSString* file = nil;
  for (NSString* a in [NSProcessInfo.processInfo.arguments subarrayWithRange:NSMakeRange(1, NSProcessInfo.processInfo.arguments.count - 1)])
    if (![a hasPrefix:@"-"]) file = a;
  NSView* content = window_.contentView;
  if (file) {
    layer = [AVSampleBufferDisplayLayer new];
    content.layer = layer;
  }
  content.wantsLayer = YES;
  content.layer.backgroundColor = NSColor.blackColor.CGColor;
  if (flag(@"--controls")) {  // what WAM's empty window shows: a hint, a transport row, a full menu bar
    NSTextField* hint = [NSTextField labelWithString:@"Open a video or drop one here"];
    hint.frame = NSMakeRect(120, 130, 260, 20);
    [content addSubview:hint];
    NSArray* icons = @[ @"play.fill", @"gobackward.5", @"goforward.5", @"speaker.wave.2.fill", @"captions.bubble", @"scissors", @"pip", @"arrow.up.left.and.arrow.down.right" ];
    for (NSUInteger i = 0; i < icons.count; ++i) {
      NSButton* b = [NSButton buttonWithImage:[NSImage imageWithSystemSymbolName:icons[i] accessibilityDescription:icons[i]] target:nil action:nil];
      b.frame = NSMakeRect(20 + 40 * i, 20, 32, 32);
      [content addSubview:b];
    }
    NSSlider* slider = [NSSlider sliderWithValue:0 minValue:0 maxValue:1 target:nil action:nil];
    slider.frame = NSMakeRect(20, 60, 440, 20);
    [content addSubview:slider];
    NSMenu* bar = [NSMenu new];
    for (int m = 0; m < 9; ++m) {
      NSMenuItem* top = [bar addItemWithTitle:@"" action:nil keyEquivalent:@""];
      top.submenu = [[NSMenu alloc] initWithTitle:[NSString stringWithFormat:@"Menu %d", m]];
      for (int i = 0; i < 12; ++i) [top.submenu addItemWithTitle:[NSString stringWithFormat:@"Command %d", i] action:nil keyEquivalent:@""];
    }
    NSApp.mainMenu = bar;
  }
  [CATransaction setCompletionBlock:^{ event("first_scene_frame", 0); }];
  [window_ orderFrontRegardless];
  [CATransaction flush];
  event("first_window_exposed", 0);
  if (file) {
    player_ = [[Player alloc] initWithLayer:layer];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, opt(@"--open-after").intValue * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self->player_ open:file]; });
  }
  const int quit = opt(@"--quit-after") ? opt(@"--quit-after").intValue : 1500;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, quit * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ event("quit", 0); exit(0); });
}
@end

int main(void) {
  event("main_entered", 0);
  @autoreleasepool {
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyAccessory;
    Delegate* d = [Delegate new];
    NSApp.delegate = d;
    [NSApp run];
  }
}
