#pragma once

#include <optional>
#include <string_view>

// Pure transport arithmetic behind Go to Time, the A-B loop and subtitle
// delay. No Qt: unit-tested in tests/transport_math_test.cpp.
namespace wam::qt::transport {

// --- Go to Time -------------------------------------------------------------

// The largest time the field accepts, so a typo cannot overflow anything.
inline constexpr double kMaximumTimecodeSeconds{1.0e7};

// "1:02:03.5", "2:03", "93", "93.25" -> seconds. Surrounding whitespace is
// ignored. At most three fields (h:m:s); every field but the last is whole;
// only the last may carry a fraction (with '.' or ','); a field after the
// first must be below 60. Anything else -- empty, negative, letters, "1::2",
// "1:60" -- is std::nullopt.
[[nodiscard]] std::optional<double> parseTimecode(std::string_view text) noexcept;

// --- A-B loop ---------------------------------------------------------------

// The shortest loop the A-B commands will set.
inline constexpr double kMinimumLoopSeconds{0.1};

struct AbLoop {
  // -1 while unset. A set loop always has 0 <= a < b, b - a >= minimum.
  double a{-1.0};
  double b{-1.0};
  [[nodiscard]] bool hasStart() const noexcept { return a >= 0.0; }
  [[nodiscard]] bool active() const noexcept { return a >= 0.0 && b > a; }
};

// One press of "Set Loop Start/End" at `position`: no loop -> A here; A set
// -> B here (a B before A swaps the two); a full loop -> cleared. A B closer
// than kMinimumLoopSeconds to A is refused: the loop is returned unchanged
// (still A only), and the caller says so.
[[nodiscard]] AbLoop cycleAbLoop(AbLoop loop, double position) noexcept;

// The loop [a, b], cut to a file of `duration` seconds (0: not known yet).
// std::nullopt when less than kMinimumLoopSeconds of it is left.
[[nodiscard]] std::optional<AbLoop> fitLoop(double a, double b, double duration) noexcept;

// "Loop From Here" (the start) and "Loop To Here" (the end): the named point
// is always `position`. The other one stays while it is on its own side of
// it; otherwise a start falls back to the beginning of the file, and an end
// is unset. With only a start set, an end is cycleAbLoop's second press, so
// one before the start swaps the two. std::nullopt (change nothing) when the
// loop would be shorter than kMinimumLoopSeconds.
[[nodiscard]] std::optional<AbLoop> setLoopPoint(AbLoop loop, bool end, double position) noexcept;

// Whether the playhead moving from `previous` to `position` reached B by
// playing and must wrap to A. True only for an active loop, `previous` inside
// [a, b), `position` at or past b, and a forward step no longer than
// `maximumStep` (natural playback). A manual seek -- a longer jump, or one
// starting outside the loop -- never wraps and never clears the loop (mpv's
// rule): seek back inside and it loops again.
[[nodiscard]] bool abLoopShouldWrap(AbLoop loop, double previous,
                                    double position,
                                    double maximumStep) noexcept;

// --- Subtitle delay ----------------------------------------------------------

inline constexpr double kMaximumSubtitleDelaySeconds{60.0};
inline constexpr double kSubtitleDelayStepSeconds{0.1};

// Clamped to +-kMaximumSubtitleDelaySeconds and snapped to whole
// milliseconds, so repeated 0.1 s steps never drift (0.1 * 3 != 0.3).
[[nodiscard]] double clampSubtitleDelay(double seconds) noexcept;

}  // namespace wam::qt::transport
