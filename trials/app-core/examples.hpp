#pragma once

#include <set>
#include <string>
#include <vector>

#include "arm.hpp"

namespace app_core {

struct Outcome {
  std::string rule, name;
  std::string difference;  // judged as today's controller does it
  std::string wrong;       // empty if it is right
  bool skipped;            // today's arm cannot do it
};
// `today`: the names of CONTRACT.md's differences that the arm may have.
[[nodiscard]] std::vector<Outcome> runExamples(const Arm& arm, const std::set<std::string>& today);
[[nodiscard]] const std::set<std::string>& differences();

}  // namespace app_core
