// Random walks: a person who does anything at any time, a world that answers
// when it likes, and plain variables that say what has to come of it. A walk
// that fails is made shorter until every step of it is needed.
#include "walk.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <limits>
#include <map>
#include <set>

#include "play_queue.hpp"
#include "world.hpp"

namespace app_core {
namespace {

struct Dice {
  std::uint64_t state;
  std::uint64_t next() {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }
  std::uint64_t roll(std::uint64_t below) { return next() % below; }
};

// What a person chose, in plain variables. Nothing here looks at the core.
struct Person {
  bool audio{false};               // an audio track was chosen for this file
  std::optional<std::uint64_t> audio_id;
  bool text{false};               // subtitles were chosen for this file, or none
  Device device{0, false, "auto"};
  Prefs prefs{AtEnd::Stop, true, 2, false, false, false, false, "", false};
};

// The queue, as a list and a place in it (rules 44 to 52).
struct Queue {
  std::deque<std::string> folders;      // asked for, not answered
  std::optional<std::string> neighbours;
  std::map<std::string, bool> with_text;  // entries that brought subtitles
  wam::PlayQueue list;
  bool by_hand{false}, restored{false};
  bool goes_on{false};  // at an end, and waits for the neighbours' list (rule 46)
  std::optional<Repeat> chosen;

  [[nodiscard]] Repeat repeat(AtEnd at_end) const {
    return chosen.value_or(at_end == AtEnd::Loop && !(by_hand && list.size() > 1) ? Repeat::One : Repeat::Off);
  }
  void sync(AtEnd at_end) { list.setRepeat(static_cast<wam::RepeatMode>(repeat(at_end))); }
  void hand() { by_hand = true; restored = false; }
};

// The lists that came for the file (rule 37).
struct Lists {
  std::vector<AudioTrack> audio;
  std::vector<TextTrack> text;
  std::vector<double> chapters;
};

// The commands about playing of rule 46.
template <class E>
constexpr bool isPlayback = std::is_same_v<E, event::Play> || std::is_same_v<E, event::Pause> || std::is_same_v<E, event::Toggle> || std::is_same_v<E, event::Seek> ||
                            std::is_same_v<E, event::Skip> || std::is_same_v<E, event::Step> || std::is_same_v<E, event::Drag> || std::is_same_v<E, event::DragEnd> ||
                            std::is_same_v<E, event::GoChapter> || std::is_same_v<E, event::NextChapter> || std::is_same_v<E, event::PreviousChapter> ||
                            std::is_same_v<E, event::Next> || std::is_same_v<E, event::Previous> || std::is_same_v<E, event::Jump> || std::is_same_v<E, event::Open> ||
                            std::is_same_v<E, event::Close>;

struct Run {
  const Arm& arm;
  const Walk& walk;
  Core core;
  World world;
  Person person;
  Queue queue;
  std::optional<Lists> read, listed;
  std::uint64_t session{0};  // the current one before the event
  bool end_due{false};       // and whether its end was due (rule 27)
  Tape* tape;
  std::string wrong{};
  struct Job {
    std::uint64_t number, track, translated;
    std::string source;
    std::set<std::uint64_t> made;
  };
  std::optional<Job> job{};  // the caption job that runs
  std::optional<std::string> translating{};  // the file whose translation runs and was not told to end
  std::optional<TrackKey> text_chosen{};  // by hand, in this file
  std::optional<bool> asked{};  // where to put an export (false) or captions (true)
  std::string awaited{};  // what the last OpenEntry asked for

  bool at_rest;  // today's controller, judged at rest only

  Run(const Arm& which, const Walk& what, Tape* to, bool resting)
      : arm(which), walk(what), core(which, !resting), world(what.seed), tape(to), at_rest(resting) {
    world.kind = what.kind || resting;
    world.native_only = resting;
  }

  void need(bool right, const std::string& rule) { if (!right && wrong.empty()) wrong = rule; }

  void send(const Event& event) {
    if (!wrong.empty() || !core.broken.empty()) return;
    const View before = core.view();
    session = core.told() ? core.told()->session : 0;
    end_due = core.told() && core.told()->end_due;
    core.send(event);
    if (tape) tape->push_back({event, core.said()});
    if (!core.broken.empty()) return;
    follow(event, before);
    if (at_rest) wrong.clear();
    world.take(core.said());
    if (const auto* next = core.said<effect::OpenEntry>()) {
      awaited = next->name;
      if (at_rest) send(*world.answer(0));  // today's queue opens by itself, in the same breath
    }
  }

