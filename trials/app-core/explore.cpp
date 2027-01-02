// explore <core.dylib> [loops] [most=<states>]
//
// Every order there is of what a person, a slow engine and a takeover can do to
// one file with a few places in it: not walks, but all of them, until no new state
// comes. It knows a core only by its seam. What it holds against the core are its
// own notes: where the finger is, what was asked for last, which device was chosen.
// The world is that of blood/model, which explores the Blood core from inside.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "arm.hpp"

using namespace app_core;

namespace {

enum Act : std::uint8_t { Toggle, SeekBack, SeekOn, Step, Drag, DragOn, LetGo, CallOff, LoopKey, NewDevice, Run, Answer, Fail, TakeOver, kActs };
constexpr const char* kNames[] = {"Toggle", "SeekBack", "SeekOn", "Step", "Drag", "DragOn", "LetGo", "CallOff", "LoopKey", "NewDevice", "Run", "Answer", "Fail", "TakeOver"};
constexpr double kLength = 12;

// The library alone, without the harness's judge: it is asked half a million times.
class Plain {
 public:
  explicit Plain(const Arm& arm) : arm_(arm), core_(arm.make()) {}
  ~Plain() { arm_.free(core_); }
  Plain(const Plain&) = delete;
  Plain& operator=(const Plain&) = delete;
  Effects send(const Event& event) {
    const Bytes message = pack(event);
    return *unpack<Effects>(answer(arm_.send(core_, message.data(), message.size(), buffer_.data(), buffer_.size())));
  }
  View view() { return *unpack<View>(answer(arm_.show(core_, buffer_.data(), buffer_.size()))); }

 private:
  std::span<const std::uint8_t> answer(std::int64_t length) {
    if (length <= 0) std::printf("the core answers %lld\n", static_cast<long long>(length)), std::exit(2);
    return std::span(buffer_).first(static_cast<std::size_t>(length - 1));
  }
  const Arm& arm_;
  std::uint64_t core_;
  Bytes buffer_ = Bytes(1 << 14);
};

// An engine that answers late, and a person. The engine is where it was until it answers.
struct World {
  Plain core;
  View view;
  std::uint64_t session{0};
  Settings told{};
  double at{0}, started{0};
  std::uint32_t device{0};
  bool live{false}, up{false};
  bool stood{false};                  // it ran to its end, said so, and has not moved since
  std::deque<Event> due{};
  std::uint64_t newest{0};            // the last move that it was given
  std::optional<double> pictured{};   // the last place it was asked to draw in this drag
  bool finger{false};                 // the person's, on the slider
  std::optional<double> aim{};        // the place asked for last, until that is answered
  std::uint32_t chosen{0};
  std::string wrong{};

  explicit World(const Arm& arm) : core(arm) { tell(event::Open{{"a", false, false}, {}, 0, {}}); }

  [[nodiscard]] Facts facts() const { return {live ? Engine::Mpv : Engine::Native, kLength, 0, 2, 2, 0, 0, 0, false, 1, {}, live, live, live, false}; }
  void wants(double to) { finger = false, aim = to; }
  void answers(std::uint64_t seek) { if (seek == newest) aim.reset(); }

