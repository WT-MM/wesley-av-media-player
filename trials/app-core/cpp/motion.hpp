// Where playback is, where it is going, and whether it wants to run.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

#include "messages.hpp"

namespace app_core {

// A time that playback can go to: a number, and not before the start.
class Place {
 public:
  constexpr Place() = default;
  // The only way in for a time from outside. None if it is no number.
  [[nodiscard]] static std::optional<Place> from(double seconds) {
    if (!std::isfinite(seconds)) return std::nullopt;
    return Place(seconds > 0 ? seconds : 0);
  }
  constexpr operator double() const { return seconds_; }  // NOLINT: it is one
  // Brought into a file that ends there; 0 means that nobody knows the end.
  [[nodiscard]] Place within(Place end) const { return end > 0 && seconds_ > end ? end : *this; }

 private:
  constexpr explicit Place(double seconds) : seconds_(seconds) {}
  double seconds_{0};
};

// Any other number from outside, brought into its bounds.
[[nodiscard]] inline std::optional<double> within(double x, double low, double high) {
  if (!std::isfinite(x)) return std::nullopt;
  return std::clamp(x, low, high);
}

// Sessions, seeks, jobs, tracks and wishes are counted together: no number comes twice.
class Numbers {
 public:
  Numbers() = default;
  Numbers(const Numbers&) = delete;
  Numbers& operator=(const Numbers&) = delete;
  [[nodiscard]] std::uint64_t next() { return ++last_; }

 private:
  std::uint64_t last_{0};
};

// What an engine was given and has answered. Another one starts with nothing, and gets it all.
struct Live {
  std::uint64_t go{0}, seek{0};  // the wish of the last move, and its number on the way to the engine
  std::uint64_t drag{0};         // the wish of the last drag it was asked to draw
  std::optional<std::uint64_t> preview{};  // the one it owes
  std::optional<std::uint64_t> audio{};    // the wish for a track that it answered last, if it was given no other since
};

class Motion {
 public:
  // Over: it ran to the end. OverForList: and only a folder's list that is due kept the
  // queue from going on (rule 46).
  enum class Play : std::uint8_t { On, Off, Over, OverForList };
  // Whether the engine ran to its end and has not moved since. Due: the end still has to
  // count, once no move and no finger is on.
  enum class Stand : std::uint8_t { No, Due, Counted };

  explicit Motion(Place at = {}) : heard(at) {}

  Play play{Play::On};
  Place heard;     // what the engine said last,
  double left{0};  // and for how long that picture goes on
  Stand stand{Stand::No};
  Place last{};    // the last picture before it stood at its end: the sound may be longer

  [[nodiscard]] bool isOn() const { return play == Play::On; }
  [[nodiscard]] bool isOver() const { return play == Play::Over || play == Play::OverForList; }
  [[nodiscard]] bool isDragged() const { return drag_.has_value(); }
  // Nothing is under way: what the engine says is where playback is.
  [[nodiscard]] bool isSteady() const { return !go_ && !drag_; }
  [[nodiscard]] Place here() const { return drag_ ? drag_->to : rest(); }

  void seek(Place to, Numbers& numbers) { setOff(to, 0, numbers); }
  void step(std::int32_t direction, Numbers& numbers) { setOff(rest(), direction, numbers); }
  void pause() { play = isOver() ? Play::Over : Play::Off; }
  void dragTo(Place to, Numbers& numbers) {
    if (drag_ && drag_->to == to) return;
    drag_ = Drag{to, numbers.next()};
    if (isOver()) play = Play::Over;
  }
  void callOff() { drag_.reset(); }

  // A new session starts where the file is, or would be without a finger on it, for that may
  // still be called off. It is a move like any other, and `Opened` answers it.
  [[nodiscard]] Place start(Numbers& numbers) {
    go_ = Go{rest(), 0, numbers.next()};
    return go_->to;
  }
  // Whether the session started where the file ought to be by now.
  [[nodiscard]] bool started(Place at) {
    if (!go_ || go_->to != at) return false;
    go_.reset();
    return true;
  }
  // Back to the start by itself, whatever a finger does meanwhile.
  void startOver(Numbers& numbers) { go_ = Go{Place(), 0, numbers.next()}; }
  // The answer to a seek or step. Only the newest ends the wait.
  void answered(const Live& by, std::uint64_t seek) {
    if (go_ && go_->wish == by.go && seek == by.seek) go_.reset();
  }
  // Another engine was given nothing, and a step would begin in another place.
  void takenOver() { if (go_) go_->step = 0; }
  // The end of the file is known, or another one than before: nothing is beyond it. A finger
  // that was has moved, and wants its picture.
  void cut(Place end, Numbers& numbers) {
    heard = heard.within(end);
    if (go_) go_->to = go_->to.within(end);
    if (drag_) dragTo(drag_->to.within(end), numbers);
  }

  // The move that this engine has not been given.
  [[nodiscard]] std::optional<Effect> moveDue(Live& live, std::uint64_t session, Numbers& numbers) const {
    if (!go_ || go_->wish == live.go) return std::nullopt;
    live.go = go_->wish;
    live.seek = numbers.next();
    if (go_->step != 0) return effect::Step{session, live.seek, go_->step};
    return effect::Seek{session, live.seek, go_->to};
  }
  // The picture for a drag: one at a time, the newest.
  [[nodiscard]] std::optional<Effect> previewDue(Live& live, std::uint64_t session, Numbers& numbers) const {
    if (!drag_ || live.preview || drag_->wish == live.drag) return std::nullopt;
    live.drag = drag_->wish;
    live.preview = numbers.next();
    return effect::Preview{session, *live.preview, drag_->to};
  }

 private:
  // The newest move, until it is answered. `to` is the place shown meanwhile: the target of a
  // seek, or where a step begins. step: 0 for a seek.
  struct Go { Place to; std::int32_t step; std::uint64_t wish; };
  // Where the pointer is.
  struct Drag { Place to; std::uint64_t wish; };

  // Where playback is once no finger is on it.
  [[nodiscard]] Place rest() const { return go_ ? go_->to : heard; }
  void setOff(Place to, std::int32_t step, Numbers& numbers) {
    go_ = Go{to, step, numbers.next()};
    drag_.reset();
    if (isOver()) play = Play::Off;
  }

  std::optional<Go> go_;
  std::optional<Drag> drag_;
};

}  // namespace app_core
