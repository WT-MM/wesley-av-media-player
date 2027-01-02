// A-B loops.
#pragma once

#include <algorithm>
#include <optional>
#include <utility>

#include "motion.hpp"

namespace app_core {

// A loop, or only its start as long as there is no `b`.
class Looping {
 public:
  explicit Looping(Place from) : a_(from) {}
  // At least 0.1 s long, or none; the last digits of a difference may be off.
  [[nodiscard]] static std::optional<Looping> between(Place a, Place b) {
    if (b - a < 0.1 - 1e-9) return std::nullopt;
    Looping both(a);
    both.b_ = b;
    return both;
  }
  [[nodiscard]] static std::optional<Looping> remembered(const Span& span) {
    const auto a = Place::from(span.a), b = Place::from(span.b);
    auto loop = a && b ? between(*a, *b) : std::nullopt;
    if (loop) loop->untold_ = true;
    return loop;
  }

  // What one end that is moved makes of a loop, or of none. None: too short.
  [[nodiscard]] static std::optional<Looping> starting(const std::optional<Looping>& loop, Place at) {
    return loop && loop->b_ && *loop->b_ > at ? between(at, *loop->b_) : Looping(at);
  }
  [[nodiscard]] static std::optional<Looping> ending(const std::optional<Looping>& loop, Place at) {
    if (loop && !loop->b_ && at < loop->a_) return between(at, loop->a_);
    return between(loop && (!loop->b_ || loop->a_ < at) ? loop->a_ : Place(), at);
  }

  [[nodiscard]] Place a() const { return a_; }
  [[nodiscard]] bool isWhole() const { return b_.has_value(); }
  [[nodiscard]] bool isAround(Place here) const { return b_ && here >= a_ && here < *b_; }

  // Where the end of the file, or Play at the end, goes back to.
  [[nodiscard]] std::optional<Place> takesBack(Place here, Place end) const {
    if (isAround(here) || (b_ && here >= a_ && isToEnd(end))) return a_;
    return std::nullopt;
  }
  // Where playback goes back to that ran from `heard` to `now`. A loop to the end waits for `Ended`.
  [[nodiscard]] std::optional<Place> turns(Place heard, Place now, double rate, Place end) const {
    if (isAround(heard) && now >= *b_ && now - heard <= std::max(1.0, rate) && !isToEnd(end)) return a_;
    return std::nullopt;
  }
  // True once: it was remembered, and playback is before its end.
  [[nodiscard]] bool isNews(Place heard) { return untold_ && heard < *b_ && std::exchange(untold_, false); }

  [[nodiscard]] Loop shown() const { return b_ ? Loop(loop::Between{a_, *b_}) : Loop(loop::From{a_}); }
  [[nodiscard]] std::optional<Span> span() const { return b_ ? std::optional(Span{a_, *b_}) : std::nullopt; }

 private:
  [[nodiscard]] bool isToEnd(Place end) const { return end > 0 && *b_ >= end - 0.05; }

  Place a_;
  std::optional<Place> b_;
  bool untold_{false};  // it was remembered, and nobody has been told of it yet
};

}  // namespace app_core
