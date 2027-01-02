// CONTRACT.md in small scenes, one or more for each rule. Where today's
// controller is meant to differ, the scene has a second version of its end,
// `today`, that is judged instead when that difference is switched on. The
// "elsewhere" ones are left out then: today QML, the engine or a reader sees to
// it, and the controller alone cannot be blamed.
#include "examples.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <utility>

#include "arm.hpp"

namespace app_core {
namespace {

constexpr const char* kFilm = "/v/film.mkv";
const AudioTrack kAudio1{1, true, 1000, "fr"}, kAudio3{3, false, 1000, "de"}, kAudio5{5, false, 1000, "en"};
TextTrack own(std::uint64_t id, bool preset = false, bool forced = false, std::uint32_t rank = 1000, const char* language = "") {
  return {{Origin::File, id, ""}, preset, forced, false, false, rank, language};
}
TrackKey file(std::uint64_t id) { return {Origin::File, id, ""}; }
TrackKey beside(const char* path) { return {Origin::Beside, 0, path}; }
TrackKey made(std::uint64_t id) { return {Origin::Made, id, ""}; }
Memory nothing() { return {std::nullopt, textmemory::Unset{}, 0, std::nullopt, std::nullopt, std::nullopt, std::nullopt}; }
Prefs plain() { return {AtEnd::Stop, true, 2, false, false, false, false, "", false}; }

struct Over {};  // a scene ends with the first thing that is wrong

// An effect that should be there; an empty one if it is not.
template <class E> struct Found {
  const E* found;
  operator bool() const { return found != nullptr; }  // NOLINT: as a pointer
  const E& operator*() const { static const E none{}; return found ? *found : none; }
  const E* operator->() const { return &**this; }
};

struct Scene {
  Core core;
  bool today;
  bool needs_mpv{false};  // which today's arm does not have
  std::string wrong{};

  Scene(const Arm& arm, bool as_today) : core(arm, !as_today), today(as_today) {}

  void need(bool right, const std::string& what) {
    if (right) return;
    wrong = what + "\n    it said " + text(core.said()) + "\n    and shows " + text(core.view());
    throw Over{};
  }
  const Effects& operator()(const Event& event) {
    const Effects& said = core.send(event);
    if (!core.broken.empty()) throw Over{};
    return said;
  }
  const Shown& file() {
    static const Shown none{};
    need(core.view().file.has_value(), "no file is shown");
    return core.view().file ? *core.view().file : none;
  }
  std::uint64_t session() const { return core.told() ? core.told()->session : 0; }
  std::uint64_t seek() const { return core.told() ? core.told()->seek : 0; }
  const Settings& settings() {
    static const Settings none{};
    need(core.told().has_value(), "nothing was opened");
    return core.told() ? core.told()->settings : none;
  }
  // Shown playing. With AtOnce only once the engine has answered.
  bool plays() { return file().playing ? !file().ended : today && (file().phase != Phase::Ready || seek() != 0); }
  template <class E> Found<E> said() const { return {core.said<E>()}; }
  template <class M> Found<M> told() const {
    for (const Effect& each : core.said())
      if (const auto* tell = std::get_if<effect::Tell>(&each.value))
        if (const auto* found = std::get_if<M>(&tell->message.value)) return {found};
    return {nullptr};
  }

  void open(const std::string& name = kFilm, std::optional<Memory> memory = {}, double resume = 0, std::vector<std::string> text = {}) {
    (*this)(event::Open{{name, name.starts_with('/'), name.starts_with('/')}, std::move(memory), resume, std::move(text)});
  }
  Facts facts(double duration = 100, bool live = false) {
    needs_mpv |= live;
    return {live ? Engine::Mpv : Engine::Native, duration, 0, 1920, 1080, 0, 0, 0, false, 1, core.told() ? core.told()->settings.audio : std::nullopt, live, live, live, live};
  }
  void opened(const Facts& facts, double at = -1, std::uint32_t entry = 1) {
    (*this)(event::Opened{session(), entry, at >= 0 ? at : core.told() ? core.told()->at : 0, facts});
  }
  void opened(double duration = 100, bool live = false) { opened(facts(duration, live)); }
  void tracks(std::vector<AudioTrack> audio, std::vector<TextTrack> text, std::vector<double> chapters = {}) {
    (*this)(event::Tracks{kFilm, true, std::move(audio), std::move(text), std::move(chapters)});
  }
  void at(double seconds, double left = 0) { (*this)(event::At{session(), seconds, left}); }
  void done(double seconds) { (*this)(event::SeekDone{session(), seek(), seconds}); }
  void ended() { (*this)(event::Ended{session()}); }
  // Plays a film of 100 s, at 30 s unless told otherwise.
  void play(double here = 30, bool live = false) {
    open();
    opened(100, live);
    tracks({kAudio1, kAudio3, kAudio5}, {own(20), own(23), own(26)}, {0, 20, 40, 60});
    at(here);
  }
  void prefs(const std::function<void(Prefs&)>& change) {
    Prefs prefs = plain();
    change(prefs);
    (*this)(event::Prefs{prefs});
  }

