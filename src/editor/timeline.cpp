#include "editor/timeline.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wam::editor {

Ticks FrameRate::frameTicks() const {
  if (num <= 0 || den <= 0 || num > 1'000'000 || den > 1'000'000) return 0;
  const Ticks scaled = kTicksPerSecond * den;
  return scaled % num == 0 ? scaled / num : 0;
}

Ticks Timeline::duration() const {
  Ticks result = 0;
  for (const Track& track : tracks) result = std::max(result, track.end());
  return result;
}

const Media* Timeline::findMedia(std::uint32_t id) const {
  for (const Media& entry : media)
    if (entry.id == id) return &entry;
  return nullptr;
}

std::optional<Timeline::ClipRef> Timeline::findClip(std::uint32_t id) const {
  for (std::size_t t = 0; t < tracks.size(); ++t)
    for (std::size_t c = 0; c < tracks[t].clips.size(); ++c)
      if (tracks[t].clips[c].id == id) return ClipRef{t, c};
  return std::nullopt;
}

Timeline emptyTimeline() {
  Timeline timeline;
  timeline.tracks = {Track{TrackKind::Video, {}, {}}, Track{TrackKind::Audio, {}, {}}};
  return timeline;
}

std::string validate(const Timeline& timeline) {
  if (timeline.rate.frameTicks() <= 0) return "unsupported frame rate";
  if (timeline.rate.num > 1000 * timeline.rate.den) return "frame rate above 1000 fps";
  const auto evenSize = [](int value) {
    return value >= 16 && value <= 8192 && value % 2 == 0;
  };
  if (!evenSize(timeline.width) || !evenSize(timeline.height))
    return "output size must be even and between 16 and 8192";
  if (timeline.next_id == 0) return "next id must be positive";
  if (timeline.tracks.empty() || timeline.tracks.size() > kMaximumTracks)
    return "track count out of range";
  if (timeline.media.size() > kMaximumMedia) return "too many media entries";

  std::unordered_set<std::uint32_t> ids;
  std::unordered_map<std::uint32_t, const Media*> media;
  for (const Media& entry : timeline.media) {
    if (entry.id == 0 || entry.id >= timeline.next_id || !ids.insert(entry.id).second)
      return "media id invalid or duplicated";
    if (entry.path.empty() || entry.path.size() > kMaximumPathBytes || entry.path.front() != '/')
      return "media path must be absolute";
    if (entry.path.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
      return "media path contains a control character";
    if (entry.duration <= 0 || entry.duration > kMaximumTicks) return "media duration out of range";
    if (!entry.has_video && !entry.has_audio) return "media has neither video nor audio";
    if (entry.width < 0 || entry.height < 0 || entry.width > 16384 || entry.height > 16384)
      return "media size out of range";
    media.emplace(entry.id, &entry);
  }

  // Dissolves live on the first video track only (the export's base
  // sequence; upper tracks are overlaid whole).
  const Track* firstVideo = nullptr;
  for (const Track& track : timeline.tracks)
    if (track.kind == TrackKind::Video) {
      firstVideo = &track;
      break;
    }
  std::size_t clips = 0;
  for (const Track& track : timeline.tracks) {
    clips += track.clips.size();
    if (clips > kMaximumClips) return "too many clips";
    Ticks previous_end = 0;
    for (const Clip& clip : track.clips) {
      if (clip.id == 0 || clip.id >= timeline.next_id || !ids.insert(clip.id).second)
        return "clip id invalid or duplicated";
      const auto found = media.find(clip.media);
      if (found == media.end()) return "clip refers to missing media";
      const Media& source = *found->second;
      if (track.kind == TrackKind::Video ? !source.has_video : !source.has_audio)
        return "clip media has no stream of its track's kind";
      if (clip.in < 0 || clip.in >= clip.out || clip.out > source.duration)
        return "clip source range out of bounds";
      if (clip.start < 0 || clip.start > kMaximumTicks || clip.end() > kMaximumTicks)
        return "clip position out of range";
      if (clip.start < previous_end) return "clips overlap or are out of order";
      previous_end = clip.end();
    }
    if (!track.transitions.empty() && &track != firstVideo) return "transitions off the first video track";
    std::unordered_map<std::uint32_t, std::size_t> position;
    for (std::size_t c = 0; c < track.clips.size(); ++c) position.emplace(track.clips[c].id, c);
    std::optional<std::size_t> last;
    for (const Transition& transition : track.transitions) {
      const auto found = position.find(transition.after);
      if (found == position.end() || found->second + 1 >= track.clips.size()) return "a transition has no next clip";
      const std::size_t at = found->second;
      if (last && at <= *last) return "transitions out of order or doubled";
      last = at;
      const Clip& a = track.clips[at];
      const Clip& b = track.clips[at + 1];
      const Ticks half = transition.duration / 2;
      const Media& source_a = *media.at(a.media);
      if (transition.duration <= 0 || transition.duration > kMaximumTransitionTicks || transition.duration % 2 != 0)
        return "transition duration out of range";
      if (a.end() != b.start) return "a transition joins clips that do not touch";
      if (transition.duration > a.duration() || transition.duration > b.duration())
        return "a transition is longer than a clip it joins";
      if (a.out + half > source_a.duration || b.in - half < 0) return "a transition has no handles";
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// Project file
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view kMagic = "wam-timeline";
constexpr int kVersion = 2;

// Bytes that would break the space-separated, newline-terminated grammar --
// and '%' itself -- are written as %XX.
std::string encodePath(const std::string& path) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string result;
  result.reserve(path.size());
  for (const char raw : path) {
    const auto byte = static_cast<unsigned char>(raw);
    if (byte <= 0x20 || byte == 0x7f || byte == '%') {
      result += '%';
      result += kHex[byte >> 4U];
      result += kHex[byte & 0xFU];
    } else {
      result += raw;
    }
  }
  return result;
}

std::optional<std::string> decodePath(std::string_view text) {
  const auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  std::string result;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      result += text[i];
      continue;
    }
    if (i + 2 >= text.size()) return std::nullopt;
    const int high = hex(text[i + 1]);
    const int low = hex(text[i + 2]);
    if (high < 0 || low < 0) return std::nullopt;
    result += static_cast<char>(high * 16 + low);
    i += 2;
  }
  return result;
}

std::vector<std::string_view> fields(std::string_view line) {
  std::vector<std::string_view> result;
  std::size_t begin = 0;
  while (begin <= line.size()) {
    const std::size_t space = line.find(' ', begin);
    const std::size_t end = space == std::string_view::npos ? line.size() : space;
    result.push_back(line.substr(begin, end - begin));
    if (space == std::string_view::npos) break;
    begin = space + 1;
  }
  return result;
}

// Strict decimal: the whole token, optional leading '-', nothing else.
template <typename Integer>
bool number(std::string_view token, Integer* value) {
  if (token.empty() || token.size() > 20) return false;
  const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), *value);
  return error == std::errc() && end == token.data() + token.size();
}

