// What one event does to the view: for each, what has to be true afterwards,
// and what may change at all. Written against CONTRACT.md, from the two views
// only, so it knows nothing of how a core keeps its state.
#include <algorithm>
#include <cmath>

#include "arm.hpp"

namespace app_core {
namespace {

enum Part : unsigned {
  kName = 1, kFacts = 2, kPlay = 4, kPosition = 8, kAudio = 16, kText = 32, kDelays = 64, kLoop = 128, kPicture = 256,
  kEdit = 512, kLanguage = 1024, kLevels = 2048, kQueue = 4096, kRepeat = 8192, kJob = 16384, kFormat = 32768, kPhase = 65536,
  kChapters = 1 << 17, kStop = 1 << 18,
};
constexpr const char* const kParts[] = {"name", "facts", "playing", "position", "audio", "subtitles", "delays", "loop", "picture",
                                        "edit", "languages", "levels", "queue", "repeat", "job", "format", "phase", "chapters", "stop after"};

bool near(double a, double b) { return std::abs(a - b) < 1e-9 || a == b; }

unsigned changed(const View& a, const View& b) {
  unsigned parts = 0;
  const auto mark = [&](bool same, Part part) { parts |= same ? 0U : part; };
  mark(a.volume == b.volume && a.muted == b.muted && a.rate == b.rate, kLevels);
  mark(a.queue == b.queue && a.current == b.current && a.folder_queue == b.folder_queue && a.listing == b.listing, kQueue);
  mark(a.repeat == b.repeat, kRepeat);
  mark(a.job == b.job && a.asking == b.asking, kJob);
  mark(a.format == b.format, kFormat);
  if (a.file.has_value() != b.file.has_value()) return parts | kName;
  if (!a.file) return parts;
  const Shown &x = *a.file, &y = *b.file;
  mark(x.source == y.source, kName);
  mark(x.phase == y.phase, kPhase);
  mark(x.engine == y.engine && x.entry == y.entry && x.duration == y.duration && x.hdr == y.hdr && x.can_delay_audio == y.can_delay_audio &&
           x.can_deinterlace == y.can_deinterlace, kFacts);
  mark(x.playing == y.playing && x.ended == y.ended, kPlay);
  mark(near(x.position, y.position), kPosition);
  mark(x.audio == y.audio && x.audio_wanted == y.audio_wanted && x.audio_tracks == y.audio_tracks, kAudio);
  mark(x.text == y.text && x.text_tracks == y.text_tracks, kText);
  mark(x.text_delay == y.text_delay && x.audio_delay == y.audio_delay, kDelays);
  mark(x.loop == y.loop, kLoop);
  mark(x.picture == y.picture && x.width == y.width && x.height == y.height, kPicture);
  mark(x.edit_from == y.edit_from && x.edit_to == y.edit_to && x.edit_speed == y.edit_speed && x.edit_pitch == y.edit_pitch && x.crop == y.crop, kEdit);
  mark(x.caption_language == y.caption_language && x.heard_language == y.heard_language, kLanguage);
  mark(x.chapters == y.chapters, kChapters);
  mark(x.stop_after == y.stop_after, kStop);
  return parts;
}

struct Step {
  const View &before, &after;
  const Effects& said;
  const std::optional<Core::Told>& told;  // before
  bool dragging;
  double place;  // where it ought to be without a drag, before
  std::string wrong{};
  unsigned may{0};

  const Shown* was() const { return before.file ? &*before.file : nullptr; }
  const Shown* is() const { return after.file ? &*after.file : nullptr; }
  void need(bool right, const char* rule) { if (!right && wrong.empty()) wrong = rule; }
  template <class E> const E* effect() const {
    for (const Effect& each : said) if (const E* found = std::get_if<E>(&each.value)) return found;
    return nullptr;
  }
  bool ours(std::uint64_t session) const { return told && told->session == session; }
  bool ready() const { return told && told->opened; }
  double inside(double to) const { return std::clamp(to, 0.0, was()->duration > 0 ? was()->duration : std::max(to, 0.0)); }

  // A command about a file, and there is one. Without one nothing happens.
  bool file() {
    if (was()) return true;
    need(said.empty(), "16: does something without a file");
    return false;
  }
  void went(double to, const char* rule) {
    may |= kPosition | kPlay;
    need(is() && near(is()->position, inside(to)), rule);
    need(is() && !is()->ended, "17: ended after a seek");
    if (!is()) return;
    const auto* seek = effect<effect::Seek>();
    if (ready()) need(seek && near(seek->to, inside(to)), "17: the seek is not sent");
  }

