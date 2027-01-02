#include "core.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace app_core::direct {
namespace {

constexpr double kMargin = 5;      // a position this near to an end is not worth keeping
constexpr double kAtEnd = 0.05;
constexpr double kShortestLoop = 0.1;
constexpr std::uint32_t kNotRead = 1000;  // the rank of a language the person does not read
constexpr std::size_t kMostFolders = 8;

double millis(double seconds, double limit) { return std::round(std::clamp(seconds, -limit, limit) * 1000) / 1000; }

const loop::Between* both(const Loop& loop) { return std::get_if<loop::Between>(&loop.value); }
double startOf(const Loop& loop) {
  if (const auto* from = std::get_if<loop::From>(&loop.value)) return from->a;
  return both(loop) ? both(loop)->a : -1;
}
std::optional<Loop> fit(double a, double b) {
  a = std::max(a, 0.0);
  if (!std::isfinite(a) || !std::isfinite(b) || b - a < kShortestLoop - 1e-9) return std::nullopt;
  return loop::Between{a, b};
}

// The one with the lowest rank among those that match; the earlier of equals.
template <class Match, class Rank> const TextTrack* best(const std::vector<TextTrack>& tracks, Match match, Rank rank) {
  const TextTrack* found = nullptr;
  for (const TextTrack& each : tracks) if (match(each) && (!found || rank(each) < rank(*found))) found = &each;
  return found;
}

// A command about playing, after which an end is no longer waited for.
bool aboutPlaying(const Event& event) {
  return std::visit([]<class E>(const E&) {
    return std::is_same_v<E, event::Play> || std::is_same_v<E, event::Pause> || std::is_same_v<E, event::Toggle> || std::is_same_v<E, event::Seek> ||
           std::is_same_v<E, event::Skip> || std::is_same_v<E, event::Step> || std::is_same_v<E, event::Drag> || std::is_same_v<E, event::DragEnd> ||
           std::is_same_v<E, event::GoChapter> || std::is_same_v<E, event::NextChapter> || std::is_same_v<E, event::PreviousChapter> ||
           std::is_same_v<E, event::Next> || std::is_same_v<E, event::Previous> || std::is_same_v<E, event::Jump>;
  }, event.value);
}

}  // namespace

Effects Core::send(const Event& event) {
  out_ = {};
  if (file_ && aboutPlaying(event)) file_->goes_on = false;
  std::visit([&](const auto& each) { on(each); }, event.value);
  syncQueue();
  settle();
  Effects effects;
  if (out_.stop) effects.push_back(effect::StopSession{});
  if (out_.open) effects.push_back(std::move(*out_.open));
  if (out_.move) effects.push_back(std::move(*out_.move));
  if (out_.apply) effects.push_back(std::move(*out_.apply));
  if (out_.preview) effects.push_back(std::move(*out_.preview));
  std::move(out_.rest.begin(), out_.rest.end(), std::back_inserter(effects));
  return effects;
}

// Closes the gap between what is wanted and what the engine was told. Every
// event ends here, so nobody has to remember to apply anything.
void Core::settle() {
  if (!file_) return;
  File& file = *file_;
  if (Live* now = live()) {
    const Settings want = settings();
    const bool other_audio = want.audio && want.audio != file.facts.audio && want.audio != now->told.audio;
    if (!file.facts.live && (want.device != now->told.device || other_audio)) {
      openSession(here());
    } else {
      if (want != now->told) out_.apply = effect::Apply{now->session, now->told = want};
      if (file_->drag && now->drawing == 0 && file_->drag->drawn != file_->drag->target) {
        now->drawing = number();
        out_.preview = effect::Preview{now->session, now->drawing, file_->drag->drawn = file_->drag->target};
      }
    }
  }
  if (const Memory now = memory(); file.source.local && now != file.saved) say(effect::SaveMemory{file.source.name, file.saved = now});
}

// ---- What is shown ---------------------------------------------------------

double Core::inside(double to) const { return std::clamp(to, 0.0, duration() > 0 ? duration() : std::max(to, 0.0)); }

double Core::here() const {
  if (file_->drag) return file_->drag->target;
  if (const auto* opening = std::get_if<Opening>(&file_->stage)) return inside(opening->at);
  const Live& now = *live();
  return inside(now.waiting ? now.waiting->target : now.position);
}

bool Core::loopsAtEnd() const { return both(file_->loop) && duration() > 0 && both(file_->loop)->b >= duration() - kAtEnd; }

// Rule 31: the end of the file takes playback back to the loop's start.
bool Core::loopTakesBack() const {
  const auto* loop = both(file_->loop);
  return loop && here() >= loop->a && (here() < loop->b || loopsAtEnd());
}

std::vector<TextTrack> Core::texts() const {
  std::vector<TextTrack> all = file_->text_tracks;
  if (file_->captions) all.push_back({{Origin::Captions, 0, ""}, false, false, false, false, kNotRead, ""});
  for (const Added& each : file_->added) all.push_back(each.track);
  return all;
}

bool Core::listed(const TrackKey& key) const {
  if (key.origin == Origin::Captions) return file_->captions;
  const auto is = [&](const TextTrack& each) { return each.key == key; };
  return std::any_of(file_->text_tracks.begin(), file_->text_tracks.end(), is) ||
         std::any_of(file_->added.begin(), file_->added.end(), [&](const Added& each) { return is(each.track); });
}

std::optional<TrackKey> Core::automaticText() const {
  for (const Added& each : file_->added) if (each.exact) return each.track.key;
  const auto rank = [](const TextTrack& each) { return each.rank; };
  const auto& own = file_->text_tracks;
  const TextTrack* found = best(own, [](const TextTrack& each) { return each.forced; }, rank);
  if (!found) found = best(own, [](const TextTrack& each) { return each.default_; }, rank);
  if (!found && prefs_.captions_for_deaf)
    found = best(own, [](const TextTrack& each) { return !each.forced && (each.rank < kNotRead || (each.for_deaf && each.language.empty())); },
                 [](const TextTrack& each) { return std::pair(each.rank, !each.for_deaf); });
  return found ? std::optional(found->key) : std::nullopt;
}

