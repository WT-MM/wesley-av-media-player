#include "platform/macos/media_service_prewarm.hpp"

#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace wam::macos {
namespace {

// Baseline-profile 64x64 parameter sets (x264, level 1.0).
constexpr std::uint8_t kSps[] = {0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x04, 0x26, 0xc0,
                                 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00,
                                 0x03, 0x00, 0xf0, 0x3c, 0x48, 0x99, 0x20};
constexpr std::uint8_t kPps[] = {0x68, 0xcb, 0x83, 0xcb, 0x20};

void warmVideoToolbox() noexcept {
  const std::uint8_t* sets[] = {kSps, kPps};
  const size_t sizes[] = {sizeof kSps, sizeof kPps};
  CMVideoFormatDescriptionRef format = nullptr;
  if (CMVideoFormatDescriptionCreateFromH264ParameterSets(
          kCFAllocatorDefault, 2, sets, sizes, 4, &format) != noErr)
    return;
  VTDecompressionOutputCallbackRecord callback{
      [](void*, void*, OSStatus, VTDecodeInfoFlags, CVImageBufferRef, CMTime,
         CMTime) {},
      nullptr};
  VTDecompressionSessionRef session = nullptr;
  if (VTDecompressionSessionCreate(kCFAllocatorDefault, format, nullptr,
                                   nullptr, &callback, &session) == noErr &&
      session != nullptr) {
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
  }
  CFRelease(format);
}

void warmAudioOutput() noexcept {
  AudioComponentDescription description{kAudioUnitType_Output,
                                        kAudioUnitSubType_DefaultOutput,
                                        kAudioUnitManufacturer_Apple, 0, 0};
  AudioComponent component = AudioComponentFindNext(nullptr, &description);
  AudioUnit unit = nullptr;
  if (component == nullptr ||
      AudioComponentInstanceNew(component, &unit) != noErr || unit == nullptr)
    return;
  if (AudioUnitInitialize(unit) == noErr) AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
}

std::once_flag started;
dispatch_group_t group = nullptr;

bool prewarmEnabled() noexcept {
  if (const char* setting = std::getenv("WAM_MEDIA_PREWARM"))
    return std::strcmp(setting, "0") != 0;
  // Default: only with the Metal scene graph. Under OpenGL the open's
  // main-thread steps queue behind Qt's GL initialization, which hides the
  // saving (measured: no first-frame gain), so it would be cost alone.
  const char* api = std::getenv("WAM_SCENEGRAPH_API");
  return api != nullptr && std::strcmp(api, "metal") == 0;
}

}  // namespace

void prewarmMediaServices() noexcept {
  if (!prewarmEnabled()) return;
  std::call_once(started, [] {
    group = dispatch_group_create();
    dispatch_queue_t queue =
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_group_async(group, queue, ^{ warmVideoToolbox(); });
    dispatch_group_async(group, queue, ^{ warmAudioOutput(); });
  });
}

void finishMediaServicePrewarm() noexcept {
  if (group != nullptr)
    dispatch_group_wait(group,
                        dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
}

}  // namespace wam::macos