  // Brings the plain variables along, and compares.
  void follow(const Event& event, const View& before) {
    const View& now = core.view();
    std::visit([&]<class E>(const E& each) {
      if constexpr (std::is_same_v<E, event::Open>) {
        if (!before.file || before.file->source.name != each.source.name) read.reset();
        listed.reset();
        text_chosen.reset();
        queue.goes_on = false;
        person.audio = each.memory && each.memory->audio;
        person.audio_id = person.audio ? std::optional(each.memory->audio->id) : std::nullopt;
        person.text = !each.text.empty() || (each.memory && !std::holds_alternative<textmemory::Unset>(each.memory->text.value));
        if (each.memory && person.prefs.remember_volume && each.memory->volume)
          need(now.volume == std::clamp(*each.memory->volume, 0.0, person.prefs.maximum_volume), "54: the remembered volume");
        else need(now.volume == before.volume, "54: opening changes the volume");
        if (each.memory && person.prefs.remember_rate && each.memory->rate) need(now.rate == *each.memory->rate, "54: the remembered rate");
        else need(now.rate == before.rate, "54: opening changes the rate");
        const Turned turned = each.memory && person.prefs.remember_rotation ? each.memory->turned.value_or(Turned{}) : Turned{};
        need(now.file->picture.turns == turned.turns && now.file->picture.flip_h == turned.flip_h && now.file->picture.flip_v == turned.flip_v,
             "54: the remembered rotation, or an upright start");
        if (each.memory) {
          need(now.file->text_delay == each.memory->text_delay, "5, 53: the remembered subtitle delay");
          const auto* both = std::get_if<loop::Between>(&now.file->loop.value);
          need(both ? each.memory->loop && both->a == each.memory->loop->a && both->b == each.memory->loop->b : !each.memory->loop, "33: the remembered loop");
        }
        const bool answers = awaited == each.source.name;
        if (const int index = queue.list.indexOf(each.source.name); index >= 0 && !(queue.restored && !answers)) queue.list.jumpTo(index);
        else {
          queue.list.replace({each.source.name}, 0);
          queue.by_hand = false;
          queue.folders.clear();
          queue.with_text.clear();
          queue.neighbours = each.source.folder ? std::optional(each.source.name) : std::nullopt;
        }
        queue.restored = false;
        if (answers && queue.with_text[each.source.name]) person.text = true;
        if (!before.file || before.file->source.name != each.source.name) {
          const std::set<std::string> given(each.text.begin(), each.text.end());
          const auto beside = std::count_if(now.file->text_tracks.begin(), now.file->text_tracks.end(), [](const TextTrack& track) { return track.key.origin == Origin::Beside; });
          need(static_cast<std::size_t>(beside) == given.size() + (answers && queue.with_text[each.source.name] ? 1U : 0U), "43a, 49: other subtitle files than those that came with it");
        }
        awaited.clear();
      }
      if constexpr (std::is_same_v<E, event::Tracks>)
        if (now.file && now.file->source.name == each.source && now.file->source.local && each.known && now.file->entry <= 1) read = Lists{each.audio, each.text, each.chapters};
      if constexpr (std::is_same_v<E, event::Listed>)
        if (before.file && before.file->phase == Phase::Ready && each.session == session) listed = Lists{each.audio, each.text, each.chapters};
      if constexpr (std::is_same_v<E, event::Opened>)
        if (each.session == session) {
          if (before.file->entry != 0 && each.entry > before.file->entry) {
            read.reset(), listed.reset();
            if (job && job->source == before.file->source.name) job.reset();  // captions of another video now
            if (translating == before.file->source.name) need(core.said<effect::CancelJob>(), "65: the translation of another video goes on");
          }
          if (each.facts.engine == Engine::Native) listed.reset();
        }
      if constexpr (std::is_same_v<E, event::ChooseAudio>) if (now.file && std::any_of(now.file->audio_tracks.begin(), now.file->audio_tracks.end(), [&](const AudioTrack& track) { return track.id == each.id; }))
          person.audio = true, person.audio_id = each.id;
      if constexpr (std::is_same_v<E, event::ChooseText> || std::is_same_v<E, event::AddText> || std::is_same_v<E, event::ToggleText>)
        if (now.file && !(std::is_same_v<E, event::ToggleText> && !before.file->text && !now.file->text)) person.text = true;
      // A translation that there is already is chosen, not made.
      if constexpr (std::is_same_v<E, event::Translate>) if (now.file && before.file && before.file->text != now.file->text) person.text = true;
      if constexpr (std::is_same_v<E, event::MadeTrack>)
        if (now.file && now.file->text == TrackKey{Origin::Made, each.track, ""} && before.file->text != now.file->text) person.text = true;
      if constexpr (std::is_same_v<E, event::Device>) person.device = each.device;
      if constexpr (std::is_same_v<E, event::Prefs>) {
        person.prefs = each.prefs;
        person.prefs.maximum_volume = std::clamp(each.prefs.maximum_volume, 1.0, 4.0);
      }
      if constexpr (std::is_same_v<E, event::AtEndChosen>) person.prefs.at_end = each.at_end, queue.chosen.reset();
      if constexpr (std::is_same_v<E, event::QueueRepeat>) queue.chosen = each.mode;
      if constexpr (std::is_same_v<E, event::QueueMove>) if (queue.list.move(static_cast<int>(each.from), static_cast<int>(each.to)) && each.from != each.to) queue.hand();
      if constexpr (std::is_same_v<E, event::QueueRemove>) if (queue.list.size() > 1 && queue.list.remove(static_cast<int>(each.index))) queue.hand();
      if constexpr (std::is_same_v<E, event::QueueShuffle>) if (queue.list.size() > 1) queue.list.shuffle(each.seed), queue.hand();
      if constexpr (std::is_same_v<E, event::QueueClear>)
        if (queue.list.size() > 1) queue.list.replace({*queue.list.currentEntry()}, 0), queue.folders.clear(), queue.hand();
      if constexpr (std::is_same_v<E, event::QueueAdd>) append(each.names);
      if constexpr (std::is_same_v<E, event::QueueOpen>) if (each.entries.size() > 1) {
        std::vector<std::string> names;
        for (const auto& entry : each.entries) if (std::find(names.begin(), names.end(), entry.name) == names.end()) names.push_back(entry.name);
        if (names.size() > 1) {
          queue.list.replace(names, 0), queue.folders.clear(), queue.neighbours.reset(), queue.hand();
          queue.with_text.clear();
          for (const auto& entry : each.entries) queue.with_text.try_emplace(entry.name, !entry.text.empty());
        }
      }
      if constexpr (std::is_same_v<E, event::QueueFolder>) if (queue.folders.size() < 8) queue.folders.push_back(each.path);
      if constexpr (std::is_same_v<E, event::QueueRestore>) if (queue.list.empty() && !each.names.empty())
        queue.list.replace(each.names, static_cast<int>(each.current)), queue.by_hand = queue.restored = true;
      if constexpr (std::is_same_v<E, event::Folder>) folder(each, before);
      if constexpr (std::is_same_v<E, event::Next>) jump(queue.list.nextIndex());
      if constexpr (std::is_same_v<E, event::Previous>) if (!(before.file && before.file->position > 3)) jump(queue.list.previousIndex());
      if constexpr (std::is_same_v<E, event::Jump>)
        if (!(before.file && static_cast<int>(each.index) == queue.list.current())) jump(static_cast<int>(std::min<std::uint32_t>(each.index, INT32_MAX)));
      if constexpr (isPlayback<E>) queue.goes_on = false;
      if constexpr (std::is_same_v<E, event::Ended> || std::is_same_v<E, event::SeekFailed> || std::is_same_v<E, event::DragEnd>) {
        // Rule 27: nothing took it back to its start, so the queue has its turn.
        const bool over = before.file && !before.file->ended && before.file->playing && now.file && now.file->ended && (std::is_same_v<E, event::Ended> || end_due);
        const bool goes = over && !before.file->stop_after && (queue.by_hand || before.repeat == Repeat::All || person.prefs.at_end == AtEnd::Next);
        need((core.said<effect::OpenEntry>() != nullptr) == (goes && queue.list.nextIndex() >= 0), "27, 44: the next entry is not asked for, or unasked");
        if (over) queue.goes_on = goes && queue.list.nextIndex() < 0 && queue.neighbours;
        if (core.said<effect::OpenEntry>()) jump(queue.list.nextIndex());
      }
      // A job that is ordered starts or is refused.
      if constexpr (std::is_same_v<E, event::AskExport> || std::is_same_v<E, event::AskCaptions>) {
        const auto* ask = core.said<effect::AskWhere>();
        need(ask ? ask->captions == std::is_same_v<E, event::AskCaptions> : refused(), "60, 61: neither asked where nor refused");
        if (ask) asked = ask->captions;
      }
      if constexpr (std::is_same_v<E, event::Failed>) if (each.session == session) queue.goes_on = false;
      // What a caption job has made so far is listed whenever its file is there.
      if constexpr (std::is_same_v<E, event::MadeTrack>)
        if (job && job->number == each.job && (each.track == job->track || each.track == job->translated)) job->made.insert(each.track);
      if constexpr (std::is_same_v<E, event::JobEnded>) if (job && job->number == each.job) job.reset();
      if constexpr (std::is_same_v<E, event::AskedNowhere>) asked.reset();
      if constexpr (std::is_same_v<E, event::ExportTo>)
        if (asked == false) need(core.said<effect::StartExport>() || refused(), "61: an export neither starts nor is refused"), asked.reset();
      if constexpr (std::is_same_v<E, event::CaptionsTo>)
        if (asked == true) need(core.said<effect::StartCaptions>() || refused(), "61: captions neither start nor are refused"), asked.reset();
      if constexpr (std::is_same_v<E, event::Translate>)
        need(core.said<effect::StartTranslation>() || refused() || (now.file && now.file->text && now.file->text->origin == Origin::Made), "63: a translation neither starts nor is refused");
    }, event.value);
    if (now.file && before.file && before.file->source == now.file->source && !std::holds_alternative<event::Open>(event.value)) {
      const bool lists = std::holds_alternative<event::Tracks>(event.value) || std::holds_alternative<event::Listed>(event.value) || std::holds_alternative<event::Beside>(event.value) ||
                         std::holds_alternative<event::SawCaptions>(event.value);
      if (lists && person.text && before.file->text && text_chosen == before.file->text &&
          std::any_of(now.file->text_tracks.begin(), now.file->text_tracks.end(), [&](const TextTrack& each) { return each.key == *before.file->text; }))
        need(now.file->text == before.file->text, "41: chosen subtitles are gone with a new list");
      if (std::holds_alternative<event::ChooseText>(event.value) || std::holds_alternative<event::ToggleText>(event.value) || std::holds_alternative<event::AddText>(event.value)) text_chosen = now.file->text;
    }
    if (const auto* start = core.said<effect::StartTranslation>()) translating = start->order.source.name;
    if (core.said<effect::CancelJob>() || !now.job) translating.reset();
    if (const auto* start = core.said<effect::StartCaptions>()) job = Job{start->job, start->track, start->translated.value_or(0), start->order.source.name, {}};
    if (job && now.file && now.file->source.name == job->source)
      for (const std::uint64_t made : job->made)
        need(std::any_of(now.file->text_tracks.begin(), now.file->text_tracks.end(), [&](const TextTrack& each) { return each.key == TrackKey{Origin::Made, made, ""}; }),
             "62, 65: captions that were made are not listed with their file");
    for (const Effect& each : core.said())
      if (const auto* tell = std::get_if<effect::Tell>(&each.value); tell && std::holds_alternative<message::AudioRefused>(tell->message.value)) person.audio_id = now.file->audio;
    // A chosen track stays chosen: nobody but the engine can refuse it, and that is told.
    if (now.file && person.audio && person.audio_id && *person.audio_id != 0 && now.file->entry <= 1)
      need(now.file->audio_wanted == person.audio_id, "43d: the audio track that was chosen is not asked for any more");
    if (now.file) {
      const Lists& lists = listed ? *listed : read ? *read : Lists{};
      std::vector<TextTrack> own;
      for (const auto& each : now.file->text_tracks) if (each.key.origin == Origin::File) own.push_back(each);
      need(now.file->audio_tracks == lists.audio && own == lists.text && now.file->chapters == lists.chapters, "37: another list than the engine's, or the readers'");
    }
    std::erase_if(queue.with_text, [&](const auto& each) { return queue.list.indexOf(each.first) < 0; });
    queue.sync(person.prefs.at_end);
    std::vector<std::string> names(queue.list.entries().begin(), queue.list.entries().end());
    need(now.queue == names, "45 to 52: the queue's entries");
    if (!names.empty()) need(static_cast<int>(now.current) == queue.list.current(), "45 to 52: the queue's current entry");
    need(now.repeat == queue.repeat(person.prefs.at_end), "47: the repeat mode");
    need(now.next == (queue.list.nextIndex() >= 0), "48: whether there is a next entry");
    need(now.previous == (queue.list.previousIndex() >= 0 || (now.file && now.file->position > 3)), "48: whether there is a previous entry");
    need(now.listing == (queue.neighbours || !queue.folders.empty()), "45, 50: whether a folder's list is due");
    need(names.empty() || now.folder_queue == !queue.by_hand, "51: whether the queue was put together by hand");
    remembered(event, before);
  }
  bool refused() const {
    const auto* tell = core.said<effect::Tell>();
    return tell && std::holds_alternative<message::Refused>(tell->message.value);
  }
  void jump(int index) {
    if (!queue.list.jumpTo(index)) return;
    queue.restored = false;
    need(core.said<effect::OpenEntry>() && core.said<effect::OpenEntry>()->name == *queue.list.currentEntry(), "48: does not ask for the entry it moved to");
  }
  void append(const std::vector<std::string>& names) {
    bool added = false;
    for (const auto& name : names) if (queue.list.indexOf(name) < 0) added |= queue.list.append(name);
    if (added) queue.hand();
  }
  void folder(const event::Folder& each, const View& before) {
    if (queue.neighbours != each.path) {
      if (queue.folders.empty() || queue.folders.front() != each.path) return need(now(before), "50: a list that nobody waits for counts");
      queue.folders.pop_front();
      if (!queue.folders.empty()) need(core.said<effect::ListFolder>() && core.said<effect::ListFolder>()->path == queue.folders.front(), "50: the next folder is not asked for");
      return append(each.names);
    }
    queue.neighbours.reset();
    if (queue.by_hand || queue.list.size() != 1 || *queue.list.currentEntry() != each.path) return;
    const auto at = std::find(each.names.begin(), each.names.end(), each.path);
    if (at == each.names.end()) return;
    queue.list.replace(each.names, static_cast<int>(at - each.names.begin()));
    queue.sync(person.prefs.at_end);
    const bool still = queue.by_hand || core.view().repeat == Repeat::All || person.prefs.at_end == AtEnd::Next;
    const bool goes = std::exchange(queue.goes_on, false) && still && queue.list.nextIndex() >= 0;
    need((core.said<effect::OpenEntry>() != nullptr) == goes, "46: the end that came first is forgotten, or it goes on unasked");
    if (core.said<effect::OpenEntry>()) jump(queue.list.nextIndex());
  }