std::optional<TrackKey> Core::text() const {
  if (std::holds_alternative<Off>(file_->text)) return std::nullopt;
  if (const auto* key = std::get_if<TrackKey>(&file_->text); key && listed(*key)) return *key;
  return automaticText();
}

std::optional<std::uint64_t> Core::audio() const {
  if (const auto* chosen = std::get_if<TrackPlace>(&file_->audio)) return chosen->id;
  return file_->better_audio;
}

Settings Core::settings() const {
  const File& file = *file_;
  const bool repeats = queue_.repeat() == wam::RepeatMode::One || (queue_.repeat() == wam::RepeatMode::All && queue_.size() == 1);
  return {!file_->wants || file_->drag, volume_, muted_, rate_, prefs_.keep_pitch, audio(), device_, text(), file.text_delay, file.audio_delay, file.picture,
          repeats && !both(file.loop)};
}

TextMemory Core::textMemory(const TextWish& wish) const {
  if (std::holds_alternative<Automatic>(wish)) return textmemory::Unset{};
  if (std::holds_alternative<Off>(wish)) return textmemory::Off{};
  if (const auto* place = std::get_if<Place>(&wish)) return textmemory::File{{0, place->place}};
  const TrackKey& key = std::get<TrackKey>(wish);
  switch (key.origin) {
    case Origin::Captions: return textmemory::Captions{};
    case Origin::Beside: return textmemory::Beside{key.path};
    case Origin::File: {
      const auto& own = file_->text_tracks;
      const auto at = std::find_if(own.begin(), own.end(), [&](const TextTrack& each) { return each.key == key; });
      return textmemory::File{{key.id, at == own.end() ? 0U : static_cast<std::uint32_t>(at - own.begin())}};
    }
    case Origin::Made: break;
  }
  for (const Added& each : file_->added)
    if (each.track.key == key) return !each.path.empty() ? TextMemory(textmemory::Beside{each.path}) : each.from ? textMemory(*each.from) : TextMemory(textmemory::Unset{});
  return textmemory::Unset{};
}

std::uint32_t Core::audioPlace() const {
  const auto& tracks = file_->audio_tracks;
  const auto at = std::find_if(tracks.begin(), tracks.end(), [&](const AudioTrack& each) { return each.id == file_->facts.audio; });
  return at == tracks.end() ? 0U : static_cast<std::uint32_t>(at - tracks.begin());
}

Memory Core::memory() const {
  const File& file = *file_;
  Memory memory;
  if (const auto* chosen = std::get_if<TrackPlace>(&file.audio)) memory.audio = *chosen;
  if (const auto* place = std::get_if<Place>(&file.audio)) memory.audio = TrackPlace{0, place->place};
  memory.text = textMemory(file.text);
  memory.text_delay = file.text_delay;
  if (const auto* loop = both(file.loop)) memory.loop = Span{loop->a, loop->b};
  memory.volume = volume_;
  memory.rate = rate_;
  memory.turned = Turned{file.picture.turns, file.picture.flip_h, file.picture.flip_v};
  return memory;
}

std::string Core::captionLanguage() const {
  const auto& playing = file_->facts.audio;
  if (file_->caption_language && file_->caption_language->first == playing.value_or(0)) return file_->caption_language->second;
  for (const AudioTrack& each : file_->audio_tracks) if (each.id == playing) return each.language;
  return {};
}

bool Core::copies() const {
  const Edit& edit = file_->edit;
  const Picture& picture = file_->picture;
  return format_ == Format::MkvCopy && edit.speed == 1 && edit.crop == Crop{0, 0, 1, 1} && picture.turns == 0 && !picture.flip_h && !picture.flip_v;
}

std::optional<Why> Core::obstacle() const {
  const Edit& edit = file_->edit;
  if (duration() > 0 && edit.to.value_or(duration()) <= edit.from + 0.001) return why::EmptySelection{};
  if (edit.to && *edit.to <= edit.from + 0.001) return why::EmptySelection{};
  if (format_ != Format::Mp4H264 && (format_ != Format::MkvCopy || copies())) return std::nullopt;
  const Facts& facts = file_->facts;
  double width = facts.stored_width, height = facts.stored_height;
  const bool stored = width > 0 && height > 0;
  if (!stored) width = facts.width, height = facts.height;
  if (((stored ? facts.turns : 0) + file_->picture.turns) % 2 != 0) std::swap(width, height);
  const auto side = [](double whole, double part) { return static_cast<std::uint32_t>(std::floor(whole * part / 2)) * 2; };
  const std::uint32_t w = side(width, edit.crop.width), h = side(height, edit.crop.height);
  if (std::max(w, h) <= 4096) return std::nullopt;
  return why::TooLarge{w, h, 4096};
}

std::optional<Why> Core::untranslatable() const {
  if (!prefs_.translates) return why::NoTranslator{};
  const auto shown = text();
  if (!shown) return why::NoText{};
  if (shown->origin == Origin::Captions) return why::LiveCaptions{};
  for (const TextTrack& each : texts()) if (each.key == *shown && each.bitmap) return why::Bitmap{};
  if (job_) return why::Busy{};
  return std::nullopt;
}

