// check <core.dylib> [walks=<number>] [length=60] [seed=1] [today=<names>|all]
//       [like=<other.dylib>] [tape=<file>]... [answers=<file>] [keep=<folder>]
// The scenes of examples.cpp, then walks. A walk that fails is made shorter and
// printed as a tape. `like`: on every walk the other core has to answer the
// same. `tape`: plays a recording and lists where the answers part. `answers`:
// writes one tape anew with what this core answers, and lists nothing. `today`:
// judge scenes as today's controller is known to differ, and walks only at
// rest.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

#include "examples.hpp"
#include "walk.hpp"

using namespace app_core;

namespace {

int examples(const Arm& arm, const std::set<std::string>& today) {
  int wrong = 0;
  std::size_t as_today = 0, skipped = 0;
  const auto outcomes = runExamples(arm, today);
  for (const Outcome& each : outcomes) {
    as_today += each.difference.empty() ? 0 : 1;
    skipped += each.skipped ? 1 : 0;
    if (each.wrong.empty()) continue;
    ++wrong;
    std::printf("rule %s, %s%s%s\n  %s\n", each.rule.c_str(), each.name.c_str(), each.difference.empty() ? "" : ", as today: ", each.difference.c_str(), each.wrong.c_str());
  }
  std::printf("%zu scenes, %zu of them as today, %zu left out: %d wrong\n", outcomes.size(), as_today, skipped, wrong);
  return wrong;
}

void print(const std::vector<Parting>& partings) {
  for (const Parting& each : partings) std::printf("  %zu > %s\n      tape: %s\n      here: %s\n", each.beat, each.event.c_str(), each.theirs.c_str(), each.ours.c_str());
}

}  // namespace

int main(int count, char** words) {
  if (count < 2) return std::fprintf(stderr, "check <core.dylib> [walks=] [length=] [seed=] [today=] [like=] [tape=]... [keep=]\n"), 2;
  std::map<std::string, std::string> options{{"walks", ""}, {"length", "60"}, {"seed", "1"}};
  std::vector<std::string> tapes;
  for (int i = 2; i != count; ++i) {
    const std::string word = words[i];
    const auto split = word.find('=');
    if (split == std::string::npos) return std::fprintf(stderr, "what is %s?\n", words[i]), 2;
    if (word.starts_with("tape=")) tapes.push_back(word.substr(5)); else options[word.substr(0, split)] = word.substr(split + 1);
  }
  const Arm arm(words[1]);
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  if (!options["answers"].empty() && tapes.size() == 1) {
    Tape answers;
    static_cast<void>(follow(arm, readTape(tapes.front()), nullptr, &answers));
    std::ofstream(options["answers"]) << text(answers);
    return 0;
  }
  if (!tapes.empty()) {
    std::size_t parted = 0;
    for (const auto& path : tapes) {
      std::string broken;
      const Tape tape = readTape(path);
      const auto partings = follow(arm, tape, &broken);
      std::printf("%s: %zu events, %zu answers part%s%s\n", path.c_str(), tape.size(), partings.size(), broken.empty() ? "" : "; ", broken.c_str());
      print(partings);
      parted += partings.size();
    }
    return parted == 0 ? 0 : 1;
  }

  std::set<std::string> today;
  if (const std::string names = options["today"]; names == "all") today = differences();
  else for (std::size_t at = 0; at < names.size();) {
    const auto end = std::min(names.find(',', at), names.size());
    if (!differences().contains(names.substr(at, end - at))) return std::fprintf(stderr, "no such difference: %s\n", names.substr(at, end - at).c_str()), 2;
    today.insert(names.substr(at, end - at));
    at = end + 1;
  }
  int wrong = examples(arm, today);
  const bool at_rest = !today.empty();
  if (options["walks"].empty()) options["walks"] = at_rest ? "300" : "20000";

  std::optional<Arm> other;
  if (!options["like"].empty()) other.emplace(options["like"]);
  const std::uint64_t first = std::strtoull(options["seed"].c_str(), nullptr, 10), walks = std::strtoull(options["walks"].c_str(), nullptr, 10);
  const std::size_t length = std::strtoul(options["length"].c_str(), nullptr, 10);
  std::map<std::string, std::pair<std::size_t, std::uint64_t>> broken;  // rule: how often, and the first seed
  std::size_t events = 0;
  for (std::uint64_t seed = first; seed != first + walks; ++seed) {
    Tape tape;
    std::string what = at_rest ? runAtRest(arm, walkFor(seed, length), &tape) : run(arm, walkFor(seed, length), &tape);
    events += tape.size();
    if (what.empty() && other)
      if (const auto partings = follow(*other, tape); !partings.empty()) what = "the two cores part";
    if (what.empty()) continue;
    auto& [times, seen] = broken[what.substr(0, what.find('\n'))];
    if (times++ == 0) seen = seed;
  }
  for (const auto& [rule, at] : broken) {
    std::printf("\n%zu walks, first %llu: %s\n", at.first, static_cast<unsigned long long>(at.second), rule.c_str());
    const bool parts = rule == "the two cores part";
    Walk walk = walkFor(at.second, length);
    if (!parts) walk = shorter(arm, std::move(walk), at_rest);
    Tape tape;
    const std::string what = at_rest ? runAtRest(arm, walk, &tape) : run(arm, walk, &tape);
    std::printf("%s\n", what.c_str());
    if (parts) print(follow(*other, tape)); else std::printf("%s", text(tape).c_str());
    if (!options["keep"].empty()) std::ofstream(options["keep"] + "/walk-" + std::to_string(at.second) + ".tape") << text(tape);
  }
  std::printf("%llu walks, %zu events%s: %zu rules broken\n", static_cast<unsigned long long>(walks), events, other ? ", two cores" : "", broken.size());
  return wrong == 0 && broken.empty() ? 0 : 1;
}
