#pragma once

// The audio-output fixtures the example test and the bug-property tests
// drive: NativeAudioOutputTestAccess (the test-seam friend), a fake AudioUnit
// call table that records calls and fails/throws on command, a wake counter,
// and a Fixture owning a ring, clock, render core and one output over them,
// plus PCM and timestamp builders. Shared by native_audio_output_test.mm and
// bug_properties_session_test.mm. ObjC++.

#include "platform/macos/native_audio_output.hpp"
#include "platform/macos/native_concurrency_limits.hpp"

#include <Foundation/Foundation.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

#include "expect.hpp"
#include "fake_host_clock.hpp"

namespace wam::macos {

struct NativeAudioOutputTestAccess {
  static void setBeforeAdmissionHook(NativeAudioOutput &output,
                                     NativeTestHook::Function hook,
                                     void *context) noexcept {
    output.before_admission_hook_ = {hook, context};
  }

  static void setBeforeStartCommitHook(NativeAudioOutput &output,
                                       NativeTestHook::Function hook,
                                       void *context) noexcept {
    output.before_start_commit_hook_ = {hook, context};
  }

  static void setAfterCallbackWakeHook(NativeAudioOutput &output,
                                       NativeTestHook::Function hook,
                                       void *context) noexcept {
    output.after_callback_wake_hook_ = {hook, context};
  }

  static void setAfterListenerWakeHook(NativeAudioOutput &output,
                                       NativeTestHook::Function hook,
                                       void *context) noexcept {
    output.after_listener_wake_hook_ = {hook, context};
  }

  static void setAfterFactsBridgeOwnerHook(
      NativeAudioOutput &output, NativeTestHook::Function hook,
      void *context) noexcept {
    output.after_facts_bridge_owner_hook_ = {hook, context};
  }

  // Seeds the exactly-adjacent carry state the render callback would have left
  // behind, so a slice sequence can be evaluated deterministically.
  static void seedCarry(NativeAudioOutput &output, __uint128_t remainder,
                        __uint128_t denominator, std::uint64_t rateScalarBits,
                        std::uint64_t endHostTicks) noexcept {
    output.timing_remainder_ = remainder;
    output.prior_timing_denominator_ = denominator;
    output.prior_rate_scalar_bits_ = rateScalarBits;
    output.prior_end_host_ticks_ = endHostTicks;
  }

  [[nodiscard]] static bool callbackInput(
      NativeAudioOutput &output, const AudioTimeStamp &timestamp,
      std::uint32_t frameCount, media::NativeAudioRenderInput *input,
      __uint128_t *nextRemainder, __uint128_t *nextDenominator,
      std::uint64_t *nextRateScalarBits) noexcept {
    return output.callbackInput(timestamp, frameCount, input, nextRemainder,
                                nextDenominator, nextRateScalarBits);
  }

  [[nodiscard]] static Float64 deviceRate(
      const NativeAudioOutput &output) noexcept {
    return output.device_rate_;
  }
};

}  // namespace wam::macos