View Core::view() const {
  View view;
  view.volume = volume_;
  view.muted = muted_;
  view.rate = rate_;
  view.format = format_;
  view.queue.assign(queue_.entries().begin(), queue_.entries().end());
  view.current = static_cast<std::uint32_t>(std::max(queue_.current(), 0));
  view.next = queue_.nextIndex() >= 0;
  view.previous = queue_.previousIndex() >= 0 || (file_ && here() > 3);
  view.repeat = static_cast<Repeat>(queue_.repeat());
  view.folder_queue = !by_hand_;
  view.listing = neighbours_of_ || !folders_.empty();
  if (job_) view.job = job_->kind;
  view.asking = asking_.index() != 0;
  if (!file_) return view;
  const File& file = *file_;
  Shown& shown = view.file.emplace();
  shown.source = file.source;
  shown.phase = live() ? Phase::Ready : file.opened ? Phase::Reopening : Phase::Opening;
  if (file.opened) shown.engine = file.facts.engine;
  shown.entry = file.entry;
  shown.playing = file_->wants;
  shown.ended = file.ended;
  shown.position = here();
  shown.duration = duration();
  shown.width = file.picture.turns % 2 == 0 ? file.facts.width : file.facts.height;
  shown.height = file.picture.turns % 2 == 0 ? file.facts.height : file.facts.width;
  shown.hdr = file.facts.hdr;
  shown.audio = file.facts.audio;
  shown.audio_wanted = audio();
  shown.audio_tracks = file.audio_tracks;
  shown.text = text();
  shown.text_tracks = texts();
  shown.text_delay = file.text_delay;
  shown.audio_delay = file.audio_delay;
  shown.can_delay_audio = file.facts.delays_audio;
  shown.can_deinterlace = file.facts.deinterlaces;
  shown.chapters = file.chapters;
  const auto after = std::upper_bound(file.chapters.begin(), file.chapters.end(), here() + 0.05);
  if (after != file.chapters.begin()) shown.chapter = static_cast<std::uint32_t>(after - file.chapters.begin() - 1);
  shown.loop = file.loop;
  shown.picture = file.picture;
  shown.edit_from = file.edit.from;
  shown.edit_to = file.edit.to;
  shown.edit_speed = file.edit.speed;
  shown.edit_pitch = file.edit.keep_pitch;
  shown.crop = file.edit.crop;
  shown.copies = copies();
  shown.obstacle = obstacle();
  shown.caption_language = captionLanguage();
  if (file.heard && file.heard->first == file.facts.audio.value_or(0)) shown.heard_language = file.heard->second;
  shown.translate_obstacle = untranslatable();
  return view;
}

// ---- Files and sessions ----------------------------------------------------

void Core::openSession(double at) {
  const Settings told = settings();
  Opening opening{number(), told, at, at};
  out_.move.reset();
  out_.apply.reset();
  out_.preview.reset();
  out_.open = effect::OpenSession{opening.session, file_->source, at, told};
  if (file_->drag) file_->drag->drawn = -1;
  file_->stage = std::move(opening);
}

void Core::savePosition() {
  if (!file_ || !file_->opened || !file_->source.local) return;
  const double at = here();
  const bool worth = at >= kMargin && !(duration() > 0 && at > duration() - kMargin);
  say(effect::SavePosition{file_->source.name, worth ? std::optional(at) : std::nullopt});
}

// The file goes, whatever comes after it.
void Core::leave() {
  savePosition();
  if (job_ && job_->kind == JobKind::Translation) say(effect::CancelJob{job_->id});
  file_.reset();
}

void Core::on(const event::Open& e) {
  const bool again = file_ && file_->source.name == e.source.name;
  File next;
  next.source = e.source;
  if (again) {  // what was read and made for it stays
    next.known = file_->known;
    next.audio_tracks = std::move(file_->audio_tracks);
    next.text_tracks = std::move(file_->text_tracks);
    next.chapters = std::move(file_->chapters);
    next.added = std::move(file_->added);
  }
  if (again && job_ && job_->kind == JobKind::Translation) {
    savePosition();
  } else {
    leave();
  }
  const bool answers = awaited_ == e.source.name;
  awaited_.reset();
  next.resumed = std::isfinite(e.resume) && e.resume >= kMargin ? e.resume : 0;
  std::string also;
  if (e.memory) {
    const Memory& memory = *e.memory;
    if (memory.audio) next.audio = memory.audio->id != 0 ? AudioWish(*memory.audio) : AudioWish(Place{memory.audio->place});
    std::visit([&]<class M>(const M& each) {
      if constexpr (std::is_same_v<M, textmemory::Off>) next.text = Off{};
      if constexpr (std::is_same_v<M, textmemory::File>) {
        if (each.track.id != 0) next.text = TrackKey{Origin::File, each.track.id, ""}; else next.text = Place{each.track.place};
      }
      if constexpr (std::is_same_v<M, textmemory::Beside>) next.text = TrackKey{Origin::Beside, 0, also = each.path};
      if constexpr (std::is_same_v<M, textmemory::Captions>) next.text = TrackKey{Origin::Captions, 0, ""};
    }, memory.text.value);
    if (std::isfinite(memory.text_delay)) next.text_delay = millis(memory.text_delay, 60);
    if (memory.loop) if (const auto loop = fit(memory.loop->a, memory.loop->b)) next.loop = *loop, next.loop_untold = true;
    if (prefs_.remember_rotation && memory.turned) next.picture = {memory.turned->turns % 4, memory.turned->flip_h, memory.turned->flip_v, false};
    if (prefs_.remember_volume && memory.volume) volume_ = std::clamp(*memory.volume, 0.0, prefs_.maximum_volume);
    if (prefs_.remember_rate && memory.rate) rate_ = std::clamp(*memory.rate, 0.25, 4.0);
  }
  file_ = std::move(next);
  // The queue: an answer moves in it, anything else may replace it.
  const int index = answers || !restored_ ? queue_.indexOf(e.source.name) : -1;
  if (index >= 0) {
    queue_.jumpTo(index);
  } else {
    queue_.replace({e.source.name}, 0);
    queue_text_.clear();
    folders_.clear();
    by_hand_ = false;
    neighbours_of_.reset();
    if (e.source.folder) {
      neighbours_of_ = e.source.name;
      say(effect::ListFolder{e.source.name, true});
    }
  }
  restored_ = false;
  syncQueue();
  if (answers)
    if (const auto with = queue_text_.find(e.source.name); with != queue_text_.end()) for (const auto& path : with->second) addText(path, false), chooseText(TrackKey{Origin::Beside, 0, path});
  for (const auto& path : e.text) addText(path, false), chooseText(TrackKey{Origin::Beside, 0, path});
  openSession(file_->resumed);
  tracksCame();
  file_->saved = memory();
  if (!again && e.source.local) {
    say(effect::ReadTracks{e.source.name});
    say(effect::ReadBeside{e.source.name, also});
  }
}

