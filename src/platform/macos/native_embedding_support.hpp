#pragma once
#include <CoreGraphics/CGColorSpace.h>
#include "native_concurrency_limits.hpp"
#include "media/native_display_geometry.hpp"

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
  // The nonlinear RGB space CoreMedia uses to display SDR Rec.709 video.
  [[nodiscard]] static CGColorSpaceRef copyVideo709ColorSpace() noexcept CF_RETURNS_RETAINED;
  static void setVividBoost(void* window, double) noexcept;
  static double vividBoost(void* window) noexcept;
  static double appliedVividBoost(void* window) noexcept;
  static media::MediaDisplayProjection displayGeometry(void* window) noexcept;
};
}
