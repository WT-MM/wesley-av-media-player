#include "qt/transport_math.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace wam::qt::transport {
namespace {

[[nodiscard]] bool isDigit(char c) noexcept { return c >= '0' && c <= '9'; }

// A whole field of 1..7 digits, or a final field with an optional fraction.
[[nodiscard]] std::optional<double> parseField(std::string_view field,
                                               bool allowFraction) noexcept {
  std::size_t i = 0;
  double value = 0.0;
  while (i < field.size() && isDigit(field[i])) {
    value = value * 10.0 + (field[i] - '0');
    ++i;
  }
  if (i == 0 || i > 7) return std::nullopt;
  if (i == field.size()) return value;
  if (!allowFraction || (field[i] != '.' && field[i] != ',') || i + 1 == field.size())
    return std::nullopt;
  double scale = 0.1;
  for (++i; i < field.size(); ++i) {
    if (!isDigit(field[i]) || scale < 1e-9) return std::nullopt;
    value += (field[i] - '0') * scale;
    scale /= 10.0;
  }
  return value;
}

}  // namespace

std::optional<double> parseTimecode(std::string_view text) noexcept {
  const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  while (!text.empty() && blank(text.front())) text.remove_prefix(1);
  while (!text.empty() && blank(text.back())) text.remove_suffix(1);
  if (text.empty()) return std::nullopt;

  std::string_view fields[3];
  int count = 0;
  for (;;) {
    const std::size_t colon = text.find(':');
    if (count == 3) return std::nullopt;
    fields[count++] = text.substr(0, colon);
    if (colon == std::string_view::npos) break;
    text.remove_prefix(colon + 1);
  }
  double total = 0.0;
  for (int k = 0; k < count; ++k) {
    const bool last = k == count - 1;
    const std::optional<double> value = parseField(fields[k], last);
    if (!value || (k > 0 && *value >= 60.0)) return std::nullopt;
    total = total * 60.0 + *value;
  }
  if (!std::isfinite(total) || total > kMaximumTimecodeSeconds) return std::nullopt;
  return total;
}

AbLoop cycleAbLoop(AbLoop loop, double position) noexcept {
  if (!std::isfinite(position) || position < 0.0) return loop;
  if (loop.active()) return AbLoop{};
  if (!loop.hasStart()) return AbLoop{position, -1.0};
  double a = loop.a;
  double b = position;
  if (b < a) std::swap(a, b);
  if (b - a < kMinimumLoopSeconds) return loop;
  return AbLoop{a, b};
}

std::optional<AbLoop> fitLoop(double a, double b, double duration) noexcept {
  if (!std::isfinite(a) || !std::isfinite(b)) return std::nullopt;
  a = std::max(0.0, a);
  if (duration > 0.0) b = std::min(b, duration);
  // A hair of tolerance, so that exactly the minimum passes whatever a is.
  if (b - a < kMinimumLoopSeconds - 1e-9) return std::nullopt;
  return AbLoop{a, b};
}

std::optional<AbLoop> setLoopPoint(AbLoop loop, bool end, double position) noexcept {
  if (!std::isfinite(position) || position < 0.0) return std::nullopt;
  if (!end) {
    if (loop.active() && position < loop.b) return fitLoop(position, loop.b, 0.0);
    return AbLoop{position, -1.0};
  }
  if (loop.hasStart() && !loop.active()) {
    const AbLoop set = cycleAbLoop(loop, position);
    return set.active() ? std::optional(set) : std::nullopt;
  }
  return fitLoop(loop.active() && position > loop.a ? loop.a : 0.0, position, 0.0);
}

bool abLoopShouldWrap(AbLoop loop, double previous, double position,
                      double maximumStep) noexcept {
  if (!loop.active() || !std::isfinite(previous) || !std::isfinite(position))
    return false;
  if (previous < loop.a || previous >= loop.b || position < loop.b) return false;
  return position - previous <= maximumStep;
}

double clampSubtitleDelay(double seconds) noexcept {
  if (!std::isfinite(seconds)) return 0.0;
  const double clamped = std::clamp(seconds, -kMaximumSubtitleDelaySeconds,
                                    kMaximumSubtitleDelaySeconds);
  return std::round(clamped * 1000.0) / 1000.0;
}

}  // namespace wam::qt::transport