  void on(const event::Open& e) {
    may = ~0U;
    need(is() && is()->source == e.source, "1: does not show the new file");
    if (!is()) return;
    const auto* open = effect<effect::OpenSession>();
    need(open && open->source == e.source, "1: does not open a session");
    need(is()->playing && !is()->ended, "1: does not want to play");
    need(is()->phase == Phase::Opening, "words: a new file is not Opening");
    const double at = std::isfinite(e.resume) && e.resume >= 5 ? e.resume : 0;
    need(near(is()->position, at) && open && near(open->at, at), "3: starts at the wrong place");
    need(!is()->stop_after, "68a: a new file has it on");
    need(is()->edit_from == 0 && !is()->edit_to && is()->edit_speed == 1 && is()->edit_pitch && is()->crop == Crop{0, 0, 1, 1},
         "58: the edit does not start fresh");
    need(is()->picture.deinterlace == false, "54: deinterlacing is remembered");
    if (!e.memory) need(std::holds_alternative<loop::None>(is()->loop.value) && is()->text_delay == 0 && is()->audio_delay == 0,
                        "1: something of the file before is left");
    need(!after.queue.empty() && after.queue[after.current] == e.source.name, "45: the queue is not at the file");
    need(before.muted == after.muted, "54: opening changes mute");
    need(before.job == after.job || before.job == JobKind::Translation, "65: opening ends a job that goes on");
    const auto* save = effect<effect::SavePosition>();
    need((save != nullptr) == (was() && was()->source.local && told && (told->opened || was()->phase == Phase::Reopening)), "56: the position of the file left is not saved, or one that never opened");
    need(!effect<effect::SaveMemory>(), "53: opening saves a memory");
  }
  void on(const event::Close&) {
    if (!file()) return;
    may = kName | kJob;
    need(!is(), "11: the window is not empty");
    need(effect<effect::StopSession>(), "11: the session is not stopped");
  }
  void on(const event::Checkpoint&) {
    if (!file()) return;
    need((effect<effect::SavePosition>() != nullptr) == (was()->source.local && (told->opened || was()->phase == Phase::Reopening)), "56: no position at a checkpoint, or one that never opened");
  }

  void played(bool play, const char* rule) {
    may = kPlay;
    if (effect<effect::Seek>() || (!ready() && was()->ended)) may |= kPosition;
    need(is() && is()->playing == play, rule);
  }
  void on(const event::Play&) { if (file()) { played(true, "12: Play does not show at once"); replay(); } }
  void on(const event::Pause&) { if (file()) { played(false, "12: Pause does not show at once"); need(!effect<effect::Seek>(), "12: Pause seeks"); } }
  void on(const event::Toggle&) { if (file()) { played(!was()->playing, "12: Toggle does not turn round what is shown"); if (!was()->playing) replay(); } }
  // Rule 15, as far as the view tells. `left` and `last` are for the examples.
  void replay() {
    if (was()->ended) need(ready() ? effect<effect::Seek>() != nullptr : was()->position == 0 || is()->position < was()->position, "15: Play after the end does not start over");
    else if (was()->duration > 0 && was()->position < was()->duration - 5) need(!effect<effect::Seek>(), "15: Play in the middle seeks");
  }

