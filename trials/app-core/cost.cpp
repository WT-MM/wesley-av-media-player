// cost <name>=<core.dylib>... : what an event costs, and what people's actions
// send to the engine. Build in release. An arm that is today's controller also
// runs its event loop, as the app does.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../harness/harness.hpp"
#include "arm.hpp"
#include "world.hpp"

using namespace app_core;

namespace {

const std::string kFilm = "/v/film.mkv";

// A file that plays, with all lists as long as they get.
struct Window {
  Core core;
  std::uint64_t session{0};
  explicit Window(const Arm& arm, int tracks = 40, int queue = 5000) : core(arm, false) {
    if (queue != 0) {
      std::vector<std::string> names{kFilm};
      for (int i = 1; i != queue; ++i) names.push_back("/q/" + std::to_string(i) + ".mkv");
      core.send(event::QueueAdd{names});
    }
    core.send(event::Open{source(kFilm), {}, 0, {}});
    session = core.told() ? core.told()->session : 0;
    core.send(event::Opened{session, 1, 0, {Engine::Native, 7200, 7199.9, 1920, 1080, 1920, 1080, 0, false, 1, {}, false, false, false, false}});
    std::vector<AudioTrack> audio;
    std::vector<TextTrack> text;
    std::vector<double> chapters;
    for (int i = 0; i != tracks; ++i) {
      audio.push_back({static_cast<std::uint64_t>(i + 1), i == 0, 1000, "xx"});
      text.push_back({{Origin::File, static_cast<std::uint64_t>(100 + i), ""}, i == 3, false, false, false, 1000, "xx"});
      chapters.push_back(i * 100.0);
    }
    core.send(event::Tracks{kFilm, true, audio, text, chapters});
  }
  void at(double seconds) { core.send(event::At{session, seconds, 0.04}); }
  // The engine answers what it was asked.
  int answer() {
    int sent = 0;
    for (int i = 0; i != 4; ++i) {
      const Effects said = core.said();
      for (const Effect& each : said) {
        sent += each.value.index() <= indexOf<Effect, effect::Preview> ? 1 : 0;
        if (const auto* seek = std::get_if<effect::Seek>(&each.value)) core.send(event::SeekDone{session, seek->seek, seek->to});
        else if (const auto* step = std::get_if<effect::Step>(&each.value)) core.send(event::SeekDone{session, step->seek, core.view().file->position});
        else if (const auto* preview = std::get_if<effect::Preview>(&each.value)) core.send(event::PreviewDone{session, preview->seek});
        else if (const auto* open = std::get_if<effect::OpenSession>(&each.value)) {
          session = open->session;
          Facts facts = core.told()->facts;
          facts.audio = facts.audio_asked = open->settings.audio;
          if (!facts.audio) facts.audio = 1;
          facts.engine = Engine::Native, facts.duration = 7200, facts.width = 1920, facts.height = 1080;
          core.send(event::Opened{session, 1, open->at, facts});
        } else continue;
        break;
      }
      if (core.said() == said) break;
    }
    return sent;
  }
};

// The library alone: packed once, sent often. Nanoseconds and allocations per call.
struct Price { double nanoseconds, allocations; };
// A core that refuses a call is quick, and that is no price.
void served(std::int64_t length, const char* call) {
  if (length > 0) return;
  std::fprintf(stderr, "%s returned %lld: the core did not do it, so nothing is measured\n", call, static_cast<long long>(length));
  std::exit(1);
}
Price price(const Arm& arm, std::uint64_t core, const std::function<Event(int)>& event) {
  constexpr int kTimes = 2000;
  std::vector<Bytes> messages;
  for (int i = 0; i != kTimes; ++i) messages.push_back(pack(event(i)));
  std::vector<std::uint8_t> into(1 << 20);
  const auto cost = trial::measureHere(5, [&] { for (const Bytes& each : messages) served(arm.send(core, each.data(), each.size(), into.data(), into.size()), "app_core_send"); });
  return {static_cast<double>(cost.nanoseconds) / kTimes, static_cast<double>(cost.allocations) / kTimes};
}

std::string number(double value) {
  char text[32];
  std::snprintf(text, sizeof text, value < 10 ? "%.1f" : "%.0f", value);
  return text;
}

}  // namespace

