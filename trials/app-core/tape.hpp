// A tape is what was sent to a core and what it answered. It is made by a walk,
// or recorded from the app, and kept as text: `> event`, then `= effect` lines.
#pragma once

#include <string>
#include <vector>

#include "arm.hpp"

namespace app_core {

struct Beat {
  Event event;
  Effects said;
};
using Tape = std::vector<Beat>;

[[nodiscard]] std::string text(const Tape& tape);
// Exits with a message if a line cannot be read.
[[nodiscard]] Tape readTape(const std::string& path);

struct Parting {
  std::size_t beat;
  std::string event, theirs, ours;  // what only they said, and only this arm
};
// Plays the events to this arm and lists the answers that are not the tape's.
// Each side picks its own numbers for sessions, seeks, jobs and tracks; they are
// matched up as they appear. The order of effects that is free does not count.
// `broken` gets what the watch has to say, if it is asked. `answers` gets the
// same events with what this arm answered, in its own numbers.
[[nodiscard]] std::vector<Parting> follow(const Arm& arm, const Tape& tape, std::string* broken = nullptr, Tape* answers = nullptr);

}  // namespace app_core