bool flag(std::string_view token, bool* value) {
  if (token != "0" && token != "1") return false;
  *value = token == "1";
  return true;
}

}  // namespace

std::string serialize(const Timeline& timeline) {
  std::string out;
  const auto line = [&out](const std::string& text) {
    out += text;
    out += '\n';
  };
  line(std::string(kMagic) + ' ' + std::to_string(kVersion));
  line("rate " + std::to_string(timeline.rate.num) + ' ' + std::to_string(timeline.rate.den));
  line("size " + std::to_string(timeline.width) + ' ' + std::to_string(timeline.height));
  line("next " + std::to_string(timeline.next_id));
  for (const Media& m : timeline.media)
    line("media " + std::to_string(m.id) + ' ' + std::to_string(m.duration) + ' ' +
         (m.has_video ? '1' : '0') + ' ' + (m.has_audio ? '1' : '0') + ' ' +
         std::to_string(m.width) + ' ' + std::to_string(m.height) + ' ' + encodePath(m.path));
  for (const Track& track : timeline.tracks) {
    line(track.kind == TrackKind::Video ? "track video" : "track audio");
    for (const Clip& c : track.clips)
      line("clip " + std::to_string(c.id) + ' ' + std::to_string(c.media) + ' ' +
           std::to_string(c.in) + ' ' + std::to_string(c.out) + ' ' + std::to_string(c.start));
    for (const Transition& t : track.transitions)
      line("dissolve " + std::to_string(t.after) + ' ' + std::to_string(t.duration));
  }
  line("end");
  return out;
}