  bool now(const View& before) const { return core.said().empty() && core.view().queue == before.queue; }

  // Rules 53 to 55, for what was saved and what ought to have been.
  void remembered(const Event& event, const View& before) {
    const auto* save = core.said<effect::SaveMemory>();
    const View& now = core.view();
    if (!save) {
      if (!before.file || !now.file || !now.file->source.local || now.file->source != before.file->source) return;
      // Of one file, and not by what an engine reported about a new entry.
      if (std::holds_alternative<event::Opened>(event.value) || std::holds_alternative<event::Open>(event.value)) return;
      const Shown &a = *before.file, &b = *now.file;
      const auto kept = [](const Loop& loop) { return std::holds_alternative<loop::Between>(loop.value) ? loop : Loop{}; };
      need(now.volume == before.volume && now.rate == before.rate && a.text_delay == b.text_delay && kept(a.loop) == kept(b.loop) && a.picture.turns == b.picture.turns &&
               a.picture.flip_h == b.picture.flip_h && a.picture.flip_v == b.picture.flip_v,
           "53: a change that is remembered is not saved");
      const auto* chosen = std::get_if<event::ChooseText>(&event.value);
      if (chosen && a.text != b.text) need((b.text && b.text->origin == Origin::Made) || (a.text && a.text->origin == Origin::Made), "53: a choice of subtitles is not saved");
      return;
    }
    need(now.file && now.file->source.local && save->source == now.file->source.name, "53: saves the memory of another file, or of an address");
    if (!wrong.empty()) return;
    const Memory& memory = save->memory;
    need(memory.volume == now.volume && memory.rate == now.rate, "54: volume and rate are not in the record");
    need(memory.turned == Turned{now.file->picture.turns, now.file->picture.flip_h, now.file->picture.flip_v}, "54: the rotation is not in the record");
    need(memory.text_delay == now.file->text_delay, "53: the subtitle delay is not in the record");
    const auto* both = std::get_if<loop::Between>(&now.file->loop.value);
    need(both ? memory.loop == Span{both->a, both->b} : !memory.loop, "53: the loop is not in the record");
    need(person.audio || !memory.audio, "53: an automatic audio track is stored as a choice");
    need(person.text || std::holds_alternative<textmemory::Unset>(memory.text.value), "53: automatic subtitles are stored as a choice");
    if (std::holds_alternative<event::ChooseText>(event.value) && !std::get<event::ChooseText>(event.value).key)
      need(std::holds_alternative<textmemory::Off>(memory.text.value), "53: subtitles chosen off are not stored");
  }

