// The tracks of a file, what was chosen, and what follows from it.
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "messages.hpp"
#include "news.hpp"

namespace app_core {

[[nodiscard]] inline TrackKey besideKey(const std::string& path) { return {Origin::Beside, 0, path}; }
[[nodiscard]] inline TrackKey madeKey(std::uint64_t track) { return {Origin::Made, track, ""}; }
[[nodiscard]] inline TrackKey captionsKey() { return {Origin::Captions, 0, ""}; }

// What a reader or an engine says is in the file.
struct Lists {
  std::vector<AudioTrack> audio;
  std::vector<TextTrack> text;
  std::vector<double> chapters;
};

// Subtitles that are not in the file: a file beside it, or what a job made.
struct Added {
  TrackKey key;
  bool exact{false};  // the file beside has its name
  // Of what was made: its file, its language, and the track it was made from; captions have none.
  std::string path{}, language{};
  bool complete{false};
  std::optional<TrackKey> of{};
};

// What was read, added or made for a file. The same file opened again gets it.
struct Kept {
  Lists read;
  std::vector<Added> added;
  std::map<std::uint64_t, std::string> heard;  // the language that was heard in an audio track

  [[nodiscard]] auto find(const TrackKey& key) const { return std::find_if(added.begin(), added.end(), [&](const Added& each) { return each.key == key; }); }
  [[nodiscard]] bool has(const TrackKey& key) const { return find(key) != added.end(); }
  void drop(const TrackKey& key) { std::erase_if(added, [&](const Added& each) { return each.key == key; }); }
};

// Takes a track that a job made, or what became of it.
inline void store(std::vector<Added>& list, Added made) {
  const auto at = std::find_if(list.begin(), list.end(), [&](const Added& each) { return each.key == made.key; });
  if (at == list.end()) list.push_back(std::move(made)); else *at = std::move(made);
}

class Tracks {
 public:
  Kept kept;
  std::optional<Lists> listed;  // by the engine; without it, what was read counts
  bool captions{false};
  std::optional<std::uint64_t> plays;
  std::map<std::uint64_t, std::string> spoken;  // chosen for an audio track's captions; 0 while it is not known what plays

  void remember(const Memory& memory) {
    audio_ = memory.audio;
    std::visit([&]<class T>(const T& text) {
      if constexpr (std::is_same_v<T, textmemory::Off>) picks_.push_back({});
      if constexpr (std::is_same_v<T, textmemory::File>) picks_.push_back({TrackKey{Origin::File, text.track.id, ""}, text.track.place});
      if constexpr (std::is_same_v<T, textmemory::Beside>) picks_.push_back({besideKey(text.path)});
      if constexpr (std::is_same_v<T, textmemory::Captions>) picks_.push_back({captionsKey()});
    }, memory.text.value);
  }

  [[nodiscard]] const Lists& lists() const { return listed ? *listed : kept.read; }

  // --- Subtitles

  // All there are, in the order of rule 38.
  [[nodiscard]] std::vector<TextTrack> text() const {
    std::vector<TextTrack> all = lists().text;
    const auto add = [&](const TrackKey& key, const std::string& language) { all.push_back({key, false, false, false, false, 1000, language}); };
    if (captions) add(captionsKey(), "");
    for (const Added& each : kept.added) add(each.key, each.language);
    return all;
  }
  [[nodiscard]] bool isListed(const TrackKey& key) const {
    if (key.origin == Origin::Captions) return captions;
    if (key.origin != Origin::File) return kept.has(key);
    const auto& own = lists().text;
    return std::any_of(own.begin(), own.end(), [&](const TextTrack& each) { return each.key == key; });
  }

  // Those that are shown: what was chosen, or while that is not there, the automatic ones.
  [[nodiscard]] std::optional<TrackKey> shown(bool for_deaf) const {
    if (!picks_.empty()) {
      const Pick& pick = picks_.back();
      if (!pick.key || isListed(*pick.key)) return pick.key;
      if (pick.key->origin == Origin::File && pick.key->id == 0 && pick.place < lists().text.size()) return lists().text[pick.place].key;
    }
    return automatic(for_deaf);
  }
  [[nodiscard]] bool isOff() const { return !picks_.empty() && !picks_.back().key; }
  [[nodiscard]] bool isChosen(const TrackKey& key) const { return !picks_.empty() && picks_.back().key == key; }
  void choose(const std::optional<TrackKey>& key) {
    std::erase_if(picks_, [&](const Pick& each) { return each.key == key; });
    picks_.push_back({key});
  }
  void noteShown(const std::optional<TrackKey>& key) { if (key) last_shown_ = key; }
  // Rule 42. None if there is nothing to show.
  [[nodiscard]] std::optional<std::optional<TrackKey>> toggled(bool for_deaf) const {
    if (shown(for_deaf)) return std::optional<TrackKey>();
    if (last_shown_ && isListed(*last_shown_)) return last_shown_;
    if (const auto key = automatic(for_deaf)) return key;
    const auto all = text();
    if (all.empty()) return std::nullopt;
    return std::optional(all.front().key);
  }

  // Lists a file once.
  void add(const std::string& path, bool exact) {
    const TrackKey key = besideKey(path);
    for (Added& each : kept.added)
      if (each.key == key) { each.exact |= exact; return; }
    kept.added.push_back({key, exact});
  }
  // Takes subtitles off the list. If they were shown, what was chosen before them comes back.
  void drop(const TrackKey& key) {
    kept.drop(key);
    std::erase_if(picks_, [&](const Pick& each) { return each.key == key; });
  }

  // --- Sound