  void on(const event::Seek& e) { if (file() && std::isfinite(e.to)) went(e.to, "17: the position is not the target"); }
  void on(const event::Skip& e) { if (file() && std::isfinite(e.by)) went(was()->position + e.by, "18: a skip does not count from here"); }
  void on(const event::Step& e) {
    if (!file() || e.direction == 0) return;
    may = kPlay;
    if (was()->playing) {
      need(!is()->playing && !effect<effect::Step>(), "21: a step while playing does not just pause");
    } else if (ready()) {
      need(effect<effect::Step>() && effect<effect::Step>()->direction == (e.direction > 0 ? 1 : -1), "21: the step is not sent");
      need(!is()->playing && !is()->ended, "21: a step plays, or stays ended");
      if (dragging) may |= kPosition;
    }
  }
  void on(const event::Drag& e) {
    if (!file() || !std::isfinite(e.to)) return;
    may = kPosition | kPlay;
    need(near(is()->position, inside(e.to)), "20: here is not where the drag is");
    need(is()->playing == was()->playing || was()->ended, "13: a drag changes what is shown as playing");
    const auto* preview = effect<effect::Preview>();
    if (ready() && told->preview == 0 && !dragging) need(preview && near(preview->to, inside(e.to)), "22: the first drag asks for no picture");
    if (ready() && told->preview != 0) need(!preview, "22: a second preview before the first is answered");
  }
  void on(const event::DragEnd& e) {
    if (!file() || (e.to && !std::isfinite(*e.to))) return;
    if (!dragging) return need(said.empty(), "23: the end of a drag that is not on does something");
    if (e.to) went(*e.to, "23: a drag does not end where it was let go");
    else {
      may = kPosition | kPlay;
      if (ready() && told->seek == 0) stands();
      if (ready() && told->end_due && told->seek == 0) return;
      need(!effect<effect::Seek>(), "23: a drag that was called off seeks");
    }
  }
  void chapter(bool there, double to) {
    if (!there) return need(said.empty(), "26: goes to a chapter that there is not");
    went(to, "26: goes to the wrong place for the chapter");
  }
  void on(const event::GoChapter& e) { if (file()) chapter(e.index < was()->chapters.size(), e.index < was()->chapters.size() ? was()->chapters[e.index] : 0); }
  void on(const event::NextChapter&) {
    if (!file()) return;
    const auto& all = was()->chapters;
    const auto next = std::find_if(all.begin(), all.end(), [&](double start) { return start > was()->position + 0.05; });
    chapter(next != all.end(), next != all.end() ? *next : 0);
  }
  void on(const event::PreviousChapter&) {
    if (!file()) return;
    const auto& all = was()->chapters;
    auto at = std::find_if(all.rbegin(), all.rend(), [&](double start) { return start <= was()->position + 0.05; });
    if (at == all.rend()) return chapter(false, 0);
    if (was()->position - *at <= 2 && std::next(at) != all.rend()) ++at;
    chapter(true, *at);
  }

  void on(const event::Volume& e) {
    if (!std::isfinite(e.to)) return;
    may = kLevels;
    need(!after.muted, "34: Volume does not unmute");
    need(after.volume <= std::max(0.0, e.to) + 1e-12 && (after.volume == std::max(0.0, e.to) || after.volume >= 1), "34: the volume is not what was asked for");
    need(after.rate == before.rate, "34: Volume changes the rate");
  }
  void on(const event::Mute& e) { may = kLevels; need(after.muted == e.on && after.volume == before.volume && after.rate == before.rate, "34: Mute"); }
  void on(const event::Rate& e) {
    if (!std::isfinite(e.to)) return;
    may = kLevels;
    need(after.rate == std::round(std::clamp(e.to, 0.25, 4.0) * 64) / 64, "34: the rate is not what was asked for");
    need(after.volume == before.volume && after.muted == before.muted, "34: Rate changes the volume");
  }

  void on(const event::ChooseAudio&) {
    if (!file()) return;
    may = kAudio | kPhase | kLanguage;
    if (effect<effect::OpenSession>()) kept();
  }
  void on(const event::ChooseText& e) {
    if (!file()) return;
    may = kText;
    if (!e.key) return need(!is()->text, "43: subtitles chosen off are shown");
    const auto& all = was()->text_tracks;
    if (std::any_of(all.begin(), all.end(), [&](const TextTrack& each) { return each.key == *e.key; }))
      need(is()->text == e.key, "43: the chosen subtitles are not shown");
  }
  void on(const event::ToggleText&) {
    if (!file()) return;
    may = kText;
    if (was()->text) need(!is()->text, "42: shown subtitles stay on");
    else if (was()->text_tracks.empty()) need(!is()->text && effect<effect::Tell>(), "42: says nothing when there are none");
    else need(is()->text.has_value(), "42: subtitles do not come back");
  }
  void on(const event::AddText& e) {
    if (!file()) return;
    may = kText;
    need(is()->text && is()->text->origin == Origin::Beside && is()->text->path == e.path, "43a: an added file is not shown");
  }
  void on(const event::TextDelay& e) {
    if (!file() || !std::isfinite(e.to)) return;
    may = kDelays;
    need(std::abs(is()->text_delay - std::clamp(e.to, -60.0, 60.0)) < 0.00051 && is()->audio_delay == was()->audio_delay, "43e: the subtitle delay");
  }
  void on(const event::AudioDelay& e) {
    if (!file() || !std::isfinite(e.to)) return;
    may = kDelays;
    need(std::abs(is()->audio_delay - (was()->can_delay_audio ? std::clamp(e.to, -10.0, 10.0) : 0.0)) < 0.00051 && is()->text_delay == was()->text_delay,
         "43e: the audio delay");
  }