void Core::on(const event::Close&) {
  if (!file_) return;
  leave();
  out_.stop = true;
}

void Core::on(const event::Checkpoint&) { savePosition(); }

void Core::on(const event::Failed& e) {
  if (!file_ || std::visit([](const auto& stage) { return stage.session; }, file_->stage) != e.session) return;
  tell(message::OpenFailed{file_->source.name, e.reason});
  leave();
}

void Core::on(const event::Opened& e) {
  if (!file_) return;
  File& file = *file_;
  const auto before = file.opened ? file.facts.audio : std::nullopt;
  const auto take = [&] {
    file.facts = e.facts;
    if (!(file.facts.duration > 0) || !std::isfinite(file.facts.duration)) file.facts.duration = 0;
    if (!file.facts.delays_audio) file.audio_delay = 0;
    if (!file.facts.deinterlaces) file.picture.deinterlace = false;
    if (file_->drag) file_->drag->target = inside(file_->drag->target);
  };
  if (Live* now = current(e.session)) {
    take();
    now->drawing = 0;
    now->position = std::max(e.at, 0.0);
    now->left = 0;
    if (e.entry == file.entry) {  // the other engine took it over
      if (file_->drag) file_->drag->drawn = -1;
      if (now->waiting) moveTo(now->waiting->target);
      return tookAudio(before, e.facts.audio_asked);
    }
    file.entry = e.entry;
    file.ended = false;
    now->waiting.reset();
    file_->drag.reset();
    file.loop = {};
    file.loop_untold = false;
    file.edit = {};
    file.known = false;
    file.audio_tracks.clear();
    file.text_tracks.clear();
    file.chapters.clear();
    file.captions = false;
    file.audio = Automatic{};
    file.better_audio.reset();
    file.better_tried = false;
    if (!std::holds_alternative<Off>(file.text)) file.text = Automatic{};
    file.saved = memory();
    return;
  }
  const auto* opening = std::get_if<Opening>(&file.stage);
  if (!opening || opening->session != e.session) return;
  const Opening was = *opening;
  const bool first = !file.opened;
  take();
  file.opened = true;
  file.entry = e.entry;
  file.stage = Live{was.session, was.told, e.at, 0, std::nullopt, 0};
  if (was.at != was.asked) {
    moveTo(was.at);
  } else if (first && file.resumed > 0) {
    if (duration() > 0 && file.resumed > duration() - kMargin) {
      moveTo(0);
      if (file.source.local) say(effect::SavePosition{file.source.name, std::nullopt});
    } else {
      tell(message::Resumed{file.resumed});
    }
  }
  tookAudio(before, e.facts.audio_asked);
  sayLoopKept();
}

// ---- Playing and seeking ---------------------------------------------------

void Core::seek(double to) {
  file_->drag.reset();
  file_->ended = false;
  moveTo(to);
}

void Core::moveTo(double to) {
  to = inside(to);
  if (auto* opening = std::get_if<Opening>(&file_->stage)) {
    opening->at = to;
    return;
  }
  Live& now = *live();
  now.waiting = Waiting{number(), to};
  out_.move = effect::Seek{now.session, now.waiting->id, to};
}

void Core::play() {
  const bool rested = !file_->wants;
  file_->wants = true;
  const double start = loopTakesBack() ? both(file_->loop)->a : 0;
  if (file_->ended) return seek(start);
  const Live* now = live();
  if (!now || now->waiting || file_->drag) return;
  const double last = file_->facts.last;
  const double end = rested && last > 0 && duration() - last <= 0.25 ? last : duration();
  if (duration() > 0 && here() >= end - std::max(kAtEnd, now->left)) seek(start);
}

void Core::on(const event::Play&) { if (file_) play(); }
void Core::on(const event::Pause&) { if (file_) file_->wants = false; }
void Core::on(const event::Toggle&) {
  if (!file_) return;
  if (file_->wants) file_->wants = false; else play();
}
void Core::on(const event::Seek& e) { if (file_ && std::isfinite(e.to)) seek(e.to); }
void Core::on(const event::Skip& e) { if (file_ && std::isfinite(e.by)) seek(here() + e.by); }

void Core::on(const event::Step& e) {
  if (!file_ || e.direction == 0) return;
  if (file_->wants || !live()) return void(file_->wants = false);
  Live& now = *live();
  const double from = here();
  file_->drag.reset();
  file_->wants = file_->ended = false;
  now.waiting = Waiting{number(), from};
  out_.move = effect::Step{now.session, now.waiting->id, e.direction > 0 ? 1 : -1};
}

void Core::on(const event::Drag& e) {
  if (!file_ || !std::isfinite(e.to)) return;
  if (!file_->drag) file_->drag = Dragging{};
  file_->drag->target = inside(e.to);
  file_->ended = false;
}
void Core::on(const event::DragEnd& e) {
  if (!file_ || !file_->drag || (e.to && !std::isfinite(*e.to))) return;
  file_->drag.reset();
  if (e.to) seek(*e.to);
}

