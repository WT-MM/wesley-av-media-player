// The file that a window shows, from `Open` until `Close`, another `Open` or `Failed`.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

#include "looping.hpp"
#include "messages.hpp"
#include "motion.hpp"
#include "news.hpp"
#include "queue.hpp"
#include "tracks.hpp"

namespace app_core {

// To the millisecond.
[[nodiscard]] inline std::optional<double> delay(double seconds, double most) {
  const auto inside = within(seconds, -most, most);
  return inside ? std::optional(std::round(*inside * 1000) / 1000 + 0.0) : std::nullopt;
}

// The engine that has the file, as far as it has been told.
struct Session {
  std::uint64_t number;
  Place start;  // where its OpenSession said
  Settings told;
  std::optional<Live> live{};  // none until it has opened
};

struct Edit {
  static constexpr Crop kWhole{0, 0, 1, 1};
  Place from{};
  std::optional<Place> to{};
  double speed{1};
  bool keep_pitch{true};
  Crop crop{kWhole};

  // An end at or beyond the other one puts that back.
  void setFrom(Place at) { from = at; if (to && from >= *to) to.reset(); }
  void setTo(Place at) { to = at; if (*to <= from) from = Place(); }
  void setCrop(const Crop& wanted) {
    const auto width = within(wanted.width, 0.02, 1), height = within(wanted.height, 0.02, 1);
    if (!width || !height) return;
    const auto x = within(wanted.x, 0, 1 - *width), y = within(wanted.y, 0, 1 - *height);
    if (x && y) crop = {*x, *y, *width, *height};
  }
};

struct File {
  std::uint64_t begun;  // the number of this file, or of the entry of a playlist that it has come to
  Source source;
  std::optional<Session> session{};  // a new file has none, and `settle` sees to one
  double text_delay{0};
  double audio_delay{0};  // as wished; an engine that cannot do it shows none
  Picture picture{};
  std::optional<Facts> facts{};  // none until it opened
  std::uint32_t entry{0};
  bool stop_after{false};  // its end stops it, whatever comes next (rule 68)
  Motion motion;
  std::optional<Looping> looping{};
  Edit edit{};
  Tracks tracks{};

  File(Source opened, Place at, Numbers& numbers) : begun(numbers.next()), source(std::move(opened)), motion(at) {}

  // None until an engine has it.
  [[nodiscard]] Live* live() { return session && session->live ? &*session->live : nullptr; }
  [[nodiscard]] bool isReady() const { return session && session->live; }

  void remember(const Memory& memory, bool rotation) {
    tracks.remember(memory);
    text_delay = delay(memory.text_delay, 60).value_or(0);
    if (memory.loop) looping = Looping::remembered(*memory.loop);
    if (rotation && memory.turned) picture = {memory.turned->turns % 4, memory.turned->flip_h, memory.turned->flip_v, false};
  }

  // What is known of it: before it opens, nothing.
  [[nodiscard]] Facts known() const { return facts.value_or(Facts{}); }
  [[nodiscard]] Place end() const { return Place::from(facts ? facts->duration : 0).value_or(Place()); }
  [[nodiscard]] Place here() const { return motion.here(); }
  void seek(Place to, Numbers& numbers) { motion.seek(to.within(end()), numbers); }

  // Rule 56.
  void savePosition(News& news) const {
    if (!source.local || !facts) return;
    const bool none = here() < 5 || (end() > 0 && here() > end() - 5) || motion.isOver();
    news.say(effect::SavePosition{source.name, none ? std::nullopt : std::optional<double>(here())});
  }

  // --- Playing

  void play(Numbers& numbers) {
    if (isAtEnd()) seek(takenBack(here()).value_or(Place()), numbers);
    motion.play = Motion::Play::On;
  }
  void step(std::int32_t direction, Numbers& numbers) {
    if (direction == 0) return;
    if (motion.isOn()) motion.pause(); else if (isReady()) motion.step(direction > 0 ? 1 : -1, numbers);
  }
  // Without a drag the file may have changed under the finger.
  void dragEnd(const std::optional<double>& to, Numbers& numbers) {
    if (!motion.isDragged()) return;
    if (!to) return motion.callOff();
    if (const auto place = Place::from(*to)) seek(*place, numbers);
  }

