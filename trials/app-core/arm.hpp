// One core behind the seam, and what every answer of it must obey whatever was
// sent: the order of effects, numbers used once, nothing for a session that is
// gone, and an engine that was told what the view shows.
#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <variant>

#include "../harness/harness.hpp"
#include "app_core.h"
#include "codec.hpp"

namespace app_core {

class Arm {
 public:
  explicit Arm(const std::string& path);
  decltype(&app_core_new) make;
  decltype(&app_core_send) send;
  decltype(&app_core_show) show;
  decltype(&app_core_free) free;
  // Only today's arm: the calls its engine got, and those that changed nothing.
  void (*calls)(std::uint64_t core, std::uint32_t* all, std::uint32_t* same);

 private:
  trial::Library library_;
};

class Core {
 public:
  // `watched` off: nobody checks, for measuring and for today's controller.
  explicit Core(const Arm& arm, bool watched = true);
  ~Core();
  Core(const Core&) = delete;
  Core& operator=(const Core&) = delete;

  const Effects& send(const Event& event);
  [[nodiscard]] const View& view() const { return view_; }
  [[nodiscard]] const Effects& said() const { return said_; }
  // The effect of this kind in the last answer, or null.
  template <class E> [[nodiscard]] const E* said() const {
    for (const Effect& each : said_)
      if (const E* found = std::get_if<E>(&each.value)) return found;
    return nullptr;
  }

  // The session that was asked for last, and what it was told.
  struct Told {
    std::uint64_t session{0};
    Source source;
    double at{0};
    Settings opened_with, settings;
    bool opened{false};
    Facts facts;
    std::uint32_t entry{0};
    std::uint64_t seek{0};     // waiting for its answer
    std::uint64_t preview{0};  // the same
    // The engine stands at the end since it said so. Due: that did not count yet.
    bool at_end{false}, end_due{false};
    std::optional<double> pictured;  // the last place a preview was asked for, in this drag
  };
  [[nodiscard]] const std::optional<Told>& told() const { return told_; }
  [[nodiscard]] bool dragging() const { return dragging_; }
  [[nodiscard]] std::uint64_t handle() const { return core_; }
  [[nodiscard]] double place() const { return owed_ ? *owed_ : told_ && !told_->opened ? told_->at : heard_; }

  // The first rule that was broken, and by which event. Empty so far.
  std::string broken;

 private:
  void note(const Event& event, const View& before);
  void judge(const Event& event, const std::optional<Told>& before);
  void fail(const std::string& what);

  const Arm& arm_;
  bool watched_;
  std::uint64_t core_;
  Bytes buffer_;
  Effects said_;
  View view_;
  std::optional<Told> told_;
  std::set<std::uint64_t> sessions_, seeks_, jobs_;
  bool dragging_{false};
  // Where the file ought to be when no drag is on: where a person, a loop or the
  // start of the file sent it, until that is done, replaced or refused; else
  // where the engine says it is.
  std::optional<double> owed_;
  double heard_{0};
};

// Empty if the step from `before` to `after` is right for this event.
[[nodiscard]] std::string wrongStep(const Event& event, const View& before, const View& after, const Effects& said,
                                    const std::optional<Core::Told>& told_before, bool dragging_before, double place_before);

}  // namespace app_core