std::optional<Timeline> parse(std::string_view text, std::string* error) {
  std::size_t line_number = 0;
  const auto refuse = [&](const std::string& why) -> std::optional<Timeline> {
    if (error != nullptr)
      *error = line_number == 0 ? why : "line " + std::to_string(line_number) + ": " + why;
    return std::nullopt;
  };
  if (text.size() > kMaximumProjectBytes) return refuse("project file is too large");
  if (text.find('\0') != std::string_view::npos) return refuse("project file contains a NUL byte");

  Timeline timeline;
  timeline.media.clear();
  timeline.tracks.clear();
  // The fixed order of a version-1 file. Every header appears exactly once.
  enum class Stage { Magic, Rate, Size, Next, Body, Ended } stage = Stage::Magic;
  bool saw_track = false;
  std::size_t clip_count = 0;
  int file_version = 0;

  std::size_t begin = 0;
  while (begin < text.size()) {
    const std::size_t newline = text.find('\n', begin);
    if (newline == std::string_view::npos) return refuse("last line is not terminated");
    const std::string_view line = text.substr(begin, newline - begin);
    begin = newline + 1;
    ++line_number;
    const auto f = fields(line);
    if (stage == Stage::Ended) return refuse("content after end");
    switch (stage) {
      case Stage::Magic: {
        int version = 0;
        if (f.size() != 2 || f[0] != kMagic) return refuse("not a WAM timeline project");
        if (!number(f[1], &version) || version < 1 || version > kVersion)
          return refuse("unsupported project version");
        file_version = version;
        stage = Stage::Rate;
        continue;
      }
      case Stage::Rate:
        if (f.size() != 3 || f[0] != "rate" || !number(f[1], &timeline.rate.num) ||
            !number(f[2], &timeline.rate.den))
          return refuse("expected: rate <num> <den>");
        stage = Stage::Size;
        continue;
      case Stage::Size:
        if (f.size() != 3 || f[0] != "size" || !number(f[1], &timeline.width) ||
            !number(f[2], &timeline.height))
          return refuse("expected: size <width> <height>");
        stage = Stage::Next;
        continue;
      case Stage::Next:
        if (f.size() != 2 || f[0] != "next" || !number(f[1], &timeline.next_id))
          return refuse("expected: next <id>");
        stage = Stage::Body;
        continue;
      case Stage::Body:
      case Stage::Ended:
        break;
    }
    if (f[0] == "media") {
      if (saw_track) return refuse("media must precede tracks");
      if (timeline.media.size() >= kMaximumMedia) return refuse("too many media entries");
      Media m;
      if (f.size() != 8 || !number(f[1], &m.id) || !number(f[2], &m.duration) ||
          !flag(f[3], &m.has_video) || !flag(f[4], &m.has_audio) || !number(f[5], &m.width) ||
          !number(f[6], &m.height))
        return refuse("expected: media <id> <duration> <video> <audio> <w> <h> <path>");
      auto path = decodePath(f[7]);
      if (!path) return refuse("malformed media path");
      m.path = std::move(*path);
      timeline.media.push_back(std::move(m));
    } else if (f[0] == "track") {
      if (f.size() != 2 || (f[1] != "video" && f[1] != "audio"))
        return refuse("expected: track video|audio");
      if (timeline.tracks.size() >= kMaximumTracks) return refuse("too many tracks");
      timeline.tracks.push_back(Track{f[1] == "video" ? TrackKind::Video : TrackKind::Audio, {}, {}});
      saw_track = true;
    } else if (f[0] == "clip") {
      if (!saw_track) return refuse("clip before any track");
      if (++clip_count > kMaximumClips) return refuse("too many clips");
      Clip c;
      if (f.size() != 6 || !number(f[1], &c.id) || !number(f[2], &c.media) ||
          !number(f[3], &c.in) || !number(f[4], &c.out) || !number(f[5], &c.start))
        return refuse("expected: clip <id> <media> <in> <out> <start>");
      // Bounded before validate() computes end() from them.
      if (std::abs(c.in) > kMaximumTicks || std::abs(c.out) > kMaximumTicks ||
          std::abs(c.start) > kMaximumTicks)
        return refuse("clip time out of range");
      timeline.tracks.back().clips.push_back(c);
    } else if (f[0] == "dissolve" && file_version >= 2) {
      if (!saw_track) return refuse("dissolve before any track");
      if (timeline.tracks.back().transitions.size() >= kMaximumClips) return refuse("too many transitions");
      Transition t;
      if (f.size() != 3 || !number(f[1], &t.after) || !number(f[2], &t.duration))
        return refuse("expected: dissolve <clip> <duration>");
      if (std::abs(t.duration) > kMaximumTicks) return refuse("dissolve duration out of range");
      timeline.tracks.back().transitions.push_back(t);
    } else if (f[0] == "end" && f.size() == 1) {
      stage = Stage::Ended;
    } else {
      return refuse("unknown line");
    }
  }
  line_number = 0;
  if (stage != Stage::Ended) return refuse("project file is truncated (no end line)");
  if (const std::string why = validate(timeline); !why.empty()) return refuse(why);
  return timeline;
}

