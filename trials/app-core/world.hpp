// Everything a core cannot see: engines that are late, out of step, that refuse,
// take over, fail or never answer; a disk; jobs; and what was remembered.
// The same numbers always give the same world.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "codec.hpp"

namespace app_core {

// What a name stands for. Local ones start with '/'.
struct Film {
  double duration{0};
  std::vector<AudioTrack> audio;
  std::vector<TextTrack> text;
  // What only mpv knows, listed after the others.
  std::vector<AudioTrack> more_audio;
  std::vector<TextTrack> more_text;
  std::vector<double> chapters;
  std::vector<BesideFile> beside;
  std::vector<std::string> folder;
  std::uint32_t entries{1};  // of a playlist
  bool native{true};
  bool known{true};  // WAM's own readers know the container
  bool captions{false};
  double claims{0};          // the duration that mpv says at first
  double silent_picture{0};  // the sound goes on for this long after the last picture
};
[[nodiscard]] Film film(const std::string& name);
[[nodiscard]] Source source(const std::string& name);

class World {
 public:
  explicit World(std::uint64_t seed) : state_(seed) {}

  void take(const Effects& effects);

  // An answer that is due; `pick` decides which if there are several. An `Open`
  // that answers `OpenEntry` always comes first.
  [[nodiscard]] std::optional<Event> answer(std::uint64_t pick);
  [[nodiscard]] bool waiting() const;
  // Playback goes on for this long, if it runs. What comes of it is an answer.
  void play(double seconds);
  void takeOver();
  void fail();
  [[nodiscard]] Event open(const std::string& name, std::vector<std::string> text = {}) const;

  struct Session {
    std::uint64_t number{0};
    Source source;
    Settings settings;
    Device device;  // that it plays on
    Facts facts;
    double length{0};  // really, whatever the facts claim
    double position{0};
    double shown{0};  // as it was last said
    std::uint32_t entry{1};
    bool up{false}, ended{false}, silent{false};
  };
  std::optional<Session> now;
  std::map<std::string, Memory> memories;
  std::map<std::string, double> positions;
  bool kind{false};  // nothing fails, refuses or stays silent
  bool native_only{false};

 private:
  enum Lane { kEngine, kStale, kDisk, kJobs, kLanes };
  [[nodiscard]] std::uint64_t random(std::uint64_t below);
  [[nodiscard]] bool chance(int percent) { return !kind && random(100) < static_cast<std::uint64_t>(percent); }
  void say(Lane lane, Event event) { lanes_[lane].push_back(std::move(event)); }
  void retire();
  void begin(std::uint32_t entry, double at);
  void knows();
  [[nodiscard]] std::optional<std::uint64_t> playable(std::optional<std::uint64_t> wanted);

  std::uint64_t state_;
  std::array<std::deque<Event>, kLanes> lanes_;
  std::optional<Event> opening_;
  std::uint64_t job_{0};
};

}  // namespace app_core