  // The track to ask for: the chosen one, or by itself another than the engine's.
  [[nodiscard]] std::optional<std::uint64_t> audioWish() const {
    if (audio_ && audio_->id != 0) return audio_->id;
    if (const auto at = audio_ ? among(*audio_, lists().audio) : std::nullopt) return at->id;
    return automatic_audio_;
  }
  void chooseAudio(std::uint64_t id) { if (among({id, 0}, lists().audio)) audio_ = TrackPlace{id, 0}; }
  // The engine says what plays, and which wish that answers.
  void hearAudio(const std::optional<std::uint64_t>& asked, const std::optional<std::uint64_t>& id, News& news) {
    const auto before = std::exchange(plays, id);
    if (auto early = spoken.extract(0)) spoken[id.value_or(0)] = std::move(early.mapped());
    if (audio_ && id && before && before != id && asked == id && audioWish() == id) news.tell(message::AudioNow{*id});
  }
  // What follows from the engine's answer and the list, whichever came last: a track may be
  // refused (rule 43c), or the engine's own may not be the one to play (rule 40).
  void weighAudio(const std::optional<std::uint64_t>& answered, News& news) {
    const auto wish = audioWish();
    if (!wish) return tryAudio();
    if (answered != wish || plays == wish) return;
    if (!audio_) return automatic_audio_.reset();
    // One that is not in the list may be known to the other engine.
    if (!among(*audio_, lists().audio)) return;
    news.tell(message::AudioRefused{*wish});
    audio_.reset();
    if (plays) audio_ = placed({*plays, 0}, lists().audio);
  }
  [[nodiscard]] std::string captionLanguage() const {
    if (const auto chosen = spoken.find(plays.value_or(0)); chosen != spoken.end()) return chosen->second;
    for (const AudioTrack& each : lists().audio) if (each.id == plays) return each.language;
    return "";
  }

  // --- What is remembered

  [[nodiscard]] std::optional<TrackPlace> storedAudio() const { return audio_ ? std::optional(placed(*audio_, lists().audio)) : std::nullopt; }
  // Captions that have no file yet, and what is made from them, leave the choice before them.
  [[nodiscard]] TextMemory storedText() const {
    for (auto pick = picks_.rbegin(); pick != picks_.rend(); ++pick) {
      if (!pick->key) return textmemory::Off{};
      if (auto memory = stored(*pick->key, pick->place)) return *memory;
    }
    return textmemory::Unset{};
  }

 private:
  // Subtitles that were chosen; no key: none. An older WAM stored the place alone: then the
  // key has no id, and the place counts once there is a list.
  struct Pick { std::optional<TrackKey> key{}; std::uint32_t place{0}; };

  static std::uint64_t id(const AudioTrack& track) { return track.id; }
  static std::uint64_t id(const TextTrack& track) { return track.key.id; }
  // Where a stored track is among these: by its id, or by its place if an older WAM stored it.
  template <class T> [[nodiscard]] static std::optional<TrackPlace> among(const TrackPlace& stored, const std::vector<T>& list) {
    for (std::uint32_t i = 0; i != list.size(); ++i)
      if (stored.id != 0 ? id(list[i]) == stored.id : i == stored.place) return TrackPlace{id(list[i]), i};
    return std::nullopt;
  }
  template <class T> [[nodiscard]] static TrackPlace placed(const TrackPlace& stored, const std::vector<T>& list) { return among(stored, list).value_or(stored); }

  // Rule 39. The lowest score wins, the earlier of equals.
  [[nodiscard]] std::optional<TrackKey> automatic(bool for_deaf) const {
    for (const Added& each : kept.added) if (each.exact) return each.key;
    const TextTrack* best = nullptr;
    std::uint64_t lowest = std::numeric_limits<std::uint64_t>::max();
    for (const TextTrack& each : lists().text) {
      const bool helps = for_deaf && (each.rank < 1000 || (each.for_deaf && each.language.empty()));
      if (!each.forced && !each.default_ && !helps) continue;
      const std::uint64_t kind = each.forced ? 0 : each.default_ ? 1 : 2;
      const std::uint64_t score = (kind << 33) + (std::uint64_t{each.rank} << 1) + (kind == 2 && !each.for_deaf ? 1 : 0);
      if (score < lowest) {
        lowest = score;
        best = &each;
      }
    }
    return best != nullptr ? std::optional(best->key) : std::nullopt;
  }

  void tryAudio() {
    const auto& all = lists().audio;
    const auto own = std::find_if(all.begin(), all.end(), [&](const AudioTrack& each) { return each.id == plays; });
    if (tried_audio_ || own == all.end()) return;
    auto best = own;
    for (auto each = all.begin(); each != all.end(); ++each)
      if (each->default_ == own->default_ && each->rank < best->rank) best = each;
    if (best == own) return;
    automatic_audio_ = best->id;
    tried_audio_ = true;
  }

  // Made ones are stored as their file, or else as what they were made from.
  [[nodiscard]] std::optional<TextMemory> stored(const TrackKey& key, std::uint32_t place) const {
    switch (key.origin) {
      case Origin::File: return textmemory::File{placed({key.id, place}, lists().text)};
      case Origin::Beside: return textmemory::Beside{key.path};
      case Origin::Captions: return textmemory::Captions{};
      case Origin::Made: break;
    }
    const auto made = kept.find(key);
    if (made == kept.added.end()) return std::nullopt;
    if (!made->path.empty()) return textmemory::Beside{made->path};
    return made->of ? stored(*made->of, 0) : std::nullopt;
  }

  // Chosen by a person, one after the other, each once. The last one counts; none: automatic.
  std::vector<Pick> picks_;
  std::optional<TrackKey> last_shown_;
  std::optional<TrackPlace> audio_;  // chosen
  // Another than the engine's own is asked for by itself once per file (rule 40).
  bool tried_audio_{false};
  std::optional<std::uint64_t> automatic_audio_;
};

}  // namespace app_core