  // Everything was answered: now the engine and the view have to agree.
  void rest() {
    for (int i = 0; world.waiting() && i != 2000; ++i) send(*world.answer(0));
    if (!wrong.empty() || !core.broken.empty()) return;
    need(!world.waiting(), "the walk never comes to rest");
    const View& now = core.view();
    need(now.file.has_value() == world.now.has_value(), "1, 11: the engine plays, and no file is shown, or the other way round");
    if (!now.file || !wrong.empty() || !world.now->up) return;
    const double close = at_rest ? 0.02 : 1e-9;  // today goes by 1/64 s
    const Shown& file = *now.file;
    const World::Session& engine = *world.now;
    need(file.phase == Phase::Ready, "5: still opening at rest");
    need(engine.source == file.source, "1: the engine plays another file");
    need(engine.settings == core.told()->settings, "the harness lost track");
    need(engine.device == person.device, "6: plays on a device that was not chosen last");
    if (!core.dragging()) {
      need(std::abs(file.position - engine.shown) < close, "20: here is not where the engine is, at rest\n    shown " + std::to_string(file.position) + ", the engine at " + std::to_string(engine.shown));
      need(engine.settings.paused == !(file.playing || file.ended) || file.ended, std::string("13: playing and the engine disagree, at rest\n    shown ") + (file.playing ? "playing" : "paused") + (file.ended ? ", ended" : "") + "; the engine " + (engine.settings.paused ? "is paused" : "plays"));
    }
    need(!(engine.ended && file.playing && !core.dragging()), "27: shown playing, and the engine stands at the end");
    need(file.audio == engine.facts.audio, "43c: shows another audio track than plays");
    if (person.audio && engine.facts.audio && std::any_of(file.audio_tracks.begin(), file.audio_tracks.end(), [&](const AudioTrack& each) { return each.id == person.audio_id; }))
      need(engine.facts.audio == person.audio_id || (engine.facts.engine == Engine::Native && person.audio_id >= 5) || core.told()->entry > 1 || person.audio_id == 0,
           "43d: the audio track chosen last does not play");
  }