void Core::on(const event::GoChapter& e) {
  if (!file_ || e.index >= file_->chapters.size()) return;
  seek(file_->chapters[e.index]);
  tell(message::Chapter{e.index});
}
void Core::on(const event::NextChapter&) {
  if (!file_) return;
  const auto& starts = file_->chapters;
  on(event::GoChapter{static_cast<std::uint32_t>(std::upper_bound(starts.begin(), starts.end(), here() + 0.05) - starts.begin())});
}
void Core::on(const event::PreviousChapter&) {
  if (!file_) return;
  const auto& starts = file_->chapters;
  auto at = std::upper_bound(starts.begin(), starts.end(), here() + 0.05) - starts.begin() - 1;
  if (at < 0) return;
  if (at > 0 && here() - starts[static_cast<std::size_t>(at)] <= 2) --at;
  on(event::GoChapter{static_cast<std::uint32_t>(at)});
}

void Core::on(const event::At& e) {
  Live* now = current(e.session);
  if (!now || !std::isfinite(e.seconds)) return;
  const double was = std::exchange(now->position, std::max(e.seconds, 0.0));
  now->left = std::isfinite(e.left) ? e.left : 0;
  if (now->waiting || file_->drag) return;
  if (const auto* loop = both(file_->loop); loop && file_->wants && !loopsAtEnd() && was >= loop->a && was < loop->b && now->position >= loop->b &&
                                            now->position - was <= std::max(1.0, rate_))
    return seek(loop->a);
  sayLoopKept();
}
void Core::on(const event::SeekDone& e) {
  Live* now = current(e.session);
  if (!now) return;
  if (std::isfinite(e.seconds)) now->position = std::max(e.seconds, 0.0);  // an older one tells that too
  if (now->waiting && now->waiting->id == e.seek) now->left = 0, now->waiting.reset();
  if (!now->waiting && !file_->drag) sayLoopKept();
}
void Core::on(const event::SeekFailed& e) {
  Live* now = current(e.session);
  if (now && now->waiting && now->waiting->id == e.seek) now->waiting.reset();
}
void Core::on(const event::PreviewDone& e) {
  if (Live* now = current(e.session); now && now->drawing == e.seek) now->drawing = 0;
}

void Core::on(const event::Ended& e) {
  Live* now = current(e.session);
  if (!now || now->waiting || file_->drag) return;
  const bool wanted = std::exchange(file_->wants, false);
  file_->ended = true;
  if (!wanted) return;
  const auto again = [&](double start) { file_->wants = true, seek(start); };
  if (loopTakesBack()) return again(both(file_->loop)->a);
  syncQueue();
  if (queue_.endOfEntryIndex() == queue_.current() && queue_.current() >= 0) return again(0);
  goOn();
}

void Core::goOn() {
  const bool may = by_hand_ || queue_.repeat() == wam::RepeatMode::All || prefs_.at_end == AtEnd::Next;
  if (may && queue_.nextIndex() >= 0) return move(queue_.nextIndex());
  file_->goes_on = may && neighbours_of_.has_value();
}

// ---- Loops -----------------------------------------------------------------

void Core::adoptLoop(Loop loop) {
  file_->loop = std::move(loop);
  file_->loop_untold = false;
  const auto* set = both(file_->loop);
  tell(message::Loop{set ? LoopChange::Set : std::holds_alternative<loop::From>(file_->loop.value) ? LoopChange::Started : LoopChange::Cleared});
  if (set && (here() < set->a || here() >= set->b)) seek(set->a);
}
void Core::on(const event::LoopKey&) {
  if (!file_) return;
  if (both(file_->loop)) return adoptLoop(loop::None{});
  if (std::holds_alternative<loop::From>(file_->loop.value)) return on(event::LoopPoint{true, here()});
  adoptLoop(loop::From{here()});
}
void Core::on(const event::LoopPoint& e) {
  if (!file_ || !std::isfinite(e.at) || e.at < 0) return;
  const double at = inside(e.at);
  const auto* set = both(file_->loop);
  std::optional<Loop> next;
  if (!e.end) next = set && at < set->b ? fit(at, set->b) : std::optional<Loop>(loop::From{at});
  else if (!set && startOf(file_->loop) >= 0) next = fit(std::min(at, startOf(file_->loop)), std::max(at, startOf(file_->loop)));
  else next = fit(set && at > set->a ? set->a : 0, at);
  if (next) adoptLoop(*next); else tell(message::Loop{LoopChange::TooShort});
}
void Core::on(const event::LoopRange& e) {
  if (!file_ || !std::isfinite(e.a) || !std::isfinite(e.b)) return;
  if (const auto next = fit(e.a, duration() > 0 ? std::min(e.b, duration()) : e.b)) adoptLoop(*next);
  else tell(message::Loop{LoopChange::TooShort});
}
void Core::on(const event::ClearLoop&) { if (file_ && !std::holds_alternative<loop::None>(file_->loop.value)) adoptLoop(loop::None{}); }

void Core::sayLoopKept() {
  if (!file_->loop_untold || !both(file_->loop) || here() >= both(file_->loop)->b) return;
  file_->loop_untold = false;
  tell(message::Loop{LoopChange::Kept});
}

// ---- Levels ----------------------------------------------------------------

void Core::on(const event::Volume& e) {
  if (!std::isfinite(e.to)) return;
  volume_ = std::clamp(e.to, 0.0, prefs_.maximum_volume);
  muted_ = false;
}
void Core::on(const event::Mute& e) { muted_ = e.on; }
void Core::on(const event::Rate& e) { if (std::isfinite(e.to)) rate_ = std::round(std::clamp(e.to, 0.25, 4.0) * 64) / 64; }