// ---------------------------------------------------------------------------
// Editing
// ---------------------------------------------------------------------------

namespace {

Clip* clipById(Timeline& timeline, std::uint32_t id, std::size_t* track = nullptr) {
  const auto ref = timeline.findClip(id);
  if (!ref) return nullptr;
  if (track != nullptr) *track = ref->track;
  return &timeline.tracks[ref->track].clips[ref->index];
}

void sortTrack(Track& track) {
  std::stable_sort(track.clips.begin(), track.clips.end(),
                   [](const Clip& a, const Clip& b) { return a.start < b.start; });
}

// Moves every clip starting at or after `from` by `delta`.
void shiftFrom(Track& track, Ticks from, Ticks delta) {
  for (Clip& clip : track.clips)
    if (clip.start >= from) clip.start += delta;
}

// Splits the clip straddling `at` (if any) in place. False when none does.
bool splitInPlace(Timeline& timeline, Track& track, Ticks at) {
  for (std::size_t i = 0; i < track.clips.size(); ++i) {
    Clip& clip = track.clips[i];
    if (clip.start < at && at < clip.end()) {
      Clip right = clip;
      right.id = timeline.next_id++;
      right.in = clip.in + (at - clip.start);
      right.start = at;
      clip.out = right.in;
      // The cut after this clip is now after its right-hand piece.
      for (Transition& transition : track.transitions)
        if (transition.after == clip.id) transition.after = right.id;
      track.clips.insert(track.clips.begin() + static_cast<std::ptrdiff_t>(i) + 1, right);
      return true;
    }
  }
  return false;
}

bool inRange(Ticks value) { return value >= 0 && value <= kMaximumTicks; }

}  // namespace

