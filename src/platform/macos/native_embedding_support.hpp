#pragma once
#include "native_concurrency_limits.hpp"
#include "media/native_display_geometry.hpp"

#include <cstdint>

namespace wam::macos {
// Host policy calls require the main thread and expose no native graph ownership.
struct NativeEmbeddingSupport {
  static constexpr auto maximumWindows = kMaximumConcurrentPlayerWindows;
  static void setTestMuted(bool) noexcept;
  static void setTestNoVideoHardware(bool) noexcept;
  struct SoftwareWorkers { unsigned active{}, pending{}, peak{}; std::uint64_t bytes{}; };
  static SoftwareWorkers softwareWorkers() noexcept;
  // Terminal host barrier, after every playback/window owner is destroyed.
  // Ordinary closes remain asynchronous; this does not pump the main queue.
  static void drainRetirementsForProcessExit() noexcept;
  static bool testMuted() noexcept;
  static bool supportsAv1() noexcept;
  static bool supportsVp9() noexcept;
  static bool layerRouteSelected() noexcept;
  static bool layerActive() noexcept;
  static void setVividBoost(void* window, double) noexcept;
  // The output device the native audio route binds new sessions to
  // (an AudioDeviceID; 0 is the system default). native_audio_output.hpp.
  static void setAudioOutputDevice(std::uint32_t device) noexcept;
  static std::uint32_t audioOutputDevice() noexcept;
  static void setUserVideoTransform(void* window, int degrees, bool flipHorizontal, bool flipVertical) noexcept;
  static int appliedVideoTurn(void* window) noexcept;
  static double vividBoost(void* window) noexcept;
  static double appliedVividBoost(void* window) noexcept;
  static media::MediaDisplayProjection displayGeometry(void* window) noexcept;
  // The first VTDecompressionSession and the first default-output AudioUnit a
  // process creates each pay a one-time system cost -- the decoder XPC service
  // connection and codec plugin load (~70-90 ms), and the audio HAL client
  // (~45-55 ms) -- that the second creation does not (~1 ms each, measured on
  // M-series macOS 26). A launch with media spends that on the open's critical
  // path, after QML has loaded. prewarmMediaServices() pays it instead on two
  // background queues while Qt initializes: it creates and immediately discards
  // a 64x64 H.264 decoder session (which also warms HEVC: the service is
  // shared) and an initialized, never-started output unit. Nothing is decoded
  // and no audio is produced.
  //
  // Idempotent; call when a launch is known to carry media. On by default only
  // with WAM_SCENEGRAPH_API=metal, where it moves first frame (measured); under
  // OpenGL Qt's main-thread GL initialization hides it. WAM_MEDIA_PREWARM=1/0
  // forces it on/off.
  static void prewarmMediaServices() noexcept;
  // Waits (bounded) for a started warm-up to finish, so no system call is in
  // flight while the process tears down. No-op if none was started.
  static void finishMediaServicePrewarm() noexcept;
};
}
