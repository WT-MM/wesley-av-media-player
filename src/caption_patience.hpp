#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#ifdef __APPLE__
#include <time.h>
#endif

namespace wam {

// How long a job waits for a service or tool that shows no sign of work before
// it gives up. Measured on an M3 Max at loads of 100 to 175: Apple Speech was
// silent for up to 11 s as it was prepared and 3.4 s in half an hour of sound,
// and Whisper on the CPU had 9 s of CPU time in every 10. Not measured for
// Apple Translation, which is asked a second time.
inline constexpr std::chrono::milliseconds kCaptionPatience = std::chrono::minutes(2);
// A download can stand still for longer. Not measured.
inline constexpr std::chrono::milliseconds kDownloadPatience = std::chrono::minutes(10);
// After it was told to stop.
inline constexpr std::chrono::milliseconds kCancelPatience = std::chrono::seconds(10);

#if defined(WAM_NATIVE_TEST_SEAMS)
namespace detail {
// Added to the clock below, so a test can let the time run out after a known
// event instead of racing a real child's startup.
inline std::atomic<std::int64_t> captionWatchdogClockSkewMs{0};
} // namespace detail
#endif

// Time this computer has been awake. On a Mac steady_clock also counts sleep,
// and a transcriber that slept along with it is not stalled.
inline std::chrono::nanoseconds watchdogNow() {
#ifdef __APPLE__
  std::chrono::nanoseconds now(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
#else
  std::chrono::nanoseconds now = std::chrono::steady_clock::now().time_since_epoch();
#endif
#if defined(WAM_NATIVE_TEST_SEAMS)
  now += std::chrono::milliseconds(detail::captionWatchdogClockSkewMs.load());
#endif
  return now;
}

// Over once nothing has progressed for `limit`; never with a limit of 0.
class Patience {
public:
  Patience(std::chrono::milliseconds limit) : limit_(limit) {}
  void progress() noexcept { last_ = watchdogNow().count(); }
  void progress(std::chrono::milliseconds limit) noexcept { limit_ = limit; progress(); }
  [[nodiscard]] bool over() const noexcept {
    const auto limit = limit_.load();
    return limit > std::chrono::milliseconds(0) &&
           watchdogNow() - std::chrono::nanoseconds(last_) >= limit;
  }

private:
  std::atomic<std::chrono::milliseconds> limit_;
  std::atomic<std::int64_t> last_{watchdogNow().count()};
};

} // namespace wam