// Drops the transitions an edit left invalid (the pair no longer touches, a
// handle is gone, a clip became shorter than the dissolve) and re-sorts the
// rest, so editing around a dissolve never has to be refused for its sake.
static void pruneTransitions(Timeline& timeline) {
  const Track* firstVideo = nullptr;
  for (const Track& track : timeline.tracks)
    if (track.kind == TrackKind::Video) {
      firstVideo = &track;
      break;
    }
  for (Track& track : timeline.tracks) {
    if (track.transitions.empty()) continue;
    std::vector<Transition> kept;
    for (std::size_t c = 0; c + 1 < track.clips.size(); ++c) {
      const Transition* t = track.transitionAfter(track.clips[c].id);
      if (t == nullptr) continue;
      const Clip& a = track.clips[c];
      const Clip& b = track.clips[c + 1];
      const Media* source = timeline.findMedia(a.media);
      const Ticks half = t->duration / 2;
      if (&track == firstVideo && source != nullptr && a.end() == b.start && t->duration > 0 &&
          t->duration % 2 == 0 && t->duration <= kMaximumTransitionTicks && t->duration <= a.duration() &&
          t->duration <= b.duration() && a.out + half <= source->duration && b.in - half >= 0)
        kept.push_back(*t);
    }
    track.transitions = std::move(kept);
  }
}

template <typename Edit>
bool Project::apply(Edit&& edit) {
  Timeline next = timeline_;
  if (!edit(next)) return false;
  pruneTransitions(next);
  if (next == timeline_ || !validate(next).empty()) return false;
  past_.push_back(std::move(timeline_));
  if (past_.size() > kHistoryDepth) past_.erase(past_.begin());
  future_.clear();
  timeline_ = std::move(next);
  return true;
}

std::optional<std::uint32_t> Project::addMedia(Media media) {
  std::uint32_t id = 0;
  const bool ok = apply([&](Timeline& t) {
    media.id = id = t.next_id++;
    t.media.push_back(std::move(media));
    return true;
  });
  return ok ? std::optional(id) : std::nullopt;
}

std::optional<std::uint32_t> Project::insertClip(std::size_t track, std::uint32_t media,
                                                 Ticks in, Ticks out, Ticks at) {
  std::uint32_t id = 0;
  const bool ok = apply([&](Timeline& t) {
    if (track >= t.tracks.size() || !inRange(in) || !inRange(out) || in >= out || !inRange(at))
      return false;
    Track& target = t.tracks[track];
    splitInPlace(t, target, at);
    shiftFrom(target, at, out - in);
    id = t.next_id++;
    target.clips.push_back(Clip{id, media, in, out, at});
    sortTrack(target);
    return true;
  });
  return ok ? std::optional(id) : std::nullopt;
}

std::optional<std::uint32_t> Project::appendClip(std::size_t track, std::uint32_t media,
                                                 Ticks in, Ticks out) {
  if (track >= timeline_.tracks.size()) return std::nullopt;
  return insertClip(track, media, in, out, timeline_.tracks[track].end());
}

std::optional<std::uint32_t> Project::split(std::uint32_t clip, Ticks at) {
  std::uint32_t id = 0;
  const bool ok = apply([&](Timeline& t) {
    std::size_t track = 0;
    const Clip* found = clipById(t, clip, &track);
    if (found == nullptr || !(found->start < at && at < found->end())) return false;
    id = t.next_id;
    return splitInPlace(t, t.tracks[track], at);
  });
  return ok ? std::optional(id) : std::nullopt;
}

std::size_t Project::splitAll(Ticks at) {
  std::size_t count = 0;
  apply([&](Timeline& t) {
    for (Track& track : t.tracks) count += splitInPlace(t, track, at) ? 1 : 0;
    return count > 0;
  });
  return count;
}

bool Project::trimStart(std::uint32_t clip, Ticks start) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || !inRange(start)) return false;
    c->in += start - c->start;
    c->start = start;
    return true;
  });
}

bool Project::trimEnd(std::uint32_t clip, Ticks end) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || !inRange(end)) return false;
    c->out = c->in + (end - c->start);
    return true;
  });
}

bool Project::rippleDelete(std::uint32_t clip) {
  return apply([&](Timeline& t) {
    const auto ref = t.findClip(clip);
    if (!ref) return false;
    Track& track = t.tracks[ref->track];
    const Clip removed = track.clips[ref->index];
    track.clips.erase(track.clips.begin() + static_cast<std::ptrdiff_t>(ref->index));
    shiftFrom(track, removed.end(), -removed.duration());
    return true;
  });
}