  void on(const event::Turn& e) {
    if (!file()) return;
    may = kPicture;
    const auto turns = static_cast<std::uint32_t>(((static_cast<std::int64_t>(was()->picture.turns) + e.quarters) % 4 + 4) % 4);
    need(is()->picture.turns == turns, "57: quarter turns do not add up");
    const bool swapped = (turns + was()->picture.turns) % 2 != 0;
    need(is()->width == (swapped ? was()->height : was()->width) && is()->height == (swapped ? was()->width : was()->height), "57: width and height");
  }
  void on(const event::Flip& e) {
    if (!file()) return;
    may = kPicture;
    need(is()->picture.flip_h == (was()->picture.flip_h != e.horizontal) && is()->picture.flip_v == (was()->picture.flip_v == e.horizontal), "57: the flip");
  }
  void on(const event::ResetPicture&) {
    if (!file()) return;
    may = kPicture;
    need(is()->picture.turns == 0 && !is()->picture.flip_h && !is()->picture.flip_v, "57: the picture is not upright");
  }
  void on(const event::Deinterlace& e) {
    if (!file()) return;
    may = kPicture;
    need(is()->picture.deinterlace == (was()->can_deinterlace && ready() ? e.on : was()->picture.deinterlace), "57: deinterlacing");
  }

  void looped() {
    may = kLoop | kPlay;
    const auto* both = std::get_if<loop::Between>(&is()->loop.value);
    if (both) need(both->a >= 0 && both->b - both->a >= 0.1 - 1e-9, "28: a loop shorter than 0.1 s");
    const bool fresh = is()->loop != was()->loop;
    const auto* said_so = effect<effect::Tell>();
    const auto* change = said_so ? std::get_if<message::Loop>(&said_so->message.value) : nullptr;
    if (both && change && change->change == LoopChange::Set) {
      if (was()->position < both->a || was()->position >= both->b) { may |= kPosition; need(near(is()->position, both->a), "30: the new loop does not play"); }
      else need(near(is()->position, was()->position), "30: a loop around here moves here");
    }
    need(!fresh || change, "30: does not say what it did");
  }
  void on(const event::LoopKey&) {
    if (!file()) return;
    looped();
    if (std::holds_alternative<loop::None>(was()->loop.value)) {
      const auto* from = std::get_if<loop::From>(&is()->loop.value);
      need(from && near(from->a, was()->position), "28: the first press does not set the start here");
    } else if (std::holds_alternative<loop::Between>(was()->loop.value)) need(std::holds_alternative<loop::None>(is()->loop.value), "28: the third press does not clear");
  }
  void on(const event::LoopPoint&) { if (file()) looped(); }
  void on(const event::LoopRange&) { if (file()) looped(); }
  void on(const event::ClearLoop&) { if (file()) { may = kLoop; need(std::holds_alternative<loop::None>(is()->loop.value), "30: the loop is not cleared"); } }

  void on(const event::EditFrom& e) {
    if (!file() || !std::isfinite(e.to)) return;
    may = kEdit;
    need(near(is()->edit_from, inside(e.to)), "58: the in point");
    if (was()->edit_to && is()->edit_from >= *was()->edit_to) need(!is()->edit_to || near(*is()->edit_to, was()->duration), "58: the out point does not go back to the end");
    else need(is()->edit_to == was()->edit_to, "58: the out point moves");
  }
  void on(const event::EditTo& e) {
    if (!file() || !std::isfinite(e.to)) return;
    may = kEdit;
    need(is()->edit_to && near(*is()->edit_to, inside(e.to)), "58: the out point");
    need(near(is()->edit_from, inside(e.to) <= was()->edit_from ? 0 : was()->edit_from), "58: the in point after an earlier out point");
  }
  void on(const event::EditCrop& e) {
    if (!file() || !std::isfinite(e.crop.x) || !std::isfinite(e.crop.y) || !std::isfinite(e.crop.width) || !std::isfinite(e.crop.height)) return;
    may = kEdit;
    const Crop& c = is()->crop;
    need(near(c.width, std::clamp(e.crop.width, 0.02, 1.0)) && near(c.height, std::clamp(e.crop.height, 0.02, 1.0)) && near(c.x, std::clamp(e.crop.x, 0.0, 1 - c.width)) &&
             near(c.y, std::clamp(e.crop.y, 0.0, 1 - c.height)), "58: the crop");
  }
  void on(const event::EditSpeed& e) { if (file() && std::isfinite(e.to)) { may = kEdit; need(is()->edit_speed == std::clamp(e.to, 0.0625, 16.0), "58: the export speed"); } }
  void on(const event::EditPitch& e) { if (file()) { may = kEdit; need(is()->edit_pitch == e.keep, "58: the export pitch"); } }
  void on(const event::EditFormat& e) { may = kFormat; need(after.format == e.format, "58: the format"); }