void Core::on(const event::Prefs& e) {
  prefs_ = e.prefs;
  prefs_.maximum_volume = std::isfinite(prefs_.maximum_volume) ? std::clamp(prefs_.maximum_volume, 1.0, 4.0) : 2;
  if (volume_ <= prefs_.maximum_volume) return;
  volume_ = prefs_.maximum_volume;
  tell(message::VolumeLowered{});
}
void Core::on(const event::AtEndChosen& e) { prefs_.at_end = e.at_end; repeat_.reset(); }
void Core::on(const event::Device& e) { device_ = e.device; }

// ---- Tracks ----------------------------------------------------------------

void Core::chooseText(TextWish wish) {
  file_->text = std::move(wish);
  file_->touched_text = true;
  if (const auto* key = std::get_if<TrackKey>(&file_->text)) file_->last_text = *key;
}
void Core::on(const event::ChooseAudio& e) {
  if (!file_) return;
  const auto& tracks = file_->audio_tracks;
  const auto at = std::find_if(tracks.begin(), tracks.end(), [&](const AudioTrack& each) { return each.id == e.id; });
  if (at != tracks.end()) file_->audio = TrackPlace{e.id, static_cast<std::uint32_t>(at - tracks.begin())};
}
void Core::on(const event::ChooseText& e) {
  if (!file_) return;
  if (!e.key) {
    if (const auto shown = text()) file_->last_text = shown;
    chooseText(Off{});
  } else if (listed(*e.key)) {
    chooseText(*e.key);
  }
}
void Core::on(const event::ToggleText&) {
  if (!file_) return;
  if (text()) return on(event::ChooseText{});
  auto next = file_->last_text && listed(*file_->last_text) ? file_->last_text : automaticText();
  if (const auto all = texts(); !next && !all.empty()) next = all.front().key;
  if (next) chooseText(*next); else refuse(why::NoText{});
}
void Core::addText(const std::string& path, bool exact) {
  const TrackKey key{Origin::Beside, 0, path};
  if (!listed(key)) file_->added.push_back({{key, false, false, false, false, kNotRead, ""}, exact, 0, {}, path, true});
}
void Core::on(const event::AddText& e) {
  if (!file_ || e.path.empty()) return;
  file_->text_before = file_->text;
  addText(e.path, false);
  chooseText(TrackKey{Origin::Beside, 0, e.path});
}
void Core::on(const event::TextDelay& e) { if (file_ && std::isfinite(e.to)) file_->text_delay = millis(e.to, 60); }
void Core::on(const event::AudioDelay& e) { if (file_ && std::isfinite(e.to)) file_->audio_delay = file_->facts.delays_audio ? millis(e.to, 10) : 0; }

// What plays may have changed: was it what was wanted?
void Core::tookAudio(std::optional<std::uint64_t> before, std::optional<std::uint64_t> asked) {
  File& file = *file_;
  const auto plays = file.facts.audio;
  const auto* chosen = std::get_if<TrackPlace>(&file.audio);
  const bool newest = asked == live()->told.audio;
  if (chosen && newest && asked == chosen->id) {
    if (plays != asked) {
      tell(message::AudioRefused{chosen->id});
      file.audio = plays ? AudioWish(TrackPlace{*plays, audioPlace()}) : AudioWish(Automatic{});
    } else if (before && before != plays) {
      tell(message::AudioNow{*plays});
    }
  }
  if (file.better_audio && newest && asked == file.better_audio && plays != asked) file.better_audio.reset();
  tracksCame();
}

// A list came, or another track plays: places become ids, and rule 40.
void Core::tracksCame() {
  File& file = *file_;
  if (const auto* place = std::get_if<Place>(&file.audio); place && !file.audio_tracks.empty()) {
    if (place->place < file.audio_tracks.size()) file.audio = TrackPlace{file.audio_tracks[place->place].id, place->place};
    else file.audio = Automatic{};
  }
  if (const auto* place = std::get_if<Place>(&file.text); place && !file.text_tracks.empty()) {
    if (place->place < file.text_tracks.size()) file.text = file.text_tracks[place->place].key;
    else file.text = Automatic{};
  }
  const auto playing = std::find_if(file.audio_tracks.begin(), file.audio_tracks.end(), [&](const AudioTrack& each) { return each.id == file.facts.audio; });
  if (!live() || file.better_tried || playing == file.audio_tracks.end() || !std::holds_alternative<Automatic>(file.audio)) return;
  file.better_tried = true;
  const AudioTrack* better = nullptr;
  for (const AudioTrack& each : file.audio_tracks)
    if (each.default_ == playing->default_ && each.rank < (better ? better->rank : playing->rank)) better = &each;
  if (better) file.better_audio = better->id;
}

void Core::on(const event::Tracks& e) {
  if (!file_ || file_->source.name != e.source || !file_->source.local || !e.known || file_->entry > 1) return;
  file_->known = true;
  file_->audio_tracks = e.audio;
  file_->text_tracks = e.text;
  file_->chapters = e.chapters;
  tracksCame();
}
void Core::on(const event::Listed& e) {
  if (!current(e.session) || file_->known) return;
  file_->audio_tracks = e.audio;
  file_->text_tracks = e.text;
  file_->chapters = e.chapters;
  tracksCame();
}
void Core::on(const event::AudioIs& e) {
  if (!current(e.session)) return;
  const auto before = std::exchange(file_->facts.audio, e.id);
  tookAudio(before, e.asked);
}
void Core::on(const event::SawCaptions& e) { if (current(e.session)) file_->captions = true; }
void Core::on(const event::Beside& e) {
  if (!file_ || file_->source.name != e.source || !file_->source.local) return;
  for (const BesideFile& each : e.files) addText(each.path, each.exact);
}
void Core::on(const event::TextUnreadable& e) {
  if (!file_ || !listed(e.key)) return;
  tell(message::TextUnreadable{e.key});
  if (e.key.origin != Origin::Beside) return;
  std::erase_if(file_->added, [&](const Added& each) { return each.track.key == e.key; });
  if (file_->last_text == e.key) file_->last_text.reset();
  if (file_->text == TextWish(e.key)) file_->text = std::exchange(file_->text_before, Automatic{});
}