namespace {

using wam::macos::NativeAudioOutput;
using wam::macos::NativeAudioOutputConfiguration;
using wam::macos::NativeAudioOutputFailure;
using wam::macos::NativeAudioOutputFacts;
using wam::macos::NativeAudioOutputProgress;
using wam::macos::NativeAudioOutputState;
using wam::macos::NativeAudioOutputTestAccess;
using wam::macos::NativeAudioOutputWakeSeam;
using wam::media::NativeAudioRenderCore;
using wam::media::NativeAudioRenderCoreTestAccess;
using wam::media::NativeAudioRenderInput;
using wam::media::NativeAudioRenderStats;
using wam::macos::NativeAudioUnitCallTable;
using wam::media::NativeMediaClock;
using wam::media::NativeMediaHostClock;
using wam::media::NativePcmRing;
using wam::media::MediaTime;

static_assert(std::is_trivially_copyable_v<NativeAudioOutputConfiguration>);
static_assert(std::is_trivially_copyable_v<NativeAudioOutputFacts>);
static_assert(noexcept(std::declval<NativeAudioOutput &>().start()));
static_assert(noexcept(std::declval<NativeAudioOutput &>().stop()));
static_assert(noexcept(std::declval<NativeAudioOutput &>().close()));

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::uint64_t kHostTicksPerSecond = 48000;
constexpr OSStatus kFakeFailure = -70001;

enum class Call : std::uint8_t {
  None,
  Find,
  New,
  GetDeviceFormat,
  SetMaximumFrames,
  GetMaximumFrames,
  SetClientFormat,
  GetClientFormat,
  AttachCallback,
  AddDeviceListener,
  Initialize,
  Start,
  Stop,
  Uninitialize,
  DetachCallback,
  RemoveDeviceListener,
  Dispose,
  HostFrequency,
};

struct FakeAudioUnit {
  std::array<Call, 64> calls{};
  std::size_t callCount{0};
  Call failAt{Call::None};
  Call throwAt{Call::None};
  bool failOnce{true};
  bool findUnavailable{false};
  bool invokeDuringStart{false};
  bool invokeDuringUninitialize{false};
  bool changeRateDuringStart{false};
  OSStatus uninitializeCallbackStatus{noErr};
  bool uninitializeCallbackSilenced{false};
  bool started{false};
  bool initialized{false};
  bool callbackAttached{false};
  bool listenerAttached{false};
  std::uint32_t maximumFrames{
      NativeAudioOutput::kMaximumFramesPerSlice};
  // Device IO buffer size. deviceBufferFrames models what the HAL reports back
  // after a set; deviceBufferFramesClamp lets a test model a device that
  // honours the property but lands somewhere else, and
  // deviceBufferFramesSupported models a device that refuses it outright (the
  // default-constructed value below matches the real system default so a test
  // that never touches these fields still sees a plausible device).
  std::uint32_t deviceBufferFrames{512};
  std::uint32_t requestedDeviceBufferFrames{0};
  std::uint32_t deviceBufferFramesClamp{0};
  bool deviceBufferFramesSupported{true};
  double deviceRate{kSampleRate};
  double hostFrequency{kHostTicksPerSecond};
  // kAudioUnitProperty_Latency as the initialized unit declares it. The real
  // unit declares 16 client frames whenever its converter is engaged and zero
  // otherwise; latencySupported false models a unit that will not say.
  double latencySeconds{0.0};
  bool latencySupported{true};
  AudioStreamBasicDescription clientFormat{};
  AURenderCallback callback{nullptr};
  void *callbackContext{nullptr};
  AudioUnitPropertyListenerProc listener{nullptr};
  void *listenerContext{nullptr};
  int componentToken{0};
  int unitToken{0};
  // The output unit subtype findNext was asked for, and the device a HAL
  // output unit was bound to (kAudioOutputUnitProperty_CurrentDevice).
  OSType subtype{0};
  AudioDeviceID boundDevice{0};
  bool bindFails{false};

  void record(Call call) {
    if (callCount < calls.size()) {
      calls[callCount++] = call;
    }
    if (throwAt == call) {
      throwAt = Call::None;
      @throw [NSException exceptionWithName:@"FakeAudioUnit"
                                     reason:nil
                                   userInfo:nil];
    }
  }

  [[nodiscard]] OSStatus status(Call call) {
    record(call);
    if (failAt == call) {
      if (failOnce) {
        failAt = Call::None;
      }
      return kFakeFailure;
    }
    return noErr;
  }

  [[nodiscard]] bool sawOrdered(
      std::initializer_list<Call> expected) const noexcept {
    std::size_t cursor = 0;
    for (Call wanted : expected) {
      while (cursor < callCount && calls[cursor] != wanted) {
        ++cursor;
      }
      if (cursor == callCount) {
        return false;
      }
      ++cursor;
    }
    return true;
  }

  static FakeAudioUnit &self(void *context) {
    return *static_cast<FakeAudioUnit *>(context);
  }

  static AudioComponent findNext(
      void *context, AudioComponent,
      const AudioComponentDescription *description) {
    FakeAudioUnit &fake = self(context);
    fake.record(Call::Find);
    if (description != nullptr) fake.subtype = description->componentSubType;
    if (fake.findUnavailable || description == nullptr ||
        description->componentType != kAudioUnitType_Output ||
        (description->componentSubType != kAudioUnitSubType_DefaultOutput &&
         description->componentSubType != kAudioUnitSubType_HALOutput) ||
        description->componentManufacturer != kAudioUnitManufacturer_Apple) {
      return nullptr;
    }
    return reinterpret_cast<AudioComponent>(&fake.componentToken);
  }

