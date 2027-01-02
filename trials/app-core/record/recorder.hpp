// Writes what happens to the first window's controllers as a tape for `check`:
// what people do, what the native engine reports, and the effects that give
// numbers to sessions, seeks and previews. record.py puts the taps into a copy
// of the sources; nothing of this is in the app. WAM_APP_CORE_TAPE names a
// folder, which gets one tape per launch. When mpv takes a file the tape says
// so and pauses until the next one.
#pragma once

#include <QDateTime>
#include <QLocale>
#include <QString>
#include <QUrl>

#include <unistd.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "codec.hpp"
#include "qt/audio_tracks.hpp"
#include "state_store.hpp"

namespace wam::tape {

namespace core = app_core;
namespace event = app_core::event;
namespace effect = app_core::effect;

class Tape {
 public:
  static Tape& only() { static Tape tape; return tape; }

  // All files are as if they lay in one folder.
  static std::string name(const std::string& path) { return path.empty() ? "" : "/v/" + path.substr(path.rfind('/') + 1); }
  static std::string name(const QUrl& url) { return url.isLocalFile() ? name(url.toLocalFile().toStdString()) : url.isEmpty() ? "" : "http://x/" + url.fileName().toStdString(); }
  static core::Source source(const QUrl& url) { return {name(url), url.isLocalFile(), url.isLocalFile()}; }
  static std::uint32_t rank(const QString& language) {
    const auto mine = QLocale::system().uiLanguages();
    const int at = qt::trackLanguageRank(language, mine);
    return at < mine.size() ? static_cast<std::uint32_t>(at) : 1000;
  }
  static std::optional<core::Memory> memory(const std::optional<FileMemory>& from) {
    if (!from) return std::nullopt;
    using Kind = FileMemory::Subtitle;
    core::Memory out{std::nullopt, core::textmemory::Unset{}, from->subtitle_delay, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
    if (from->audio_track >= 0) out.audio = core::TrackPlace{from->audio_native_id, static_cast<std::uint32_t>(from->audio_track)};
    if (from->subtitle == Kind::Off) out.text = core::textmemory::Off{};
    if (from->subtitle == Kind::Embedded) out.text = core::textmemory::File{{0, static_cast<std::uint32_t>(from->subtitle_index)}};
    if (from->subtitle == Kind::ClosedCaptions) out.text = core::textmemory::Captions{};
    if (from->subtitle == Kind::File) out.text = core::textmemory::Beside{name("/" + from->subtitle_file)};
    if (from->loop_start >= 0) out.loop = core::Span{from->loop_start, from->loop_end};
    if (from->volume >= 0) out.volume = from->volume / 100.0;
    if (from->speed > 0) out.rate = from->speed;
    out.turned = core::Turned{static_cast<std::uint32_t>(from->rotation / 90 % 4), from->flip_horizontal, from->flip_vertical};
    return out;
  }

  // ---- What the taps call

  bool mine(const void* window) {
    if (!out_.is_open()) return false;
    if (window_ == nullptr) window_ = window;
    return window_ == window;
  }
  void tell(const core::Event& each) { if (!paused_) line("> " + text(each)); }
  void opening(const QUrl& url, double at, std::optional<std::uint64_t> audio) {
    paused_ = opened = false;
    asked = audio;
    core::Settings settings{};
    settings.audio = audio;
    line("= " + text(core::Effect(effect::OpenSession{++session, source(url), at, settings})));
  }
  void seek(std::uint64_t request, double to, int step) {
    if (paused_) return;
    if (step != 0) line("= " + text(core::Effect(effect::Step{session, request, step})));
    else line("= " + text(core::Effect(effect::Seek{session, request, to})));
  }
  void preview(std::uint64_t request, double to) { if (!paused_ && out_.is_open()) line("= " + text(core::Effect(effect::Preview{session, kPreviews + request, to}))); }
  template <class Audio, class Text> void tracks(const QUrl& url, const Audio& audio, const Text& texts, const std::vector<double>& chapters) {
    core::event::Tracks lists{name(url), true, {}, {}, chapters};
    for (const auto& each : audio) lists.audio.push_back({each.nativeId, each.defaultFlag, rank(QString::fromStdString(each.language)), each.language});
    for (const auto& each : texts) {
      const std::uint64_t id = each.matroskaTrack != 0 ? each.matroskaTrack : each.mp4Track;
      if (id != 0) lists.text.push_back({{core::Origin::File, id, ""}, each.defaultFlag, each.forcedFlag, each.label.contains("SDH"), false, rank(each.language), each.language.toStdString()});
    }
    const std::string now = text(core::Event(lists));
    if (now != lists_) tell(lists);
    lists_ = now;
  }
  void mpvHasIt() { if (!paused_) line("# mpv has the file from here"); paused_ = true; }
  void settings(const core::Prefs& prefs) {
    const std::string now = text(core::Event(event::Prefs{prefs}));
    if (now != prefs_) line("> " + now);
    prefs_ = now;
  }

  static constexpr std::uint64_t kPreviews = 1'000'000;  // seeks and previews count apart in the controller
  std::uint64_t session{0};
  std::optional<std::uint64_t> asked;
  bool opened{false}, dragging{false};
  int step{0};

  // One thing that is done. What it does inside is its own business, but for a
  // file that the queue opens: that is told after it, as the answer it is.
  class Scope {
   public:
    Scope(const void* window, std::optional<core::Event> each) : tape_(only()), counts_(tape_.mine(window)) {
      if (counts_ && tape_.depth_++ == 0 && each) tape_.tell(*each);
    }
    ~Scope() { if (counts_ && --tape_.depth_ == 0) tape_.flush(); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

   private:
    Tape& tape_;
    bool counts_;
  };
  class Opening {
   public:
    Opening(const void* window, const core::Event& each) : tape_(only()), counts_(tape_.mine(window)) {
      if (!counts_) return;
      tape_.holding_ = tape_.depth_++ != 0;
      tape_.paused_ = false;
      tape_.lists_.clear();
      tape_.tell(each);
    }
    ~Opening() { if (counts_ && --tape_.depth_ == 0) tape_.flush(); }
    Opening(const Opening&) = delete;
    Opening& operator=(const Opening&) = delete;

   private:
    Tape& tape_;
    bool counts_;
  };

 private:
  Tape() {
    if (const char* folder = std::getenv("WAM_APP_CORE_TAPE"))
      out_.open(std::string(folder) + "/" + std::to_string(QDateTime::currentMSecsSinceEpoch()) + "-" + std::to_string(::getpid()) + ".tape");
  }
  void line(const std::string& each) { if (holding_) later_.push_back(each); else out_ << each << '\n' << std::flush; }
  void flush() {
    holding_ = false;
    for (const auto& each : later_) out_ << each << '\n';
    later_.clear();
    out_.flush();
  }

  std::ofstream out_;
  const void* window_{nullptr};
  int depth_{0};
  bool holding_{false}, paused_{false};
  std::vector<std::string> later_;
  std::string lists_, prefs_;
};

}  // namespace wam::tape

// A tap at the start of a function, for the rest of it.
#define TAPE_IN(window, ...) const ::wam::tape::Tape::Scope tape_scope(window, __VA_ARGS__)
#define TAPE_MINE(window) if (auto& tape = ::wam::tape::Tape::only(); tape.mine(window))