  // The queue has its own walk (walk.cpp); here, what it may touch.
  void queue() { may = kQueue | kRepeat | kPosition | kPlay; }
  void on(const event::Next&) { queue(); }
  void on(const event::Previous&) { queue(); }
  void on(const event::Jump&) { queue(); }
  void on(const event::QueueOpen&) { queue(); }
  void on(const event::QueueAdd&) { queue(); }
  void on(const event::QueueFolder&) { queue(); }
  void on(const event::QueueMove&) { queue(); }
  void on(const event::QueueRemove&) { queue(); }
  void on(const event::QueueClear&) { queue(); }
  void on(const event::QueueShuffle&) { queue(); }
  void on(const event::QueueRestore&) { queue(); }
  void on(const event::QueueRepeat& e) { may = kRepeat | kQueue; need(after.repeat == e.mode, "47: the repeat mode is not what was chosen"); }
  void on(const event::AtEndChosen&) { may = kRepeat; }
  void on(const event::Folder&) { queue(); }
  void on(const event::StopAfter& e) { if (file()) { may = kStop; need(is()->stop_after == e.on, "68: it is not what was asked"); } }

  void on(const event::AskExport&) { may = kJob; }
  void on(const event::ExportTo&) { may = kJob; }
  void on(const event::AskCaptions&) { may = kJob; }
  void on(const event::CaptionsTo&) { may = kJob; }
  void on(const event::AskedNowhere&) { may = kJob; need(!after.asking, "61: still asks"); }
  void on(const event::Translate&) { may = kJob | kText; }
  void on(const event::CaptionLanguage& e) { if (file()) { may = kLanguage; need(is()->caption_language == e.code, "66: the language chosen for captions"); } }
  void on(const event::CancelJob&) { need((effect<effect::CancelJob>() != nullptr) == before.job.has_value(), "60: cancels no job, or not the one there is"); }
  void on(const event::MadeTrack&) { may = kText; }
  void on(const event::JobHeard&) { may = kLanguage; }
  void on(const event::JobAsks&) {}
  void on(const event::JobEnded&) { may = kJob | kText; }

  void on(const event::Prefs& e) {
    may = kLevels | kRepeat | kText;
    need(after.volume == std::min(before.volume, std::clamp(e.prefs.maximum_volume, 1.0, 4.0)) && after.muted == before.muted && after.rate == before.rate,
         "35: the new maximum");
  }
  void on(const event::Device& e) {
    may = kPhase;
    if (ready()) need((effect<effect::OpenSession>() != nullptr) == (!told->facts.live && e.device != told->settings.device), "6: opened again for a device without need, or not at all");
    if (effect<effect::OpenSession>()) { kept(); need(effect<effect::OpenSession>()->settings.device == e.device, "6: opened again on another device"); }
  }

  // A re-opening: everything stays (rule 7).
  void kept() {
    if (!was() || !is()) return need(false, "7: a re-opening loses the file");
    need(is()->phase == Phase::Reopening || was()->phase == Phase::Opening, "words: a re-opening is not shown as one");
    need(near(is()->position, was()->position) && is()->duration == was()->duration && is()->width == was()->width, "7: a re-opening moves, or forgets the length or size");
    need(is()->playing == was()->playing, "7: a re-opening changes what is shown as playing");
    const auto* open = effect<effect::OpenSession>();
    need(open->settings.paused == !(was()->playing || (dragging && was()->playing)) || dragging, "7: a re-opening forgets that it plays");
    need(near(open->at, inside(place)), "7: opened again at another place");
  }