  // What becomes of an act, or nothing if it cannot happen now.
  std::optional<Event> event(Act act) {
    const bool free = due.size() < 2;
    const auto take = [&] { Event event = std::move(due.front()); due.pop_front(); return event; };
    switch (act) {
      case Toggle: return event::Toggle{};
      case SeekBack: if (!free) return {}; wants(0); return event::Seek{0};
      case SeekOn: if (!free) return {}; wants(6); return event::Seek{6};
      case Step: if (!free) return {}; return event::Step{1};
      case Drag: case DragOn:
        if (!finger) pictured.reset();
        finger = true;
        return event::Drag{act == Drag ? 0.0 : 6.0};
      case LetGo: if (!free || !finger) return {}; wants(6); return event::DragEnd{6};
      case CallOff: if (!finger) return {}; finger = false; return event::DragEnd{};
      case LoopKey: return event::LoopKey{};
      case NewDevice: chosen = 1 - chosen; return event::Device{{chosen, true, ""}};
      case Run:
        if (!up || told.paused || !free || at >= kLength) return {};
        at = std::min(at + 6, kLength);
        if (at == kLength) due.push_front(event::Ended{session, kLength});  // before it goes where it was sent
        return event::At{session, at, 0};
      case Answer: {
        if (due.empty()) return {};
        const Event event = take();
        if (const auto* opened = std::get_if<event::Opened>(&event.value)) {
          up = true;
          if (aim == opened->at) aim.reset();
        } else if (const auto* done = std::get_if<event::SeekDone>(&event.value)) {
          at = done->seconds, stood = false;
          answers(done->seek);
        } else if (std::holds_alternative<event::Ended>(event.value)) stood = true;
        return event;
      }
      case Fail: {
        if (due.empty() || !std::holds_alternative<event::SeekDone>(due.front().value)) return {};
        const auto done = std::get<event::SeekDone>(take().value);
        answers(done.seek);
        return event::SeekFailed{session, done.seek};
      }
      case TakeOver:
        if (!up || live) return {};
        live = true, stood = false, due.clear(), pictured.reset();
        return event::Opened{session, 1, at, facts()};
      case kActs: break;
    }
    return {};
  }

  void hear(const Effect& effect, bool takes_over) {
    std::visit([&]<class E>(const E& e) {
      if constexpr (std::is_same_v<E, effect::StopSession>) up = false;
      if constexpr (std::is_same_v<E, effect::OpenSession>) {
        session = e.session, at = started = e.at, told = e.settings, device = e.settings.device.id;
        live = up = stood = false, newest = 0, pictured.reset(), due.clear();
        due.push_back(event::Opened{session, 1, at, facts()});
      }
      if constexpr (std::is_same_v<E, effect::Seek>) newest = e.seek, due.push_back(event::SeekDone{session, e.seek, e.to});
      if constexpr (std::is_same_v<E, effect::Step>) {
        newest = e.seek, finger = false;
        if (takes_over) wrong = "a step begins where the other engine is";
        double from = at;
        for (const Event& each : due) if (const auto* done = std::get_if<event::SeekDone>(&each.value)) from = done->seconds;
        // Forth and back, so that there are few places.
        due.push_back(event::SeekDone{session, e.seek, std::fmod(from, 6) == 0 && from < kLength ? from + 1 : from - 1});
      }
      if constexpr (std::is_same_v<E, effect::Apply>) {
        told = e.settings;
        if (live) device = e.settings.device.id;
      }
      if constexpr (std::is_same_v<E, effect::Preview>) pictured = e.to, due.push_back(event::PreviewDone{session, e.seek});
    }, effect.value);
  }

  void tell(const Event& event) {
    const auto* opened = std::get_if<event::Opened>(&event.value);
    const bool takes_over = opened != nullptr && live;
    const bool key = std::holds_alternative<event::LoopKey>(event.value), toggle = std::holds_alternative<event::Toggle>(event.value);
    // The core may go somewhere by itself: into a loop, or back to the start.
    const bool by_itself = key || toggle || std::holds_alternative<event::At>(event.value) || std::holds_alternative<event::Ended>(event.value);
    const double was_at = view.file ? view.file->position : 0;
    const bool was_over = view.file && view.file->ended, was_up = up;
    const Effects said = core.send(event);
    view = core.view();
    if (by_itself && !was_up) {
      // Then it says so only later, and here it is not known where to.
      aim.reset();
      if ((toggle && was_over) || (key && view.file->position != was_at)) finger = false;
    }
    for (const Effect& each : said) {
      if (const auto* seek = std::get_if<effect::Seek>(&each.value); seek && by_itself) wants(seek->to);
      hear(each, takes_over);
    }
  }

