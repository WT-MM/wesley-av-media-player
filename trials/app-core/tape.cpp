#include "tape.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <utility>

namespace app_core {
namespace {

// Calls f(kind, number) for every number that a core picked.
template <class T, class F> void numbers(T& value, F&& f) {
  if constexpr (std::is_same_v<T, TrackKey>) {
    if (value.origin == Origin::Made) f('t', value.id);
  } else if constexpr (requires { typename T::Value; }) {
    std::visit([&](auto& each) { numbers(each, f); }, value.value);
  } else if constexpr (requires { value.has_value(); }) {
    if (value) numbers(*value, f);
  } else if constexpr (requires { typename T::value_type; } && !std::is_same_v<T, std::string>) {
    for (auto& each : value) numbers(each, f);
  } else if constexpr (std::is_class_v<T> && !std::is_same_v<T, std::string>) {
    eachField(value, [&](const char* name, auto& field) {
      const auto one = [&](std::uint64_t& number) {
        for (const auto& [field_name, kind] : {std::pair{"session", 's'}, {"seek", 'k'}, {"job", 'j'}, {"track", 't'}, {"translated", 't'}})
          if (std::strcmp(name, field_name) == 0) f(kind, number);
      };
      using Field = std::remove_cvref_t<decltype(field)>;
      if constexpr (std::is_same_v<Field, std::uint64_t>) one(field);
      else if constexpr (std::is_same_v<Field, std::optional<std::uint64_t>>) { if (field) one(*field); }
      else numbers(field, f);
    });
  }
}

struct Matching {
  std::map<std::pair<char, std::uint64_t>, std::uint64_t> ours, theirs;

  void learn(const Effect& mine, const Effect& other) {
    std::vector<std::pair<char, std::uint64_t>> a, b;
    Effect x = mine, y = other;
    numbers(x, [&](char kind, std::uint64_t& number) { a.emplace_back(kind, number); });
    numbers(y, [&](char kind, std::uint64_t& number) { b.emplace_back(kind, number); });
    for (std::size_t i = 0; i != std::min(a.size(), b.size()); ++i)
      if (a[i].first == b[i].first && !theirs.contains(a[i]) && !ours.contains(b[i])) ours[b[i]] = a[i].second, theirs[a[i]] = b[i].second;
  }
  template <class T> T toOurs(T value) const { return change(std::move(value), ours); }
  template <class T> T toTheirs(T value) const { return change(std::move(value), theirs); }
  template <class T> static T change(T value, const auto& table) {
    numbers(value, [&](char kind, std::uint64_t& number) {
      const auto at = table.find({kind, number});
      number = at != table.end() ? at->second : number == 0 ? 0 : 1'000'000'000 + number;  // one that the other side does not have
    });
    return value;
  }
};

bool toEngine(const Effect& effect) { return effect.value.index() <= indexOf<Effect, effect::Preview>; }

}  // namespace

std::string text(const Tape& tape) {
  std::string out;
  for (const Beat& beat : tape) {
    out += "> " + text(beat.event) + "\n";
    for (const Effect& each : beat.said) out += "= " + text(each) + "\n";
  }
  return out;
}

Tape readTape(const std::string& path) {
  std::ifstream in(path);
  Tape tape;
  std::string line;
  for (int number = 1; std::getline(in, line); ++number) {
    if (line.empty() || line.starts_with('#')) continue;
    if (line.starts_with("> ")) {
      if (auto event = parse<Event>(std::string_view(line).substr(2))) { tape.push_back({std::move(*event), {}}); continue; }
    } else if (line.starts_with("= ") && !tape.empty()) {
      if (auto effect = parse<Effect>(std::string_view(line).substr(2))) { tape.back().said.push_back(std::move(*effect)); continue; }
    }
    std::fprintf(stderr, "%s:%d cannot be read: %s\n", path.c_str(), number, line.c_str());
    std::exit(2);
  }
  if (tape.empty()) std::fprintf(stderr, "%s has no events\n", path.c_str()), std::exit(2);
  return tape;
}

std::vector<Parting> follow(const Arm& arm, const Tape& tape, std::string* broken, Tape* answers) {
  Core core(arm, broken != nullptr);
  Matching matching;
  std::vector<Parting> partings;
  for (std::size_t i = 0; i != tape.size(); ++i) {
    const Beat& beat = tape[i];
    const Event event = matching.toOurs(beat.event);
    const Effects& said = core.send(event);
    if (answers) answers->push_back({event, said});
    if (broken && broken->empty()) *broken = core.broken;
    // The same kind of effect, in order, is taken for the same one.
    std::map<std::size_t, std::size_t> nth;
    for (const Effect& mine : said) {
      std::size_t skip = nth[mine.value.index()]++;
      for (const Effect& other : beat.said) if (other.value.index() == mine.value.index() && skip-- == 0) { matching.learn(mine, other); break; }
    }
    const auto lines = [&](const Effects& effects, bool translate) {
      std::vector<std::string> engine, rest;
      for (const Effect& each : effects) (toEngine(each) ? engine : rest).push_back(text(translate ? matching.toTheirs(each) : each));
      std::sort(rest.begin(), rest.end());
      engine.insert(engine.end(), rest.begin(), rest.end());
      return engine;
    };
    auto theirs = lines(beat.said, false), ours = lines(said, true);
    if (theirs == ours) continue;
    Parting parting{i, text(beat.event), {}, {}};
    for (const auto& each : theirs) if (std::find(ours.begin(), ours.end(), each) == ours.end()) parting.theirs += each + " ";
    for (const auto& each : ours) if (std::find(theirs.begin(), theirs.end(), each) == theirs.end()) parting.ours += each + " ";
    partings.push_back(std::move(parting));
  }
  return partings;
}

}  // namespace app_core
