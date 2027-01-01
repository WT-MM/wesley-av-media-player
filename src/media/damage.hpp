#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

// What a viewer may miss of a damaged film. Short damage is a short still with
// the sound going on, or a short silence; a film that is damaged throughout is
// for a player that shows something of every picture.
namespace wam::media {

// Times and lengths are seconds of film. One credit is for one track.
class DamageCredit {
 public:
  // A still lasts until the next key frame, and broadcasts and streams mostly
  // have one every half second to two seconds. Files with one every ten seconds
  // are left after three.
  static constexpr double kFull{3.0};
  // What plays gives a tenth of its length back. A film that stands still for
  // more than a tenth of the time is worse than one with torn pictures: with a
  // loss every ten seconds and stills of 0.8 s it stays here; with one every
  // five seconds it is left after about half a minute.
  static constexpr double kReturned{0.1};

  void played(double seconds) noexcept {
    left_ = std::min(kFull, left_ + std::max(0.0, seconds) * kReturned);
  }
  void missed(double seconds) noexcept { left_ -= std::max(0.0, seconds); }
  [[nodiscard]] bool allows(double seconds) const noexcept { return seconds <= left_; }

 private:
  double left_{kFull};
};

// The pictures of one decoder. After a refusal the last good picture stays until
// the next key frame: nothing between them can be relied on.
//
// A decoder may answer late. `leavesOut` and `tries` go with the pictures that
// it is given, `show` and `drop` with its answers, each in the order of decoding.
class PictureDamage {
 public:
  // A new generation, as after a seek: full credit, and nothing to wait for.
  void restart() noexcept {
    const Totals totals = totals_;
    const bool proven = proven_;
    *this = {};
    totals_ = totals;
    proven_ = proven;
  }

  [[nodiscard]] bool waiting() const noexcept { return waiting_; }

  // Whether a picture is left out without asking the decoder: while a key frame
  // is waited for, and behind one the pictures that are shown before it, which
  // need what was lost.
  [[nodiscard]] bool leavesOut(double begin, bool key) const noexcept {
    if (key) return false;
    return triedAt_ ? waiting_ && begin < *triedAt_ : unusable(begin, key);
  }
  // A key frame is given to the decoder. What follows it goes too, without
  // waiting for the answer: a decoder may keep one picture until it has more.
  void tries(double begin) noexcept { triedAt_ = begin; }

  // A picture is missing that those up to the next key frame may need.
  void lose() noexcept { waiting_ = proven_; }

  // A picture that was refused or left out. False if the film should be left:
  // the credit is used up, or this decoder never showed a picture of it and may
  // just be the wrong one.
  [[nodiscard]] bool drop(double begin, double end, bool key) noexcept {
    if (!proven_) return false;
    ++totals_.pictures;
    if (key) triedAt_.reset();
    if (begin < startedAt_) return true;
    waiting_ = true;
    if (shownUntil_ == kNever) shownUntil_ = begin;
    return credit_.allows(end - shownUntil_);
  }

  // Whether a picture cannot be right although the decoder gave it: it was on its
  // way when the one that it needs was refused.
  [[nodiscard]] bool unusable(double begin, bool key) const noexcept {
    return !key && (waiting_ || begin < startedAt_);
  }

  // A picture that was decoded and is not `unusable`. False as above: a source
  // may leave out what it cannot read, and then a still is known by its end.
  [[nodiscard]] bool show(double begin, double end, bool key) noexcept {
    proven_ = true;
    if (waiting_ && key) {
      const double still = shownUntil_ == kNever ? 0 : std::max(0.0, begin - shownUntil_);
      credit_.missed(still);
      totals_.seconds += still;
    } else {
      credit_.played(end - begin);
    }
    if (key) {
      startedAt_ = std::exchange(waiting_, false) ? begin : kNever;
      triedAt_.reset();
    }
    shownUntil_ = std::max(shownUntil_, end);
    return credit_.allows(0);
  }

  struct Totals {
    std::uint64_t pictures{0};  // that were dropped
    double seconds{0};          // of stills
  };
  [[nodiscard]] const Totals& totals() const noexcept { return totals_; }

 private:
  static constexpr double kNever{-std::numeric_limits<double>::infinity()};

  DamageCredit credit_;
  Totals totals_;
  double shownUntil_{kNever};
  // The key frame that ended a still, until the next one.
  double startedAt_{kNever};
  // A key frame that there is no answer for yet.
  std::optional<double> triedAt_;
  bool proven_{false};
  bool waiting_{false};
};

}  // namespace wam::media
