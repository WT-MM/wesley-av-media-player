#pragma once
#include "native_concurrency_limits.hpp"
#include "media/native_display_geometry.hpp"

#include <chrono>
#include <cstdint>

namespace wam::macos {
// Host policy calls require the main thread and expose no native graph ownership.
struct NativeEmbeddingSupport {
  static constexpr auto maximumWindows = kMaximumConcurrentPlayerWindows;
  static void setTestMuted(bool) noexcept;
  static void setTestNoVideoHardware(bool) noexcept;
  static void setTestPredatesMacOS14(bool) noexcept;
  struct SoftwareWorkers { unsigned active{}, pending{}, peak{}; std::uint64_t bytes{}; };
  static SoftwareWorkers softwareWorkers() noexcept;
  // Terminal host barrier, after every playback/window owner is destroyed.
  // Ordinary closes remain asynchronous; this does not pump the main queue.
  // False if one is still closing after `limit`: then only _Exit is safe.
  [[nodiscard]] static bool drainRetirementsForProcessExit(std::chrono::milliseconds limit) noexcept;
  static bool testMuted() noexcept;
  static bool supportsAv1() noexcept;
  static bool supportsVp9() noexcept;
  static void setVividBoost(void* window, double) noexcept;
  static void setUserVideoTransform(void* window, int degrees, bool flipHorizontal, bool flipVertical) noexcept;
  static int appliedVideoTurn(void* window) noexcept;
  static double vividBoost(void* window) noexcept;
  static double appliedVividBoost(void* window) noexcept;
  static media::MediaDisplayProjection displayGeometry(void* window) noexcept;
};
}