  // The last that starts at or before here.
  [[nodiscard]] std::optional<std::uint32_t> chapter() const {
    const auto& all = tracks.lists().chapters;
    for (std::size_t i = all.size(); i-- != 0;) if (all[i] <= here() + 0.05) return static_cast<std::uint32_t>(i);
    return std::nullopt;
  }
  void goChapter(std::size_t at, Numbers& numbers, News& news) {
    const auto& all = tracks.lists().chapters;
    const auto to = at < all.size() ? Place::from(all[at]) : std::nullopt;
    if (!to) return;
    seek(*to, numbers);
    news.tell(message::Chapter{static_cast<std::uint32_t>(at)});
  }
  void nextChapter(Numbers& numbers, News& news) {
    const auto& all = tracks.lists().chapters;
    const auto next = std::find_if(all.begin(), all.end(), [&](double start) { return start > here() + 0.05; });
    goChapter(static_cast<std::size_t>(next - all.begin()), numbers, news);
  }
  void previousChapter(Numbers& numbers, News& news) {
    const auto at = chapter();
    if (at) goChapter(*at > 0 && here() - tracks.lists().chapters[*at] <= 2 ? *at - 1 : *at, numbers, news);
  }

  // Takes the loop that a command made; none: it would be too short.
  void setLoop(const std::optional<Looping>& made, Numbers& numbers, News& news) {
    if (!made) return news.tell(message::Loop{LoopChange::TooShort});
    looping = made;
    news.tell(message::Loop{made->isWhole() ? LoopChange::Set : LoopChange::Started});
    if (made->isWhole() && !made->isAround(here())) seek(made->a(), numbers);
  }
  void clearLoop(News& news) {
    if (std::exchange(looping, std::nullopt)) news.tell(message::Loop{LoopChange::Cleared});
  }
  void loopKey(Numbers& numbers, News& news) {
    if (looping && looping->isWhole()) return clearLoop(news);
    setLoop(looping ? Looping::ending(looping, here()) : Looping(here()), numbers, news);
  }

  // --- What an engine reports

  // The place it says. If nothing is on the way, a remembered loop may now be told (rule 33).
  void hear(double seconds, double left, News& news) {
    if (const auto place = Place::from(seconds)) {
      motion.heard = place->within(end());
      motion.stand = Motion::Stand::No;
    }
    motion.left = Place::from(left).value_or(Place());
    if (looping && motion.isSteady() && looping->isNews(motion.heard)) news.tell(message::Loop{LoopChange::Kept});
  }
  // Playback goes on. True if the loop takes it back.
  bool goesOn(double seconds, double left, double rate, Numbers& numbers, News& news) {
    const auto now = Place::from(seconds);
    if (!now) return false;
    const auto back = looping && motion.isOn() && motion.isSteady() ? looping->turns(motion.heard, *now, rate, end()) : std::nullopt;
    hear(*now, left, news);
    if (back) seek(*back, numbers);
    return back.has_value();
  }
  // The duration turns out to be another one (E13).
  void lengthIs(double duration, Numbers& numbers) {
    if (!std::isfinite(duration)) return;
    facts->duration = duration;
    motion.cut(end(), numbers);
  }
  // Playback ran to the end, which is there, whatever the duration claimed.
  void ended(double at) {
    if (motion.stand == Motion::Stand::No) {
      motion.stand = Motion::Stand::Due;
      motion.last = motion.heard;
    }
    motion.heard = Place::from(at).value_or(motion.heard).within(end());
  }
  // Rule 27, looked at after every event: an end counts as soon as nothing else is on, and once.
  void countEnd(Queue& queue, AtEnd at_end, Numbers& numbers, News& news) {
    if (motion.stand == Motion::Stand::No || !motion.isSteady() || motion.isOver()) return;
    const bool again = std::exchange(motion.stand, Motion::Stand::Counted) == Motion::Stand::Counted;
    // If it had counted, it was sent back and could not go.
    if (again || !motion.isOn()) { motion.play = Motion::Play::Over; return; }
    if (const auto back = takenBack(motion.last)) return seek(*back, numbers);
    if (std::exchange(stop_after, false)) { motion.play = Motion::Play::Over; return; }
    if (queue.repeatsEntry(at_end)) return seek(Place(), numbers);
    motion.play = queue.waits(at_end) ? Motion::Play::OverForList : Motion::Play::Over;
    if (queue.goesOn(at_end)) queue.goTo(queue.next(at_end), news);
  }
  // An engine has the file: the session's first, one that takes over (rule 9), or the next entry (rule 10).
  void opened(const event::Opened& e, double rate, Numbers& numbers, News& news) {
    const bool first = !isReady(), was_open = facts.has_value(), next = !first && e.entry > entry;
    const auto asked = first ? session->told.audio : e.facts.audio_asked;
    session->live = Live{.audio = asked};
    if (next) startEntry(Place::from(e.at).value_or(Place()), numbers);
    entry = e.entry;
    facts = e.facts;
    if (e.facts.engine == Engine::Native) tracks.listed.reset();
    const bool started = first && motion.started(session->start);  // before the end cuts both
    motion.cut(end(), numbers);
    tracks.hearAudio(asked, e.facts.audio, news);
    if (!first && !next) {
      motion.takenOver();
      goesOn(e.at, 0, rate, numbers, news);
      return;
    }
    // A file opens elsewhere than at the start only where it was left last time.
    const Place start = session->start;
    if (started && !was_open && start >= 5) {
      if (end() > 0 && start > end() - 5) {
        motion.startOver(numbers);
        if (source.local) news.say(effect::SavePosition{source.name, std::nullopt});
      } else news.tell(message::Resumed{start});
    }
    hear(e.at, 0, news);
  }