int main(int count, char** words) {
  std::vector<std::pair<std::string, std::unique_ptr<Arm>>> arms;
  for (int i = 1; i != count; ++i) {
    const std::string word = words[i];
    const auto split = word.find('=');
    if (split == std::string::npos) return std::fprintf(stderr, "cost <name>=<core.dylib>...\n"), 2;
    arms.emplace_back(word.substr(0, split), std::make_unique<Arm>(word.substr(split + 1)));
  }
  std::vector<std::vector<std::string>> rows{{"one event: ns, allocations"}};
  for (const auto& [name, arm] : arms) rows.front().push_back(name);

  // Raw calls on a core that Window has set up. Its handle is found by asking
  // for a new one and setting it up by hand, so the numbers are the library's.
  const auto timed = [&](const std::string& what, int queue, const std::function<Event(int, std::uint64_t)>& event) {
    std::vector<std::string> row{what};
    for (const auto& [name, arm] : arms) {
      Window window(*arm, 40, queue);
      window.at(100);
      const Price each = price(*arm, window.core.handle(), [&](int i) { return event(i, window.session); });
      row.push_back(number(each.nanoseconds) + ", " + number(each.allocations));
    }
    rows.push_back(row);
  };
  timed("nothing: what the seam costs", 0, [](int, std::uint64_t) { return event::MadeTrack{}; });
  timed("At, playing, 40 tracks, queue of 5,000", 5000, [](int i, std::uint64_t session) { return event::At{session, 100 + i * 0.02, 0.04}; });
  timed("At, playing, 40 tracks, queue of 1", 0, [](int i, std::uint64_t session) { return event::At{session, 100 + i * 0.02, 0.04}; });
  timed("Drag", 0, [](int i, std::uint64_t) { return event::Drag{100 + i * 0.5}; });
  timed("Volume", 0, [](int i, std::uint64_t) { return event::Volume{0.5 + (i % 50) * 0.01}; });
  timed("Toggle", 0, [](int, std::uint64_t) { return event::Toggle{}; });
  timed("Seek", 0, [](int i, std::uint64_t) { return event::Seek{static_cast<double>(i)}; });
  {
    std::vector<std::string> row{"the view, 40 tracks, queue of 5,000"};
    for (const auto& [name, arm] : arms) {
      Window window(*arm);
      std::vector<std::uint8_t> into(1 << 21);
      const auto cost = trial::measureHere(5, [&] { for (int i = 0; i != 20; ++i) served(arm->show(window.core.handle(), into.data(), into.size()), "app_core_show"); });
      row.push_back(number(static_cast<double>(cost.nanoseconds) / 20) + ", " + number(static_cast<double>(cost.allocations) / 20));
    }
    rows.push_back(row);
  }
  trial::printTable(rows);

  // What a person's action makes the core send to the engine, until it is quiet.
  rows = {{"commands to the engine"}};
  for (const auto& [name, arm] : arms) rows.front().push_back(name);
  const auto actions = std::vector<std::pair<std::string, std::vector<Event>>>{
      {"open a file", {event::Open{source("/v/next.mkv"), {}, 0, {}}}},
      {"pause, and play", {event::Pause{}, event::Play{}}},
      {"seek", {event::Seek{500}}},
      {"skip", {event::Skip{5}}},
      {"drag over 10 places, let go", [] { std::vector<Event> all; for (int i = 0; i != 10; ++i) all.push_back(event::Drag{200.0 + i}); all.push_back(event::DragEnd{210}); return all; }()},
      {"volume", {event::Volume{0.4}}},
      {"rate", {event::Rate{2}}},
      {"another audio track", {event::ChooseAudio{3}}},
      {"another output device", {event::Device{{7, true, "dac"}}}},
      {"subtitles off, and on", {event::ToggleText{}, event::ToggleText{}}},
      {"a loop from here", {event::LoopRange{400, 410}}},
  };
  for (const auto& [what, events] : actions) {
    std::vector<std::string> row{what};
    for (const auto& [name, arm] : arms) {
      Window window(*arm, 5, 0);
      window.at(100);
      int sent = 0;
      std::uint32_t before = 0, same_before = 0;
      if (arm->calls) arm->calls(window.core.handle(), &before, &same_before);
      for (const Event& each : events) window.core.send(each), sent += window.answer();
      if (!window.core.broken.empty()) return std::fprintf(stderr, "%s, %s: %s\n", name.c_str(), what.c_str(), window.core.broken.c_str()), 1;
      std::uint32_t after = 0, same_after = 0;
      if (arm->calls) arm->calls(window.core.handle(), &after, &same_after);
      row.push_back(arm->calls ? std::to_string(after - before) + ", " + std::to_string(same_after - same_before) + " for nothing" : std::to_string(sent));
    }
    rows.push_back(row);
  }
  std::printf("\n");
  trial::printTable(rows);
  return 0;
}
