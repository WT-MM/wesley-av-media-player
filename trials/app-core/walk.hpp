#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "tape.hpp"

namespace app_core {

// One thing that happens: what, and two numbers to fill it in with. Any list of
// these is a walk, so leaving some out gives another one.
struct Act {
  std::uint32_t kind;
  std::uint64_t a;
  double x;
};
struct Walk {
  std::uint64_t seed;
  bool kind;  // a world in which nothing goes wrong
  std::vector<Act> acts;
};

[[nodiscard]] Walk walkFor(std::uint64_t seed, std::size_t length);
// Empty, or the rule that was broken and where. `tape` gets every step.
[[nodiscard]] std::string run(const Arm& arm, const Walk& walk, Tape* tape = nullptr);
// The same for today's controller: judged only when all has been answered, by
// what the engine does then, what is shown, and what was chosen last. Only the
// native route, and nothing fails.
[[nodiscard]] std::string runAtRest(const Arm& arm, Walk walk, Tape* tape = nullptr);
// A walk that breaks the same rule, and of which nothing can be left out.
[[nodiscard]] Walk shorter(const Arm& arm, Walk walk, bool at_rest = false);

}  // namespace app_core