  void perform(const Act& act);
};

const char* const kNames[] = {"/v/a.mkv", "/v/b.mkv", "/v/c.mkv", "http://x/stream", "/v/list.m3u", "/w/e.mp4"};

void Run::perform(const Act& act) {
  const std::uint64_t a = act.a;
  const double x = act.x;
  const auto name = [&](std::uint64_t which) { return std::string(kNames[which % std::size(kNames)]); };
  const auto& file = core.view().file;
  switch (act.kind) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
      if (const auto event = world.answer(a)) send(*event);
      return;
    case 8: case 9: world.play(0.2 + static_cast<double>(a % 7)); return;
    case 10: world.play(1000); return;
    case 11: if (a % 4 == 0) world.takeOver(); return;
    case 12: if (a % 9 == 0) world.fail(); return;
    case 13: case 14: return send(world.open(name(a), a % 11 == 0 ? std::vector<std::string>{"/drop/1.srt", "/drop/2.srt"} : std::vector<std::string>{}));
    case 15: if (a % 5 == 0) send(event::Close{}); return;
    case 16: return send(event::Checkpoint{});
    case 17: return send(event::Play{});
    case 18: return send(event::Pause{});
    case 19: case 20: return send(event::Toggle{});
    case 21: case 22: return send(event::Seek{x});
    case 23: return send(event::Skip{a % 2 == 0 ? 5.0 : -5.0});
    case 24: if (at_rest && core.dragging()) return;  // today the drag stays on
      return send(event::Step{a % 2 == 0 ? 1 : -1});
    case 25: case 26: case 27: return send(event::Drag{x});
    case 28: return send(event::DragEnd{a % 5 == 0 ? std::nullopt : std::optional(x)});
    case 29: return send(a % 3 == 0 ? Event(event::NextChapter{}) : a % 3 == 1 ? Event(event::PreviousChapter{}) : Event(event::GoChapter{static_cast<std::uint32_t>(a % 9)}));
    case 30: return send(event::Volume{x / 50});
    case 31: return send(event::Mute{a % 2 == 0});
    case 32: return send(event::Rate{x / 30});
    case 33: case 34: return send(event::ChooseAudio{1 + 2 * (a % 4)});
    case 35: case 36: {
      if (!file || file->text_tracks.empty() || a % 4 == 0) return send(event::ChooseText{});
      return send(event::ChooseText{file->text_tracks[a % file->text_tracks.size()].key});
    }
    case 37: return send(event::ToggleText{});
    case 38: return send(event::AddText{a % 2 == 0 ? "/drop/1.srt" : "/drop/3.srt"});
    case 39: return send(event::TextDelay{x / 10 - 5});
    case 40: return send(event::AudioDelay{x / 20 - 2});
    case 41: return send(event::Turn{static_cast<std::int32_t>(a % 5) - 2});
    case 42: return send(event::Flip{a % 2 == 0});
    case 43: return send(a % 2 == 0 ? Event(event::ResetPicture{}) : Event(event::Deinterlace{a % 4 == 1}));
    case 44: case 45: return send(event::LoopKey{});
    case 46: return send(event::LoopPoint{a % 2 == 0, x});
    case 47: return send(event::LoopRange{x, x + static_cast<double>(a % 9) * 0.5});
    case 48: return send(event::ClearLoop{});
    case 49: return send(event::EditFrom{x});
    case 50: return send(event::EditTo{x});
    case 51: return send(event::EditCrop{{x / 200, x / 300, x / 100, static_cast<double>(a % 10) / 8}});
    case 52: return send(a % 3 == 0 ? Event(event::EditSpeed{x / 20}) : a % 3 == 1 ? Event(event::EditPitch{a % 2 == 0}) : Event(event::EditFormat{static_cast<Format>(a % 5)}));
    case 53: return send(event::Next{});
    case 54: return send(event::Previous{});
    case 55: return send(event::Jump{static_cast<std::uint32_t>(a % 6)});
    case 56: {
      std::vector<QueueEntry> entries;
      for (std::uint64_t i = 0; i != a % 4; ++i) entries.push_back({name(a + i), i == 1 ? std::vector<std::string>{"/drop/q.srt"} : std::vector<std::string>{}});
      return send(event::QueueOpen{entries});
    }
    case 57: return send(event::QueueAdd{{name(a), name(a / 7)}});
    case 58: return send(event::QueueFolder{"/f" + std::to_string(a % 3)});
    case 59: return send(event::QueueMove{static_cast<std::uint32_t>(a % 5), static_cast<std::uint32_t>(a / 5 % 5)});
    case 60: return send(event::QueueRemove{static_cast<std::uint32_t>(a % 5)});
    case 61: return send(a % 3 == 0 ? Event(event::QueueClear{}) : Event(event::QueueShuffle{a}));
    case 62: return send(event::QueueRepeat{static_cast<Repeat>(a % 3)});
    case 63: return send(event::QueueRestore{{name(a), name(a + 1), "/old/z.mkv"}, static_cast<std::uint32_t>(a % 3)});
    case 64: return send(event::AskExport{});
    case 65: return send(event::AskCaptions{});
    case 66: case 67: {
      if (a % 7 == 0) return send(event::AskedNowhere{});
      const auto* ask = core.said<effect::AskWhere>();
      return send(ask && ask->captions ? Event(event::CaptionsTo{"/out/c.srt"}) : a % 2 == 0 ? Event(event::ExportTo{"/out/x.mp4"}) : Event(event::CaptionsTo{"/out/c.srt"}));
    }
    case 68: return send(event::Translate{a % 2 == 0 ? "de" : "en"});
    case 69: return send(event::CancelJob{});
    case 70: return send(event::CaptionLanguage{a % 2 == 0 ? "fr" : ""});
    case 71: {
      Prefs prefs = person.prefs;
      prefs.maximum_volume = 1 + static_cast<double>(a % 4) * 0.5;
      prefs.remember_volume = (a & 16) != 0;
      prefs.remember_rate = (a & 32) != 0;
      prefs.remember_rotation = (a & 64) != 0;
      prefs.captions_for_deaf = (a & 128) != 0;
      prefs.translates = (a & 256) != 0;
      prefs.translate_to = (a & 512) != 0 ? "de" : "";
      return send(event::Prefs{prefs});
    }
    case 72: return send(event::AtEndChosen{static_cast<AtEnd>(a % 3)});
    case 73: case 74: return send(event::Device{a % 3 == 0 ? Device{static_cast<std::uint32_t>(a / 3 % 2), false, "auto"} : Device{static_cast<std::uint32_t>(a % 3), true, "dac"}});
    case 75: if (file && file->text) send(event::TextUnreadable{*file->text}); return;
    case 76: {
      // Answers that nobody asked for, and numbers that are none.
      const double none[] = {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -1e300, 1e300};
      const double odd = none[a % 4];
      const double there = world.now ? world.now->position : 3, end = core.told() ? core.told()->facts.duration : 0;
      const Event strange[] = {event::Seek{odd}, event::Drag{odd}, event::Volume{odd}, event::Rate{odd}, event::At{a % 5, none[a % 2], odd}, event::SeekDone{a % 5, a % 7, end > 0 ? std::min(there, end) : there},
                               event::PreviewDone{a % 5, a % 7}, event::Ended{world.now && world.now->number == a % 5 ? 1000000 + a : a % 5, 3}, event::Tracks{"/gone.mkv", true, {}, {}, {1, 2}}, event::Folder{"/gone", {"/gone/x"}},
                               event::MadeTrack{a % 9, 3, "", "en", true}, event::JobEnded{a % 9, jobend::Cancelled{}}, event::Beside{"/gone.mkv", {{"/gone.srt", true}}},
                               event::LoopRange{odd, 3}, event::TextDelay{odd}, event::EditTo{odd}, event::Skip{odd}, event::LoopPoint{true, odd}};
      const Event& chosen = strange[a / 4 % std::size(strange)];
      // No window drags to no number, and today's controller trusts the owner
      // that an end is one.
      if (at_rest && (std::holds_alternative<event::Drag>(chosen.value) || std::holds_alternative<event::Ended>(chosen.value))) return;
      return send(chosen);
    }
    case 77: return send(event::StopAfter{a % 3 != 0});
    default: if (a % 6 == 0) rest(); return;
  }
}

std::string outcome(const Arm& arm, const Walk& walk, Tape* tape, bool at_rest) {
  Run run(arm, walk, tape, at_rest);
  for (const Act& act : walk.acts) {
    run.perform(act);
    if (!run.core.broken.empty()) return run.core.broken;
    if (!run.wrong.empty()) return run.wrong;
  }
  run.rest();
  return !run.core.broken.empty() ? run.core.broken : run.wrong;
}

// The rule at fault, without what came after it.
std::string rule(const std::string& whole) { return whole.substr(0, whole.find('\n')); }

}  // namespace

