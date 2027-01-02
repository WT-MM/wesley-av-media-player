#include "core.hpp"

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <utility>

namespace app_core {
namespace {

template <class... Rows> struct Table : Rows... { using Rows::operator()...; };
template <class... Rows> Table(Rows...) -> Table<Rows...>;

// To the nearest 1/64.
std::optional<double> toRate(double x) {
  const auto inside = within(x, 0.25, 4);
  return inside ? std::optional(std::round(*inside * 64) / 64) : std::nullopt;
}

void refuse(News& news, const Why& why) { news.tell(message::Refused{why}); }

}  // namespace

// --- Every event

// A session or a job that is over has no more to say (rules 2 and 67).
template <class E> bool WindowCore::isLate(const E& e) const {
  if constexpr (requires { e.session; }) return !session_ || session_->number != e.session;
  else if constexpr (requires { e.job; }) return !job_ || job_->number != e.job;
  else return false;
}

auto WindowCore::reports(File& file, Live& live, News& news) {
  return Table{
      [&](const event::Listed& e) { file.tracks.listed = Lists{e.audio, e.text, e.chapters}; },
      [&](const event::SawCaptions&) { file.tracks.captions = true; },
      [&](const event::AudioIs& e) {
        file.tracks.hearAudio(e.asked, e.id, news);
        live.audio = e.asked;
      },
      [&](const event::SeekDone& e) { file.motion.answered(live, e.seek); file.hear(e.seconds, 0, news); },
      [&](const event::SeekFailed& e) { file.motion.answered(live, e.seek); },
      [&](const event::PreviewDone& e) { if (live.preview == e.seek) live.preview.reset(); },
      [&](const event::Ended&) { file.ended(); },
  };
}

// Without a file they do nothing (rule 16).
auto WindowCore::commands(File& file, News& news) {
  return Table{
      [&](const event::Checkpoint&) { file.savePosition(news); },
      [&](const event::Play&) { file.play(numbers_); },
      [&](const event::Pause&) { file.motion.pause(); },
      [&](const event::Toggle&) { if (file.motion.isOn()) file.motion.pause(); else file.play(numbers_); },
      [&](const event::Seek& e) { if (const auto to = Place::from(e.to)) file.seek(*to, numbers_); },
      [&](const event::Skip& e) { if (const auto to = Place::from(file.here() + e.by)) file.seek(*to, numbers_); },
      [&](const event::Step& e) { file.step(e.direction, session_->live.has_value(), numbers_); },
      [&](const event::Drag& e) { if (const auto to = Place::from(e.to)) file.motion.dragTo(to->within(file.end()), numbers_); },
      [&](const event::DragEnd& e) { file.dragEnd(e.to, numbers_); },
      [&](const event::GoChapter& e) { file.goChapter(e.index, numbers_, news); },
      [&](const event::NextChapter&) { file.nextChapter(numbers_, news); },
      [&](const event::PreviousChapter&) { file.previousChapter(numbers_, news); },

      [&](const event::ChooseAudio& e) { file.tracks.chooseAudio(e.id); },
      [&](const event::ChooseText& e) { if (!e.key || file.tracks.isListed(*e.key)) chooseText(file, e.key); },
      [&](const event::ToggleText&) {
        const auto key = file.tracks.toggled(prefs_.captions_for_deaf);
        if (key) chooseText(file, *key); else refuse(news, why::NoText{});
      },
      [&](const event::AddText& e) { give(file, e.path); },
      [&](const event::TextDelay& e) { file.text_delay = delay(e.to, 60).value_or(file.text_delay); },
      [&](const event::AudioDelay& e) { if (!file.facts || file.facts->delays_audio) file.audio_delay = delay(e.to, 10).value_or(file.audio_delay); },
      [&](const event::CaptionLanguage& e) { file.tracks.spoken[file.tracks.plays.value_or(0)] = e.code; },

      [&](const event::Turn& e) { file.turn(e.quarters); },
      [&](const event::Flip& e) { bool& flip = e.horizontal ? file.picture.flip_h : file.picture.flip_v; flip = !flip; },
      [&](const event::ResetPicture&) { file.picture = {0, false, false, file.picture.deinterlace}; },
      [&](const event::Deinterlace& e) { if (!file.facts || file.facts->deinterlaces) file.picture.deinterlace = e.on; },

      [&](const event::LoopKey&) { file.loopKey(numbers_, news); },
      [&](const event::LoopPoint& e) {
        const auto at = Place::from(e.at);
        if (at) file.setLoop((e.end ? Looping::ending : Looping::starting)(file.looping, at->within(file.end())), numbers_, news);
      },
      [&](const event::LoopRange& e) {
        const auto a = Place::from(e.a), b = Place::from(e.b);
        if (a && b) file.setLoop(Looping::between(a->within(file.end()), b->within(file.end())), numbers_, news);
      },
      [&](const event::ClearLoop&) { file.clearLoop(news); },

      [&](const event::EditFrom& e) { if (const auto to = Place::from(e.to)) file.edit.setFrom(to->within(file.end())); },
      [&](const event::EditTo& e) { if (const auto to = Place::from(e.to)) file.edit.setTo(to->within(file.end())); },
      [&](const event::EditCrop& e) { file.edit.setCrop(e.crop); },
      [&](const event::EditSpeed& e) { file.edit.speed = within(e.to, 0.0625, 16).value_or(file.edit.speed); },
      [&](const event::EditPitch& e) { file.edit.keep_pitch = e.keep; },

      [&](const event::Tracks& e) {
        // A later entry of a playlist is another file (E9).
        if (e.known && file.source.local && file.source.name == e.source && file.entry <= 1) file.tracks.kept.read = {e.audio, e.text, e.chapters};
      },
      [&](const event::Beside& e) {
        if (!file.source.local || file.source.name != e.source) return;
        for (const BesideFile& each : e.files) file.tracks.add(each.path, each.exact);
      },
      [&](const event::TextUnreadable& e) {
        if (!file.tracks.isListed(e.key)) return;
        if (e.key.origin == Origin::Beside) file.tracks.drop(e.key);
        news.tell(message::TextUnreadable{e.key});
      },
      [&](const event::JobHeard& e) { if (job_->isOf(file)) file.tracks.kept.heard[job_->audio.value_or(0)] = e.language; },
  };
}

// About the window, its queue and its jobs, with a file or without.
auto WindowCore::others(News& news) {
  return Table{
      [&](const event::Open& e) { open(e, news); },
      [&](const event::Close&) { if (file_) static_cast<void>(leave(true, news)); },
      [&](const event::Failed& e) {
        const std::string source = file_->source.name;
        static_cast<void>(leave(true, news));
        session_.reset();
        news.tell(message::OpenFailed{source, e.reason});
      },
      [&](const event::Opened& e) {
        const std::uint64_t begun = file_->begun;
        file_->opened(*session_, e, rate_, numbers_, news);
        if (file_->begun != begun) letGo(*file_, true, news);
      },
      [](const event::At&) {},  // see `update`

      [&](const event::Volume& e) { if (const auto to = within(e.to, 0, prefs_.maximum_volume)) { volume_ = *to; muted_ = false; } },
      [&](const event::Mute& e) { muted_ = e.on; },
      [&](const event::Rate& e) { rate_ = toRate(e.to).value_or(rate_); },
      [&](const event::EditFormat& e) { format_ = e.format; },
      [&](const event::Device& e) { device_ = e.device; },
      [&](const event::Prefs& e) {
        const auto most = within(e.prefs.maximum_volume, 1, 4);
        if (!most) return;
        prefs_ = e.prefs;
        prefs_.maximum_volume = *most;
        if (volume_ > *most) {
          volume_ = *most;
          news.tell(message::VolumeLowered{});
        }
      },
      [&](const event::AtEndChosen& e) { prefs_.at_end = e.at_end; queue_.mode.reset(); },

      [&](const event::Next&) { queue_.goTo(queue_.next(prefs_.at_end), news); },
      [&](const event::Previous&) { if (file_ && file_->here() > 3) file_->seek(Place(), numbers_); else queue_.goTo(queue_.previous(prefs_.at_end), news); },
      [&](const event::Jump& e) { if (file_ && e.index == queue_.current()) file_->seek(Place(), numbers_); else queue_.goTo(e.index, news); },
      [&](const event::QueueOpen& e) { queue_.openAll(e.entries, news); },
      [&](const event::QueueAdd& e) { queue_.add(e.names); },
      [&](const event::QueueFolder& e) { if (!queue_.addFolder(e.path, news)) refuse(news, why::Busy{}); },
      [&](const event::QueueMove& e) { queue_.move(e.from, e.to); },
      [&](const event::QueueRemove& e) { queue_.remove(e.index, news); },
      [&](const event::QueueClear&) { queue_.clear(); },
      [&](const event::QueueShuffle& e) { queue_.shuffle(e.seed); },
      [&](const event::QueueRepeat& e) { queue_.mode = e.mode; },
      [&](const event::QueueRestore& e) { queue_.restore(e.names, e.current); },
      [&](const event::Folder& e) {
        // The end of the file may have waited for this list (rule 46).
        if (queue_.listed(e.path, e.names, news) && file_ && file_->motion.play == Motion::Play::OverForList && queue_.goesOn(prefs_.at_end))
          queue_.goTo(queue_.next(prefs_.at_end), news);
      },

      [&](const event::AskExport&) {
        if (!file_) return refuse(news, why::NoFile{});
        if (job_) return refuse(news, why::Busy{});
        if (const auto obstacle = file_->exportObstacle(format_)) return refuse(news, *obstacle);
        const Edit& edit = file_->edit;
        asked_ = ExportOrder{file_->source, edit.from, edit.to.value_or(file_->end()), edit.speed, edit.keep_pitch, edit.crop, file_->shownPicture(), format_, file_->tracks.plays};
        news.say(effect::AskWhere{false});
      },
      [&](const event::AskCaptions&) {
        if (!file_) return refuse(news, why::NoFile{});
        if (job_) return refuse(news, why::Busy{});
        asked_ = CaptionOrder{file_->source, file_->end(), file_->tracks.plays, file_->tracks.captionLanguage(), prefs_.translate_to};
        news.say(effect::AskWhere{true});
      },
      [&](const event::AskedNowhere&) { asked_ = {}; },
      [&](const event::ExportTo& e) { if (const auto order = takeAsked<ExportOrder>(news)) startExport(*order, e.path, news); },
      [&](const event::CaptionsTo& e) { if (const auto order = takeAsked<CaptionOrder>(news)) startCaptions(*order, e.path, news); },
      [&](const event::Translate& e) { if (file_) translate(*file_, e.to, news); else refuse(news, why::NoFile{}); },
      [&](const event::CancelJob&) { if (job_) news.say(effect::CancelJob{job_->number}); },
      [&](const event::MadeTrack& e) { made(e); },
      [&](const event::JobAsks& e) {
        auto& asked = job_->questions;
        if (std::find(asked.begin(), asked.end(), e.question) != asked.end()) return;
        asked.push_back(e.question);
        news.say(effect::Ask{e.job, e.question});
      },
      [&](const event::JobEnded& e) { jobEnded(e.end, news); },
  };
}

std::vector<Effect> WindowCore::update(const Event& event) {
  std::vector<Effect> out;
  News news;
  if (std::visit([&](const auto& e) { return isLate(e); }, event.value)) return out;
  if (const auto* at = std::get_if<event::At>(&event.value)) {
    // The one that comes all the time changes no wish, unless a loop turns.
    if (session_->live && file_->goesOn(at->seconds, at->left, rate_, numbers_, news)) settle(out);
  } else {
    const auto before = record();
    std::visit([&]<class E>(const E& e) {
      if constexpr (std::is_invocable_v<decltype(reports(*file_, *session_->live, news)), const E&>) {
        // Nothing else counts before it has opened.
        if (session_->live) reports(*file_, *session_->live, news)(e);
      } else if constexpr (std::is_invocable_v<decltype(commands(*file_, news)), const E&>) {
        if (file_) commands(*file_, news)(e);
      } else {
        others(news)(e);
      }
    }, event.value);
    conclude(before, news);
    settle(out);
  }
  news.into(out);
  return out;
}

// --- Files come and go

// Another file, or the same again, which keeps what was read, added and made for it.
void WindowCore::open(const event::Open& e, News& news) {
  std::vector<std::string> given = queue_.open(e.source, news);
  given.insert(given.end(), e.text.begin(), e.text.end());
  const Memory* const memory = e.memory ? &*e.memory : nullptr;
  const bool again = file_ && file_->source.name == e.source.name;
  Kept kept;
  if (file_) kept = leave(!again, news);
  if (!again) {
    kept = {};

    if (e.source.local) {
      const auto* beside = memory ? std::get_if<textmemory::Beside>(&memory->text.value) : nullptr;
      news.say(effect::ReadTracks{e.source.name});
      news.say(effect::ReadBeside{e.source.name, beside ? beside->path : ""});
    }
  }
  // Rule 54. To put the volume back does not unmute.
  if (memory && prefs_.remember_volume && memory->volume) volume_ = within(*memory->volume, 0, prefs_.maximum_volume).value_or(volume_);
  if (memory && prefs_.remember_rate && memory->rate) rate_ = toRate(*memory->rate).value_or(rate_);

  const Place resume = Place::from(e.resume).value_or(Place());
  File file(e.source, Place(), numbers_);
  file.seek(resume >= 5 ? resume : Place(), numbers_);
  if (memory) file.remember(*memory, prefs_.remember_rotation);
  if (!again && job_ && job_->isOf(file)) kept.added = std::exchange(job_->away, {});
  file.tracks.kept = std::move(kept);
  for (const std::string& path : given) give(file, path);
  file_.put(std::move(file));
}

// The only way out of a file, by `Open` of this name or of another, `Close` or `Failed`.
// Answers what the same file gets if it is opened again.
Kept WindowCore::leave(bool for_good, News& news) {
  File file = file_.take();
  file.savePosition(news);
  if (for_good) letGo(file, false, news);
  return std::move(file.tracks.kept);
}

// The file is left, or its entry is over: a translation ends, and captions go on. They keep
// what they made for a file that may come back.
void WindowCore::letGo(const File& file, bool past, News& news) {
  if (!job_ || !job_->isOf(file)) return;
  if (job_->kind == JobKind::Translation) news.say(effect::CancelJob{job_->number});
  job_->past = past;
  for (const Promise& each : job_->makes)
    if (const auto made = file.tracks.kept.find(madeKey(each.track)); made != file.tracks.kept.added.end()) job_->away.push_back(*made);
}

// A subtitle file that a person adds or opens with the file.
void WindowCore::give(File& file, const std::string& path) {
  file.tracks.add(path, false);
  chooseText(file, besideKey(path));
}

// A person chooses subtitles: nothing that a job makes for the file is shown by itself any more.
void WindowCore::chooseText(File& file, const std::optional<TrackKey>& key) {
  file.tracks.choose(key);
  if (job_ && job_->isOf(file)) for (Promise& each : job_->makes) each.offer = false;
}

// --- Jobs

// The order that the panel was opened for, once; none if that was for something else.
template <class Order> std::optional<Order> WindowCore::takeAsked(News& news) {
  if (!std::holds_alternative<Order>(asked_)) return std::nullopt;
  Order order = std::get<Order>(std::exchange(asked_, {}));
  if (!job_) return order;
  refuse(news, why::Busy{});
  return std::nullopt;
}

void WindowCore::startExport(const ExportOrder& order, const std::string& path, News& news) {
  job_.put({numbers_.next(), order.source.name, JobKind::Export, std::nullopt, {}});
  news.say(effect::StartExport{job_->number, order, path});
}

void WindowCore::startCaptions(const CaptionOrder& order, const std::string& path, News& news) {
  const std::uint64_t track = numbers_.next();
  std::optional<std::uint64_t> translated;
  std::vector<Promise> makes{{track}};
  if (!order.translate_to.empty()) {
    translated = numbers_.next();
    makes.push_back({*translated, madeKey(track)});
  }
  job_.put({numbers_.next(), order.source.name, JobKind::Captions, order.audio, std::move(makes)});
  news.say(effect::StartCaptions{job_->number, track, translated, order, path});
}

// The track that is shown, or why it cannot be translated: rule 63, in its order.
std::variant<Why, TextTrack> WindowCore::translatable(const File& file, const std::string& to) const {
  if (!prefs_.translates) return why::NoTranslator{};
  const auto key = shown(file);
  if (!key) return why::NoText{};
  const auto all = file.tracks.text();
  const auto track = std::find_if(all.begin(), all.end(), [&](const TextTrack& each) { return each.key == *key; });
  if (track->bitmap) return why::Bitmap{};
  if (key->origin == Origin::Captions) return why::LiveCaptions{};
  if (job_) return why::Busy{};
  if (!to.empty() && track->language == to) return why::SameLanguage{};
  return *track;
}

void WindowCore::translate(File& file, const std::string& to, News& news) {
  const auto answer = translatable(file, to);
  if (const Why* obstacle = std::get_if<Why>(&answer)) return refuse(news, *obstacle);
  const TextTrack& track = std::get<TextTrack>(answer);
  for (const Added& each : file.tracks.kept.added)
    if (each.of == track.key && each.language == to) return file.tracks.choose(TrackKey(each.key));
  const std::uint64_t made = numbers_.next();
  job_.put({numbers_.next(), file.source.name, JobKind::Translation, std::nullopt, {{made, track.key}}});
  news.say(effect::StartTranslation{job_->number, made, {file.source, track.key, track.language, to}});
}

// A track appears or grows.
void WindowCore::made(const event::MadeTrack& e) {
  const auto promise = std::find_if(job_->makes.begin(), job_->makes.end(), [&](const Promise& each) { return each.track == e.track; });
  if (promise == job_->makes.end()) return;
  Added made{madeKey(e.track), false, e.path, e.language, e.complete, promise->of};
  if (!file_ || !job_->isOf(*file_)) return store(job_->away, std::move(made));
  store(file_->tracks.kept.added, std::move(made));
  // Captions are shown, and a translation if subtitles are on.
  if (std::exchange(promise->offer, false) && (!promise->of || shown(*file_))) file_->tracks.choose(madeKey(e.track));
}

// The only way for a job to end. What it did not finish goes, and what was shown of it goes back.
void WindowCore::jobEnded(const JobEnd& end, News& news) {
  const Job job = job_.take();
  const bool here = file_ && job.isOf(*file_);
  if (here && !std::holds_alternative<jobend::Done>(end.value)) {
    Tracks& tracks = file_->tracks;
    for (auto each = job.makes.rbegin(); each != job.makes.rend(); ++each) {
      const TrackKey key = madeKey(each->track);
      if (const auto made = tracks.kept.find(key); made != tracks.kept.added.end() && made->complete) continue;
      const bool was_chosen = tracks.isChosen(key);
      tracks.drop(key);
      if (was_chosen) tracks.choose(each->of);
    }
  }
  news.tell(message::JobEnded{job.source, here, end});
}

// --- What follows

std::optional<WindowCore::Record> WindowCore::record() const {
  if (!file_ || !file_->source.local) return std::nullopt;
  const Picture& p = file_->picture;
  return Record{file_->begun, {file_->tracks.storedAudio(), file_->tracks.storedText(), file_->text_delay, file_->looping ? file_->looping->span() : std::nullopt,
                               volume_, rate_, Turned{p.turns, p.flip_h, p.flip_v}}};
}

// What follows from a change, whatever made it. A record that changed is saved (rule 53).
void WindowCore::conclude(const std::optional<Record>& before, News& news) {
  if (!file_) return;
  file_->countEnd(queue_, prefs_.at_end, numbers_, news);
  // After `Open` the session is still the one of the file before.
  if (session_ && session_->file == file_->number && session_->live) file_->tracks.weighAudio(session_->live->audio, news);
  const auto now = record();
  if (before && now && before->begun == now->begun && before->memory != now->memory) news.say(effect::SaveMemory{file_->source.name, now->memory});
}

// --- The engine

// What it ought to be told now.
Settings WindowCore::wanted(const File& file) const {
  const bool loops = file.looping && file.looping->isWhole();
  return {!file.motion.isOn() || file.motion.isDragged(), volume_, muted_, rate_, prefs_.keep_pitch, file.tracks.audioWish(), device_, shown(file),
          file.text_delay, file.shownAudioDelay(), file.shownPicture(), queue_.repeatsEntry(prefs_.at_end) && !loops};
}

// Whether what is wanted takes another session: for another file, or because this engine
// takes a track or a device only when it opens.
bool WindowCore::cannot(const File& file, const Settings& wanted) const {
  if (session_->file != file.number) return true;
  if (!session_->live || file.known().live) return false;
  const bool other_track = wanted.audio && wanted.audio != session_->told.audio && wanted.audio != file.tracks.plays;
  return wanted.device != session_->told.device || other_track;
}

// Brings the engine to what is wished. Nothing else talks to it, and every event ends here,
// so what changed is sent, whatever changed it, once and in this order.
void WindowCore::settle(std::vector<Effect>& out) {
  if (!file_) {
    if (session_) out.emplace_back(effect::StopSession{});
    session_.reset();
    return;
  }
  File& file = *file_;
  Settings wanted = this->wanted(file);
  file.tracks.noteShown(wanted.text);
  if (!session_ || cannot(file, wanted)) {
    session_ = Session{numbers_.next(), file.number, file.motion.start(numbers_), wanted};
    out.emplace_back(effect::OpenSession{session_->number, file.source, session_->start, std::move(wanted)});
    return;
  }
  // One that is opening hears nothing until it has opened.
  if (!session_->live) return;
  Live& live = *session_->live;
  if (auto go = file.motion.moveDue(live, session_->number, numbers_)) out.push_back(std::move(*go));
  if (wanted != session_->told) {
    if (wanted.audio != session_->told.audio) live.audio.reset();
    session_->told = wanted;
    out.emplace_back(effect::Apply{session_->number, std::move(wanted)});
  }
  if (auto preview = file.motion.previewDue(live, session_->number, numbers_)) out.push_back(std::move(*preview));
}

// --- What is shown

View WindowCore::view() const {
  const AtEnd at_end = prefs_.at_end;
  return {file_ ? std::optional(view(*file_)) : std::nullopt, volume_, muted_, rate_, format_,
          queue_.names(), queue_.current(), queue_.next(at_end).has_value(), (file_ && file_->here() > 3) || queue_.previous(at_end),
          queue_.repeat(at_end), !queue_.isByHand(), queue_.isListing(), job_ ? std::optional(job_->kind) : std::nullopt, asked_.index() != 0};
}

Shown WindowCore::view(const File& file) const {
  const Facts known = file.known();
  const Tracks& tracks = file.tracks;
  const auto [width, height] = file.size();
  const auto heard = tracks.kept.heard.find(tracks.plays.value_or(0));
  Shown shown;
  shown.source = file.source;
  shown.phase = session_ && session_->live ? Phase::Ready : file.facts ? Phase::Reopening : Phase::Opening;
  shown.engine = file.facts ? std::optional(known.engine) : std::nullopt;
  shown.entry = file.entry;
  shown.playing = file.motion.isOn();
  shown.ended = file.motion.isOver();
  shown.position = file.here();
  shown.duration = file.end();
  shown.width = width;
  shown.height = height;
  shown.hdr = known.hdr;
  shown.audio = tracks.plays;
  shown.audio_wanted = tracks.audioWish();
  shown.audio_tracks = tracks.lists().audio;
  shown.text = this->shown(file);
  shown.text_tracks = tracks.text();
  shown.text_delay = file.text_delay;
  shown.audio_delay = file.shownAudioDelay();
  shown.can_delay_audio = known.delays_audio;
  shown.can_deinterlace = known.deinterlaces;
  shown.chapters = tracks.lists().chapters;
  shown.chapter = file.chapter();
  if (file.looping) shown.loop = file.looping->shown();
  shown.picture = file.shownPicture();
  shown.edit_from = file.edit.from;
  if (file.edit.to) shown.edit_to = *file.edit.to;
  shown.edit_speed = file.edit.speed;
  shown.edit_pitch = file.edit.keep_pitch;
  shown.crop = file.edit.crop;
  shown.copies = file.copies(format_);
  shown.obstacle = file.exportObstacle(format_);
  shown.caption_language = tracks.captionLanguage();
  if (heard != tracks.kept.heard.end()) shown.heard_language = heard->second;
  const auto translation = translatable(file, prefs_.translate_to);
  if (const Why* obstacle = std::get_if<Why>(&translation)) shown.translate_obstacle = *obstacle;
  return shown;
}

}  // namespace app_core
