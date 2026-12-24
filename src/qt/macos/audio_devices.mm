// CoreAudio's output devices for AudioOutputModel: read-only queries of the
// HAL's device list plus one listener for devices arriving, leaving and the
// default output moving. Nothing here changes the system's configuration.
#include "qt/audio_output.hpp"

#include <QMetaObject>
#include <QPointer>

#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>

#include <array>
#include <vector>

namespace wam::qt {
namespace {

constexpr AudioObjectPropertyAddress kDevices{kAudioHardwarePropertyDevices,
                                              kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};
constexpr AudioObjectPropertyAddress kDefaultOutput{
    kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
    kAudioObjectPropertyElementMain};

std::vector<AudioDeviceID> deviceIds() {
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &kDevices, 0, nullptr, &size) != noErr)
    return {};
  std::vector<AudioDeviceID> ids(std::min<std::size_t>(size / sizeof(AudioDeviceID), 256));
  size = UInt32(ids.size() * sizeof(AudioDeviceID));
  if (ids.empty() ||
      AudioObjectGetPropertyData(kAudioObjectSystemObject, &kDevices, 0, nullptr, &size, ids.data()) != noErr)
    return {};
  ids.resize(size / sizeof(AudioDeviceID));
  return ids;
}

QString stringProperty(AudioDeviceID id, AudioObjectPropertySelector selector) {
  const AudioObjectPropertyAddress address{selector, kAudioObjectPropertyScopeGlobal,
                                           kAudioObjectPropertyElementMain};
  CFStringRef value = nullptr;
  UInt32 size = sizeof(value);
  if (AudioObjectGetPropertyData(id, &address, 0, nullptr, &size, &value) != noErr || value == nullptr)
    return {};
  const QString text = QString::fromCFString(value);
  CFRelease(value);
  return text;
}

bool hasOutput(AudioDeviceID id) {
  const AudioObjectPropertyAddress streams{kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                           kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(id, &streams, 0, nullptr, &size) != noErr || size == 0)
    return false;
  const AudioObjectPropertyAddress hidden{kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeOutput,
                                          kAudioObjectPropertyElementMain};
  UInt32 isHidden = 0;
  size = sizeof(isHidden);
  return AudioObjectGetPropertyData(id, &hidden, 0, nullptr, &size, &isHidden) != noErr || isHidden == 0;
}

class CoreAudioDevices final : public AudioDeviceSystem {
public:
  ~CoreAudioDevices() override {
    if (block_ != nil) {
      AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDevices, dispatch_get_main_queue(), block_);
      AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &kDefaultOutput, dispatch_get_main_queue(),
                                             block_);
    }
    // A notification already queued on the main queue must not reach a
    // destroyed object.
    *alive_ = false;
  }

  std::vector<AudioOutputDevice> outputDevices() const override {
    std::vector<AudioOutputDevice> devices;
    for (const AudioDeviceID id : deviceIds()) {
      if (devices.size() == kMaximumAudioOutputDevices)
        break;
      if (!hasOutput(id))
        continue;
      const QString uid = stringProperty(id, kAudioDevicePropertyDeviceUID);
      if (!uid.isEmpty())
        devices.push_back({uid, stringProperty(id, kAudioObjectPropertyName)});
    }
    return devices;
  }

  QString defaultOutputUid() const override {
    AudioDeviceID id = kAudioObjectUnknown;
    UInt32 size = sizeof(id);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &kDefaultOutput, 0, nullptr, &size, &id) != noErr ||
        id == kAudioObjectUnknown)
      return {};
    return stringProperty(id, kAudioDevicePropertyDeviceUID);
  }

  std::uint32_t deviceId(const QString &uid) const override {
    for (const AudioDeviceID id : deviceIds())
      if (hasOutput(id) && stringProperty(id, kAudioDevicePropertyDeviceUID) == uid)
        return id;
    return 0;
  }

  void watch(std::function<void()> changed) override {
    if (block_ != nil)
      return;
    auto alive = alive_;
    // Delivered on the main queue, which is the Qt GUI thread on macOS.
    block_ = ^(UInt32, const AudioObjectPropertyAddress *) {
      if (*alive)
        changed();
    };
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDevices, dispatch_get_main_queue(), block_);
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDefaultOutput, dispatch_get_main_queue(), block_);
  }

private:
  AudioObjectPropertyListenerBlock block_ = nil;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace

std::unique_ptr<AudioDeviceSystem> makeSystemAudioDevices() {
  return std::make_unique<CoreAudioDevices>();
}

} // namespace wam::qt
