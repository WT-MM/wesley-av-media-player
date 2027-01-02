#include "world.hpp"

#include <algorithm>
#include <utility>

namespace app_core {
namespace {

std::uint64_t mix(std::uint64_t z) {
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
std::uint64_t hash(std::string_view text) {
  std::uint64_t value = 1469598103934665603ULL;
  for (const char c : text) value = (value ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
  return mix(value);
}

}  // namespace

Source source(const std::string& name) { return {name, name.starts_with('/'), name.starts_with('/')}; }

Film film(const std::string& name) {
  std::uint64_t dice = hash(name);
  const auto roll = [&](std::uint64_t below) { return (dice = mix(dice + 0x9E3779B97F4A7C15ULL)) % below; };
  Film film;
  const bool local = name.starts_with('/');
  film.duration = !local && roll(3) == 0 ? 0 : 20 + static_cast<double>(roll(400)) * 0.25;
  const char* const languages[] = {"en", "de", "fr", ""};
  const auto rank = [&](const char* language) -> std::uint32_t { return *language == 'e' ? 0 : *language == 'd' ? 1 : 1000; };
  for (std::uint64_t i = 0, n = roll(4); i != n; ++i) {
    const char* language = languages[roll(4)];
    film.audio.push_back({i * 2 + 1, i == 0 || roll(4) == 0, rank(language), language});
  }
  for (std::uint64_t i = 0, n = roll(4); i != n; ++i) {
    const char* language = languages[roll(4)];
    film.text.push_back({{Origin::File, 20 + i * 3, ""}, roll(4) == 0, roll(6) == 0, roll(4) == 0, roll(4) == 0, rank(language), language});
  }
  if (roll(2) == 0) for (double at = 0; at < film.duration - 1; at += 1 + static_cast<double>(roll(20))) film.chapters.push_back(at);
  if (local) {
    const std::string stem = name.substr(0, name.rfind('.'));
    if (roll(3) == 0) film.beside.push_back({stem + ".srt", true});
    if (roll(3) == 0) film.beside.push_back({stem + ".de.srt", false});
    for (const char letter : {'a', 'b', 'c', 'd'}) film.folder.push_back(std::string("/v/") + letter + ".mkv");
    if (std::find(film.folder.begin(), film.folder.end(), name) == film.folder.end()) film.folder.push_back(name);
  }
  film.entries = name.ends_with(".m3u") ? 3 : 1;
  film.native = local && film.entries == 1 && roll(3) != 0;
  film.known = local && film.entries == 1 && roll(4) != 0;
  film.captions = roll(4) == 0;
  film.silent_picture = roll(4) == 0 ? 7 : 0;
  const auto claim = roll(6);
  film.claims = claim == 0 ? film.duration - 3 : claim == 1 ? film.duration + 40 : film.duration;
  if (!film.audio.empty() && roll(3) == 0) film.more_audio.push_back({7, false, rank("de"), "de"});
  if (roll(3) == 0) film.more_text.push_back({{Origin::File, 40, ""}, false, false, false, true, rank("de"), "de"});
  return film;
}

std::uint64_t World::random(std::uint64_t below) { return mix(state_ += 0x9E3779B97F4A7C15ULL) % below; }

bool World::waiting() const {
  return opening_ || std::any_of(lanes_.begin(), lanes_.end(), [](const auto& lane) { return !lane.empty(); });
}

std::optional<Event> World::answer(std::uint64_t pick) {
  if (opening_) return std::exchange(opening_, std::nullopt);
  std::vector<std::deque<Event>*> due;
  for (auto& lane : lanes_) if (!lane.empty()) due.push_back(&lane);
  if (due.empty()) return std::nullopt;
  auto& lane = *due[pick % due.size()];
  Event event = std::move(lane.front());
  lane.pop_front();
  if (const auto* failed = std::get_if<event::Failed>(&event.value); failed && now && now->number == failed->session) retire();
  return event;
}

Event World::open(const std::string& name, std::vector<std::string> text) const {
  const auto memory = memories.find(name);
  const auto position = positions.find(name);
  return event::Open{source(name), memory == memories.end() ? std::nullopt : std::optional(memory->second),
                     position == positions.end() ? 0 : position->second, std::move(text)};
}

std::optional<std::uint64_t> World::playable(std::optional<std::uint64_t> wanted) {
  const Film film = app_core::film(now->source.name);
  auto tracks = film.audio;
  if (now->facts.engine == Engine::Mpv) tracks.insert(tracks.end(), film.more_audio.begin(), film.more_audio.end());
  if (tracks.empty()) return std::nullopt;
  const bool there = wanted && std::any_of(tracks.begin(), tracks.end(), [&](const AudioTrack& each) { return each.id == *wanted; });
  // The third track of any file is one that the native engine cannot play.
  if (there && (kind || !(now->facts.engine == Engine::Native && *wanted == 5))) return wanted;
  const auto preset = std::find_if(tracks.begin(), tracks.end(), [](const AudioTrack& each) { return each.default_; });
  return preset == tracks.end() ? tracks.front().id : preset->id;
}

// The session is over; what it had still to say may come at any time.
void World::retire() {
  if (!now) return;
  for (auto& event : lanes_[kEngine]) say(kStale, std::move(event));
  lanes_[kEngine].clear();
  if (now->up) {
    say(kStale, event::At{now->number, now->position + 0.777, 0});
    if (random(3) == 0) say(kStale, event::Ended{now->number, now->position});
  }
  if (random(3) == 0) say(kStale, event::Failed{now->number, "late"});
  now.reset();
}

// A file of the session begins: what the engine says then.
void World::begin(std::uint32_t entry, double at) {
  const Film film = app_core::film(now->source.name);
  const double duration = film.duration;
  now->entry = entry;
  now->up = true;
  now->ended = false;
  now->position = now->shown = duration > 0 ? std::min(at, duration) : at;
  Facts& facts = now->facts;
  // mpv estimates, and may find out while it plays.
  now->length = duration;
  facts.duration = duration > 0 && facts.engine == Engine::Mpv && at < duration ? std::max(film.claims, now->position) : duration;
  facts.last = duration > 0 && facts.duration == duration && random(2) == 0 ? duration - 0.1 : 0;
  facts.width = 1920;
  facts.height = 1080;
  facts.stored_width = facts.engine == Engine::Native ? 1440 : 0;
  facts.stored_height = facts.engine == Engine::Native ? 1080 : 0;
  facts.audio_asked = now->settings.audio;
  facts.audio = playable(now->settings.audio);
  say(kEngine, event::Opened{now->number, entry, now->position, facts});
  if (facts.engine == Engine::Mpv) {
    auto audio = film.audio;
    audio.insert(audio.end(), film.more_audio.begin(), film.more_audio.end());
    auto text = film.text;
    text.insert(text.end(), film.more_text.begin(), film.more_text.end());
    for (auto& each : text) each.key.id += entry - 1;
    say(kEngine, event::Listed{now->number, std::move(audio), std::move(text), film.chapters});
  }
  if (film.captions && facts.engine == Engine::Native) say(kEngine, event::SawCaptions{now->number});
}

void World::take(const Effects& effects) {
  for (const Effect& effect : effects) {
    std::visit([&]<class E>(const E& each) {
      if constexpr (std::is_same_v<E, effect::StopSession>) retire();
      if constexpr (std::is_same_v<E, effect::OpenSession>) {
        retire();
        now.emplace();
        now->number = each.session;
        now->source = each.source;
        now->settings = each.settings;
        now->device = each.settings.device;
        const bool native = native_only || (film(each.source.name).native && !chance(10));
        now->facts.engine = native ? Engine::Native : Engine::Mpv;
        now->facts.live = now->facts.delays_audio = now->facts.deinterlaces = now->facts.repeats = !native;
        if (chance(6)) return say(kEngine, event::Failed{each.session, "cannot open"});
        if (chance(4)) { now->silent = true; return; }
        begin(1, each.at);
      }
      if constexpr (requires { each.session; } && !std::is_same_v<E, effect::OpenSession>) {
        if (!now || now->number != each.session || !now->up) return;
        if constexpr (std::is_same_v<E, effect::Apply>) {
          const auto wanted = now->settings.audio;
          now->settings = each.settings;
          if (now->facts.live) now->device = each.settings.device;
          if (now->facts.live && wanted != each.settings.audio) {
            now->facts.audio = playable(each.settings.audio);
            say(kEngine, event::AudioIs{now->number, each.settings.audio, now->facts.audio});
          }
        }
        if constexpr (std::is_same_v<E, effect::Seek>) {
          if (chance(8)) return say(kEngine, event::SeekFailed{each.session, each.seek});
          const double duration = now->length;
          now->position = now->shown = duration > 0 ? std::min(each.to, duration) : each.to;
          now->ended = false;
          say(kEngine, event::SeekDone{each.session, each.seek, now->position});
        }
        if constexpr (std::is_same_v<E, effect::Step>) {
          const double duration = now->length;
          now->position = now->shown = std::clamp(now->position + 0.04 * each.direction, 0.0, duration > 0 ? duration : now->position + 1);
          if (now->position > now->facts.duration) knows();
          now->ended = false;
          say(kEngine, event::SeekDone{each.session, each.seek, now->position});
        }
        if constexpr (std::is_same_v<E, effect::Preview>) {
          if (now->facts.live) {  // mpv draws by going there
            now->position = now->shown = now->length > 0 ? std::min(each.to, now->length) : each.to;
            now->ended = false;
            say(kEngine, event::At{each.session, now->position, 0});
          }
          say(kEngine, event::PreviewDone{each.session, each.seek});
        }
      }
      if constexpr (std::is_same_v<E, effect::SaveMemory>) memories[each.source] = each.memory;
      if constexpr (std::is_same_v<E, effect::SavePosition>) {
        if (each.seconds) positions[each.source] = *each.seconds; else positions.erase(each.source);
      }
      if constexpr (std::is_same_v<E, effect::OpenEntry>) opening_ = open(each.name);
      if constexpr (std::is_same_v<E, effect::ReadTracks>) {
        const Film film = app_core::film(each.source);
        if (film.known) say(kDisk, event::Tracks{each.source, true, film.audio, film.text, film.chapters});
        else say(kDisk, event::Tracks{each.source, false, {}, {}, {}});
      }
      if constexpr (std::is_same_v<E, effect::ReadBeside>) {
        auto files = film(each.source).beside;
        if (!each.also.empty() && random(3) != 0 && std::none_of(files.begin(), files.end(), [&](const BesideFile& file) { return file.path == each.also; }))
          files.push_back({each.also, false});
        say(kDisk, event::Beside{each.source, std::move(files)});
      }
      if constexpr (std::is_same_v<E, effect::ListFolder>) {
        if (each.neighbours) say(kDisk, event::Folder{each.path, film(each.path).folder});
        else say(kDisk, event::Folder{each.path, {each.path + "/1.mkv", each.path + "/2.mkv"}});
      }
      if constexpr (std::is_same_v<E, effect::StartExport>) {
        job_ = each.job;
        say(kJobs, event::JobEnded{each.job, chance(30) ? JobEnd(jobend::Failed{"disk full"}) : JobEnd(jobend::Done{each.path})});
      }
      if constexpr (std::is_same_v<E, effect::StartCaptions>) {
        job_ = each.job;
        if (chance(30)) say(kJobs, event::JobAsks{each.job, Question::Engine});
        say(kJobs, event::JobHeard{each.job, "es"});
        say(kJobs, event::MadeTrack{each.job, each.track, "", "es", false});
        if (each.translated) say(kJobs, event::MadeTrack{each.job, *each.translated, "", each.order.translate_to, false});
        if (chance(25)) return say(kJobs, event::JobEnded{each.job, jobend::Failed{"no speech"}});
        say(kJobs, event::MadeTrack{each.job, each.track, each.path, "es", true});
        if (each.translated) say(kJobs, event::MadeTrack{each.job, *each.translated, each.path + "." + each.order.translate_to, each.order.translate_to, true});
        say(kJobs, event::JobEnded{each.job, jobend::Done{each.path}});
      }
      if constexpr (std::is_same_v<E, effect::StartTranslation>) {
        job_ = each.job;
        if (chance(30)) say(kJobs, event::JobAsks{each.job, Question::LanguagePack});
        say(kJobs, event::MadeTrack{each.job, each.track, "", each.order.to, false});
        if (chance(25)) return say(kJobs, event::JobEnded{each.job, jobend::Failed{"no service"}});
        say(kJobs, event::MadeTrack{each.job, each.track, "", each.order.to, true});
        say(kJobs, event::JobEnded{each.job, jobend::Done{""}});
      }
      if constexpr (std::is_same_v<E, effect::CancelJob>) {
        if (each.job != job_) return;
        lanes_[kJobs].clear();
        say(kJobs, event::JobEnded{each.job, jobend::Cancelled{}});
      }
    }, effect.value);
  }
}

// How long the film really is.
void World::knows() {
  if (now->facts.duration != now->length) say(kEngine, event::Length{now->number, now->facts.duration = now->length});
}

void World::play(double seconds) {
  if (!now || !now->up || now->ended || now->settings.paused) return;
  const double duration = now->length;
  now->position += seconds * now->settings.rate;
  if (now->facts.duration != duration && (now->position > now->facts.duration || random(8) == 0)) knows();
  const bool over = duration > 0 && now->position >= duration;
  if (over) now->position = duration;
  // Positions come with pictures; after the last one only the end is told.
  const double last = duration > 0 ? duration - film(now->source.name).silent_picture : now->position;
  now->shown = std::max(now->shown, std::min(now->position, last));
  say(kEngine, event::At{now->number, now->shown, over ? 0 : 0.04});
  if (!over) return;
  if (!native_only && now->entry < film(now->source.name).entries) return begin(now->entry + 1, 0);
  if (now->facts.repeats && now->settings.repeat) { now->position = now->shown = 0; return say(kEngine, event::At{now->number, 0, 0.04}); }
  now->ended = true;
  now->shown = duration;
  say(kEngine, event::Ended{now->number, now->position});
}

void World::takeOver() {
  if (!now || !now->up || now->facts.engine == Engine::Mpv || native_only) return;
  now->facts.engine = Engine::Mpv;
  now->device = now->settings.device;
  now->facts.live = now->facts.delays_audio = now->facts.deinterlaces = now->facts.repeats = true;
  // What was asked and not answered is forgotten (E8).
  std::erase_if(lanes_[kEngine], [](const Event& event) {
    return std::holds_alternative<event::SeekDone>(event.value) || std::holds_alternative<event::SeekFailed>(event.value) ||
           std::holds_alternative<event::PreviewDone>(event.value);
  });
  begin(now->entry, now->position);
}

void World::fail() {
  if (!now) return;
  now->up = false;
  say(kEngine, event::Failed{now->number, "gone"});
}

}  // namespace app_core
