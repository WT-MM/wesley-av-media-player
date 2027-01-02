#include "arm.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace app_core {
namespace {

// Where an effect stands among those for the engine; 0 for all others.
int engineOrder(const Effect& effect) {
  switch (effect.value.index()) {
    case indexOf<Effect, effect::StopSession>: return 1;
    case indexOf<Effect, effect::OpenSession>: return 2;
    case indexOf<Effect, effect::Seek>: return 3;
    case indexOf<Effect, effect::Step>: return 3;
    case indexOf<Effect, effect::Apply>: return 4;
    case indexOf<Effect, effect::Preview>: return 5;
    default: return 0;
  }
}

template <class E> std::uint64_t sessionOf(const E& each) {
  if constexpr (requires { each.session; }) return each.session;
  else return 0;
}

// Whether this event sends a file to a place. The step oracle sees to it that it
// is the right one.
bool moves(const Event& event, const View& before, const Effects& said) {
  const auto told = [&]<class M>(const M*) {
    return std::any_of(said.begin(), said.end(), [](const Effect& each) {
      const auto* tell = std::get_if<effect::Tell>(&each.value);
      const auto* message = tell ? std::get_if<M>(&tell->message.value) : nullptr;
      if constexpr (std::is_same_v<M, message::Loop>) return message && message->change == LoopChange::Set;
      else return message != nullptr;
    });
  };
  const Shown& file = *before.file;
  return std::visit([&]<class E>(const E& each) {
    if constexpr (std::is_same_v<E, event::Seek>) return std::isfinite(each.to);
    else if constexpr (std::is_same_v<E, event::Skip>) return std::isfinite(each.by);
    else if constexpr (std::is_same_v<E, event::DragEnd>) return each.to.has_value() && std::isfinite(*each.to);
    else if constexpr (std::is_same_v<E, event::Jump>) return each.index == before.current && each.index < before.queue.size();
    else if constexpr (std::is_same_v<E, event::Previous>) return file.position > 3;
    else if constexpr (std::is_same_v<E, event::Play> || std::is_same_v<E, event::Toggle>) return file.ended;
    else if constexpr (std::is_same_v<E, event::GoChapter> || std::is_same_v<E, event::NextChapter> || std::is_same_v<E, event::PreviousChapter>) return told(static_cast<message::Chapter*>(nullptr));
    else if constexpr (std::is_same_v<E, event::LoopKey> || std::is_same_v<E, event::LoopPoint> || std::is_same_v<E, event::LoopRange>) return told(static_cast<message::Loop*>(nullptr));
    else return false;
  }, event.value);
}

}  // namespace

Arm::Arm(const std::string& path) : library_(path) {
  const auto find = [&](auto& function, const char* name) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(library_.symbol(name));
    if (function == nullptr) {
      std::fprintf(stderr, "%s has no %s\n", path.c_str(), name);
      std::exit(2);
    }
  };
  find(make, "app_core_new");
  find(send, "app_core_send");
  find(show, "app_core_show");
  find(free, "app_core_free");
  calls = reinterpret_cast<decltype(calls)>(library_.symbol("app_core_calls"));
}

Core::Core(const Arm& arm, bool watched) : arm_(arm), watched_(watched), core_(arm.make()), buffer_(1 << 21) {
  if (core_ == 0) fail("app_core_new returned 0");
  const auto length = arm_.show(core_, buffer_.data(), buffer_.size());
  const auto view = length > 0 ? unpack<View>(std::span(buffer_).first(static_cast<std::size_t>(length - 1))) : std::nullopt;
  if (!view) fail("a new core has no readable view"); else view_ = *view;
}

Core::~Core() { arm_.free(core_); }

void Core::fail(const std::string& what) { if (broken.empty()) broken = what; }

const Effects& Core::send(const Event& event) {
  const auto told_before = told_;
  const bool dragging_before = dragging_;
  const double place_before = place();
  const View before = view_;
  const Bytes message = pack(event);
  auto length = arm_.send(core_, message.data(), message.size(), buffer_.data(), buffer_.size());
  auto said = length > 0 ? unpack<Effects>(std::span(buffer_).first(static_cast<std::size_t>(length - 1))) : std::nullopt;
  said_.clear();
  if (said) said_ = std::move(*said);
  else fail("send returned " + std::to_string(length));
  length = arm_.show(core_, buffer_.data(), buffer_.size());
  auto view = length > 0 ? unpack<View>(std::span(buffer_).first(static_cast<std::size_t>(length - 1))) : std::nullopt;
  if (view) view_ = std::move(*view);
  else fail("show returned " + std::to_string(length));
  note(event, before);
  if (watched_ && broken.empty()) judge(event, told_before);
  if (watched_ && broken.empty()) fail(wrongStep(event, before, view_, said_, told_before, dragging_before, place_before));
  if (!broken.empty() && broken.find('\n') == std::string::npos && !broken.ends_with(';')) {
    broken += "\n    after " + text(event) + "\n    it said " + text(said_) + "\n    and shows " + text(view_) + "\n    without a drag it ought to be at " + std::to_string(place()) + ";";
  }
  return said_;
}