  static OSStatus instanceNew(void *context, AudioComponent component,
                              AudioComponentInstance *instance) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::New);
    if (result == noErr && component != nullptr && instance != nullptr) {
      *instance = reinterpret_cast<AudioComponentInstance>(&fake.unitToken);
    }
    return result;
  }

  static OSStatus instanceDispose(void *context,
                                  AudioComponentInstance instance) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::Dispose);
    if (result == noErr &&
        instance != reinterpret_cast<AudioComponentInstance>(
                        &fake.unitToken)) {
      return kAudio_ParamError;
    }
    return result;
  }

  static OSStatus setProperty(void *context, AudioUnit,
                              AudioUnitPropertyID property,
                              AudioUnitScope scope,
                              AudioUnitElement element, const void *data,
                              UInt32 dataSize) {
    FakeAudioUnit &fake = self(context);
    if (element != 0) {
      return kAudio_ParamError;
    }
    if (property == kAudioOutputUnitProperty_CurrentDevice &&
        scope == kAudioUnitScope_Global) {
      if (fake.subtype != kAudioUnitSubType_HALOutput || fake.bindFails ||
          data == nullptr || dataSize != sizeof(AudioDeviceID)) {
        return kAudioUnitErr_InvalidProperty;
      }
      fake.boundDevice = *static_cast<const AudioDeviceID *>(data);
      return noErr;
    }
    if (property == kAudioUnitProperty_MaximumFramesPerSlice &&
        scope == kAudioUnitScope_Global) {
      const OSStatus result = fake.status(Call::SetMaximumFrames);
      if (result == noErr && data != nullptr &&
          dataSize == sizeof(std::uint32_t)) {
        fake.maximumFrames = *static_cast<const std::uint32_t *>(data);
      }
      return result;
    }
    if (property == kAudioDevicePropertyBufferFrameSize &&
        scope == kAudioUnitScope_Global) {
      if (!fake.deviceBufferFramesSupported) {
        return kAudioUnitErr_InvalidProperty;
      }
      if (data == nullptr || dataSize != sizeof(std::uint32_t)) {
        return kAudio_ParamError;
      }
      fake.requestedDeviceBufferFrames =
          *static_cast<const std::uint32_t *>(data);
      fake.deviceBufferFrames = fake.deviceBufferFramesClamp != 0
                                    ? fake.deviceBufferFramesClamp
                                    : fake.requestedDeviceBufferFrames;
      return noErr;
    }
    if (property == kAudioUnitProperty_StreamFormat &&
        scope == kAudioUnitScope_Input) {
      const OSStatus result = fake.status(Call::SetClientFormat);
      if (result == noErr && data != nullptr &&
          dataSize == sizeof(AudioStreamBasicDescription)) {
        fake.clientFormat =
            *static_cast<const AudioStreamBasicDescription *>(data);
      }
      return result;
    }
    if (property == kAudioUnitProperty_SetRenderCallback &&
        scope == kAudioUnitScope_Input && data != nullptr &&
        dataSize == sizeof(AURenderCallbackStruct)) {
      const auto &installed =
          *static_cast<const AURenderCallbackStruct *>(data);
      const bool detach = installed.inputProc == nullptr;
      const OSStatus result = fake.status(
          detach ? Call::DetachCallback : Call::AttachCallback);
      if (result == noErr) {
        fake.callbackAttached = !detach;
        fake.callback = installed.inputProc;
        fake.callbackContext = installed.inputProcRefCon;
      }
      return result;
    }
    return kAudioUnitErr_InvalidProperty;
  }

  static OSStatus getProperty(void *context, AudioUnit,
                              AudioUnitPropertyID property,
                              AudioUnitScope scope,
                              AudioUnitElement element, void *data,
                              UInt32 *dataSize) {
    FakeAudioUnit &fake = self(context);
    if (element != 0 || data == nullptr || dataSize == nullptr) {
      return kAudio_ParamError;
    }
    if (property == kAudioUnitProperty_StreamFormat &&
        scope == kAudioUnitScope_Output) {
      const OSStatus result = fake.status(Call::GetDeviceFormat);
      if (result == noErr &&
          *dataSize >= sizeof(AudioStreamBasicDescription)) {
        auto format = AudioStreamBasicDescription{};
        format.mSampleRate = fake.deviceRate;
        *static_cast<AudioStreamBasicDescription *>(data) = format;
        *dataSize = sizeof(format);
      }
      return result;
    }
    if (property == kAudioUnitProperty_MaximumFramesPerSlice &&
        scope == kAudioUnitScope_Global) {
      const OSStatus result = fake.status(Call::GetMaximumFrames);
      if (result == noErr && *dataSize >= sizeof(std::uint32_t)) {
        *static_cast<std::uint32_t *>(data) = fake.maximumFrames;
        *dataSize = sizeof(std::uint32_t);
      }
      return result;
    }
    if (property == kAudioDevicePropertyBufferFrameSize &&
        scope == kAudioUnitScope_Global) {
      if (!fake.deviceBufferFramesSupported) {
        return kAudioUnitErr_InvalidProperty;
      }
      if (*dataSize < sizeof(std::uint32_t)) {
        return kAudio_ParamError;
      }
      *static_cast<std::uint32_t *>(data) = fake.deviceBufferFrames;
      *dataSize = sizeof(std::uint32_t);
      return noErr;
    }
    if (property == kAudioUnitProperty_StreamFormat &&
        scope == kAudioUnitScope_Input) {
      const OSStatus result = fake.status(Call::GetClientFormat);
      if (result == noErr &&
          *dataSize >= sizeof(AudioStreamBasicDescription)) {
        *static_cast<AudioStreamBasicDescription *>(data) =
            fake.clientFormat;
        *dataSize = sizeof(AudioStreamBasicDescription);
      }
      return result;
    }
    if (property == kAudioUnitProperty_Latency &&
        scope == kAudioUnitScope_Global) {
      if (!fake.latencySupported || !fake.initialized) {
        return kAudioUnitErr_InvalidProperty;
      }
      if (*dataSize < sizeof(Float64)) {
        return kAudio_ParamError;
      }
      *static_cast<Float64 *>(data) = fake.latencySeconds;
      *dataSize = sizeof(Float64);
      return noErr;
    }
    return kAudioUnitErr_InvalidProperty;
  }

  static OSStatus initialize(void *context, AudioUnit) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::Initialize);
    if (result == noErr) {
      fake.initialized = true;
    }
    return result;
  }

  static OSStatus uninitialize(void *context, AudioUnit) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::Uninitialize);
    if (fake.invokeDuringUninitialize && fake.callback != nullptr) {
      fake.invokeDuringUninitialize = false;
      std::array<float, 16> samples{};
      samples.fill(8.0F);
      AudioTimeStamp timestamp{};
      timestamp.mHostTime = 200;
      timestamp.mFlags = kAudioTimeStampHostTimeValid;
      fake.uninitializeCallbackStatus = fake.invoke(
          timestamp, 8, samples.data(), sizeof(samples));
      fake.uninitializeCallbackSilenced = std::all_of(
          samples.begin(), samples.end(),
          [](float sample) { return sample == 0.0F; });
    }
    if (result == noErr) {
      fake.initialized = false;
    }
    return result;
  }

  static OSStatus start(void *context, AudioUnit) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::Start);
    if (fake.invokeDuringStart && fake.callback != nullptr) {
      std::array<float, 16> samples{};
      samples.fill(8.0F);
      AudioBufferList list{};
      list.mNumberBuffers = 1;
      list.mBuffers[0].mNumberChannels = 2;
      list.mBuffers[0].mDataByteSize = sizeof(samples);
      list.mBuffers[0].mData = samples.data();
      AudioTimeStamp timestamp{};
      timestamp.mHostTime = 100;
      timestamp.mFlags = kAudioTimeStampHostTimeValid;
      AudioUnitRenderActionFlags flags = 0;
      static_cast<void>(fake.callback(fake.callbackContext, &flags,
                                      &timestamp, 0, 8, &list));
    }
    if (fake.changeRateDuringStart) {
      fake.changeRateDuringStart = false;
      fake.changeDeviceRate(44100.0);
    }
    if (result == noErr) {
      fake.started = true;
    }
    return result;
  }

  static OSStatus stop(void *context, AudioUnit) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::Stop);
    if (result == noErr) {
      fake.started = false;
    }
    return result;
  }

  static OSStatus addPropertyListener(
      void *context, AudioUnit, AudioUnitPropertyID property,
      AudioUnitPropertyListenerProc listener, void *listenerContext) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::AddDeviceListener);
    if (result == noErr && property == kAudioUnitProperty_StreamFormat &&
        listener != nullptr) {
      fake.listenerAttached = true;
      fake.listener = listener;
      fake.listenerContext = listenerContext;
    }
    return result;
  }

  static OSStatus removePropertyListener(
      void *context, AudioUnit, AudioUnitPropertyID property,
      AudioUnitPropertyListenerProc listener, void *listenerContext) {
    FakeAudioUnit &fake = self(context);
    const OSStatus result = fake.status(Call::RemoveDeviceListener);
    if (result == noErr && property == kAudioUnitProperty_StreamFormat &&
        listener == fake.listener && listenerContext == fake.listenerContext) {
      fake.listenerAttached = false;
      fake.listener = nullptr;
      fake.listenerContext = nullptr;
    }
    return result;
  }

  void changeDeviceRate(double rate) noexcept {
    deviceRate = rate;
    republishDeviceFormat();
  }

  // The notification the HAL posts without changing anything: the built-in
  // speaker re-publishing its format a couple of seconds after first audio,
  // or another client moving the device-global IO buffer size.
  void republishDeviceFormat() noexcept {
    if (listenerAttached && listener != nullptr) {
      listener(listenerContext, reinterpret_cast<AudioUnit>(&unitToken),
               kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0);
    }
  }

  static Float64 hostClockFrequency(void *context) {
    FakeAudioUnit &fake = self(context);
    fake.record(Call::HostFrequency);
    return fake.hostFrequency;
  }

  [[nodiscard]] NativeAudioUnitCallTable table() noexcept {
    return {this,
            &findNext,
            &instanceNew,
            &instanceDispose,
            &setProperty,
            &getProperty,
            &initialize,
            &uninitialize,
            &start,
            &stop,
            &addPropertyListener,
            &removePropertyListener,
            &hostClockFrequency};
  }

  [[nodiscard]] OSStatus invoke(AudioTimeStamp timestamp,
                                std::uint32_t frames, float *samples,
                                std::uint32_t byteSize,
                                std::uint32_t channels = 2,
                                std::uint32_t buffers = 1,
                                std::uint32_t bus = 0) const noexcept {
    if (callback == nullptr) {
      return kAudio_ParamError;
    }
    AudioBufferList list{};
    list.mNumberBuffers = buffers;
    list.mBuffers[0].mNumberChannels = channels;
    list.mBuffers[0].mDataByteSize = byteSize;
    list.mBuffers[0].mData = samples;
    AudioUnitRenderActionFlags flags = 0;
    return callback(callbackContext, &flags, &timestamp, bus, frames,
                    buffers == 0 ? nullptr : &list);
  }
};