  void sought(double to, const std::string& why = "it does not seek there") { need(said<effect::Seek>() && std::abs(said<effect::Seek>()->to - to) < (today ? 0.02 : 1e-6), why); }  // today: a grid of 1/64 s
  void stays(const std::string& why = "it seeks") { need(!said<effect::Seek>(), why); }
  void here(double at) { need(std::abs(file().position - at) < (today ? 0.02 : 1e-6), "here is " + std::to_string(file().position) + ", not " + std::to_string(at)); }
  void quiet(const std::string& why = "it does something") { need(core.said().empty(), why); }
  void refused(const Why& why) { need(told<message::Refused>() && told<message::Refused>()->why == why, "it is not refused, or for another reason"); }
  void asks(const std::string& name) { need(said<effect::OpenEntry>() && said<effect::OpenEntry>()->name == name, "it does not ask for " + name); }
  void queue(std::vector<std::string> names, std::uint32_t current) { need(core.view().queue == names && core.view().current == current, "the queue is another"); }
  void loop(LoopChange change) { need(told<message::Loop>() && told<message::Loop>()->change == change, "it does not tell what became of the loop"); }
  void between(double a, double b) {
    const auto* both = std::get_if<loop::Between>(&file().loop.value);
    need(both && std::abs(both->a - a) < 1e-6 && std::abs(both->b - b) < 1e-6, "the loop is another");
  }
  const Memory& saved() {
    static const Memory none = nothing();
    need(said<effect::SaveMemory>(), "no memory is saved");
    return said<effect::SaveMemory>() ? said<effect::SaveMemory>()->memory : none;
  }
  void text_is(std::optional<TrackKey> key) { need(file().text == key && (!core.told() || !core.told()->opened || settings().text == key), "other subtitles are shown, or not told to the engine"); }
};

struct Example {
  const char* rule;
  const char* name;
  std::function<void(Scene&)> play;
  const char* difference{""};
  std::function<void(Scene&)> today{};
};

const std::vector<Example>& all() {
  static const std::vector<Example> examples{
      // --- Files and sessions
      {"1", "the same name again is a new file", [](Scene& s) { s.play(); s(event::Pause{}); s(event::EditFrom{10}); s.open(); s.here(0); s.need(s.plays() && s.file().edit_from == 0, "something of the old file is left"); s.need(s.said<effect::OpenSession>(), "no session"); }},
      {"1", "the same name again: rotation, delay and loop start fresh", [](Scene& s) { s.play(); s(event::Turn{1}); s(event::TextDelay{2}); s(event::LoopRange{10, 20}); s.open(); s.need(s.file().picture.turns == 0 && s.file().text_delay == 0 && std::holds_alternative<loop::None>(s.file().loop.value), "they are left"); }, "FreshFile",
       [](Scene& s) { s.play(); s(event::Turn{1}); s(event::TextDelay{2}); s.open(); s.need(s.file().picture.turns == 0 && s.file().text_delay == 2, "the rotation is left, or the delay is gone"); }},
      {"2", "reports of an old session are dropped", [](Scene& s) { s.play(); const auto old = s.session(); s.open("/v/other.mkv"); s.opened(50); s(event::At{old, 44, 0}); s.here(0); s(event::Ended{old}); s.need(s.file().playing, "it ends"); s(event::Failed{old, "x"}); s.need(s.core.view().file.has_value(), "it fails"); }},
      {"3", "opens where it was left", [](Scene& s) { s.open(kFilm, {}, 40); s.need(s.said<effect::OpenSession>()->at == 40, "it opens elsewhere"); s.here(40); s.opened(); s.stays(); s.need(s.told<message::Resumed>() && s.told<message::Resumed>()->seconds == 40, "it does not tell"); }, "ResumeOpens",
       [](Scene& s) { s.open(kFilm, {}, 40); s.need(s.said<effect::OpenSession>()->at == 0, "it opens there"); s.opened(); s.at(0.1); s.sought(40); }},
      {"3", "a place in the first 5 s is none", [](Scene& s) { s.open(kFilm, {}, 4.9); s.need(s.said<effect::OpenSession>() && s.said<effect::OpenSession>()->at == 0, "it opens there"); s.opened(); s.need(!s.told<message::Resumed>(), "it tells"); }},
      {"4", "a place at the end starts over and is forgotten", [](Scene& s) { s.open(kFilm, {}, 97); s.opened(); s.sought(0); s.need(s.said<effect::SavePosition>() && !s.said<effect::SavePosition>()->seconds && !s.told<message::Resumed>(), "the place is not forgotten"); }, "ResumeOpens", [](Scene&) {}},
      {"5", "a seek while opening counts", [](Scene& s) { s.open(); s(event::Seek{33}); s.here(33); s.quiet("it talks to an engine that is not up"); s.opened(); s.sought(33); }, "OpeningCounts", [](Scene& s) { s.open(); s(event::Seek{33}); s.opened(); s.stays(); }},
      {"5", "a seek while opening at another place wins", [](Scene& s) { s.open(kFilm, {}, 40); s(event::Seek{10}); s.opened(); s.sought(10); s.need(!s.told<message::Resumed>(), "it tells that it resumed"); }, "OpeningCounts", [](Scene&) {}},
      {"5", "pause while opening opens paused", [](Scene& s) { s.open(); s(event::Pause{}); s.need(!s.file().playing, "still shown playing"); s.opened(); s.need(s.said<effect::Apply>() && s.settings().paused, "the engine is not paused"); }},
      {"5", "volume while opening goes out when it opens", [](Scene& s) { s.open(); s(event::Volume{0.5}); s.need(!s.said<effect::Apply>(), "it talks to an engine that is not up"); s.opened(); s.need(s.settings().volume == 0.5, "the engine is not told"); }},
      {"6", "another device while opening: once, at the same place", [](Scene& s) { s.open(); s(event::Device{{7, true, "dac"}}); s.quiet(); s.opened(); s.need(s.said<effect::OpenSession>() && s.said<effect::OpenSession>()->at == 0 && s.settings().device.id == 7, "it does not open again there"); s.need(!s.said<effect::StopSession>() && !s.said<effect::Apply>(), "it says too much"); }},
      {"6", "A, then B, then A while opening with A opens nothing", [](Scene& s) { s.open(); s(event::Device{{7, true, "dac"}}); s(event::Device{{0, false, "auto"}}); s.opened(); s.need(!s.said<effect::OpenSession>(), "it opens again"); }},
      {"6", "a live engine takes the device as a setting", [](Scene& s) { s.play(30, true); s(event::Device{{7, true, "dac"}}); s.need(s.said<effect::Apply>() && !s.said<effect::OpenSession>(), "it opens again, or says nothing"); }},
      {"7", "a re-opening keeps the file", [](Scene& s) { s.play(); s(event::LoopRange{20, 50}); s(event::EditFrom{11}); s(event::Device{{7, true, "dac"}}); s.need(s.said<effect::OpenSession>() && s.said<effect::OpenSession>()->at == 30, "it does not open again here"); s.here(30); s.between(20, 50); s.need(s.file().duration == 100 && s.file().edit_from == 11 && s.file().audio_tracks.size() == 3 && s.file().playing && s.file().phase == Phase::Reopening, "something is gone"); }},
      {"7", "a re-opening of a paused file stays paused", [](Scene& s) { s.play(); s(event::Pause{}); s(event::Device{{7, true, "dac"}}); s.need(s.settings().paused, "it opens playing"); s.opened(); s.need(s.settings().paused && !s.file().playing, "it plays"); }},
      {"7", "a re-opening after the end stays at the end", [](Scene& s) { s.play(); s.at(100); s.ended(); s(event::Device{{7, true, "dac"}}); s.opened(); s.need(s.file().ended && !s.file().playing && s.settings().paused, "it goes on"); s(event::Play{}); s.sought(0); }, "Small", [](Scene&) {}},
      {"8", "a file that fails leaves an empty window", [](Scene& s) { s.open(); s(event::Failed{s.session(), "broken"}); s.need(!s.core.view().file && s.told<message::OpenFailed>() && s.told<message::OpenFailed>()->source == kFilm && s.told<message::OpenFailed>()->reason == "broken", "it is not told, or stays"); s.queue({kFilm}, 0); s(event::Play{}); s.quiet(); }},
      {"9", "the other engine takes over: the waiting seek goes out again", [](Scene& s) { s.play(); s(event::Seek{70}); s.opened(s.facts(100, true), 30); s.sought(70); s.here(70); s.need(s.file().engine == Engine::Mpv && s.file().playing, "the facts are old"); }},
      {"9", "the other engine takes over, and the seek fails", [](Scene& s) { s.play(); s(event::Seek{70}); s.opened(s.facts(100, true), 42); s(event::SeekFailed{s.session(), s.seek()}); s.here(42); }},
      {"9", "the other engine takes over during a drag", [](Scene& s) { s.play(); s(event::Drag{50}); s.opened(s.facts(100, true), 30); s.stays(); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 50, "no picture is asked for"); s.here(50); }},
      {"9", "the other engine takes over while a step waits", [](Scene& s) { s.play(); s(event::Pause{}); s(event::Step{1}); s.opened(s.facts(100, true), 42); s.sought(30); s.here(30); }},
      {"10", "a playlist's next entry", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::LoopRange{10, 20}); s(event::EditFrom{5}); s(event::ChooseText{}); s.opened(s.facts(60, true), 0, 2); s.need(s.file().duration == 60 && s.file().edit_from == 0 && std::holds_alternative<loop::None>(s.file().loop.value) && s.file().playing && s.file().entry == 2, "something of the entry before is left"); s.here(0); }, "Playlists",
       [](Scene&) {}},
      {"10", "subtitles off stay off in the next entry", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::Listed{s.session(), {}, {own(20, true)}, {}}); s.text_is(file(20)); s(event::ChooseText{}); s.opened(s.facts(60, true), 0, 2); s(event::Listed{s.session(), {}, {own(21, true)}, {}}); s.text_is(std::nullopt); }, "Playlists", [](Scene&) {}},
      {"4", "starting over does not take the finger off the slider", [](Scene& s) { s.open(kFilm, {}, 98); s(event::Drag{50}); s.opened(); s.sought(0); s.here(50); s.done(0); s(event::DragEnd{}); s.here(0); }, "elsewhere", [](Scene&) {}},
      {"5", "a place beyond the end, in a file that was left beyond it", [](Scene& s) { s.open(kFilm, {}, 120); s(event::Seek{150}); s.opened(); s.here(100); }, "elsewhere", [](Scene&) {}},
      {"5", "delay, deinterlacing and language chosen while it opens", [](Scene& s) { s.open(); s(event::AudioDelay{0.5}); s(event::Deinterlace{true}); s(event::CaptionLanguage{"de"}); s.opened(100, true); s.need(s.settings().audio_delay == 0.5 && s.settings().picture.deinterlace, "the engine is not told"); s.need(s.file().caption_language == "de", "the language is lost"); }, "elsewhere", [](Scene&) {}},
      {"9", "a takeover behind the end of the loop goes back", [](Scene& s) { s.play(5); s(event::LoopRange{10, 20}); s.done(10); s.at(19.9); s.opened(s.facts(100, true), 20.05); s.sought(10); }, "elsewhere", [](Scene&) {}},
      {"10", "a language that was chosen for one entry is not the next one's", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::Listed{s.session(), {kAudio1}, {}, {}}); s(event::CaptionLanguage{"de"}); s.need(s.file().caption_language == "de", "not taken"); s.opened(s.facts(60, true), 0, 2); s(event::Listed{s.session(), {kAudio1}, {}, {}}); s.need(s.file().caption_language == "fr", "it is"); }, "Playlists", [](Scene&) {}},
      {"15", "Play over, with the finger on the slider", [](Scene& s) { s.play(); s.at(100); s.ended(); s(event::Drag{50}); s(event::Play{}); s.sought(0, "it does not start over"); }, "elsewhere", [](Scene&) {}},
      {"10", "what was read about one entry is not the next one's", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::Tracks{"/v/list.m3u", true, {kAudio1}, {own(20, true)}, {0, 9}}); s.need(s.file().text_tracks.size() == 1, "no list"); s.opened(s.facts(60, true), 0, 2); s.need(s.file().audio_tracks.empty() && s.file().text_tracks.empty() && s.file().chapters.empty(), "the first entry's tracks are still there"); }, "Playlists", [](Scene&) {}},
      {"11", "Close", [](Scene& s) { s.play(); s(event::Close{}); s.need(s.said<effect::StopSession>() && !s.core.view().file, "it is not stopped"); s.queue({kFilm}, 0); s(event::Close{}); s.quiet("a second Close does something"); }},

      // --- Playing
      {"12", "Play and Pause show at once", [](Scene& s) { s.play(); s(event::Pause{}); s.need(!s.file().playing && s.settings().paused, "Pause does not show"); s(event::Play{}); s.need(s.file().playing && !s.settings().paused, "Play does not show"); s(event::Toggle{}); s(event::Toggle{}); s.need(s.file().playing, "two Toggles are not none"); }, "AtOnce",
       [](Scene& s) { s.play(); s(event::Pause{}); s.need(s.settings().paused, "the engine is not paused"); }},
      {"13", "a drag pauses the engine and not the button", [](Scene& s) { s.play(); s(event::Drag{50}); s.need(s.settings().paused && s.file().playing, "it is not so"); s(event::DragEnd{50}); s.need(!s.settings().paused, "it does not play on"); }},
      {"13", "a pause during a drag stays", [](Scene& s) { s.play(); s(event::Drag{50}); s(event::Pause{}); s(event::DragEnd{60}); s.sought(60); s.need(s.settings().paused && !s.file().playing, "it plays"); }},
      {"15", "Play after the end starts over", [](Scene& s) { s.play(); s.at(100); s.ended(); s.need(s.file().ended && !s.file().playing && s.settings().paused, "it has not ended"); s(event::Play{}); s.sought(0); s.need(s.plays() && !s.settings().paused, "it does not play"); }},
      {"15", "Play on the last picture starts over", [](Scene& s) { s.play(); s(event::Pause{}); s.at(99.9, 0.12); s(event::Play{}); s.sought(0); }},
      {"15", "Play shortly before the end goes on", [](Scene& s) { s.play(); s(event::Pause{}); s.at(99.9, 0.04); s(event::Play{}); s.stays(); }},
      {"15", "Play at the end of the shorter of sound and picture", [](Scene& s) { s.open(); auto facts = s.facts(); facts.last = 99.8; s.opened(facts); s.at(50); s(event::Pause{}); s.at(99.8, 0.04); s(event::Play{}); s.sought(0); }},
      {"15", "the same, with a film whose sound goes on for long", [](Scene& s) { s.open(); auto facts = s.facts(); facts.last = 90; s.opened(facts); s.at(50); s(event::Pause{}); s.at(91, 0.04); s(event::Play{}); s.stays(); }},
      {"15", "Play after the end with a loop goes to the loop", [](Scene& s) { s.play(); s(event::LoopRange{60, 100}); s.done(60); s(event::Pause{}); s.at(100); s(event::Play{}); s.sought(60); }},
      {"15", "Play while a seek waits does not seek", [](Scene& s) { s.play(); s(event::Pause{}); s(event::Seek{100}); s(event::Play{}); s.stays(); }},
      {"15", "Play at the end of a stream of unknown length", [](Scene& s) { s.open("http://x/live"); s.opened(0, true); s.at(500); s(event::Pause{}); s(event::Play{}); s.stays(); }},
      {"15", "Play after the end of something of unknown length", [](Scene& s) { s.open("http://x/clip"); s.opened(0, true); s.at(50); s.ended(); s.need(s.file().ended, "it has not ended"); s(event::Play{}); s.sought(0); }},
      {"15", "Play after the end, while it opens again", [](Scene& s) { s.play(); s.at(100); s.ended(); s(event::Device{{7, true, "dac"}}); s(event::Play{}); s.here(0); s.need(s.plays(), "it does not play"); s.opened(); if (!s.today) s.sought(0); s.here(0); s.need(s.plays(), "it stops"); }},
      {"16", "commands without a file do nothing", [](Scene& s) {
         for (const Event& each : std::vector<Event>{event::Play{}, event::Pause{}, event::Toggle{}, event::Seek{3}, event::Skip{5}, event::Step{1}, event::Drag{3}, event::DragEnd{3}, event::NextChapter{}, event::ChooseText{}, event::ToggleText{}, event::AddText{"/a.srt"}, event::TextDelay{1},
                                                     event::Turn{1}, event::LoopKey{}, event::LoopPoint{true, 3}, event::LoopRange{1, 2}, event::EditFrom{3}, event::EditSpeed{2}, event::Checkpoint{}, event::CancelJob{}}) { s(each); s.quiet(text(each) + " does something"); } }, "Small", [](Scene&) {}},

      // --- Seeking
      {"17", "targets are brought into the file", [](Scene& s) { s.play(); s(event::Seek{400}); s.sought(100); s(event::Seek{-3}); s.sought(0); s(event::Seek{std::nan("")}); s.quiet("it goes to no number"); }},
      {"17", "only the newest seek's answer counts", [](Scene& s) { s.play(); s(event::Seek{70}); const auto first = s.said<effect::Seek>()->seek; s(event::Seek{80}); s(event::SeekDone{s.session(), first, 70}); s.here(80); s.at(70.1); s.here(80); s.done(79.9); s.here(79.9); s.at(80.2); s.here(80.2); }, "elsewhere", [](Scene&) {}},
      {"18", "two quick skips add up", [](Scene& s) { s.play(); s(event::Skip{5}); s.sought(35); s(event::Skip{5}); s.sought(40); s(event::Skip{-60}); s.sought(0); }},
      {"19", "a seek that fails", [](Scene& s) { s.play(); s(event::Seek{70}); s(event::SeekFailed{s.session(), s.seek()}); s.here(30); s.at(30.5); s.here(30.5); }, "elsewhere", [](Scene&) {}},
      {"19", "a seek that fails after one that did not", [](Scene& s) { s.play(); s(event::Seek{70}); const auto first = s.said<effect::Seek>()->seek; s(event::Seek{80}); s(event::SeekDone{s.session(), first, 70}); s(event::SeekFailed{s.session(), s.seek()}); s.here(70); }, "elsewhere", [](Scene&) {}},
      {"21", "Step", [](Scene& s) { s.play(); s(event::Step{1}); s.need(!s.said<effect::Step>() && s.settings().paused && !s.file().playing, "a step while playing does not just pause"); s(event::Step{-1}); s.need(s.said<effect::Step>() && s.said<effect::Step>()->direction == -1, "no step"); s.here(30); s.done(29.96); s.here(29.96); }},
      {"21", "Step back from the end", [](Scene& s) { s.play(); s.at(100); s.ended(); s(event::Step{-1}); s.need(s.said<effect::Step>() && (s.today || !s.file().ended), "no step, or still ended"); }},
      {"21", "Step takes the place of a seek", [](Scene& s) { s.play(); s(event::Pause{}); s(event::Seek{70}); const auto seek = s.said<effect::Seek>()->seek; s(event::Step{1}); s(event::SeekDone{s.session(), seek, 70}); s.here(70); s.done(70.04); s.here(70.04); }},
      {"21", "Step while opening only pauses", [](Scene& s) { s.open(); s(event::Step{1}); s.quiet(); s.need(!s.file().playing, "it plays"); }},
      {"22", "one preview at a time, then the newest", [](Scene& s) { s.play(); s(event::Drag{40}); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 40, "no preview"); const auto first = s.said<effect::Preview>()->seek; s(event::Drag{41}); s.need(!s.said<effect::Preview>(), "a second one"); s(event::Drag{42}); s.here(42); s(event::PreviewDone{s.session(), first}); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 42, "not the newest"); s(event::PreviewDone{s.session(), s.said<effect::Preview>()->seek}); s.quiet("it draws the same again"); }},
      {"22", "one preview at a time over two drags", [](Scene& s) { s.play(); s(event::Drag{40}); const auto first = s.said<effect::Preview>()->seek; s(event::DragEnd{45}); s(event::Drag{50}); s.need(!s.said<effect::Preview>(), "a second one"); s(event::PreviewDone{s.session(), first}); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 50, "not the newest"); }, "elsewhere", [](Scene&) {}},
      {"23", "a drag ends where it is let go", [](Scene& s) { s.play(); s(event::Drag{40}); s(event::DragEnd{44}); s.sought(44); s.here(44); s(event::DragEnd{50}); s.quiet("the end of no drag does something"); }, "elsewhere", [](Scene&) {}},
      {"23", "a drag that is called off", [](Scene& s) { s.play(); s(event::Drag{40}); s(event::DragEnd{}); s.stays(); s.here(30); s.need(!s.settings().paused && s.file().playing, "it does not play on"); }, "elsewhere", [](Scene&) {}},
      {"23", "a seek, a drag that is called off, and another device in between", [](Scene& s) { s.play(); s(event::Seek{6}); s(event::Drag{0}); s(event::Device{{7, true, "dac"}}); s.need(s.said<effect::OpenSession>() && s.said<effect::OpenSession>()->at == 6, "it opens under the finger"); s.here(0); s(event::DragEnd{}); s.here(6); s.opened(); s.here(6); s.stays(); }, "elsewhere", [](Scene&) {}},
      {"23", "the same, and the finger lets go", [](Scene& s) { s.play(); s(event::Seek{6}); s(event::Drag{50}); s(event::Device{{7, true, "dac"}}); s.opened(); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 50, "no picture"); s(event::DragEnd{55}); s.sought(55); }, "elsewhere", [](Scene&) {}},
      {"24", "a skip ends a drag", [](Scene& s) { s.play(); s(event::Drag{40}); s(event::Skip{5}); s.sought(45); s.need(!s.settings().paused, "still paused"); s(event::DragEnd{70}); s.quiet("the drag was still on"); }, "elsewhere", [](Scene&) {}},
      {"25", "a drag while opening", [](Scene& s) { s.open(); s(event::Drag{40}); s.quiet(); s.here(40); s.opened(); s.stays(); s.need(s.said<effect::Preview>() && s.said<effect::Preview>()->to == 40 && s.settings().paused, "the drag does not go on"); s(event::DragEnd{41}); s.sought(41); }, "OpeningCounts", [](Scene&) {}},
      {"25", "a drag while opening, let go", [](Scene& s) { s.open(); s(event::Drag{40}); s(event::DragEnd{41}); s.quiet(); s.here(41); s.opened(); s.sought(41); }, "OpeningCounts", [](Scene&) {}},
      {"25", "a drag while opening, called off", [](Scene& s) { s.open(kFilm, {}, 20); s(event::Drag{40}); s(event::DragEnd{}); s.here(20); s.opened(); s.stays(); }, "OpeningCounts", [](Scene&) {}},
      {"26", "chapters", [](Scene& s) { s.play(21); s.need(s.file().chapter == 1, "another chapter is here"); s(event::NextChapter{}); s.sought(40); s.need(s.told<message::Chapter>() && s.told<message::Chapter>()->index == 2 && s.file().chapter == 2, "it does not tell"); s(event::NextChapter{}); s.sought(60); s(event::NextChapter{}); s.quiet("there is no chapter after the last"); s(event::GoChapter{0}); s.sought(0); s(event::GoChapter{9}); s.quiet(); }},
      {"26", "the chapter before", [](Scene& s) { s.play(23); s(event::PreviousChapter{}); s.sought(20); s.done(20); s.at(21.9); s(event::PreviousChapter{}); s.sought(0); s(event::PreviousChapter{}); s.sought(0); }},

      // --- The end, and loops
      {"27", "the end", [](Scene& s) { s.play(); s.at(100); s.ended(); s.need(s.file().ended && !s.file().playing && s.settings().paused, "it has not ended"); s.stays(); }},
      {"27", "the picture ends before the sound", [](Scene& s) { s.play(); s.at(88); s.ended(); s.here(100); s.need(s.file().ended, "it has not ended"); }},
      {"56", "a file that has ended is finished, wherever its last picture was", [](Scene& s) { s.play(); s.at(88); s.ended(); s(event::Checkpoint{}); s.need(s.said<effect::SavePosition>() && !s.said<effect::SavePosition>()->seconds, "it is remembered at its last picture"); }},
      {"27", "an end while a seek waits is none", [](Scene& s) { s.play(); s(event::Seek{10}); s.ended(); s.quiet(); s.need(s.file().playing, "it ends"); }, "elsewhere", [](Scene&) {}},
      {"27", "an end that counts after all: the seek fails", [](Scene& s) { s.play(); s(event::Seek{10}); s.ended(); s(event::SeekFailed{s.session(), s.seek()}); s.need(s.file().ended && !s.file().playing && s.settings().paused, "shown playing at the end"); s.here(100); }, "elsewhere", [](Scene&) {}},
      {"27", "an end that counts after all: the drag is called off", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s.open("/v/a.mkv"); s.opened(); s.at(99); s(event::Drag{50}); s.ended(); s.need(s.file().playing, "it ends under the finger"); s(event::DragEnd{}); s.asks("/v/b.mkv"); }, "elsewhere", [](Scene&) {}},
      {"27", "a file that repeats, and cannot go back", [](Scene& s) { s.play(); s(event::QueueRepeat{Repeat::One}); s.at(100); s.ended(); s.sought(0); s(event::SeekFailed{s.session(), s.seek()}); s.stays("it tries for ever"); s.need(s.file().ended && !s.file().playing && s.settings().paused, "shown playing at the end"); }, "elsewhere", [](Scene&) {}},
      {"27", "an end that the seek left behind", [](Scene& s) { s.play(); s(event::Seek{10}); s.ended(); s.done(10); s(event::Drag{50}); s(event::DragEnd{}); s.here(10); s.need(s.file().playing && !s.file().ended, "it ends late"); }, "elsewhere", [](Scene&) {}},
      {"27", "an end while paused stays there", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s.open("/v/a.mkv"); s.opened(); s(event::Pause{}); s.at(100); s.ended(); s.need(!s.said<effect::OpenEntry>() && !s.file().playing, "it goes on"); }},
      {"27", "a loop comes before the queue", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s.open("/v/a.mkv"); s.opened(); s(event::LoopRange{50, 100}); s.done(50); s.at(100); s.ended(); s.sought(50); s.need(!s.said<effect::OpenEntry>() && s.plays(), "the queue goes on"); }},
      {"28", "three presses of the loop key", [](Scene& s) { s.play(); s(event::LoopKey{}); s.loop(LoopChange::Started); s.at(40); s(event::LoopKey{}); s.loop(LoopChange::Set); s.between(30, 40); s.sought(30); s.done(30); s(event::LoopKey{}); s.loop(LoopChange::Cleared); s.stays(); }},
      {"28", "the end before the start swaps them", [](Scene& s) { s.play(); s(event::LoopKey{}); s(event::Seek{12}); s(event::LoopKey{}); s.between(12, 30); s.stays("it goes where it is"); }},
      {"28", "too close", [](Scene& s) { s.play(); s(event::LoopKey{}); s.at(30.05); s(event::LoopKey{}); s.loop(LoopChange::TooShort); s.need(std::holds_alternative<loop::From>(s.file().loop.value), "the start is gone"); }},
      {"29", "dragging the ends", [](Scene& s) { s.play(); s(event::LoopPoint{false, 20}); s.loop(LoopChange::Started); s(event::LoopPoint{true, 50}); s.between(20, 50); s(event::LoopPoint{false, 25}); s.between(25, 50); s(event::LoopPoint{true, 400}); s.between(25, 100); s(event::LoopPoint{false, 100}); s.need(std::holds_alternative<loop::From>(s.file().loop.value), "a start at the end keeps the end"); }},
      {"29", "an end without a start, or before it", [](Scene& s) { s.play(); s(event::LoopPoint{true, 50}); s.between(0, 50); s(event::LoopPoint{false, 40}); s(event::LoopPoint{true, 35}); s.between(0, 35); }},
      {"30", "a new loop plays", [](Scene& s) { s.play(); s(event::LoopRange{50, 60}); s.loop(LoopChange::Set); s.sought(50); s(event::ClearLoop{}); s.loop(LoopChange::Cleared); s(event::ClearLoop{}); s.quiet("no loop is cleared aloud"); }},
      {"31", "playback goes round", [](Scene& s) { s.play(); s(event::LoopRange{25, 40}); s.at(39.9); s.at(40.01); s.sought(25); s.need(s.file().playing && !s.said<effect::Apply>(), "it stops"); }},
      {"31", "a seek past the end of a loop leaves it", [](Scene& s) { s.play(); s(event::LoopRange{25, 40}); s(event::Seek{70}); s.done(70); s.at(70.1); s.stays(); s.at(71); s.stays(); }},
      {"31", "a jump over the end does not count", [](Scene& s) { s.play(); s(event::LoopRange{25, 40}); s.at(30); s.at(45); s.stays(); }},
      {"31", "at 4 times the speed steps are longer", [](Scene& s) { s.play(); s(event::Rate{4}); s(event::LoopRange{25, 40}); s.at(38); s.at(41.5); s.sought(25); }},
      {"31", "a loop to the end waits for the end", [](Scene& s) { s.play(); s(event::LoopRange{80, 100}); s.done(80); s.at(99.97); s.at(100); s.stays("it goes round before the end"); s.ended(); s.sought(80); s.need(s.plays() && !s.settings().paused, "it stops"); }},
      {"31", "the end outside a loop is the end", [](Scene& s) { s.play(); s(event::LoopRange{25, 40}); s(event::Seek{90}); s.done(90); s.at(100); s.ended(); s.stays(); s.need(s.file().ended, "it has not ended"); }},
      {"31", "paused inside a loop", [](Scene& s) { s.play(); s(event::LoopRange{25, 40}); s.at(39.9); s(event::Pause{}); s.at(40.1); s.stays(); }},
      {"32", "an engine repeats by itself, and not with a loop", [](Scene& s) { s.play(); s(event::QueueRepeat{Repeat::One}); s.need(s.settings().repeat, "it is not told"); s(event::LoopRange{25, 40}); s.need(!s.settings().repeat, "it repeats over the loop"); s(event::ClearLoop{}); s.need(s.settings().repeat, "it does not repeat any more"); }},
      {"33", "a remembered loop is told once", [](Scene& s) { auto memory = nothing(); memory.loop = Span{20, 40}; s.open(kFilm, memory); s.need(!s.told<message::Loop>(), "too early"); s.opened(); s.loop(LoopChange::Kept); s.between(20, 40); s.at(1); s.quiet("twice"); }, "Small", [](Scene& s) { auto memory = nothing(); memory.loop = Span{20, 40}; s.open(kFilm, memory); s.opened(); s.between(20, 40); s.at(1); s.loop(LoopChange::Kept); s.at(2); s.quiet("twice"); }},
      {"33", "a remembered loop behind the place where it opens", [](Scene& s) { auto memory = nothing(); memory.loop = Span{20, 40}; s.open(kFilm, memory, 60); s.opened(); s.need(!s.told<message::Loop>(), "it is not in it"); s.stays(); s(event::Seek{10}); s.need(!s.told<message::Loop>(), "too early"); s.done(10); s.loop(LoopChange::Kept); }, "ResumeOpens", [](Scene&) {}},
      {"33", "a remembered loop that is changed first", [](Scene& s) { auto memory = nothing(); memory.loop = Span{20, 40}; s.open(kFilm, memory); s(event::ClearLoop{}); s.opened(); s.need(!s.told<message::Loop>(), "it tells of a loop that is gone"); }},
      {"33", "a remembered loop that is replaced first", [](Scene& s) { auto memory = nothing(); memory.loop = Span{20, 40}; s.open(kFilm, memory); s(event::LoopRange{0, 50}); s.loop(LoopChange::Set); s.opened(); s.need(!s.told<message::Loop>(), "it tells of a loop that is new"); }},

      // --- Levels
      {"34", "a record with a volume that is none", [](Scene& s) { s.prefs([](Prefs& p) { p.remember_volume = true; }); s(event::Volume{0.5}); auto memory = nothing(); memory.volume = std::numeric_limits<double>::quiet_NaN(); s.open(kFilm, memory); s.need(s.settings().volume == 0.5, "it is taken"); }, "elsewhere", [](Scene&) {}},
      {"34", "volume and rate", [](Scene& s) { s.play(); s(event::Mute{true}); s.need(s.settings().muted, "not muted"); s(event::Volume{0.5}); s.need(!s.settings().muted && s.settings().volume == 0.5, "Volume does not unmute"); s(event::Volume{9}); s.need(s.core.view().volume == 2, "beyond the maximum"); s(event::Rate{9}); s.need(s.settings().rate == 4, "beyond 4"); s(event::Rate{1.1}); s.need(s.settings().rate == 1.09375, "not the nearest 1/64"); s.open("/v/b.mkv"); s.need(s.settings().volume == 2 && s.settings().rate == 1.09375, "they do not stay"); }},
      {"35", "a lower maximum lowers, and stays muted", [](Scene& s) { s.play(); s(event::Volume{1.8}); s(event::Mute{true}); s.prefs([](Prefs& p) { p.maximum_volume = 1; }); s.need(s.core.view().volume == 1 && s.told<message::VolumeLowered>(), "it does not lower, or not aloud"); s.need(s.core.view().muted, "it unmutes"); }},
      {"35", "a maximum above the volume says nothing", [](Scene& s) { s.play(); s.prefs([](Prefs& p) { p.maximum_volume = 1.5; }); s.quiet(); }},

      // --- Tracks
      {"36", "what is asked for about a new file", [](Scene& s) { auto memory = nothing(); memory.text = textmemory::Beside{"/subs/x.srt"}; s.open(kFilm, memory); s.need(s.said<effect::ReadTracks>() && s.said<effect::ReadBeside>() && s.said<effect::ReadBeside>()->also == "/subs/x.srt", "not asked"); s.opened(); s.tracks({kAudio1}, {}); s.open(); s.need(!s.said<effect::ReadTracks>() && !s.said<effect::ReadBeside>() && s.file().audio_tracks.size() == 1, "the same file is read again"); s.open("http://x/y"); s.need(!s.said<effect::ReadTracks>(), "an address is read"); }, "elsewhere", [](Scene&) {}},
      {"36", "the same file keeps the subtitle files it was given", [](Scene& s) { s.play(); s(event::AddText{"/d/a.srt"}); auto memory = s.saved(); s.open(kFilm, memory); s.text_is(beside("/d/a.srt")); s.open(); s.need(s.file().text_tracks.size() == 4, "they are gone"); s.text_is(std::nullopt); }, "elsewhere", [](Scene&) {}},
      {"37", "the list is that of the engine that plays", [](Scene& s) { s.open(); s.opened(s.facts(100, true)); s.tracks({kAudio1}, {own(20)}, {0, 9}); s.need(s.file().audio_tracks.size() == 1, "the readers' list does not stand in"); s(event::Listed{s.session(), {kAudio1, kAudio3}, {own(20), own(40)}, {0}}); s.need(s.file().audio_tracks.size() == 2 && s.file().text_tracks.size() == 2 && s.file().chapters.size() == 1, "not mpv's list"); s.tracks({kAudio1}, {own(20)}); s.need(s.file().audio_tracks.size() == 2, "the readers' list replaces mpv's"); s(event::Tracks{"/v/gone.mkv", true, {}, {}, {}}); s.need(s.file().audio_tracks.size() == 2, "another file's list counts"); }},
      {"37", "the native engine follows mpv in a re-opening", [](Scene& s) { s.open(); auto facts = s.facts(100, true); facts.live = false; s.opened(facts); s.tracks({kAudio1}, {}); s(event::Listed{s.session(), {kAudio1, kAudio3}, {}, {}}); s(event::Device{{7, true, "dac"}}); s.need(s.file().audio_tracks.size() == 2, "the list goes before the engine"); s.opened(); s.need(s.file().audio_tracks.size() == 1, "mpv's list stays"); }},
      {"37", "mpv's list goes with mpv", [](Scene& s) { s.open(); s.opened(s.facts(100, true)); s.tracks({kAudio1}, {}); s(event::Listed{s.session(), {kAudio1, kAudio3}, {}, {}}); s.open(); s.need(s.file().audio_tracks.size() == 1, "it stays while the file opens again"); s.opened(); s.need(s.file().audio_tracks.size() == 1, "it stays with the native engine"); }},
      {"38", "the order of subtitles", [](Scene& s) { s.play(); s(event::Beside{kFilm, {{"/v/film.de.srt", false}, {"/v/film.de.srt", false}}}); s(event::SawCaptions{s.session()}); const auto& all = s.file().text_tracks; s.need(all.size() == 5 && all[3].key.origin == Origin::Captions && all[4].key.path == "/v/film.de.srt", "another order, or one twice"); }, "Small", [](Scene&) {}},
      {"39", "automatic: a file beside with the same name", [](Scene& s) { s.play(); s.text_is(std::nullopt); s(event::Beside{kFilm, {{"/v/film.de.srt", false}, {"/v/film.srt", true}}}); s.text_is(beside("/v/film.srt")); s.need(!s.said<effect::SaveMemory>(), "it is stored"); }, "NoDefaults", [](Scene& s) { s.play(); s.text_is(std::nullopt); s(event::Beside{kFilm, {{"/v/film.de.srt", false}, {"/v/film.srt", true}}}); s.text_is(beside("/v/film.srt")); }},
      {"39", "automatic: forced before default, then rank", [](Scene& s) { s.open(); s.opened(); s.tracks({}, {own(20, true), own(23, false, true), own(26, false, true, 0)}); s.text_is(file(26)); }},
      {"39", "automatic: default, the earlier of equals", [](Scene& s) { s.open(); s.opened(); s.tracks({}, {own(20), own(23, true), own(26, true)}); s.text_is(file(23)); }},
      {"39", "automatic: captions for the deaf", [](Scene& s) { s.prefs([](Prefs& p) { p.captions_for_deaf = true; }); s.open(); s.opened(); auto deaf = own(26, false, false, 2, "en"); deaf.for_deaf = true; s.tracks({}, {own(20), own(23, false, false, 2, "en"), deaf}); s.text_is(file(26)); s.prefs([](Prefs&) {}); s.text_is(std::nullopt); }, "Small", [](Scene& s) { s.prefs([](Prefs& p) { p.captions_for_deaf = true; }); s.open(); s.opened(); auto deaf = own(26, false, false, 2, "en"); deaf.for_deaf = true; s.tracks({}, {own(20), own(23, false, false, 2, "en"), deaf}); s.text_is(file(26)); }},
      {"40", "another language that the person reads, once", [](Scene& s) { s.play(30, true); s.need(!s.settings().audio, "it asks without need"); s.open("/v/b.mkv"); s.opened(100, true); auto mine = kAudio3; mine.rank = 0; mine.default_ = true; s(event::Tracks{"/v/b.mkv", true, {kAudio1, mine, kAudio5}, {}, {}}); s.need(s.settings().audio == 3, "not asked for"); s(event::AudioIs{s.session(), 3, 1}); s.need(!s.settings().audio && !s.told<message::AudioRefused>(), "a refusal is told, or it goes on asking"); }},
      {"40", "not one that is no default", [](Scene& s) { s.open(); s.opened(); auto mine = kAudio3; mine.rank = 0; s.tracks({kAudio1, mine}, {}); s.need(!s.settings().audio && !s.said<effect::OpenSession>(), "it is asked for"); }},
      {"41", "a remembered track is waited for", [](Scene& s) { auto memory = nothing(); memory.text = textmemory::Beside{"/subs/late.srt"}; s.open(kFilm, memory); s.opened(); s.tracks({}, {own(20, true)}); s.text_is(file(20)); s(event::Beside{kFilm, {{"/subs/late.srt", false}}}); s.text_is(beside("/subs/late.srt")); }},
      {"41", "one that never comes stays remembered", [](Scene& s) { auto memory = nothing(); memory.text = textmemory::File{{77, 5}}; s.open(kFilm, memory); s.opened(); s.tracks({}, {own(20)}); s(event::TextDelay{1}); s.need(s.saved().text == TextMemory(textmemory::File{{77, 0}}) || s.saved().text == TextMemory(textmemory::File{{77, 5}}), "it is forgotten"); }, "TrackIds", [](Scene&) {}},
      {"41", "a remembered audio track is asked for at once", [](Scene& s) { auto memory = nothing(); memory.audio = TrackPlace{5, 2}; s.open(kFilm, memory); s.need(s.settings().audio == 5 && s.file().audio_wanted == 5, "not asked for"); auto facts = s.facts(); facts.audio = 5; s.opened(facts); s.tracks({kAudio1, kAudio3, kAudio5}, {}); s.need(!s.said<effect::OpenSession>() && !s.told<message::AudioRefused>() && s.file().audio == 5, "opened twice, or refused"); }},
      {"41", "a remembered audio track that the list does not have", [](Scene& s) { auto memory = nothing(); memory.audio = TrackPlace{9, 3}; s.open(kFilm, memory); s.opened(); s.need(!s.told<message::AudioRefused>() && !s.said<effect::OpenSession>(), "told, or tried again"); s.tracks({kAudio1, kAudio3}, {}); s.need(!s.told<message::AudioRefused>() && !s.said<effect::OpenSession>() && s.file().audio == 1, "told, or tried again"); s(event::TextDelay{1}); s.need(s.saved().audio && s.saved().audio->id == 9, "forgotten"); }, "TrackIds", [](Scene&) {}},
      {"41", "the other engine knows it", [](Scene& s) { auto memory = nothing(); memory.audio = TrackPlace{5, 2}; memory.text = textmemory::File{{40, 3}}; s.open(kFilm, memory); s.opened(); s.tracks({kAudio1}, {own(20, true)}); s.text_is(file(20)); auto facts = s.facts(100, true); facts.audio = facts.audio_asked = 5; s.opened(facts, 3); s(event::Listed{s.session(), {kAudio1, kAudio5}, {own(20, true), own(40)}, {}}); s.text_is(file(40)); s.need(s.file().audio == 5 && s.settings().audio == 5, "it does not play"); }},
      {"43c", "a refusal is told when the list comes", [](Scene& s) { auto memory = nothing(); memory.audio = TrackPlace{5, 2}; s.open(kFilm, memory); s.opened(); s.need(!s.told<message::AudioRefused>(), "too early"); s.tracks({kAudio1, kAudio3, kAudio5}, {}); s.need(s.told<message::AudioRefused>() && s.told<message::AudioRefused>()->id == 5 && s.settings().audio == 1, "not told, or asked for again"); }, "elsewhere", [](Scene&) {}},
      {"42", "ToggleText", [](Scene& s) { s.play(); s(event::ToggleText{}); s.text_is(file(20)); s(event::ChooseText{file(26)}); s(event::ToggleText{}); s.text_is(std::nullopt); s(event::ToggleText{}); s.text_is(file(26)); }},
      {"42", "ToggleText with none", [](Scene& s) { s.open(); s.opened(); s(event::ToggleText{}); s.refused(why::NoText{}); }},
      {"43a", "a file that is added", [](Scene& s) { s.play(); s(event::AddText{"/d/a.srt"}); s.text_is(beside("/d/a.srt")); s.need(s.saved().text == TextMemory(textmemory::Beside{"/d/a.srt"}), "not stored"); s(event::AddText{"/d/a.srt"}); s.need(s.file().text_tracks.size() == 4, "listed twice"); }},
      {"43a", "files that come with Open", [](Scene& s) { s.open(kFilm, {}, 0, {"/d/a.srt", "/d/b.srt"}); s.text_is(beside("/d/b.srt")); s.need(s.settings().text == beside("/d/b.srt") && s.file().text_tracks.size() == 2, "the engine opens without"); s.open("/v/b.mkv"); s.need(s.file().text_tracks.empty() && !s.file().text, "they stay for the next file"); }, "OpeningCounts", [](Scene& s) { s.open(kFilm, {}, 0, {"/d/a.srt", "/d/b.srt"}); s.opened(); s.tracks({}, {}); s(event::Beside{kFilm, {}}); s.text_is(beside("/d/b.srt")); }},
      {"41", "an old record of a track that never comes stays", [](Scene& s) { auto memory = nothing(); memory.audio = TrackPlace{0, 5}; s.open(kFilm, memory); s.opened(); s.tracks({kAudio1, kAudio3}, {}); s(event::Volume{0.5}); s.need(s.said<effect::SaveMemory>() && s.said<effect::SaveMemory>()->memory.audio == TrackPlace{0, 5}, "it is forgotten"); }, "elsewhere", [](Scene&) {}},
      {"43b", "a file that came with Open and cannot be read: the remembered track", [](Scene& s) { auto memory = nothing(); memory.text = textmemory::File{{23, 1}}; s.open(kFilm, memory, 0, {"/d/a.srt"}); s.opened(); s.tracks({kAudio1}, {own(20, true), own(23)}); s(event::TextUnreadable{{Origin::Beside, 0, "/d/a.srt"}}); s.need(s.settings().text == own(23).key, "it does not come back"); }, "elsewhere", [](Scene&) {}},
      {"43b", "a file that cannot be read", [](Scene& s) { s.play(); s(event::ChooseText{file(23)}); s(event::AddText{"/d/a.srt"}); s(event::TextUnreadable{beside("/d/a.srt")}); s.need(s.told<message::TextUnreadable>() && s.file().text_tracks.size() == 3, "not told, or still listed"); s.text_is(file(23)); }, "elsewhere", [](Scene&) {}},
      {"43c", "an audio track that is refused", [](Scene& s) { s.play(); s(event::ChooseAudio{5}); s.need(s.said<effect::OpenSession>() && s.settings().audio == 5, "not asked for"); auto facts = s.facts(); facts.audio = 1; s.opened(facts); s.need(s.told<message::AudioRefused>() && s.told<message::AudioRefused>()->id == 5 && s.file().audio == 1, "not told"); s.need(!s.said<effect::OpenSession>() && s.saved().audio == TrackPlace{1, 0}, "tried again, or remembered"); }},
      {"43c", "an audio track that is taken", [](Scene& s) { s.play(); s(event::ChooseAudio{3}); auto facts = s.facts(); facts.audio = 3; s.opened(facts); s.need(s.told<message::AudioNow>() && s.told<message::AudioNow>()->id == 3, "not told"); }},
      {"43c", "an answer to an older choice is no refusal", [](Scene& s) { s.play(30, true); s(event::ChooseAudio{3}); s(event::ChooseAudio{5}); s(event::AudioIs{s.session(), 3, 3}); s.need(!s.told<message::AudioRefused>() && s.settings().audio == 5, "it takes it for one"); s(event::AudioIs{s.session(), 5, 5}); s.need(s.told<message::AudioNow>() && s.told<message::AudioNow>()->id == 5, "not told"); }},
      {"43c", "a refused track that is chosen again is asked for again", [](Scene& s) { s.play(); s(event::ChooseAudio{5}); auto facts = s.facts(); facts.audio = 1; s.opened(facts); s.need(s.told<message::AudioRefused>(), "not told"); s(event::ChooseAudio{5}); s.need(s.said<effect::OpenSession>() && s.settings().audio == 5, "not asked for"); }, "elsewhere", [](Scene&) {}},
      {"43d", "a second choice while the first is opening", [](Scene& s) { s.play(); s(event::ChooseAudio{3}); s(event::ChooseAudio{5}); auto facts = s.facts(); facts.audio = facts.audio_asked = 3; s.opened(facts); s.need(s.said<effect::OpenSession>() && s.settings().audio == 5, "it is lost"); }, "LastChoice",
       [](Scene& s) { s.play(); s(event::ChooseAudio{3}); s(event::ChooseAudio{5}); auto facts = s.facts(); facts.audio = facts.audio_asked = 3; s.opened(facts); s.need(!s.said<effect::OpenSession>(), "it is not ignored"); }},
      {"43", "the same file opened again keeps its audio track", [](Scene& s) { s.play(); s(event::ChooseAudio{3}); auto facts = s.facts(); facts.audio = 3; s.opened(facts); auto memory = nothing(); memory.audio = TrackPlace{3, 1}; s.open(kFilm, memory); s.need(s.settings().audio == 3 && !s.told<message::AudioRefused>(), "it is opened with another, or told to be refused"); }, "elsewhere", [](Scene&) {}},
      {"43d", "there and back again, and the last choice wins", [](Scene& s) { s.play(30, true); s(event::ChooseAudio{5}); s(event::ChooseAudio{1}); s(event::ChooseAudio{5}); for (const std::uint64_t each : {5, 1, 5}) { s(event::AudioIs{s.session(), each, each}); s.need(s.settings().audio == 5 && !s.told<message::AudioRefused>(), "an older answer undoes it"); } s.need(s.file().audio == 5, "another is shown"); }, "elsewhere", [](Scene&) {}},
      {"43d", "a track that is not listed cannot be chosen", [](Scene& s) { s.play(); s(event::ChooseAudio{9}); s.quiet(); s(event::ChooseText{file(99)}); s.quiet(); }},
      {"43e", "delays", [](Scene& s) { s.play(); s(event::TextDelay{-0.12345}); s.need(std::abs(s.settings().text_delay + 0.123) < 1e-9, "not to the millisecond"); s(event::TextDelay{100}); s.need(s.settings().text_delay == 60, "beyond 60"); s(event::AudioDelay{1}); s.need(s.settings().audio_delay == 0, "an engine that cannot is told"); s.open("/v/b.mkv"); s.opened(100, true); s(event::AudioDelay{-20}); s.need(s.settings().audio_delay == -10, "beyond -10"); }},

      // --- Queue
      {"44", "the next one plays", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s.open("/v/a.mkv"); s.opened(); s.at(100); s.ended(); s.asks("/v/b.mkv"); s.queue({"/v/a.mkv", "/v/b.mkv"}, 1); }},
      {"44", "a folder's neighbour only if the setting says so", [](Scene& s) { s.play(); s(event::Folder{kFilm, {"/v/a.mkv", kFilm, "/v/z.mkv"}}); s.queue({"/v/a.mkv", kFilm, "/v/z.mkv"}, 1); s.at(100); s.ended(); s.need(!s.said<effect::OpenEntry>(), "it goes on"); s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s(event::Play{}); s.done(0); s.at(100); s.ended(); s.asks("/v/z.mkv"); }},
      {"45", "a name in the queue moves to it", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s.open("/v/b.mkv"); s.queue({"/v/a.mkv", "/v/b.mkv"}, 1); s.need(!s.said<effect::ListFolder>(), "it lists the folder"); s.open("/v/c.mkv"); s.queue({"/v/c.mkv"}, 0); s.need(s.said<effect::ListFolder>() && s.said<effect::ListFolder>()->neighbours && s.said<effect::ListFolder>()->path == "/v/c.mkv", "it does not list the folder"); }},
      {"45", "a list that comes too late", [](Scene& s) { s.open("/v/a.mkv"); s(event::QueueAdd{{"/v/x.mkv"}}); s(event::Folder{"/v/a.mkv", {"/v/a.mkv", "/v/b.mkv"}}); s.queue({"/v/a.mkv", "/v/x.mkv"}, 0); }},
      {"46", "the end came before the folder's list", [](Scene& s) { s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s.play(); s.at(100); s.ended(); s.need(s.file().ended, "it has not ended"); s(event::Folder{kFilm, {kFilm, "/v/z.mkv"}}); s.asks("/v/z.mkv"); }},
      {"46", "the same, and a command in between", [](Scene& s) { s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s.play(); s.at(100); s.ended(); s(event::Play{}); s(event::Folder{kFilm, {kFilm, "/v/z.mkv"}}); s.need(!s.said<effect::OpenEntry>(), "it goes on"); }},
      {"46", "Pause at the end is a command too", [](Scene& s) { s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s.play(); s.at(100); s.ended(); s(event::Pause{}); s(event::Folder{kFilm, {kFilm, "/v/z.mkv"}}); s.need(!s.said<effect::OpenEntry>(), "it goes on"); }},
      {"46", "a file that fails at its end does not go on", [](Scene& s) { s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s.play(); s.at(100); s.ended(); s(event::Failed{s.session(), "gone"}); s(event::Folder{kFilm, {kFilm, "/v/z.mkv"}}); s.need(!s.said<effect::OpenEntry>(), "it goes on"); }},
      {"46", "another folder's list is not the one it waits for", [](Scene& s) { s.prefs([](Prefs& p) { p.at_end = AtEnd::Next; }); s.play(); s(event::QueueFolder{"/f/1"}); s.at(100); s.ended(); s(event::Folder{"/f/1", {"/f/1/a.mkv"}}); s.need(!s.said<effect::OpenEntry>(), "it goes on by itself"); s.queue({kFilm, "/f/1/a.mkv"}, 0); s(event::Folder{kFilm, {kFilm, "/v/z.mkv"}}); s.need(!s.said<effect::OpenEntry>(), "it goes on by itself"); s.queue({kFilm, "/f/1/a.mkv"}, 0); }},
      {"47", "repeat", [](Scene& s) { s.play(); s(event::AtEndChosen{AtEnd::Loop}); s.need(s.core.view().repeat == Repeat::One, "Loop does not repeat one"); s.at(100); s.ended(); s.sought(0); s.need(s.plays(), "it stops"); s(event::QueueAdd{{"/v/b.mkv"}}); s.need(s.core.view().repeat == Repeat::Off, "a queue made by hand repeats one"); s(event::QueueRepeat{Repeat::All}); s(event::AtEndChosen{AtEnd::Stop}); s.need(s.core.view().repeat == Repeat::Off, "the setting does not win again"); }},
      {"47", "repeat all over one entry repeats it", [](Scene& s) { s.play(); s(event::QueueRepeat{Repeat::All}); s.need(s.settings().repeat, "the engine is not told"); s.at(100); s.ended(); s.sought(0); s.need(s.plays(), "it stops"); }, "Small", [](Scene& s) { s.play(); s(event::QueueRepeat{Repeat::All}); s.at(100); s.ended(); s.sought(0); }},
      {"48", "next, previous, jump", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv", "/v/c.mkv"}}); s.open("/v/a.mkv"); s.opened(); s.need(s.core.view().next && !s.core.view().previous, "a wrong offer"); s(event::Next{}); s.asks("/v/b.mkv"); s(event::Next{}); s.asks("/v/c.mkv"); s(event::Next{}); s.quiet("past the last"); s.open("/v/c.mkv"); s.opened(); s.at(4); s(event::Previous{}); s.sought(0); s.done(0); s(event::Previous{}); s.asks("/v/b.mkv"); s(event::Jump{0}); s.asks("/v/a.mkv"); s(event::Jump{7}); s.quiet(); }},
      {"48", "repeat all joins the ends", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv"}}); s(event::QueueRepeat{Repeat::All}); s.open("/v/b.mkv"); s.opened(); s.at(100); s.ended(); s.asks("/v/a.mkv"); }},
      {"48", "a file that fails is passed", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv", "/v/c.mkv"}}); s.open("/v/a.mkv"); s.opened(); s(event::Next{}); s.open("/v/b.mkv"); s(event::Failed{s.session(), "x"}); s(event::Next{}); s.asks("/v/c.mkv"); s.queue({"/v/a.mkv", "/v/b.mkv", "/v/c.mkv"}, 2); }},
      {"49", "subtitles of an entry", [](Scene& s) { s(event::QueueOpen{{{"/v/a.mkv", {"/d/a.srt"}}, {"/v/b.mkv", {}}}}); s.asks("/v/a.mkv"); s.open("/v/a.mkv", {}, 0, {"/d/z.srt"}); s.need(s.file().text_tracks.size() == 2 && s.file().text_tracks[0].key == beside("/d/a.srt"), "not added first"); s.text_is(beside("/d/z.srt")); }, "OpeningCounts", [](Scene&) {}},
      {"49", "an entry that is removed and added again brings nothing", [](Scene& s) { s(event::QueueOpen{{{"/v/a.mkv", {}}, {"/v/b.mkv", {"/d/b.srt"}}}}); s.open("/v/a.mkv"); s(event::QueueRemove{1}); s(event::QueueAdd{{"/v/b.mkv"}}); s(event::Next{}); s.asks("/v/b.mkv"); s.open("/v/b.mkv"); s.need(s.file().text_tracks.empty(), "its old subtitle files are back"); }, "OpeningCounts", [](Scene&) {}},
      {"50", "opening and adding", [](Scene& s) { s(event::QueueOpen{{{"/v/a.mkv", {}}}}); s.quiet("one file is no queue"); s(event::QueueOpen{{{"/v/a.mkv", {}}, {"/v/b.mkv", {}}}}); s.asks("/v/a.mkv"); s(event::QueueAdd{{"/v/b.mkv", "/v/c.mkv"}}); s.queue({"/v/a.mkv", "/v/b.mkv", "/v/c.mkv"}, 0); }},
      {"50", "5,000 and no more", [](Scene& s) { std::vector<std::string> names; for (int i = 0; i != 5100; ++i) names.push_back("/q/" + std::to_string(i) + ".mkv"); s(event::QueueAdd{names}); s.need(s.core.view().queue.size() == 5000 && s.core.view().queue.back() == "/q/4999.mkv", "another number"); }},
      {"50", "folders, one after the other, at most 8", [](Scene& s) { s(event::QueueFolder{"/f/1"}); s.need(s.said<effect::ListFolder>() && !s.said<effect::ListFolder>()->neighbours, "not listed"); s(event::QueueFolder{"/f/2"}); s.quiet("two at once"); s(event::Folder{"/f/1", {"/f/1/a.mkv"}}); s.need(s.said<effect::ListFolder>() && s.said<effect::ListFolder>()->path == "/f/2", "the next one is not listed"); for (int i = 3; i != 10; ++i) s(event::QueueFolder{"/f/" + std::to_string(i)}); s.quiet("8 are too many"); s(event::QueueFolder{"/f/10"}); s.refused(why::Busy{}); s.queue({"/f/1/a.mkv"}, 0); s(event::QueueClear{}); }},
      {"50", "Clear with one entry leaves a folder that is due", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv"}}); s(event::QueueFolder{"/f/1"}); s.need(s.core.view().listing, "nothing is due"); s(event::QueueClear{}); s.quiet(); s(event::Folder{"/f/1", {"/f/1/b.mkv"}}); s.queue({"/v/a.mkv", "/f/1/b.mkv"}, 0); s.need(!s.core.view().listing, "still due"); }},
      {"51", "remove, clear, move", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv", "/v/c.mkv"}}); s.open("/v/b.mkv"); s(event::QueueMove{1, 0}); s.queue({"/v/b.mkv", "/v/a.mkv", "/v/c.mkv"}, 0); s(event::QueueRemove{0}); s.asks("/v/a.mkv"); s(event::QueueRemove{1}); s.queue({"/v/a.mkv"}, 0); s(event::QueueRemove{0}); s.queue({"/v/a.mkv"}, 0); s(event::QueueAdd{{"/v/d.mkv"}}); s(event::QueueClear{}); s.queue({"/v/a.mkv"}, 0); }},
      {"51", "shuffle puts the current one first", [](Scene& s) { s(event::QueueAdd{{"/v/a.mkv", "/v/b.mkv", "/v/c.mkv", "/v/d.mkv"}}); s.open("/v/c.mkv"); s(event::QueueShuffle{7}); s.need(s.core.view().current == 0 && s.core.view().queue[0] == "/v/c.mkv" && s.core.view().queue.size() == 4, "it does not"); }},
      {"52", "a queue from last time", [](Scene& s) { s(event::QueueRestore{{"/v/a.mkv", "/v/b.mkv"}, 1}); s.quiet("it opens something"); s.queue({"/v/a.mkv", "/v/b.mkv"}, 1); s.open("/v/b.mkv"); s.queue({"/v/b.mkv"}, 0); s(event::QueueRestore{{"/v/x.mkv"}, 0}); s.queue({"/v/b.mkv"}, 0); }},
      {"52", "one that the person chose from", [](Scene& s) { s(event::QueueRestore{{"/v/a.mkv", "/v/b.mkv"}, 1}); s(event::Jump{1}); s.asks("/v/b.mkv"); s.open("/v/b.mkv"); s.queue({"/v/a.mkv", "/v/b.mkv"}, 1); }},

      // --- Memory and position
      {"53", "what is automatic is not stored", [](Scene& s) { s.open(); s.opened(); s.tracks({kAudio1, kAudio3}, {own(20, true)}); s.text_is(file(20)); s.need(!s.said<effect::SaveMemory>(), "stored unasked"); s(event::Volume{0.5}); s.need(!s.saved().audio && s.saved().text == TextMemory(textmemory::Unset{}) && s.saved().volume == 0.5, "stored as a choice"); }, "NoDefaults",
       [](Scene&) {}},
      {"53", "nothing is stored for an address", [](Scene& s) { s.open("http://x/y"); s.opened(100, true); s(event::Turn{1}); s.need(!s.said<effect::SaveMemory>(), "stored"); }},
      {"53", "mute is not stored", [](Scene& s) { s.play(); s(event::Mute{true}); s.need(!s.said<effect::SaveMemory>(), "stored"); }},
      {"53", "a new entry saves nothing", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::LoopRange{10, 20}); s.need(s.said<effect::SaveMemory>(), "the loop is not stored"); s.opened(s.facts(60, true), 0, 2); s.need(!s.said<effect::SaveMemory>(), "the loop is taken out of the record"); }, "Playlists", [](Scene&) {}},
      {"54", "volume and rate come back, and when", [](Scene& s) { auto memory = nothing(); memory.volume = 0.3; memory.rate = 2; s.open(kFilm, memory); s.need(s.settings().volume == 1 && s.settings().rate == 1, "put back with the settings off"); s.prefs([](Prefs& p) { p.remember_volume = p.remember_rate = true; }); s(event::Mute{true}); s.open(kFilm, memory); s.need(s.settings().volume == 0.3 && s.settings().rate == 2 && s.settings().muted, "not put back, or unmuted"); }},
      {"54", "the rotation comes back, and when", [](Scene& s) { auto memory = nothing(); memory.turned = Turned{1, true, false}; s.open(kFilm, memory); s.need(s.file().picture == Picture{0, false, false, false}, "put back with the setting off"); s.prefs([](Prefs& p) { p.remember_rotation = true; }); s.open(kFilm, memory); s.need(s.file().picture == Picture{1, true, false, false}, "not put back"); s.opened(); s.tracks({}, {}); s(event::TextDelay{1}); s.need(s.saved().turned == Turned{1, true, false}, "not in the record"); }},
      {"55", "a track of an older WAM", [](Scene& s) { auto memory = nothing(); memory.text = textmemory::File{{0, 1}}; memory.audio = TrackPlace{0, 2}; s.open(kFilm, memory); s.opened(100, true); s.tracks({kAudio1, kAudio3, kAudio5}, {own(20), own(23)}); s.text_is(file(23)); s.need(s.settings().audio == 5, "not by its place"); s(event::TextDelay{1}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}) && s.saved().audio == TrackPlace{5, 2}, "not stored with its id"); }, "TrackIds", [](Scene&) {}},
      {"55", "a track of an older WAM, when the list is there already", [](Scene& s) { s.play(); auto memory = nothing(); memory.text = textmemory::File{{0, 1}}; memory.audio = TrackPlace{0, 2}; s.open(kFilm, memory); s.need(s.settings().text == file(23) && s.settings().audio == 5, "the engine opens with others"); }, "TrackIds", [](Scene&) {}},
      {"55", "a chosen track", [](Scene& s) { s.play(); s(event::ChooseText{file(23)}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}), "not stored"); s(event::ChooseText{}); s.need(s.saved().text == TextMemory(textmemory::Off{}), "off is not stored"); }, "TrackIds", [](Scene&) {}},
      {"55", "captions without a file yet", [](Scene& s) { s.play(); s(event::ChooseText{file(23)}); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.text_is(made(start.track)); s(event::TextDelay{1}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}), "the choice before them is lost"); s(event::AddText{"/d/a.srt"}); s(event::ChooseText{made(start.track)}); s(event::TextDelay{2}); s.need(s.saved().text == TextMemory(textmemory::Beside{"/d/a.srt"}), "not the last choice before them"); s(event::MadeTrack{start.job, start.track, "/o/c.srt", "fr", true}); s.need(s.saved().text == TextMemory(textmemory::Beside{"/o/c.srt"}), "their file is not stored"); }, "Small", [](Scene&) {}},
      {"55", "a translation of captions without a file", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; p.translate_to = "de"; }); s.play(); s(event::ChooseText{file(23)}); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s.need(start.translated.has_value(), "no second track"); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s(event::MadeTrack{start.job, *start.translated, "", "de", false}); s.text_is(made(*start.translated)); s(event::TextDelay{1}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}), "the choice before them is lost"); s(event::ChooseText{made(start.track)}); s(event::TextDelay{2}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}), "the choice before them is lost"); }, "Small", [](Scene&) {}},
      {"56", "positions", [](Scene& s) { s.open(); s(event::Checkpoint{}); s.quiet("one that never opened"); s.opened(); s.at(50); s(event::Checkpoint{}); s.need(s.said<effect::SavePosition>() && s.said<effect::SavePosition>()->seconds == 50, "not saved"); s.at(3); s(event::Checkpoint{}); s.need(s.said<effect::SavePosition>() && !s.said<effect::SavePosition>()->seconds, "the first 5 s"); s.at(96); s.open("/v/b.mkv"); s.need(s.said<effect::SavePosition>() && !s.said<effect::SavePosition>()->seconds && s.said<effect::SavePosition>()->source == kFilm, "the last 5 s"); }},
      {"56", "the place of a file that fails", [](Scene& s) { s.play(50); s(event::Failed{s.session(), "gone"}); s.need(s.said<effect::SavePosition>() && s.said<effect::SavePosition>()->seconds == 50, "not saved"); }},

      // --- Picture and Quick Edit
      {"57", "turns and flips", [](Scene& s) { s.play(); s(event::Turn{1}); s.need(s.settings().picture.turns == 1 && s.file().width == 1080 && s.file().height == 1920, "not turned"); s(event::Turn{-2}); s.need(s.settings().picture.turns == 3, "not added up"); s(event::Flip{true}); s.need(s.settings().picture.flip_h, "not flipped"); s(event::ResetPicture{}); s.need(s.settings().picture == Picture{0, false, false, false} && s.file().width == 1920, "not upright"); s(event::Deinterlace{true}); s.need(!s.settings().picture.deinterlace, "an engine that cannot"); }, "Small", [](Scene& s) { s.play(); s(event::Turn{1}); s.need(s.settings().picture.turns == 1 && s.file().width == 1080 && s.file().height == 1920, "not turned"); s(event::Turn{-2}); s.need(s.settings().picture.turns == 3, "not added up"); s(event::Flip{true}); s.need(s.settings().picture.flip_h, "not flipped"); s(event::ResetPicture{}); s.need(s.settings().picture == Picture{0, false, false, false}, "not upright"); }},
      {"58", "in and out points", [](Scene& s) { s.play(); s(event::EditTo{50}); s(event::EditFrom{60}); s.need(s.file().edit_from == 60 && !s.file().edit_to, "the out point stays"); s(event::EditTo{40}); s.need(s.file().edit_from == 0 && s.file().edit_to == 40, "the in point stays"); s(event::EditSpeed{99}); s.need(s.file().edit_speed == 16, "beyond 16"); s(event::EditCrop{{0.9, 0, 0.5, 0.001}}); s.need(s.file().crop == Crop{0.5, 0, 0.5, 0.02}, "another crop"); s(event::EditFormat{Format::Gif}); s.open("/v/b.mkv"); s.need(s.core.view().format == Format::Gif && s.file().edit_speed == 1, "the format goes, or the speed stays"); }},
      {"59", "what stands in the way of an export", [](Scene& s) {
         s.open(); auto facts = s.facts(); facts.stored_width = 7680; facts.stored_height = 4320; facts.turns = 1; s.opened(facts);
         s.need(s.file().obstacle == Why(why::TooLarge{4320, 7680, 4096}), "too large for H.264, sides turned"); s(event::EditCrop{{0, 0, 0.9, 0.5}}); s.need(!s.file().obstacle, "the crop makes it fit");
         s(event::EditCrop{{0, 0, 1, 1}}); s(event::EditFormat{Format::MkvCopy}); s.need(s.file().copies && !s.file().obstacle, "a copy has no limit"); s(event::Turn{1}); s.need(!s.file().copies && s.file().obstacle == Why(why::TooLarge{7680, 4320, 4096}), "it does not copy any more");
         s(event::EditFormat{Format::Gif}); s.need(!s.file().obstacle, "a GIF is small"); s(event::EditFrom{100}); s.need(s.file().obstacle == Why(why::EmptySelection{}), "nothing is selected"); }},

      // --- Jobs
      {"60", "one job at a time", [](Scene& s) { s(event::AskExport{}); s.refused(why::NoFile{}); s.play(); s(event::AskExport{}); s.need(s.said<effect::AskWhere>() && !s.said<effect::AskWhere>()->captions && s.core.view().asking, "not asked where"); s(event::ExportTo{"/o/x.mp4"}); s.need(s.said<effect::StartExport>() && s.core.view().job == JobKind::Export && !s.core.view().asking, "not started"); const auto job = s.said<effect::StartExport>()->job; s(event::AskCaptions{}); s.refused(why::Busy{}); s(event::AskExport{}); s.refused(why::Busy{}); s(event::CancelJob{}); s.need(s.said<effect::CancelJob>() && s.said<effect::CancelJob>()->job == job, "not cancelled"); s(event::JobEnded{job, jobend::Cancelled{}}); s.need(!s.core.view().job && s.told<message::JobEnded>() && s.told<message::JobEnded>()->here, "not over"); }},
      {"60", "an export with an obstacle", [](Scene& s) { s.play(); s(event::EditFrom{100}); s(event::AskExport{}); s.refused(why::EmptySelection{}); }},
      {"61", "what is exported is what was asked", [](Scene& s) { s.play(); s(event::EditFrom{10}); s(event::Turn{1}); s(event::AskExport{}); s(event::EditFrom{20}); s.open("/v/b.mkv"); s(event::ExportTo{"/o/x.mp4"}); const auto start = s.said<effect::StartExport>(); s.need(start && start->order.source.name == kFilm && start->order.from == 10 && start->order.to == 100 && start->order.picture.turns == 1, "it is something else"); s(event::ExportTo{"/o/y.mp4"}); s.quiet("twice"); }},
      {"61", "a panel that is closed", [](Scene& s) { s.play(); s(event::AskExport{}); s(event::AskedNowhere{}); s(event::ExportTo{"/o/x.mp4"}); s.quiet("it starts"); }},
      {"62", "captions appear", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = s.said<effect::StartCaptions>(); s.need(start && !start->translated && start->order.language == "fr", "not started"); const auto job = start->job, track = start->track; s(event::MadeTrack{job, track, "", "fr", false}); s.text_is(made(track)); s(event::ChooseText{}); s(event::MadeTrack{job, track, "/o/c.srt", "fr", true}); s.text_is(std::nullopt); s(event::ChooseText{made(track)}); s.need(s.saved().text == TextMemory(textmemory::Beside{"/o/c.srt"}), "not stored as its file"); }},
      {"62", "a choice since the job began wins", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s(event::ChooseText{file(23)}); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.text_is(file(23)); s.need(s.file().text_tracks.size() == 4, "not listed"); }},
      {"63", "translating", [](Scene& s) { s.play(); s(event::Translate{"de"}); s.refused(why::NoTranslator{}); s.prefs([](Prefs& p) { p.translates = true; }); s(event::Translate{"de"}); s.refused(why::NoText{}); s(event::ChooseText{file(23)}); s.need(!s.file().translate_obstacle, "an obstacle is shown"); s(event::Translate{"de"}); const auto start = s.said<effect::StartTranslation>(); s.need(start && start->order.text == file(23) && start->order.to == "de", "not started"); const auto job = start->job, track = start->track; s(event::MadeTrack{job, track, "", "de", true}); s.text_is(made(track)); s(event::TextDelay{1}); s.need(s.saved().text == TextMemory(textmemory::File{{23, 1}}), "not stored as what it was made from"); s(event::JobEnded{job, jobend::Done{""}}); s(event::ChooseText{file(23)}); s(event::Translate{"de"}); s.need(!s.said<effect::StartTranslation>(), "it translates again"); s.text_is(made(track)); }},
      {"63", "what cannot be translated", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.open(); s.opened(); auto picture = own(20, true); picture.bitmap = true; s.tracks({}, {picture, own(23, false, false, 1, "de")}); s(event::Translate{"de"}); s.refused(why::Bitmap{}); s(event::ChooseText{file(23)}); s(event::Translate{"de"}); s.refused(why::SameLanguage{}); s(event::SawCaptions{s.session()}); s(event::ChooseText{TrackKey{Origin::Captions, 0, ""}}); s(event::Translate{"de"}); s.refused(why::LiveCaptions{}); }},
      {"64", "a translation that fails", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.play(); s(event::ChooseText{file(23)}); s(event::Translate{"de"}); const auto start = *s.said<effect::StartTranslation>(); s(event::MadeTrack{start.job, start.track, "", "de", false}); s.text_is(made(start.track)); s(event::JobEnded{start.job, jobend::Failed{"no"}}); s.text_is(file(23)); s.need(s.file().text_tracks.size() == 3 && s.told<message::JobEnded>(), "the track stays"); }},
      {"65", "another file ends a translation, and no export", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.play(); s(event::ChooseText{file(23)}); s(event::Translate{"de"}); const auto job = s.said<effect::StartTranslation>()->job; s.open("/v/b.mkv"); s.need(s.said<effect::CancelJob>() && s.said<effect::CancelJob>()->job == job, "it goes on"); s(event::JobEnded{job, jobend::Cancelled{}}); s.opened(); s(event::AskExport{}); s(event::ExportTo{"/o/x.mp4"}); s.open(); s.need(!s.said<effect::CancelJob>() && s.core.view().job == JobKind::Export, "the export ends"); }},
      {"65", "a file that fails ends its translation", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.play(); s(event::ChooseText{file(23)}); s(event::Translate{"de"}); const auto job = s.said<effect::StartTranslation>()->job; s(event::Failed{s.session(), "gone"}); s.need(s.said<effect::CancelJob>() && s.said<effect::CancelJob>()->job == job, "it goes on"); }},
      {"65", "captions of a file that was left", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s.open("/v/b.mkv"); s.need(!s.said<effect::CancelJob>(), "the job ends"); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.need(s.file().text_tracks.empty(), "listed for another file"); s.open(); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.need(s.file().text_tracks.size() == 1, "not listed when it comes back"); }},
      {"65", "captions that appeared while their file was left", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s.open("/v/b.mkv"); s.opened(); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.open(); s.opened(); s.need(s.file().text_tracks.size() == 1 && s.file().text_tracks[0].key == made(start.track), "not listed when it comes back"); }},
      {"62", "captions of one video never show under another", [](Scene& s) { s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::AddText{"/d/a.srt"}); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.opened(s.facts(60, true), 0, 2); s.need(s.file().text_tracks.empty() && !s.said<effect::CancelJob>() && s.core.view().job == JobKind::Captions, "they are left, or the job ends"); s(event::MadeTrack{start.job, start.track, "", "fr", false}); s.need(s.file().text_tracks.empty(), "they come back under the other video"); s(event::JobEnded{start.job, jobend::Done{"/o/c.srt"}}); s.need(s.told<message::JobEnded>() && !s.told<message::JobEnded>()->here && !s.core.view().job, "it is not told, or as if its video were here"); }, "Playlists", [](Scene&) {}},
      {"62", "subtitles turned off while captions are made stay off, also in the same file again", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = *s.said<effect::StartCaptions>(); s(event::ChooseText{}); s.open(); s.opened(); s(event::MadeTrack{start.job, start.track, "", "fr", false}); const auto& listed = s.file().text_tracks; s.need(std::any_of(listed.begin(), listed.end(), [&](const TextTrack& each) { return each.key == made(start.track); }), "not listed"); s.need(s.settings().text != made(start.track), "they are shown"); }, "elsewhere", [](Scene&) {}},
      {"65", "a job is told to end once", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.play(); s(event::ChooseText{own(20).key}); s(event::Translate{"de"}); s.need(s.said<effect::StartTranslation>(), "not started"); s.open("/v/b.mkv"); s.need(s.said<effect::CancelJob>(), "it goes on"); s.open("/v/c.mkv"); s.need(!s.said<effect::CancelJob>(), "told twice"); s.open(); s.open("/v/c.mkv"); s.need(!s.said<effect::CancelJob>(), "told again"); }},
      {"65", "a new entry ends a translation", [](Scene& s) { s.prefs([](Prefs& p) { p.translates = true; }); s.open("/v/list.m3u"); s.opened(s.facts(100, true)); s(event::Listed{s.session(), {}, {own(20, true)}, {}}); s(event::Translate{"de"}); s.need(s.said<effect::StartTranslation>(), "not started"); const auto job = s.said<effect::StartTranslation>()->job; s.opened(s.facts(60, true), 0, 2); s.need(s.said<effect::CancelJob>() && s.said<effect::CancelJob>()->job == job, "it goes on"); }, "Playlists", [](Scene&) {}},
      {"66", "what was heard belongs to the track it was heard in", [](Scene& s) { s.play(30, true); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto job = s.said<effect::StartCaptions>()->job; s(event::ChooseAudio{3}); s(event::AudioIs{s.session(), 3, 3}); s(event::JobHeard{job, "es"}); s.need(s.file().heard_language.empty(), "it is shown for another"); s(event::ChooseAudio{1}); s(event::AudioIs{s.session(), 1, 1}); s.need(s.file().heard_language == "es", "it is forgotten"); }, "elsewhere", [](Scene&) {}},
      {"66", "a language for each track", [](Scene& s) { s.play(30, true); s(event::CaptionLanguage{"es"}); s(event::ChooseAudio{3}); s(event::AudioIs{s.session(), 3, 3}); s(event::CaptionLanguage{"it"}); s(event::ChooseAudio{1}); s(event::AudioIs{s.session(), 1, 1}); s.need(s.file().caption_language == "es", "the second choice has wiped out the first"); }, "elsewhere", [](Scene&) {}},
      {"66", "the language that is spoken", [](Scene& s) { s.play(30, true); s.need(s.file().caption_language == "fr", "not the track's"); s(event::CaptionLanguage{"es"}); s.need(s.file().caption_language == "es", "not the chosen one"); s(event::ChooseAudio{3}); s(event::AudioIs{s.session(), 3, 3}); s.need(s.file().caption_language == "de", "chosen for another track"); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto start = s.said<effect::StartCaptions>(); s.need(start && start->order.language == "de" && start->order.audio == 3, "another language or track is ordered"); if (start) s(event::JobHeard{start->job, "nl"}); s.need(s.file().heard_language == "nl", "not shown"); }},
      {"67", "questions, once", [](Scene& s) { s.play(); s(event::AskCaptions{}); s(event::CaptionsTo{"/o/c.srt"}); const auto job = s.said<effect::StartCaptions>()->job; s(event::JobAsks{job, Question::Engine}); s.need(s.said<effect::Ask>() && s.said<effect::Ask>()->job == job, "not asked"); s(event::JobAsks{job, Question::Engine}); s.quiet("asked twice"); s(event::JobAsks{job + 90, Question::LanguagePack}); s.quiet("another job asks"); s(event::JobEnded{job + 90, jobend::Done{""}}); s.quiet("another job ends"); s.need(s.core.view().job.has_value(), "another job ended this one"); }},
  };
  return examples;
}

}  // namespace

std::vector<Outcome> runExamples(const Arm& arm, const std::set<std::string>& today) {
  std::vector<Outcome> outcomes;
  for (const Example& each : all()) {
    const bool old = today.contains(each.difference);
    Scene scene(arm, !today.empty());
    try { (old && each.today ? each.today : each.play)(scene); } catch (const Over&) {}
    // Today's arm has no mpv, starts no jobs, and saves no positions: the window does.
    const int rule = std::atoi(each.rule);
    const bool skipped = !today.empty() && (scene.needs_mpv || rule == 56 || rule >= 60 || std::string_view(each.difference) == "elsewhere");
    outcomes.push_back({each.rule, each.name, old ? each.difference : "", skipped ? "" : !scene.core.broken.empty() ? scene.core.broken : scene.wrong, skipped});
  }
  return outcomes;
}

const std::set<std::string>& differences() {
  static const std::set<std::string> names{"AtOnce", "ResumeOpens", "OpeningCounts", "LastChoice", "FreshFile", "NoDefaults", "TrackIds", "Playlists", "Small"};
  return names;
}

}  // namespace app_core