// ---- Picture and Quick Edit ------------------------------------------------

void Core::on(const event::Turn& e) {
  if (file_) file_->picture.turns = static_cast<std::uint32_t>(((static_cast<std::int64_t>(file_->picture.turns) + e.quarters) % 4 + 4) % 4);
}
void Core::on(const event::Flip& e) {
  if (!file_) return;
  bool& flip = e.horizontal ? file_->picture.flip_h : file_->picture.flip_v;
  flip = !flip;
}
void Core::on(const event::ResetPicture&) { if (file_) file_->picture = {0, false, false, file_->picture.deinterlace}; }
void Core::on(const event::Deinterlace& e) { if (live() && file_->facts.deinterlaces) file_->picture.deinterlace = e.on; }

void Core::on(const event::EditFrom& e) {
  if (!file_ || !std::isfinite(e.to)) return;
  Edit& edit = file_->edit;
  edit.from = inside(e.to);
  if (edit.to && edit.from >= *edit.to) edit.to.reset();
}
void Core::on(const event::EditTo& e) {
  if (!file_ || !std::isfinite(e.to)) return;
  Edit& edit = file_->edit;
  edit.to = inside(e.to);
  if (*edit.to <= edit.from) edit.from = 0;
}
void Core::on(const event::EditCrop& e) {
  const auto& [x, y, width, height] = e.crop;
  if (!file_ || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height)) return;
  Crop& crop = file_->edit.crop;
  crop.width = std::clamp(width, 0.02, 1.0);
  crop.height = std::clamp(height, 0.02, 1.0);
  crop.x = std::clamp(x, 0.0, 1 - crop.width);
  crop.y = std::clamp(y, 0.0, 1 - crop.height);
}
void Core::on(const event::EditSpeed& e) { if (file_ && std::isfinite(e.to)) file_->edit.speed = std::clamp(e.to, 0.0625, 16.0); }
void Core::on(const event::EditPitch& e) { if (file_) file_->edit.keep_pitch = e.keep; }
void Core::on(const event::EditFormat& e) { format_ = e.format; }

// ---- Queue -----------------------------------------------------------------

void Core::syncQueue() {
  const bool loops = prefs_.at_end == AtEnd::Loop && !(by_hand_ && queue_.size() > 1);
  queue_.setRepeat(static_cast<wam::RepeatMode>(repeat_.value_or(loops ? Repeat::One : Repeat::Off)));
}
void Core::move(int index) {
  if (!queue_.jumpTo(index)) return;
  restored_ = false;
  awaited_ = *queue_.currentEntry();
  say(effect::OpenEntry{*awaited_});
}
void Core::append(const std::vector<std::string>& names) {
  bool added = false;
  for (const std::string& name : names) if (queue_.indexOf(name) < 0) added |= queue_.append(name);
  if (added) byHand();
}
void Core::on(const event::Next&) { syncQueue(); move(queue_.nextIndex()); }
void Core::on(const event::Previous&) {
  if (file_ && here() > 3) return seek(0);
  syncQueue();
  move(queue_.previousIndex());
}
void Core::on(const event::Jump& e) {
  if (e.index >= static_cast<std::uint32_t>(queue_.size())) return;
  if (file_ && static_cast<int>(e.index) == queue_.current()) return seek(0);
  move(static_cast<int>(e.index));
}
void Core::on(const event::QueueOpen& e) {
  std::vector<std::string> names;
  std::map<std::string, std::vector<std::string>> text;
  for (const QueueEntry& each : e.entries) if (text.emplace(each.name, each.text).second) names.push_back(each.name);
  if (names.size() < 2) return;
  queue_.replace(std::move(names), 0);
  queue_text_ = std::move(text);
  folders_.clear();
  neighbours_of_.reset();
  byHand();
  move(0);
}
void Core::on(const event::QueueAdd& e) { append(e.names); }
void Core::on(const event::QueueFolder& e) {
  if (folders_.size() >= kMostFolders) return refuse(why::Busy{});
  folders_.push_back(e.path);
  if (folders_.size() == 1) say(effect::ListFolder{e.path, false});
}
void Core::on(const event::Folder& e) {
  if (neighbours_of_ == e.path) {
    neighbours_of_.reset();
    const bool waits = file_ && std::exchange(file_->goes_on, false);
    const auto at = std::find(e.names.begin(), e.names.end(), e.path);
    if (by_hand_ || queue_.size() != 1 || *queue_.currentEntry() != e.path || at == e.names.end()) return;
    queue_.replace(e.names, static_cast<int>(at - e.names.begin()));
    syncQueue();
    if (waits && file_->source.name == e.path) goOn();
  } else if (!folders_.empty() && folders_.front() == e.path) {
    folders_.pop_front();
    append(e.names);
    if (!folders_.empty()) say(effect::ListFolder{folders_.front(), false});
  }
}
void Core::on(const event::QueueMove& e) {
  if (e.from != e.to && e.from < INT32_MAX && e.to < INT32_MAX && queue_.move(static_cast<int>(e.from), static_cast<int>(e.to))) byHand();
}
void Core::on(const event::QueueRemove& e) {
  if (queue_.size() < 2 || e.index >= static_cast<std::uint32_t>(queue_.size())) return;
  const bool current = static_cast<int>(e.index) == queue_.current();
  queue_.remove(static_cast<int>(e.index));
  byHand();
  if (current) move(queue_.current());
}
void Core::on(const event::QueueClear&) {
  if (queue_.size() < 2) return;
  folders_.clear();
  queue_.replace({*queue_.currentEntry()}, 0);
  byHand();
}
void Core::on(const event::QueueShuffle& e) {
  if (queue_.size() < 2) return;
  queue_.shuffle(e.seed);
  byHand();
}
void Core::on(const event::QueueRepeat& e) { repeat_ = e.mode; }
void Core::on(const event::QueueRestore& e) {
  if (e.names.empty() || !queue_.empty()) return;
  queue_.replace(e.names, static_cast<int>(std::min<std::uint32_t>(e.current, INT32_MAX)));
  by_hand_ = restored_ = true;
}