// What the world knows from listening: sessions, answers that are due, drags.
void Core::note(const Event& event, const View& before) {
  const auto ours = [&](std::uint64_t session) { return told_ && told_->session == session; };
  const auto within = [&](double at) { return std::clamp(at, 0.0, told_->facts.duration > 0 ? told_->facts.duration : std::max(at, 0.0)); };
  std::visit([&]<class E>(const E& each) {
    if constexpr (std::is_same_v<E, event::Opened>) {
      if (!ours(each.session)) return;
      if (told_->entry < each.entry && told_->entry != 0) dragging_ = false;
      // A place beyond the end, asked for before the end was known, is the end.
      if (owed_ && each.facts.duration > 0) owed_ = std::min(*owed_, each.facts.duration);
      if (told_->opened ? told_->entry < each.entry && told_->entry != 0 : owed_ && std::abs(*owed_ - told_->at) < 1e-9) owed_.reset();
      heard_ = std::isfinite(each.at) ? std::max(each.at, 0.0) : 0;
      told_->pictured.reset();
      told_->at_end = told_->end_due = false;
      told_->opened = true;
      told_->facts = each.facts;
      told_->entry = each.entry;
      told_->seek = told_->preview = 0;
    } else if constexpr (std::is_same_v<E, event::SeekDone> || std::is_same_v<E, event::SeekFailed>) {
      if (ours(each.session)) {
        if constexpr (std::is_same_v<E, event::SeekDone>) told_->at_end = told_->end_due = false;
        if constexpr (requires { each.seconds; }) if (std::isfinite(each.seconds)) heard_ = within(each.seconds);
        if (each.seek != 0 && told_->seek == each.seek) {
          told_->seek = 0;
          owed_.reset();
          if (!dragging_) told_->end_due = false;  // it counts in this answer
        }
      }
    } else if constexpr (std::is_same_v<E, event::At>) {
      if (ours(each.session) && told_->opened && std::isfinite(each.seconds)) heard_ = within(each.seconds), told_->at_end = told_->end_due = false;
    } else if constexpr (std::is_same_v<E, event::Ended>) {
      if (ours(each.session) && told_->opened) {
        told_->at_end = true;
        told_->end_due = told_->seek != 0 || dragging_;
        if (std::isfinite(each.at)) heard_ = std::max(each.at, 0.0);
      }
    } else if constexpr (std::is_same_v<E, event::Length>) {
      if (ours(each.session) && told_->opened && std::isfinite(each.duration)) {
        told_->facts.duration = std::max(each.duration, 0.0);
        // A picture from beyond the new end was that of the end.
        if (told_->pictured && each.duration > 0) told_->pictured = std::min(*told_->pictured, each.duration);
      }
    } else if constexpr (std::is_same_v<E, event::PreviewDone>) {
      if (ours(each.session) && told_->preview == each.seek) told_->preview = 0;
    } else if constexpr (std::is_same_v<E, event::Failed>) {
      if (ours(each.session)) told_.reset(), owed_.reset(), dragging_ = false;
    } else if constexpr (std::is_same_v<E, event::Drag>) {
      if (told_ && std::isfinite(each.to)) {
        if (!dragging_) told_->pictured.reset();
        dragging_ = true;
      }
    } else if constexpr (std::is_same_v<E, event::DragEnd>) {
      if (!each.to || std::isfinite(*each.to)) {
        dragging_ = false;
        if (told_ && !each.to && told_->seek == 0) told_->end_due = false;
      }
    } else if constexpr (std::is_same_v<E, event::Open> || std::is_same_v<E, event::Close>) {
      dragging_ = false;
      owed_.reset();
    } else if constexpr (std::is_same_v<E, event::Play> || std::is_same_v<E, event::Toggle>) {
      // From the end it starts over, which a session that is not up is not told.
      if (before.file && before.file->ended && told_ && !told_->opened) dragging_ = false;
    } else if constexpr (std::is_same_v<E, event::Seek>) {
      if (std::isfinite(each.to)) dragging_ = false;
    } else if constexpr (std::is_same_v<E, event::Skip>) {
      if (std::isfinite(each.by)) dragging_ = false;
    }
    // A session that has not opened is not told of a seek, and only the place shows it.
    if constexpr (std::is_same_v<E, event::Jump>) {
      if (before.file && each.index == before.current && each.index < before.queue.size()) dragging_ = false;
    } else if constexpr (std::is_same_v<E, event::Previous>) {
      if (before.file && before.file->position > 3) dragging_ = false;
    }
  }, event.value);
  for (const Effect& effect : said_)
    if (const auto* tell = std::get_if<effect::Tell>(&effect.value)) {
      const auto* loop = std::get_if<message::Loop>(&tell->message.value);
      if (std::holds_alternative<message::Chapter>(tell->message.value)) dragging_ = false;
      if (loop && loop->change == LoopChange::Set && before.file && view_.file && before.file->position != view_.file->position) dragging_ = false;
    }
  if (told_ && !told_->opened && !dragging_ && before.file && view_.file && moves(event, before, said_)) owed_ = view_.file->position;
  for (const Effect& effect : said_) {
    std::visit([&]<class E>(const E& each) {
      if constexpr (std::is_same_v<E, effect::StopSession>) told_.reset();
      if constexpr (std::is_same_v<E, effect::OpenSession>)
        told_ = Told{each.session, each.source, each.at, each.settings, each.settings, false, {}, 0, 0, 0};
      if constexpr (std::is_same_v<E, effect::Seek> || std::is_same_v<E, effect::Step>) {
        if (!std::holds_alternative<event::Opened>(event.value)) dragging_ = false;
        if (told_) told_->seek = each.seek;
        if constexpr (std::is_same_v<E, effect::Seek>) owed_ = each.to; else if (view_.file) owed_ = view_.file->position;
      }
      if constexpr (std::is_same_v<E, effect::Preview>) if (told_) told_->preview = each.seek, told_->pictured = each.to;
      if constexpr (std::is_same_v<E, effect::Apply>) if (told_) told_->settings = each.settings;
    }, effect.value);
  }
}