struct WakeCounter {
  std::atomic<bool> pending{false};
  std::atomic<std::uint64_t> videoDueHostTicks{0};
  std::atomic<std::uint64_t> calls{0};
  std::atomic<std::uint64_t> orderingViolations{0};
  std::atomic<bool> block{false};
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  NativeAudioOutput *output{nullptr};

  static void signal(void *context) noexcept {
    auto &wake = *static_cast<WakeCounter *>(context);
    wake.calls.fetch_add(1, std::memory_order_relaxed);
    if (wake.output != nullptr) {
      const NativeAudioOutputFacts facts = wake.output->facts();
      if (facts.callbackEntries != 0 || facts.admittedCallbacks != 0) {
        wake.orderingViolations.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (wake.block.load(std::memory_order_acquire)) {
      wake.entered.store(true, std::memory_order_release);
      while (!wake.release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    }
  }

  [[nodiscard]] NativeAudioOutputWakeSeam seam() noexcept {
    return {&pending, &signal, this, &videoDueHostTicks};
  }

  void clear() noexcept { pending.store(false, std::memory_order_release); }
};

struct Fixture {
  std::uint64_t hostFrequency{kHostTicksPerSecond};
  FakeHostClock host;
  // Heap-backed. One ring is half a megabyte of PCM payload -- the capacity
  // the maximum playback rate needs -- and several of these fixtures are live
  // in one stack frame, which overflows the 8 MiB main-thread stack outright.
  std::unique_ptr<NativePcmRing> ringStorage{
      std::make_unique<NativePcmRing>(1)};
  NativePcmRing &ring{*ringStorage};
  NativeMediaClock clock;
  NativeAudioRenderCore core;
  FakeAudioUnit fake;
  WakeCounter wake;
  std::shared_ptr<NativeAudioOutput> output;
  bool anchored{false};

  explicit Fixture(std::uint64_t frequency = kHostTicksPerSecond,
                   MediaTime initialPosition = {0, 1})
      : hostFrequency(frequency), clock(host.seam(frequency)),
        core(ring, clock, frequency) {
    fake.hostFrequency = static_cast<double>(frequency);
    anchored = clock.anchor(1, initialPosition, {}, false);
    output = NativeAudioOutput::create(core, fake.table(), wake.seam());
    wake.output = output.get();
  }

  ~Fixture() { cleanup(); }

  [[nodiscard]] NativeAudioOutputConfiguration configuration(
      std::uint32_t sampleRate = kSampleRate,
      std::uint64_t frameCursor = 0) const noexcept {
    const std::uint64_t divisor = std::gcd(
        frameCursor, static_cast<std::uint64_t>(sampleRate));
    const MediaTime paused{
        static_cast<std::int64_t>(frameCursor / divisor),
        static_cast<std::int32_t>(
            static_cast<std::uint64_t>(sampleRate) / divisor)};
    return {1, frameCursor, {0, 1}, hostFrequency, sampleRate, paused};
  }

  [[nodiscard]] bool configure() {
    return anchored && output &&
           output->configure(configuration()) ==
               NativeAudioOutputProgress::Done;
  }

  [[nodiscard]] bool start() {
    core.setPaused(false);
    return configure() &&
           output->start() == NativeAudioOutputProgress::Done;
  }

  void cleanup() noexcept {
    fake.failAt = Call::None;
    fake.throwAt = Call::None;
    for (unsigned attempt = 0; output && attempt != 4; ++attempt) {
      if (output->close() == NativeAudioOutputProgress::Done) {
        break;
      }
    }
    output.reset();
    std::shared_ptr<NativeAudioOutput> recovered =
        NativeAudioOutput::recoverQuarantined();
    for (unsigned attempt = 0; recovered && attempt != 4; ++attempt) {
      if (recovered->close() == NativeAudioOutputProgress::Done) {
        break;
      }
    }
  }
};

[[nodiscard]] bool publishConstant(NativePcmRing &ring,
                                   std::size_t frames,
                                   float value = 1.0F, std::uint64_t generation = 1) noexcept {
  std::array<float, NativePcmRing::kSamplesPerSlab> samples{};
  std::fill_n(samples.begin(), frames * NativePcmRing::kChannels, value);
  return ring.publish(
             generation, std::span<const float>(samples).first(
                    frames * NativePcmRing::kChannels),
             frames) == NativePcmRing::PublishResult::Published;
}

[[nodiscard]] AudioTimeStamp hostTimestamp(
    std::uint64_t hostTicks) noexcept {
  AudioTimeStamp timestamp{};
  timestamp.mHostTime = hostTicks;
  timestamp.mFlags = kAudioTimeStampHostTimeValid;
  return timestamp;
}

[[nodiscard]] AudioTimeStamp sampleTimestamp(
    std::uint64_t hostTicks, double sampleTime,
    double rateScalar = 1.0) noexcept {
  AudioTimeStamp timestamp{};
  timestamp.mHostTime = hostTicks;
  timestamp.mSampleTime = sampleTime;
  timestamp.mRateScalar = rateScalar;
  timestamp.mFlags = kAudioTimeStampHostTimeValid |
                     kAudioTimeStampSampleTimeValid |
                     kAudioTimeStampRateScalarValid;
  return timestamp;
}

struct BlockingHook {
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};

  static void run(void *context) noexcept {
    auto &hook = *static_cast<BlockingHook *>(context);
    hook.entered.store(true, std::memory_order_release);
    while (!hook.release.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }
};

}  // namespace