// ---- Jobs ------------------------------------------------------------------

void Core::on(const event::AskExport&) {
  if (!file_) return refuse(why::NoFile{});
  if (job_) return refuse(why::Busy{});
  if (auto why = obstacle()) return refuse(std::move(*why));
  const Edit& edit = file_->edit;
  asking_ = ExportOrder{file_->source, edit.from, edit.to.value_or(duration()), edit.speed, edit.keep_pitch, edit.crop, file_->picture, format_, audioPlace()};
  say(effect::AskWhere{false});
}
void Core::on(const event::AskCaptions&) {
  if (!file_) return refuse(why::NoFile{});
  if (job_) return refuse(why::Busy{});
  asking_ = CaptionOrder{file_->source, duration(), audioPlace(), captionLanguage(), prefs_.translate_to};
  say(effect::AskWhere{true});
}
void Core::on(const event::AskedNowhere&) { asking_ = {}; }

void Core::start(JobKind kind) {
  job_.emplace();
  job_->id = number();
  job_->kind = kind;
  if (file_) file_->touched_text = false;
}
void Core::on(const event::ExportTo& e) {
  const auto* order = std::get_if<ExportOrder>(&asking_);
  if (!order) return;
  const ExportOrder taken = *order;
  asking_ = {};
  if (job_) return refuse(why::Busy{});
  start(JobKind::Export);
  job_->source = taken.source;
  say(effect::StartExport{job_->id, taken, e.path});
}
void Core::on(const event::CaptionsTo& e) {
  const auto* order = std::get_if<CaptionOrder>(&asking_);
  if (!order) return;
  const CaptionOrder taken = *order;
  asking_ = {};
  if (job_) return refuse(why::Busy{});
  start(JobKind::Captions);
  job_->source = taken.source;
  job_->track = number();
  if (!taken.translate_to.empty()) job_->translated = number(), job_->to = taken.translate_to, job_->from = TrackKey{Origin::Made, job_->track, ""};
  say(effect::StartCaptions{job_->id, job_->track, job_->translated != 0 ? std::optional(job_->translated) : std::nullopt, taken, e.path});
}
void Core::on(const event::Translate& e) {
  if (!file_) return refuse(why::NoFile{});
  if (auto why = untranslatable()) return refuse(std::move(*why));
  const TrackKey from = *text();
  const auto all = texts();
  const auto track = std::find_if(all.begin(), all.end(), [&](const TextTrack& each) { return each.key == from; });
  if (track->language == e.to) return refuse(why::SameLanguage{});
  for (const Added& each : file_->added)
    if (each.from == from && each.track.language == e.to) return chooseText(each.track.key);
  start(JobKind::Translation);
  job_->source = file_->source;
  job_->translated = number();
  job_->to = e.to;
  job_->from = from;
  const auto& own = file_->text_tracks;
  const auto place = std::find_if(own.begin(), own.end(), [&](const TextTrack& each) { return each.key == from; });
  say(effect::StartTranslation{job_->id, job_->translated,
                               {file_->source, from, place == own.end() ? 0U : static_cast<std::uint32_t>(place - own.begin()), track->language, e.to}});
}
void Core::on(const event::CaptionLanguage& e) { if (file_) file_->caption_language.emplace(file_->facts.audio.value_or(0), e.code); }
void Core::on(const event::CancelJob&) { if (job_) say(effect::CancelJob{job_->id}); }

void Core::on(const event::MadeTrack& e) {
  if (!job_ || job_->id != e.job || e.track == 0 || (e.track != job_->track && e.track != job_->translated) || !file_ || file_->source.name != job_->source.name) return;
  const TrackKey key{Origin::Made, e.track, ""};
  auto at = std::find_if(file_->added.begin(), file_->added.end(), [&](const Added& each) { return each.track.key == key; });
  const bool translation = e.track == job_->translated;
  if (at == file_->added.end()) at = file_->added.insert(at, Added{{key, false, false, false, false, kNotRead, ""}, false, job_->id, translation ? job_->from : std::nullopt, "", false});
  at->track.language = e.language;
  at->path = e.path;
  at->complete = e.complete;
  if (job_->shown.insert(e.track).second && !file_->touched_text && (!translation || text())) {
    chooseText(key);
    file_->touched_text = false;
  }
}
void Core::on(const event::JobHeard& e) {
  if (job_ && job_->id == e.job && file_ && file_->source.name == job_->source.name) file_->heard.emplace(file_->facts.audio.value_or(0), e.language);
}
void Core::on(const event::JobAsks& e) {
  if (job_ && job_->id == e.job && !std::exchange(job_->asked[static_cast<std::size_t>(e.question)], true)) say(effect::Ask{e.job, e.question});
}
void Core::on(const event::JobEnded& e) {
  if (!job_ || job_->id != e.job) return;
  const Running done = *std::exchange(job_, std::nullopt);
  const bool here = file_ && file_->source.name == done.source.name;
  if (here && !std::holds_alternative<jobend::Done>(e.end.value)) {
    std::erase_if(file_->added, [&](const Added& each) { return each.job == done.id && !each.complete; });
    if (const auto* shown = std::get_if<TrackKey>(&file_->text); shown && shown->origin == Origin::Made && !listed(*shown)) {
      if (shown->id == done.translated && done.from && listed(*done.from)) file_->text = *done.from; else file_->text = Off{};
    }
  }
  tell(message::JobEnded{done.source.name, here, e.end});
}

}  // namespace app_core::direct
