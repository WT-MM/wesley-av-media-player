#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <utility>

namespace wam {

// How long a job waits for a service or tool that shows no sign of work before
// it gives up. Measured on an M3 Max at loads of 100 to 175: Apple Speech was
// silent for up to 11 s as it was prepared and 3.4 s in half an hour of sound,
// and Whisper on the CPU had 9 s of CPU time in every 10. Not measured for
// Apple Translation, which is asked a second time.
inline constexpr std::chrono::milliseconds kCaptionPatience = std::chrono::minutes(2);
// A download can stand still for longer. Not measured.
inline constexpr std::chrono::milliseconds kDownloadPatience = std::chrono::minutes(10);
// After it was told to stop, which Apple Speech answered within 20 ms at a load
// of 350. A window that closes may wait for it.
inline constexpr std::chrono::milliseconds kCancelPatience = std::chrono::seconds(2);
// over() is asked many times a second. After a longer gap the computer slept, or
// WAM itself was paused, as macOS does when memory runs out. That does not count.
inline constexpr std::chrono::seconds kUnwatched{3};

#if defined(WAM_NATIVE_TEST_SEAMS)
namespace detail {
// Added to the clock below, so a test can let the time run out after a known
// event instead of racing a real child's startup.
inline std::atomic<std::int64_t> captionWatchdogClockSkewMs{0};
} // namespace detail
#endif

// Over once nothing has progressed for `limit`; never with a limit of 0. One
// thread waits; progress() may come from any.
class Patience {
public:
  using Clock = std::chrono::steady_clock;
  Patience(std::chrono::milliseconds limit) { begin(limit); }
  void begin(std::chrono::milliseconds limit) noexcept {
    limit_ = limit;
    checked_ = Clock::now();
    progress();
  }
  void progress() noexcept { last_ = now(); }
  [[nodiscard]] bool over() noexcept {
    const auto time = Clock::now();
    if (const auto gap = time - std::exchange(checked_, time); gap > kUnwatched)
      last_ = last_.load() + gap;
    return limit_ > std::chrono::milliseconds(0) && now() - last_.load() >= limit_;
  }

private:
  static Clock::duration now() noexcept {
    auto time = Clock::now().time_since_epoch();
#if defined(WAM_NATIVE_TEST_SEAMS)
    time += std::chrono::milliseconds(detail::captionWatchdogClockSkewMs.load());
#endif
    return time;
  }
  std::chrono::milliseconds limit_{};
  Clock::time_point checked_{};
  std::atomic<Clock::duration> last_{};
};

} // namespace wam