  // Whether what is wanted takes another session: there is none, or this engine takes a track
  // or a device only when it opens.
  [[nodiscard]] bool needsSession(const Settings& wanted) const {
    if (!session) return true;
    if (!session->live || known().live) return false;
    const bool other_track = wanted.audio && wanted.audio != session->told.audio && wanted.audio != tracks.plays;
    return wanted.device != session->told.device || other_track;
  }

  // --- Picture and export

  void turn(std::int32_t quarters) { picture.turns = static_cast<std::uint32_t>(((std::int64_t{picture.turns} + quarters) % 4 + 4) % 4); }
  // As the engine does it.
  [[nodiscard]] Picture shownPicture() const { return {picture.turns, picture.flip_h, picture.flip_v, picture.deinterlace && known().deinterlaces}; }
  [[nodiscard]] double shownAudioDelay() const { return known().delays_audio ? audio_delay : 0; }

  [[nodiscard]] std::pair<double, double> size() const {
    const double width = Place::from(known().width).value_or(Place()), height = Place::from(known().height).value_or(Place());
    return picture.turns % 2 == 0 ? std::pair(width, height) : std::pair(height, width);
  }
  // Rule 59: whether the streams are copied as they are.
  [[nodiscard]] bool copies(Format format) const {
    return format == Format::MkvCopy && edit.speed == 1 && edit.crop == Edit::kWhole && picture.turns == 0 && !picture.flip_h && !picture.flip_v;
  }
  [[nodiscard]] std::optional<Why> exportObstacle(Format format) const {
    const double out = edit.to ? *edit.to : end();
    if ((edit.to || out > 0) && out - edit.from <= 0.001) return why::EmptySelection{};
    if (format != Format::Mp4H264 && (format != Format::MkvCopy || copies(format))) return std::nullopt;
    auto [width, height] = size();
    if (const Facts stored = known(); stored.stored_width != 0 && stored.stored_height != 0) {
      width = stored.stored_width;
      height = stored.stored_height;
      if ((stored.turns % 2 + picture.turns) % 2 == 1) std::swap(width, height);
    }
    const auto even = [](double side) { return static_cast<std::uint32_t>(std::min(side / 2, 1e9)) * 2; };
    const std::uint32_t w = even(width * edit.crop.width), h = even(height * edit.crop.height);
    return w > 4096 || h > 4096 ? std::optional<Why>(why::TooLarge{w, h, 4096}) : std::nullopt;
  }

 private:
  [[nodiscard]] std::optional<Place> takenBack(Place from) const { return looping ? looping->takesBack(from, end()) : std::nullopt; }
  // Rule 15.
  [[nodiscard]] bool isAtEnd() const {
    if (motion.isOver()) return true;
    if (!motion.isSteady() || end() == 0) return false;
    const double last = known().last;
    const double stop = !motion.isOn() && last > 0 && last >= end() - 0.25 && last < end() ? last : end();
    return motion.heard >= stop - std::max(0.05, motion.left);
  }
  // What a new entry of a playlist takes over is named here. All else is fresh.
  void startEntry(Place at, Numbers& numbers) {
    File fresh(source, at, numbers);
    fresh.session = std::move(session);
    fresh.text_delay = text_delay;
    fresh.audio_delay = audio_delay;
    fresh.picture = picture;
    fresh.stop_after = stop_after;
    if (!motion.isOn()) fresh.motion.play = Motion::Play::Off;
    if (tracks.isOff()) fresh.tracks.choose(std::nullopt);
    *this = std::move(fresh);
  }
};

}  // namespace app_core