  void on(const event::Tracks& e) {
    if (was() && was()->source.name == e.source && was()->source.local) may = kAudio | kText | kChapters | kPhase | kLanguage;
    if (effect<effect::OpenSession>()) kept();
  }
  void on(const event::Beside& e) { if (was() && was()->source.name == e.source && was()->source.local) may = kText; }
  void on(const event::TextUnreadable& e) {
    if (!file()) return;
    may = kText;
    if (e.key.origin == Origin::Beside)
      need(std::none_of(is()->text_tracks.begin(), is()->text_tracks.end(), [&](const TextTrack& each) { return each.key == e.key; }), "43b: an unreadable file stays listed");
  }

  // Reports: only those of the current session do anything.
  bool current(std::uint64_t session) {
    if (ours(session)) return true;
    need(said.empty(), "2: an old report does something");
    return false;
  }
  void on(const event::Opened& e) {
    if (!current(e.session)) return;
    may = kFacts | kPhase | kPosition | kPicture | kAudio | kLanguage | kDelays | kText;
    need(is()->duration == std::max(0.0, e.facts.duration) || !std::isfinite(e.facts.duration), "7: the duration is not the one reported");
    need(is()->playing == was()->playing || (told->opened && e.entry > told->entry), "13: opening changes what is shown as playing");
    if (told->opened && e.entry > told->entry) {
      may |= kLoop | kEdit | kChapters | kPlay;
      need(!effect<effect::SaveMemory>(), "53: a new entry saves the record");
      need(is()->audio_tracks.empty() && is()->text_tracks.empty() && is()->chapters.empty(), "10: tracks of the entry before are left");
      need(std::holds_alternative<loop::None>(is()->loop.value) && is()->edit_from == 0 && !is()->edit_to, "10: a new entry keeps the loop or the edit");
    }
    if (!told->opened) {
      const double length = is()->duration, asked = was()->position;
      const bool over = was()->phase == Phase::Opening && asked >= 5 && asked == told->at && length > 0 && asked > length - 5;
      need(near(is()->position, over && !dragging ? 0 : length > 0 ? std::min(asked, length) : asked), "4, 5: a seek while opening is lost, or a place at the end is kept");
      const bool resumed = was()->phase == Phase::Opening && told->at >= 5 && !over && inside(place) == told->at;
      bool tells = false;
      for (const Effect& each : said)
        if (const auto* tell = std::get_if<effect::Tell>(&each.value)) tells |= std::holds_alternative<message::Resumed>(tell->message.value);
      if (!dragging && (length == 0 || told->at <= length)) need(tells == resumed, "4: whether it resumed is not told");
    }
  }
  void on(const event::Listed& e) { if (current(e.session)) may = kAudio | kText | kChapters | kPhase | kLanguage; }
  void on(const event::AudioIs& e) { if (current(e.session) && told->opened) { may = kAudio | kLanguage; need(is()->audio == e.id, "43c: shows another audio track than plays"); } }
  void on(const event::Length& e) {
    if (!current(e.session) || !told->opened || !std::isfinite(e.duration)) return;
    may = kFacts | kEdit | kPosition;
    need(is()->position == (is()->duration > 0 ? std::min(was()->position, is()->duration) : was()->position), "20: a new duration moves it, or leaves it outside");
    need(std::all_of(said.begin(), said.end(), [](const Effect& each) { return std::holds_alternative<effect::Preview>(each.value); }), "20: a new duration does something");
    need(is()->duration == std::max(e.duration, 0.0), "20: the duration is not the one reported");
  }
  void on(const event::SawCaptions& e) { if (current(e.session)) may = kText; }
  void on(const event::At& e) {
    if (!current(e.session) || !told->opened || !std::isfinite(e.seconds)) return;
    may = kPosition;
    if (told->seek != 0 || dragging) return need(near(is()->position, was()->position) && said.empty(), "17, 20: a report moves here during a seek or drag");
    const auto* back = effect<effect::Seek>();
    if (const auto* loop = std::get_if<loop::Between>(&was()->loop.value)) {
      const double step = e.seconds - was()->position;
      const bool round = was()->playing && was()->position >= loop->a && was()->position < loop->b && e.seconds >= loop->b && step <= std::max(1.0, before.rate) &&
                         !(was()->duration > 0 && loop->b >= was()->duration - 0.05);
      need((back != nullptr) == round, "31: playback leaves a loop, or is taken back into one");
    }
    if (!back) return need(near(is()->position, inside(e.seconds)), "20: here is not what the engine says");
    const auto* both = std::get_if<loop::Between>(&was()->loop.value);
    need(both && near(back->to, both->a) && was()->position < both->b && e.seconds >= both->b && was()->playing, "31: a report seeks without a loop that ends");
    need(near(is()->position, back->to), "20: here is not where the loop goes");
  }
  void on(const event::SeekDone& e) {
    if (!current(e.session)) return;
    if (told->seek != 0 && told->seek != e.seek) return need(said.empty(), "17: the answer to an older seek counts");
    may = kPosition;
    if (std::isfinite(e.seconds) && !dragging && told->opened) need(near(is()->position, inside(e.seconds)), "20: here is not where the seek landed");
  }
  void on(const event::SeekFailed& e) {
    if (!current(e.session) || told->seek != e.seek || e.seek == 0) return need(said.empty(), "17: the answer to an older seek counts");
    may = kPosition;
    if (!dragging) stands();
  }
  // Nothing is on any more, and the engine may stand at its end.
  void stands() {
    if (told->end_due) return ended();
    if (!told->at_end) return;
    may |= kPlay;
    need(is()->ended && !is()->playing && !effect<effect::Seek>(), "27: the engine stands at the end, and the file is not shown as ended");
  }
  // Rule 27: the end counts, now or after all.
  void ended() {
    may = kPlay | kPosition | kQueue | kStop;
    if (!was()->playing) return need(!is()->playing && !effect<effect::Seek>() && !effect<effect::OpenEntry>() && is()->stop_after == was()->stop_after, "27: a paused file goes on at the end");
    need(is()->stop_after == (was()->stop_after && is()->playing), "68c: it stays on after it has stopped the file, or goes before");
    need(!is()->playing || effect<effect::Seek>(), "27: still playing after the end");
    if (const auto* loop = std::get_if<loop::Between>(&was()->loop.value); loop && !dragging && told->seek == 0 && was()->position >= loop->a &&
                                                                            (was()->position < loop->b || (was()->duration > 0 && loop->b >= was()->duration - 0.05)))
      need(effect<effect::Seek>() && near(effect<effect::Seek>()->to, loop->a), "27, 31: the end does not go back to the loop");
    else if (was()->stop_after && !std::holds_alternative<loop::Between>(was()->loop.value)) need(is()->ended && !effect<effect::Seek>() && !effect<effect::OpenEntry>(), "68: the file does not stop at its end");
    else if (after.repeat == Repeat::One && !std::holds_alternative<loop::Between>(was()->loop.value)) need(effect<effect::Seek>() && effect<effect::Seek>()->to == 0, "27: the file does not repeat");
    need(is()->playing || is()->ended, "27: stopped but not ended");
  }
  void on(const event::PreviewDone& e) {
    if (!current(e.session)) return;
    if (told->preview != e.seek || e.seek == 0) return need(said.empty(), "22: the answer to an older preview counts");
  }
  void on(const event::Ended& e) {
    if (!current(e.session) || !told->opened) return;
    if (told->seek != 0 || dragging) return need(said.empty(), "27: an end during a seek or drag counts");
    ended();
  }
  void on(const event::Failed& e) {
    if (!current(e.session)) return;
    may = kName | kJob;
    need(!is(), "8: a failed file stays");
    const auto* tell = effect<effect::Tell>();
    need(tell != nullptr, "8: says nothing of a failed file");
    need(before.job == after.job || before.job == JobKind::Translation, "8: a failed file ends a job that goes on");
  }
};

}  // namespace

std::string wrongStep(const Event& event, const View& before, const View& after, const Effects& said,
                      const std::optional<Core::Told>& told_before, bool dragging_before, double place_before) {
  Step step{before, after, said, told_before, dragging_before, place_before};
  std::visit([&](const auto& each) { step.on(each); }, event.value);
  if (!step.wrong.empty()) return step.wrong;
  if (const unsigned stray = changed(before, after) & ~step.may) {
    std::string parts;
    for (std::size_t i = 0; i != std::size(kParts); ++i) if (stray >> i & 1) parts += std::string(parts.empty() ? "" : ", ") + kParts[i];
    return "changes what it may not: " + parts;
  }
  return {};
}

}  // namespace app_core