  // What may never be, and what has to be once everything was answered.
  [[nodiscard]] std::string judge() const {
    const Shown& file = *view.file;
    if (!wrong.empty()) return wrong;
    if (std::count_if(due.begin(), due.end(), [](const Event& each) { return std::holds_alternative<event::PreviewDone>(each.value); }) > 1) return "two previews are out";
    if (!finger && aim && file.position != *aim) return "here is not the place that was asked for";
    if (up && finger && !told.paused) return "it runs under the finger";
    if (!due.empty()) return "";
    if (file.phase != Phase::Ready) return "opens for ever";
    if (told.paused != (!file.playing || finger)) return "play and engine differ";
    if (device != chosen) return "another device";
    if (stood && !finger && !file.ended) return "the engine stands at its end, and the file goes on";
    if (!finger && file.position != at) return "here is not where the engine is";
    if (finger && pictured != file.position) return "the newest picture was not asked for";
    return "";
  }

  // All that can make a difference later. Of numbers it counts only which is the newest.
  [[nodiscard]] std::string print() const {
    const Bytes shown = pack(view), settings = pack(Effects{effect::Apply{0, told}});
    std::string out(shown.begin(), shown.end());
    out.append(settings.begin(), settings.end());
    const auto add = [&](double number) { out.append(reinterpret_cast<const char*>(&number), sizeof number); };
    // Where it was opened matters until it has, and the last picture as long as the finger is there.
    for (const double each : {at, up ? -1 : started, double(device), double(live), double(up), double(stood), double(finger), double(chosen), aim.value_or(-1), finger ? pictured.value_or(-1) : -1}) add(each);
    for (const Event& each : due) {
      const auto* done = std::get_if<event::SeekDone>(&each.value);
      add(static_cast<double>(each.value.index()));
      add(done ? done->seconds : 0);
      add(done != nullptr && done->seek == newest);
    }
    return out;
  }
};

}  // namespace

int main(int count, char** words) {
  if (count < 2) return std::fprintf(stderr, "explore <core.dylib> [loops] [most=<states>]\n"), 2;
  const Arm arm(words[1]);
  bool loops = false;
  std::size_t most = SIZE_MAX, states = 0, steps = 0, depth = 0;
  for (int i = 2; i != count; ++i) {
    if (std::strcmp(words[i], "loops") == 0) loops = true;
    if (std::strncmp(words[i], "most=", 5) == 0) most = std::strtoull(words[i] + 5, nullptr, 10);
  }
  // A state is the way that leads to it; two ways to the same print are one.
  std::deque<std::vector<Act>> open{{}};
  std::unordered_set<std::string> seen;
  for (; !open.empty() && states < most; open.pop_front(), ++states) {
    const std::vector<Act> way = open.front();
    for (int act = -1; act != kActs; ++act) {
      if ((act < 0 && !way.empty()) || (act == LoopKey && !loops)) continue;
      World world(arm);
      for (const Act each : way) world.tell(*world.event(each));
      std::vector<Act> next = way;
      if (act >= 0) {
        const auto event = world.event(static_cast<Act>(act));
        if (!event) continue;
        world.tell(*event);
        next.push_back(static_cast<Act>(act));
        ++steps;
      }
      if (const std::string wrong = world.judge(); !wrong.empty()) {
        std::printf("%s, after", wrong.c_str());
        for (const Act each : next) std::printf(" %s", kNames[each]);
        std::printf("\n");
        return 1;
      }
      if (!seen.insert(world.print()).second || act < 0) continue;
      depth = std::max(depth, next.size());
      open.push_back(std::move(next));
    }
  }
  std::printf("%zu states, %zu steps, at most %zu deep: %s\n", states, steps, depth, open.empty() ? "all of them, and nothing wrong" : "not all, and nothing wrong so far");
  return 0;
}