void Core::judge(const Event& event, const std::optional<Told>& before) {
  // Order, and at most one of each.
  int last = 0;
  Settings settings = before ? before->settings : Settings{};
  bool opened = before && before->opened;
  if (const auto* now = std::get_if<event::Opened>(&event.value); now && before && before->session == now->session) opened = true;
  std::uint64_t session = before ? before->session : 0;
  if (const auto* gone = std::get_if<event::Failed>(&event.value); gone && gone->session == session) session = 0;
  for (const Effect& effect : said_) {
    const int order = engineOrder(effect);
    if (order != 0 && order <= last) return fail("order: effects for the engine are not in theirs, or twice");
    if (order != 0) last = order;
    std::visit([&]<class E>(const E& each) {
      if constexpr (std::is_same_v<E, effect::OpenSession>) {
        if (each.session == 0 || !sessions_.insert(each.session).second) fail("order: a session number is 0 or used twice");
        if (!std::isfinite(each.at) || each.at < 0) fail("17: opens at no place");
        session = each.session;
        opened = false;
        settings = each.settings;
      } else if constexpr (std::is_same_v<E, effect::StopSession>) {
        if (session == 0) fail("order: stops what does not play");
        session = 0;
      } else if constexpr (requires { each.session; }) {
        if (each.session != session) fail("order: talks to a session that is not the current one");
        else if (!opened) fail("order: talks to a session that has not opened");
      }
      if constexpr (requires { each.seek; })
        if (each.seek == 0 || !seeks_.insert(each.seek).second) fail("order: a seek number is 0 or used twice");
      if constexpr (requires { each.to; } && !std::is_same_v<E, effect::StartTranslation>)
        if (!std::isfinite(each.to) || each.to < 0) fail("17: seeks to no place");
      if constexpr (std::is_same_v<E, effect::Apply>) {
        if (each.settings == settings) fail("order: Apply with nothing new");
        settings = each.settings;
      }
      if constexpr (std::is_same_v<E, effect::SavePosition>)
        if (each.seconds && !(*each.seconds >= 5)) fail("56: saves a position in the first 5 s");
      if constexpr (requires { each.order; })
        if (each.job == 0 || !jobs_.insert(each.job).second) fail("order: a job number is 0 or used twice");
    }, effect.value);
  }
  // The view, by itself and against what the engine was told.
  if (view_.file.has_value() != told_.has_value()) return fail("1, 8, 11: a file without a session, or a session without a file");
  if (view_.volume < 0 || view_.volume > 4 || view_.rate < 0.25 || view_.rate > 4) return fail("34: volume or rate out of range");
  if (!view_.queue.empty() && view_.current >= view_.queue.size()) return fail("51: the queue's current entry is none");
  if (!view_.file) return;
  const Shown& file = *view_.file;
  const Settings& now = told_->settings;
  std::optional<std::uint32_t> chapter;
  for (std::size_t i = 0; i != file.chapters.size(); ++i) if (file.chapters[i] <= file.position + 0.05) chapter = static_cast<std::uint32_t>(i);
  if (file.chapter != chapter) return fail("26: another chapter is here");
  const bool upright = file.picture.turns == 0 && !file.picture.flip_h && !file.picture.flip_v;
  const bool copies = view_.format == Format::MkvCopy && file.edit_speed == 1 && file.crop == Crop{0, 0, 1, 1} && upright;
  if (file.copies != copies) return fail("59: copies");
  std::optional<Why> obstacle;
  if (told_->opened && (view_.format == Format::Mp4H264 || (view_.format == Format::MkvCopy && !copies))) {
    const Facts& facts = told_->facts;
    double sides[] = {static_cast<double>(facts.stored_width), static_cast<double>(facts.stored_height)};
    std::uint32_t turns = facts.turns + file.picture.turns;
    if (facts.stored_width == 0 || facts.stored_height == 0) sides[0] = facts.width, sides[1] = facts.height, turns = file.picture.turns;
    const auto even = [](double side) { return static_cast<std::uint32_t>(side / 2) * 2; };
    const std::uint32_t width = even(sides[turns % 2] * file.crop.width), height = even(sides[1 - turns % 2] * file.crop.height);
    if (width > 4096 || height > 4096) obstacle = why::TooLarge{width, height, 4096};
  }
  const double out = file.edit_to.value_or(file.duration);
  if ((file.duration > 0 || file.edit_to) && out - file.edit_from <= 0.001) obstacle = why::EmptySelection{};
  if (told_->opened && file.obstacle != obstacle) return fail("59: what stands in the way of an export");
  if ((file.phase == Phase::Ready) != told_->opened) return fail("words: the phase is not that of the session");
  if (!std::isfinite(file.position) || file.position < 0 || (file.duration > 0 && file.position > file.duration + 1e-6))
    return fail("17, 20: the position is outside the file");
  if (file.playing && file.ended) return fail("14: playing and ended");
  if (!dragging_) {
    const double ought = std::max(0.0, file.duration > 0 ? std::min(place(), file.duration) : place());
    if (std::abs(file.position - ought) > 1e-6) return fail("20: a place that was asked for is lost");
  } else if (told_->opened && told_->preview == 0 && (!told_->pictured || std::abs(*told_->pictured - file.position) > 1e-9)) {
    return fail("22: the newest picture of a drag is never asked for");
  }
  if (file.text && std::none_of(file.text_tracks.begin(), file.text_tracks.end(), [&](const TextTrack& each) { return each.key == *file.text; }))
    return fail("41: shows a track that is not listed");
  if (file.source != told_->source) return fail("1: the file shown is not the one opened");
  if (!told_->opened) return;  // changes wait for it
  if (now.volume != view_.volume || now.muted != view_.muted || now.rate != view_.rate) return fail("34: the engine was not told the level");
  if (now.audio != file.audio_wanted) return fail("43f: audio_wanted is not what the engine is asked for");
  if (now.text != file.text) return fail("43f: the engine was not told the subtitles");
  if (now.text_delay != file.text_delay || now.audio_delay != file.audio_delay) return fail("43e: the engine was not told the delay");
  if (now.picture != file.picture) return fail("57: the engine was not told the picture");
  const bool loops = std::holds_alternative<loop::Between>(file.loop.value);
  const bool repeats = view_.repeat == Repeat::One || (view_.repeat == Repeat::All && view_.queue.size() == 1);
  if (now.repeat != (repeats && !loops && !file.stop_after)) return fail("32, 68b: the engine was not told to repeat, or not to");
  if (!now.paused && !file.playing) return fail("13: the engine runs, and the file is shown paused");
  if (now.paused && file.playing && !dragging_) return fail("13: the engine is paused, and the file is shown playing");
  if (!now.paused && dragging_) return fail("13: the engine runs during a drag");
}

}  // namespace app_core