bool Project::move(std::uint32_t clip, std::size_t track, Ticks start) {
  return apply([&](Timeline& t) {
    const auto ref = t.findClip(clip);
    if (!ref || track >= t.tracks.size() || !inRange(start)) return false;
    if (t.tracks[track].kind != t.tracks[ref->track].kind) return false;
    Clip moved = t.tracks[ref->track].clips[ref->index];
    t.tracks[ref->track].clips.erase(t.tracks[ref->track].clips.begin() +
                                     static_cast<std::ptrdiff_t>(ref->index));
    moved.start = start;
    t.tracks[track].clips.push_back(moved);
    sortTrack(t.tracks[track]);
    return true;
  });
}

bool Project::reorder(std::uint32_t clip, std::size_t index) {
  return apply([&](Timeline& t) {
    const auto ref = t.findClip(clip);
    if (!ref) return false;
    Track& track = t.tracks[ref->track];
    Clip lifted = track.clips[ref->index];
    track.clips.erase(track.clips.begin() + static_cast<std::ptrdiff_t>(ref->index));
    shiftFrom(track, lifted.end(), -lifted.duration());
    const Ticks at = index < track.clips.size() ? track.clips[index].start : track.end();
    shiftFrom(track, at, lifted.duration());
    lifted.start = at;
    track.clips.push_back(lifted);
    sortTrack(track);
    return true;
  });
}

namespace {
std::vector<std::uint32_t> distinct(std::vector<std::uint32_t> ids) {
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  return ids;
}
}  // namespace

bool Project::moveMany(const std::vector<std::uint32_t>& requested, Ticks delta) {
  const auto clips = distinct(requested);
  return apply([&](Timeline& t) {
    if (clips.empty() || delta == 0 || delta < -kMaximumTicks || delta > kMaximumTicks) return false;
    for (const std::uint32_t id : clips) {
      Clip* c = clipById(t, id);
      if (c == nullptr) return false;
      c->start += delta;
      if (!inRange(c->start)) return false;
    }
    for (Track& track : t.tracks) sortTrack(track);
    return true;
  });
}

std::optional<std::uint32_t> Project::overwriteClip(std::size_t track, std::uint32_t media,
                                                    Ticks in, Ticks out, Ticks at) {
  std::uint32_t id = 0;
  const bool ok = apply([&](Timeline& t) {
    if (track >= t.tracks.size() || !inRange(in) || !inRange(out) || in >= out || !inRange(at) ||
        at + (out - in) > kMaximumTicks)
      return false;
    const Ticks end = at + (out - in);
    Track& target = t.tracks[track];
    // A clip spanning the whole range becomes two; then every clip is cut
    // back to whatever of it lies outside [at, end).
    splitInPlace(t, target, at);
    splitInPlace(t, target, end);
    std::erase_if(target.clips, [&](const Clip& c) { return c.start >= at && c.end() <= end; });
    id = t.next_id++;
    target.clips.push_back(Clip{id, media, in, out, at});
    sortTrack(target);
    return true;
  });
  return ok ? std::optional(id) : std::nullopt;
}

bool Project::removeClips(const std::vector<std::uint32_t>& requested, bool ripple) {
  const auto clips = distinct(requested);
  return apply([&](Timeline& t) {
    if (clips.empty()) return false;
    std::vector<Clip> doomed;
    for (const std::uint32_t id : clips) {
      const Clip* c = clipById(t, id);
      if (c == nullptr) return false;
      doomed.push_back(*c);
    }
    // Latest first, so each ripple's shift is measured on clips not yet moved.
    std::sort(doomed.begin(), doomed.end(), [](const Clip& a, const Clip& b) { return a.start > b.start; });
    for (const Clip& c : doomed) {
      std::size_t index = 0;
      clipById(t, c.id, &index);
      Track& track = t.tracks[index];
      std::erase_if(track.clips, [&](const Clip& x) { return x.id == c.id; });
      if (ripple) shiftFrom(track, c.end(), -c.duration());
    }
    return true;
  });
}