Walk walkFor(std::uint64_t seed, std::size_t length) {
  Dice dice{seed * 7919 + 17};
  Walk walk{seed, dice.roll(4) == 0, {}};
  for (std::size_t i = 0; i != length; ++i)
    walk.acts.push_back({static_cast<std::uint32_t>(dice.roll(80)), dice.next() >> 1, static_cast<double>(dice.roll(1200)) / 10});
  return walk;
}

std::string run(const Arm& arm, const Walk& walk, Tape* tape) { return outcome(arm, walk, tape, false); }
std::string runAtRest(const Arm& arm, Walk walk, Tape* tape) { return outcome(arm, walk, tape, true); }

Walk shorter(const Arm& arm, Walk walk, bool at_rest) {
  const std::string wanted = rule(outcome(arm, walk, nullptr, at_rest));
  for (std::size_t chunk = std::max<std::size_t>(1, walk.acts.size() / 2); chunk != 0; chunk = chunk == 1 ? 0 : (chunk + 1) / 2)
    for (std::size_t at = 0; at < walk.acts.size();) {
      Walk less = walk;
      const auto first = less.acts.begin() + static_cast<std::ptrdiff_t>(at);
      less.acts.erase(first, first + static_cast<std::ptrdiff_t>(std::min(chunk, less.acts.size() - at)));
      if (rule(outcome(arm, less, nullptr, at_rest)) == wanted) walk = std::move(less); else at += chunk;
    }
  return walk;
}

}  // namespace app_core