bool Project::addTransition(std::uint32_t clip, Ticks duration) {
  return apply([&](Timeline& t) {
    const auto ref = t.findClip(clip);
    const Ticks frame = t.rate.frameTicks();
    if (!ref || frame <= 0 || duration <= 0) return false;
    Track& track = t.tracks[ref->track];
    if (track.kind != TrackKind::Video || ref->index + 1 >= track.clips.size()) return false;
    const Clip& a = track.clips[ref->index];
    const Clip& b = track.clips[ref->index + 1];
    const Media* source = t.findMedia(a.media);
    if (source == nullptr || a.end() != b.start) return false;
    // Half the dissolve, in whole frames, limited by every constraint.
    const Ticks half = std::min({std::min(duration, kMaximumTransitionTicks) / 2, source->duration - a.out, b.in,
                                 a.duration() / 2, b.duration() / 2});
    const Ticks frames = half / frame;
    if (frames < 1) return false;
    std::erase_if(track.transitions, [&](const Transition& x) { return x.after == clip; });
    track.transitions.push_back(Transition{clip, 2 * frames * frame});
    return true;  // pruneTransitions re-sorts
  });
}

bool Project::removeTransition(std::uint32_t clip) {
  return apply([&](Timeline& t) {
    for (Track& track : t.tracks)
      if (std::erase_if(track.transitions, [&](const Transition& x) { return x.after == clip; }) > 0) return true;
    return false;
  });
}

std::optional<std::size_t> Project::addTrack(TrackKind kind) {
  std::size_t at = 0;
  const bool ok = apply([&](Timeline& t) {
    if (t.tracks.size() >= kMaximumTracks) return false;
    at = 0;
    for (std::size_t i = 0; i < t.tracks.size(); ++i)
      if (t.tracks[i].kind == kind) at = i + 1;
    if (at == 0) at = kind == TrackKind::Video ? 0 : t.tracks.size();
    t.tracks.insert(t.tracks.begin() + static_cast<std::ptrdiff_t>(at), Track{kind, {}, {}});
    return true;
  });
  return ok ? std::optional(at) : std::nullopt;
}

bool Project::undo() {
  if (past_.empty()) return false;
  future_.push_back(std::move(timeline_));
  timeline_ = std::move(past_.back());
  past_.pop_back();
  return true;
}

bool Project::redo() {
  if (future_.empty()) return false;
  past_.push_back(std::move(timeline_));
  timeline_ = std::move(future_.back());
  future_.pop_back();
  return true;
}

void Project::reset(Timeline timeline) {
  timeline_ = std::move(timeline);
  past_.clear();
  future_.clear();
}

static void pruneTransitions(Timeline& timeline);

Timeline extractRange(const Timeline& timeline, Ticks from, Ticks to) {
  Timeline result = timeline;
  for (Track& track : result.tracks) {
    std::vector<Clip> kept;
    for (Clip clip : track.clips) {
      const Ticks start = std::max(clip.start, from);
      const Ticks end = std::min(clip.end(), to);
      if (start >= end) continue;
      clip.in += start - clip.start;
      clip.out = clip.in + (end - start);
      clip.start = start - from;
      kept.push_back(clip);
    }
    track.clips = std::move(kept);
  }
  pruneTransitions(result);  // a dissolve whose pair the range cut goes
  return result;
}

Ticks snapToFrame(double seconds, FrameRate rate) {
  const Ticks frame = rate.frameTicks();
  if (!std::isfinite(seconds) || seconds <= 0.0 || frame <= 0) return 0;
  const double maximum_frames = static_cast<double>(kMaximumTicks / frame);
  const double frames = std::min(std::round(seconds * static_cast<double>(kTicksPerSecond) /
                                            static_cast<double>(frame)),
                                 maximum_frames);
  return static_cast<Ticks>(frames) * frame;
}

double toSeconds(Ticks ticks) {
  return static_cast<double>(ticks) / static_cast<double>(kTicksPerSecond);
}

}  // namespace wam::editor
