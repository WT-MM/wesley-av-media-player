#include "editor/timeline.hpp"

#include "wam_editor_core.h"

#include <algorithm>
#include <tuple>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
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

const Clip* Track::clipAt(Ticks at) const {
  const auto clip = std::upper_bound(clips.begin(), clips.end(), at, [](Ticks t, const Clip& c) { return t < c.end(); });
  return clip != clips.end() && clip->start <= at ? &*clip : nullptr;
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
  timeline.tracks = {Track{TrackKind::Video, {}, {}, 1, {}}, Track{TrackKind::Audio, {}, {}, 2, {}}};
  timeline.next_id = 3;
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
    if (entry.title) {
      const Title& t = *entry.title;
      if (!entry.path.empty() || !entry.has_video || entry.has_audio) return "a title is a picture without a file";
      if (t.text.size() > 4096 || t.font.size() > 256 || t.size < 8 || t.size > 1000) return "title out of range";
      if (t.font.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos ||
          t.text.find('\0') != std::string::npos)
        return "title contains a control character";
    } else if (entry.path.empty() || entry.path.size() > kMaximumPathBytes || entry.path.front() != '/')
      return "media path must be absolute";
    if (entry.path.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
      return "media path contains a control character";
    if (entry.duration <= 0 || entry.duration > kMaximumTicks) return "media duration out of range";
    if (!entry.has_video && !entry.has_audio) return "media has neither video nor audio";
    if (entry.width < 0 || entry.height < 0 || entry.width > 16384 || entry.height > 16384)
      return "media size out of range";
    media.emplace(entry.id, &entry);
  }

  // Placement and picture keyframes are for upper video tracks only (the
  // first one is the export's base sequence).
  const Track* firstVideo = nullptr;
  for (const Track& track : timeline.tracks)
    if (track.kind == TrackKind::Video) {
      firstVideo = &track;
      break;
    }
  for (const Track& track : timeline.tracks)
    if (track.id == 0 || track.id >= timeline.next_id || !ids.insert(track.id).second)
      return "track id invalid or duplicated";
  std::size_t clips = 0;
  std::unordered_map<std::uint32_t, std::pair<const Clip*, TrackKind>> all;
  for (const Track& track : timeline.tracks) {
    clips += track.clips.size();
    if (clips > kMaximumClips) return "too many clips";
    Ticks previous_end = 0;
    for (const Clip& clip : track.clips) {
      if (clip.id == 0 || clip.id >= timeline.next_id || !ids.insert(clip.id).second)
        return "clip id invalid or duplicated";
      all.emplace(clip.id, std::pair{&clip, track.kind});
      if (clip.speed < kMinimumSpeed || clip.speed > kMaximumSpeed) return "clip speed out of range";
      if (clip.gain_cdb < -6000 || clip.gain_cdb > 1200) return "clip gain out of range";
      if (clip.pos_x < -kPlacementUnity || clip.pos_x > kPlacementUnity || clip.pos_y < -kPlacementUnity ||
          clip.pos_y > kPlacementUnity || clip.scale < 500 || clip.scale > 4 * kPlacementUnity || clip.opacity < 0 ||
          clip.opacity > kPlacementUnity)
        return "clip placement out of range";
      const bool placed = clip.pos_x != 0 || clip.pos_y != 0 || clip.scale != kPlacementUnity ||
                          clip.opacity != kPlacementUnity;
      if (placed && (track.kind != TrackKind::Video || &track == firstVideo))
        return "placement is only for upper video tracks";
      // Keyframes: sorted, distinct, on the clip, in the static field's range,
      // and only where that field applies.
      for (std::size_t k = 0; k < kKeyParams; ++k) {
        const auto& keys = clip.keys[k];
        if (keys.size() > kMaximumKeysPerParam) return "too many keyframes";
        const auto param = KeyParam(k);
        const bool picture = param != KeyParam::Gain;
        if (!keys.empty() && picture && (track.kind != TrackKind::Video || &track == firstVideo))
          return "picture keyframes are only for upper video tracks";
        for (std::size_t i = 0; i < keys.size(); ++i) {
          const Keyframe& key = keys[i];
          if (key.at < 0 || key.at > clip.duration() || (i > 0 && key.at <= keys[i - 1].at))
            return "keyframes out of order or off the clip";
          const auto [lo, hi] = param == KeyParam::Opacity ? std::pair{0, kPlacementUnity}
                              : param == KeyParam::Scale   ? std::pair{500, 4 * kPlacementUnity}
                              : param == KeyParam::Gain    ? std::pair{-6000, 1200}
                                                           : std::pair{-kPlacementUnity, kPlacementUnity};
          if (key.value < lo || key.value > hi) return "keyframe value out of range";
        }
      }
      if (clip.label > 7) return "clip label out of range";
      if (clip.markers.size() > kMaximumMarkers) return "too many clip markers";
      for (std::size_t i = 0; i < clip.markers.size(); ++i) {
        const Marker& m = clip.markers[i];
        if (m.at < 0 || m.at > clip.duration() || (i > 0 && m.at <= clip.markers[i - 1].at) || m.colour > 7 ||
            m.name.size() > 256 || m.name.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
          return "clip marker invalid";
      }
      const ClipEffects& fx = clip.effects;
      if (fx.any() && track.kind != TrackKind::Video) return "effects are only for pictures";
      if (fx.exposure_cev < -400 || fx.exposure_cev > 400 || fx.contrast < 0 || fx.contrast > 200 ||
          fx.saturation < 0 || fx.saturation > 200 || fx.temperature < -100 || fx.temperature > 100 ||
          fx.rotation_cdeg < -18000 || fx.rotation_cdeg > 18000)
        return "clip effect out of range";
      for (const std::int32_t edge : {fx.crop_l, fx.crop_t, fx.crop_r, fx.crop_b})
        if (edge < 0 || edge > 4500) return "clip crop out of range";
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
      if (clip.duration() <= 0) return "clip shorter than a tick";
      if (clip.fade_in < 0 || clip.fade_out < 0 || clip.fade_in + clip.fade_out > clip.duration())
        return "clip fades out of range";
      previous_end = clip.end();
    }
    if (!track.transitions.empty() && track.kind != TrackKind::Video) return "transitions on a sound track";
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
      if (a.out + a.toSource(half) > source_a.duration || b.in - b.toSource(half) < 0)
        return "a transition has no handles";
    }
  }
  if (timeline.markers.size() > kMaximumMarkers) return "too many markers";
  for (std::size_t i = 0; i < timeline.markers.size(); ++i) {
    const Marker& m = timeline.markers[i];
    if (m.at < 0 || m.at > kMaximumTicks || (i > 0 && m.at <= timeline.markers[i - 1].at) || m.colour > 7 ||
        m.name.size() > 256 || m.name.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
      return "marker invalid";
  }
  // A link joins a picture and its sound, of one source, exactly aligned,
  // each naming the other.
  for (const auto& [id, entry] : all) {
    const Clip& c = *entry.first;
    if (c.link == 0) continue;
    const auto partner = all.find(c.link);
    if (partner == all.end() || partner->second.first->link != c.id || partner->second.second == entry.second)
      return "a link has no partner of the other kind";
    const Clip& p = *partner->second.first;
    if (p.media != c.media || p.start != c.start || p.in != c.in || p.out != c.out || p.speed != c.speed)
      return "linked clips are not aligned";
  }
  return {};
}

// ---------------------------------------------------------------------------
// Project file
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view kMagic = "wam-timeline";
constexpr int kVersion = 7;
constexpr std::string_view kKeyNames[kKeyParams] = {"opacity", "x", "y", "scale", "gain"};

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

// Version 4's effect fields; false for any other key (or a bad flip).
bool effectField(std::string_view key, long long v, ClipEffects& fx) {
  const auto narrow = [v] { return std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX)); };
  if (key == "exp") fx.exposure_cev = narrow();
  else if (key == "con") fx.contrast = narrow();
  else if (key == "sat") fx.saturation = narrow();
  else if (key == "temp") fx.temperature = narrow();
  else if (key == "cropl") fx.crop_l = narrow();
  else if (key == "cropt") fx.crop_t = narrow();
  else if (key == "cropr") fx.crop_r = narrow();
  else if (key == "cropb") fx.crop_b = narrow();
  else if (key == "rot") fx.rotation_cdeg = narrow();
  else if (key == "fliph" && (v == 0 || v == 1)) fx.flip_h = v == 1;
  else if (key == "flipv" && (v == 0 || v == 1)) fx.flip_v = v == 1;
  else return false;
  return true;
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
  for (const Media& m : timeline.media) {
    if (m.title) {
      const Title& t = *m.title;
      char rgba[9];
      std::snprintf(rgba, sizeof rgba, "%08x", t.rgba);
      line("title " + std::to_string(m.id) + ' ' + std::to_string(t.size) + ' ' + rgba + ' ' +
           "lcr"[static_cast<int>(t.align)] + ' ' + "tmb"[static_cast<int>(t.place)] + ' ' +
           (t.font.empty() ? std::string("-") : encodePath(t.font)) + ' ' +
           (t.text.empty() ? std::string("-") : encodePath(t.text)));
      continue;
    }
    line("media " + std::to_string(m.id) + ' ' + std::to_string(m.duration) + ' ' +
         (m.has_video ? '1' : '0') + ' ' + (m.has_audio ? '1' : '0') + ' ' +
         std::to_string(m.width) + ' ' + std::to_string(m.height) + ' ' + encodePath(m.path));
  }
  for (const Track& track : timeline.tracks) {
    std::string switches;
    if (track.flags.locked) switches += 'l';
    if (track.flags.muted) switches += 'm';
    if (track.flags.solo) switches += 's';
    if (track.flags.hidden) switches += 'h';
    if (track.flags.sync_locked) switches += 'y';
    line(std::string(track.kind == TrackKind::Video ? "track video " : "track audio ") + std::to_string(track.id) +
         ' ' + (switches.empty() ? std::string("-") : switches));
    for (const Clip& c : track.clips) {
      std::string text = "clip " + std::to_string(c.id) + ' ' + std::to_string(c.media) + ' ' +
                         std::to_string(c.in) + ' ' + std::to_string(c.out) + ' ' + std::to_string(c.start);
      // Only what differs from a plain clip, in a fixed order.
      const auto field = [&text](const char* key, long long value, long long plain) {
        if (value != plain) text += std::string(" ") + key + '=' + std::to_string(value);
      };
      field("gain", c.gain_cdb, 0);
      field("fin", c.fade_in, 0);
      field("fout", c.fade_out, 0);
      field("link", c.link, 0);
      field("speed", c.speed, kSpeedUnity);
      field("x", c.pos_x, 0);
      field("y", c.pos_y, 0);
      field("scale", c.scale, kPlacementUnity);
      field("opacity", c.opacity, kPlacementUnity);
      const ClipEffects& fx = c.effects;
      field("exp", fx.exposure_cev, 0);
      field("con", fx.contrast, 100);
      field("sat", fx.saturation, 100);
      field("temp", fx.temperature, 0);
      field("cropl", fx.crop_l, 0);
      field("cropt", fx.crop_t, 0);
      field("cropr", fx.crop_r, 0);
      field("cropb", fx.crop_b, 0);
      field("rot", fx.rotation_cdeg, 0);
      field("fliph", fx.flip_h ? 1 : 0, 0);
      field("flipv", fx.flip_v ? 1 : 0, 0);
      field("label", c.label, 0);
      line(text);
      for (const Marker& m : c.markers)
        line("cmarker " + std::to_string(c.id) + ' ' + std::to_string(m.at) + ' ' + std::to_string(m.colour) + ' ' +
             (m.name.empty() ? std::string("-") : encodePath(m.name)));
      for (std::size_t k = 0; k < kKeyParams; ++k)
        for (const Keyframe& key : c.keys[k])
          line("key " + std::to_string(c.id) + ' ' + std::string(kKeyNames[k]) + ' ' + std::to_string(key.at) + ' ' +
               std::to_string(key.value) + ' ' + (key.ease ? "ease" : "linear"));
    }
    for (const Transition& t : track.transitions)
      line("dissolve " + std::to_string(t.after) + ' ' + std::to_string(t.duration));
  }
  for (const Marker& m : timeline.markers)
    line("marker " + std::to_string(m.at) + ' ' + std::to_string(m.colour) + ' ' +
         (m.name.empty() ? std::string("-") : encodePath(m.name)));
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
  bool migrate_track_ids = false;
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
    if (f[0] == "title" && file_version >= 3) {
      if (saw_track) return refuse("titles must precede tracks");
      if (timeline.media.size() >= kMaximumMedia) return refuse("too many media entries");
      Media m;
      Title t;
      std::uint32_t rgba = 0;
      if (f.size() != 8 || !number(f[1], &m.id) || !number(f[2], &t.size) || f[3].size() != 8 ||
          std::from_chars(f[3].data(), f[3].data() + 8, rgba, 16).ptr != f[3].data() + 8 || f[4].size() != 1 ||
          std::string_view("lcr").find(f[4][0]) == std::string_view::npos || f[5].size() != 1 ||
          std::string_view("tmb").find(f[5][0]) == std::string_view::npos)
        return refuse("expected: title <id> <size> <rrggbbaa> <l|c|r> <t|m|b> <font> <text>");
      t.rgba = rgba;
      t.align = static_cast<TitleAlign>(std::string_view("lcr").find(f[4][0]));
      t.place = static_cast<TitlePlace>(std::string_view("tmb").find(f[5][0]));
      auto font = f[6] == "-" ? std::optional<std::string>("") : decodePath(f[6]);
      auto words = f[7] == "-" ? std::optional<std::string>("") : decodePath(f[7]);
      if (!font || !words) return refuse("malformed title text");
      t.font = std::move(*font);
      t.text = std::move(*words);
      m.title = std::move(t);
      m.duration = kTitleSourceTicks;
      m.has_video = true;
      timeline.media.push_back(std::move(m));
    } else if (f[0] == "media") {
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
      const bool current = file_version >= 3;
      if (f.size() != (current ? 4u : 2u) || (f[1] != "video" && f[1] != "audio"))
        return refuse(current ? "expected: track video|audio <id> <switches>" : "expected: track video|audio");
      if (timeline.tracks.size() >= kMaximumTracks) return refuse("too many tracks");
      Track track{f[1] == "video" ? TrackKind::Video : TrackKind::Audio, {}, {}, 0, {}};
      if (current) {
        if (!number(f[2], &track.id)) return refuse("malformed track id");
        if (f[3] != "-") {
          for (const char c : f[3]) {
            bool* sw = c == 'l' ? &track.flags.locked : c == 'm' ? &track.flags.muted
                     : c == 's' ? &track.flags.solo : c == 'h' ? &track.flags.hidden
                     : c == 'y' && file_version >= 7 ? &track.flags.sync_locked : nullptr;
            if (sw == nullptr || *sw) return refuse("malformed track switches");
            *sw = true;
          }
        }
      } else {
        migrate_track_ids = true;  // older files: ids assigned below
      }
      timeline.tracks.push_back(std::move(track));
      saw_track = true;
    } else if (f[0] == "clip") {
      if (!saw_track) return refuse("clip before any track");
      if (++clip_count > kMaximumClips) return refuse("too many clips");
      Clip c;
      if (f.size() < 6 || (file_version < 3 && f.size() != 6) || !number(f[1], &c.id) || !number(f[2], &c.media) ||
          !number(f[3], &c.in) || !number(f[4], &c.out) || !number(f[5], &c.start))
        return refuse("expected: clip <id> <media> <in> <out> <start> [key=value...]");
      // Version 3's optional fields, each at most once, in any order.
      std::unordered_set<std::string_view> keys;
      for (std::size_t k = 6; k < f.size(); ++k) {
        const auto equals = f[k].find('=');
        if (equals == std::string_view::npos || !keys.insert(f[k].substr(0, equals)).second)
          return refuse("malformed clip field");
        const std::string_view key = f[k].substr(0, equals), value = f[k].substr(equals + 1);
        long long v = 0;
        if (!number(value, &v) || std::llabs(v) > kMaximumTicks) return refuse("malformed clip field value");
        if (key == "gain") c.gain_cdb = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (key == "fin") c.fade_in = v;
        else if (key == "fout") c.fade_out = v;
        else if (key == "link") c.link = v < 0 || v > UINT32_MAX ? 0xffffffffu : std::uint32_t(v);
        else if (key == "speed") c.speed = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (key == "x") c.pos_x = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (key == "y") c.pos_y = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (key == "scale") c.scale = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (key == "opacity") c.opacity = std::int32_t(std::clamp<long long>(v, INT32_MIN, INT32_MAX));
        else if (file_version >= 4 && effectField(key, v, c.effects)) {}
        else if (file_version >= 6 && key == "label") c.label = std::uint8_t(std::clamp<long long>(v, 0, 255));
        else return refuse("unknown clip field");
      }
      // Bounded before validate() computes end() from them.
      if (std::abs(c.in) > kMaximumTicks || std::abs(c.out) > kMaximumTicks ||
          std::abs(c.start) > kMaximumTicks)
        return refuse("clip time out of range");
      timeline.tracks.back().clips.push_back(c);
    } else if ((f[0] == "marker" || f[0] == "cmarker") && file_version >= 6) {
      const bool onClip = f[0] == "cmarker";
      Marker m;
      int colour = 0;
      std::uint32_t id = 0;
      const std::size_t base = onClip ? 2 : 1;
      if (f.size() != base + 3 || (onClip && !number(f[1], &id)) || !number(f[base], &m.at) ||
          !number(f[base + 1], &colour) || colour < 0 || colour > 255)
        return refuse(onClip ? "expected: cmarker <clip> <at> <colour> <name>" : "expected: marker <at> <colour> <name>");
      m.colour = std::uint8_t(colour);
      auto name = f[base + 2] == "-" ? std::optional<std::string>("") : decodePath(f[base + 2]);
      if (!name) return refuse("malformed marker name");
      m.name = std::move(*name);
      if (onClip) {
        if (!saw_track || timeline.tracks.back().clips.empty() || timeline.tracks.back().clips.back().id != id)
          return refuse("a clip marker must follow its clip");
        if (timeline.tracks.back().clips.back().markers.size() >= kMaximumMarkers) return refuse("too many clip markers");
        timeline.tracks.back().clips.back().markers.push_back(std::move(m));
      } else {
        if (timeline.markers.size() >= kMaximumMarkers) return refuse("too many markers");
        timeline.markers.push_back(std::move(m));
      }
    } else if (f[0] == "key" && file_version >= 5) {
      // A keyframe of the clip on the line(s) above, on this track.
      if (!saw_track || timeline.tracks.back().clips.empty()) return refuse("keyframe before any clip");
      Clip& clip = timeline.tracks.back().clips.back();
      std::uint32_t id = 0;
      Keyframe key;
      const auto param = std::find(std::begin(kKeyNames), std::end(kKeyNames), f.size() > 2 ? f[2] : "");
      if (f.size() != 6 || !number(f[1], &id) || id != clip.id || param == std::end(kKeyNames) ||
          !number(f[3], &key.at) || !number(f[4], &key.value) || (f[5] != "ease" && f[5] != "linear"))
        return refuse("expected: key <clip> <opacity|x|y|scale|gain> <at> <value> <linear|ease>");
      key.ease = f[5] == "ease";
      auto& keys = clip.keys[std::size_t(param - std::begin(kKeyNames))];
      if (keys.size() >= kMaximumKeysPerParam) return refuse("too many keyframes");
      keys.push_back(key);  // order and range are validate()'s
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
  // Versions 1 and 2 have no track ids: they are assigned from `next`, which
  // is what migrating to version 3 means.
  if (migrate_track_ids)
    for (Track& track : timeline.tracks) {
      if (timeline.next_id == UINT32_MAX) return refuse("no ids left for tracks");
      track.id = timeline.next_id++;
    }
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
// Splits the clip at track index `i` at `at`, returning the right piece's id.
std::uint32_t splitClip(Timeline& timeline, Track& track, std::size_t i, Ticks at) {
  Clip& clip = track.clips[i];
  Clip right = clip;
  right.id = timeline.next_id++;
  right.in = clip.sourceAt(at);
  right.start = at;
  right.link = 0;
  clip.out = right.in;
  // Keyframes and markers go with the content: each piece keeps its own.
  const Ticks offset = at - clip.start;
  right.markers.clear();
  for (const Marker& m : clip.markers)
    if (m.at >= offset) right.markers.push_back({m.at - offset, m.colour, m.name});
  clip.markers.erase(std::remove_if(clip.markers.begin(), clip.markers.end(),
                                    [offset](const Marker& m) { return m.at >= offset; }),
                     clip.markers.end());
  for (std::size_t k = 0; k < kKeyParams; ++k) {
    auto& left = clip.keys[k];
    auto& rk = right.keys[k];
    rk.clear();
    for (const Keyframe& key : left)
      if (key.at >= offset) rk.push_back({key.at - offset, key.value, key.ease});
    left.erase(std::remove_if(left.begin(), left.end(), [offset](const Keyframe& key) { return key.at > offset; }),
               left.end());
  }
  // Fades stay at the outer ends.
  right.fade_in = 0;
  clip.fade_out = 0;
  right.fade_out = std::min(right.fade_out, right.duration());
  clip.fade_in = std::min(clip.fade_in, clip.duration());
  // The cut after this clip is now after its right-hand piece.
  for (Transition& transition : track.transitions)
    if (transition.after == clip.id) transition.after = right.id;
  track.clips.insert(track.clips.begin() + static_cast<std::ptrdiff_t>(i) + 1, right);
  return right.id;
}

// Splits the clip straddling `at` (if any) in place -- and its linked
// partner with it, linking the two right-hand pieces. False when none does.
bool splitInPlace(Timeline& timeline, Track& track, Ticks at) {
  for (std::size_t i = 0; i < track.clips.size(); ++i) {
    if (!(track.clips[i].start < at && at < track.clips[i].end())) continue;
    const std::uint32_t partner = track.clips[i].link;
    const std::uint32_t right = splitClip(timeline, track, i, at);
    if (partner != 0)
      for (Track& other : timeline.tracks) {
        if (&other == &track) continue;
        for (std::size_t j = 0; j < other.clips.size(); ++j)
          if (other.clips[j].id == partner && other.clips[j].start < at && at < other.clips[j].end()) {
            const std::uint32_t partner_right = splitClip(timeline, other, j, at);
            for (Clip& c : track.clips)
              if (c.id == right) c.link = partner_right;
            for (Clip& c : other.clips)
              if (c.id == partner_right) c.link = right;
          }
      }
    return true;
  }
  return false;
}

bool inRange(Ticks value) { return value >= 0 && value <= kMaximumTicks; }

// The tracks that must ripple together when time opens or closes at `at`:
// `seeds`, every sync-locked track, and -- repeatedly -- the track of each
// linked partner of a clip that would move (a pair never comes apart).
std::vector<bool> rippleTracks(const Timeline& t, std::vector<bool> set, Ticks at) {
  std::unordered_map<std::uint32_t, std::size_t> track_of;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    if (t.tracks[i].flags.sync_locked) set[i] = true;
    for (const Clip& c : t.tracks[i].clips) track_of.emplace(c.id, i);
  }
  for (bool grew = true; grew;) {
    grew = false;
    for (std::size_t i = 0; i < t.tracks.size(); ++i) {
      if (!set[i]) continue;
      for (const Clip& c : t.tracks[i].clips) {
        if (c.link == 0 || c.end() <= at) continue;
        const auto partner = track_of.find(c.link);
        if (partner != track_of.end() && !set[partner->second]) set[partner->second] = grew = true;
      }
    }
  }
  return set;
}

// Opens (delta > 0) or closes (delta < 0) time at `at` on each track in
// `set` but `skip`: opening splits a clip straddling `at` and moves
// everything from there by delta; closing [at, at - delta) moves everything
// after it back, and is refused -- never cutting a clip the edit did not
// name -- when anything but an `exempt` clip lies in that span.
bool rippleTime(Timeline& t, const std::vector<bool>& set, std::size_t skip, Ticks at, Ticks delta,
                const std::vector<std::uint32_t>& exempt) {
  const Ticks end = at - delta;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    if (!set[i] || i == skip) continue;
    Track& track = t.tracks[i];
    if (delta > 0) {
      splitInPlace(t, track, at);
      shiftFrom(track, at, delta);
      continue;
    }
    for (const Clip& c : track.clips)
      if (c.start < end && c.end() > at && std::find(exempt.begin(), exempt.end(), c.id) == exempt.end())
        return false;
    for (Clip& c : track.clips)
      if (c.start >= end) c.start += delta;
  }
  return true;
}

// A new clip of `media`, or none if the range or speed is out of bounds.
std::optional<Clip> newClip(std::uint32_t media, Ticks in, Ticks out, Ticks at, std::int32_t speed) {
  if (!inRange(in) || !inRange(out) || in >= out || !inRange(at) || speed < kMinimumSpeed || speed > kMaximumSpeed)
    return std::nullopt;
  Clip clip{0, media, in, out, at};
  clip.speed = speed;
  if (clip.end() > kMaximumTicks) return std::nullopt;
  return clip;
}

// Gives the new clips (one per listed track, `ids` in the same order) their
// ids and places them; a picture and a sound of one media are linked.
bool placeNew(Timeline& t, const std::vector<std::size_t>& tracks, const Clip& proto, std::vector<std::uint32_t>& ids) {
  ids.clear();
  for (const std::size_t i : tracks) {
    Clip clip = proto;
    clip.id = t.next_id++;
    ids.push_back(clip.id);
    t.tracks[i].clips.push_back(clip);
    sortTrack(t.tracks[i]);
  }
  if (tracks.size() == 2 && t.tracks[tracks[0]].kind != t.tracks[tracks[1]].kind)
    for (std::size_t k = 0; k < 2; ++k)
      for (Clip& c : t.tracks[tracks[k]].clips)
        if (c.id == ids[k]) c.link = ids[1 - k];
  return true;
}

bool distinctTracks(const Timeline& t, const std::vector<std::size_t>& tracks) {
  if (tracks.empty()) return false;
  for (std::size_t a = 0; a < tracks.size(); ++a) {
    if (tracks[a] >= t.tracks.size()) return false;
    for (std::size_t b = a + 1; b < tracks.size(); ++b)
      if (tracks[a] == tracks[b]) return false;
  }
  return true;
}

}  // namespace

// Drops the transitions an edit left invalid (the pair no longer touches, a
// handle is gone, a clip became shorter than the dissolve) and re-sorts the
// rest, so editing around a dissolve never has to be refused for its sake.
static void pruneTransitions(Timeline& timeline) {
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
      if (track.kind == TrackKind::Video && source != nullptr && a.end() == b.start && t->duration > 0 &&
          t->duration % 2 == 0 && t->duration <= kMaximumTransitionTicks && t->duration <= a.duration() &&
          t->duration <= b.duration() && a.out + a.toSource(half) <= source->duration && b.in - b.toSource(half) >= 0)
        kept.push_back(*t);
    }
    track.transitions = std::move(kept);
  }
}

// Keeps linked pairs together after an edit: whichever partner the edit
// moved or trimmed, the other takes the same place; a partner the edit
// removed leaves its clip unlinked. (If following would overlap another
// clip, validation then refuses the whole edit.)
static void repairLinks(const Timeline& before, Timeline& after) {
  std::unordered_map<std::uint32_t, Clip*> now;
  std::unordered_map<std::uint32_t, const Clip*> was;
  for (Track& track : after.tracks)
    for (Clip& clip : track.clips) now.emplace(clip.id, &clip);
  for (const Track& track : before.tracks)
    for (const Clip& clip : track.clips) was.emplace(clip.id, &clip);
  const auto geometry = [](const Clip& c) { return std::tuple(c.start, c.in, c.out, c.speed); };
  bool moved = false;
  for (auto& [id, clip] : now) {
    if (clip->link == 0) continue;
    const auto partner = now.find(clip->link);
    if (partner == now.end() || partner->second->link != id) {
      clip->link = 0;
      continue;
    }
    Clip* other = partner->second;
    const auto clip_was = was.find(id), other_was = was.find(other->id);
    const bool clip_changed = clip_was == was.end() || geometry(*clip_was->second) != geometry(*clip);
    const bool other_changed = other_was == was.end() || geometry(*other_was->second) != geometry(*other);
    Clip* from = clip_changed && !other_changed ? clip : other_changed && !clip_changed ? other : nullptr;
    Clip* to = from == clip ? other : clip;
    if (from != nullptr && geometry(*from) != geometry(*to)) {
      to->start = from->start;
      to->in = from->in;
      to->out = from->out;
      to->speed = from->speed;
      moved = true;
    }
  }
  if (moved)
    for (Track& track : after.tracks) sortTrack(track);
}

// Keyframes are clip-relative: a trim from the start (start and in point
// both moved) shifts them so they stay on the same content, and any an edit
// left off the clip are dropped.
static void fitKeys(const Timeline& before, Timeline& after) {
  std::unordered_map<std::uint32_t, const Clip*> was;
  for (const Track& track : before.tracks)
    for (const Clip& clip : track.clips) was.emplace(clip.id, &clip);
  for (Track& track : after.tracks)
    for (Clip& clip : track.clips) {
      const auto found = was.find(clip.id);
      const Ticks shift = found != was.end() && found->second->in != clip.in && found->second->start != clip.start
                              ? found->second->start - clip.start
                              : 0;
      for (auto& keys : clip.keys) {
        for (Keyframe& key : keys) key.at += shift;
        keys.erase(std::remove_if(keys.begin(), keys.end(),
                                  [&clip](const Keyframe& key) { return key.at < 0 || key.at > clip.duration(); }),
                   keys.end());
      }
      for (Marker& m : clip.markers) m.at += shift;
      clip.markers.erase(std::remove_if(clip.markers.begin(), clip.markers.end(),
                                        [&clip](const Marker& m) { return m.at < 0 || m.at > clip.duration(); }),
                         clip.markers.end());
    }
}

// --- Undo snapshots -------------------------------------------------------
//
// A snapshot is the timeline as a list of chunks for the Rust store
// (wam_history_*), which keeps equal chunks once: the header (everything
// but the tracks), then per track its header and its clips in runs of
// kClipsPerChunk. An edit to one clip changes one run, so the step costs
// that run. Every field is varint (signed ones zigzag) so a typical clip is
// about 40 bytes. The encoding is private to this process and round-trips
// exactly; a new field in Timeline, Media, Track or Clip must be added to
// both encode and decode below (the "undo snapshots round-trip" property
// catches a mismatch on any field the random walk touches).
namespace {

constexpr std::size_t kClipsPerChunk = 32;

struct Encoder {
  std::string data;
  std::vector<std::size_t> lens;
  std::size_t mark = 0;
  void u(std::uint64_t v) {
    for (; v >= 0x80; v >>= 7) data.push_back(static_cast<char>(v | 0x80));
    data.push_back(static_cast<char>(v));
  }
  void s(std::int64_t v) { u((static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63)); }
  void str(const std::string& v) {
    u(v.size());
    data += v;
  }
  void marker(const Marker& m) {
    s(m.at);
    u(m.colour);
    str(m.name);
  }
  void end() {
    lens.push_back(data.size() - mark);
    mark = data.size();
  }
};

// Reads what Encoder wrote. Bounds-checked (past the end reads zeros), though
// the bytes are only ever this process's own.
struct Decoder {
  const std::uint8_t* p;
  const std::uint8_t* end;
  std::uint64_t u() {
    std::uint64_t v = 0;
    for (int shift = 0; p < end && shift < 64; shift += 7) {
      const std::uint8_t b = *p++;
      v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
      if ((b & 0x80) == 0) break;
    }
    return v;
  }
  std::int64_t s() {
    const std::uint64_t v = u();
    return static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1);
  }
  std::int32_t i32() { return static_cast<std::int32_t>(s()); }
  std::string str() {
    const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(u(), static_cast<std::uint64_t>(end - p)));
    std::string v(reinterpret_cast<const char*>(p), n);
    p += n;
    return v;
  }
  Marker marker() {
    Marker m;
    m.at = s();
    m.colour = static_cast<std::uint8_t>(u());
    m.name = str();
    return m;
  }
};

// `start` is stored relative to the previous clip's start (the run's base for
// the first clip), so a ripple that shifts every later clip changes only the
// track header, which holds the bases, and the run that holds the edit.
void encodeClip(Encoder& e, const Clip& c, Ticks previous_start) {
  e.u(c.id);
  e.u(c.media);
  e.s(c.in);
  e.s(c.out);
  e.s(c.start - previous_start);
  e.s(c.gain_cdb);
  e.s(c.fade_in);
  e.s(c.fade_out);
  e.u(c.link);
  e.s(c.speed);
  e.s(c.pos_x);
  e.s(c.pos_y);
  e.s(c.scale);
  e.s(c.opacity);
  const ClipEffects& f = c.effects;
  for (const std::int32_t v : {f.exposure_cev, f.contrast, f.saturation, f.temperature, f.crop_l, f.crop_t, f.crop_r,
                               f.crop_b, f.rotation_cdeg})
    e.s(v);
  e.u((f.flip_h ? 1u : 0u) | (f.flip_v ? 2u : 0u));
  for (const auto& keys : c.keys) {
    e.u(keys.size());
    for (const Keyframe& k : keys) {
      e.s(k.at);
      e.s(k.value);
      e.u(k.ease ? 1 : 0);
    }
  }
  e.u(c.markers.size());
  for (const Marker& m : c.markers) e.marker(m);
  e.u(c.label);
}

Clip decodeClip(Decoder& d, Ticks previous_start) {
  Clip c;
  c.id = static_cast<std::uint32_t>(d.u());
  c.media = static_cast<std::uint32_t>(d.u());
  c.in = d.s();
  c.out = d.s();
  c.start = previous_start + d.s();
  c.gain_cdb = d.i32();
  c.fade_in = d.s();
  c.fade_out = d.s();
  c.link = static_cast<std::uint32_t>(d.u());
  c.speed = d.i32();
  c.pos_x = d.i32();
  c.pos_y = d.i32();
  c.scale = d.i32();
  c.opacity = d.i32();
  ClipEffects& f = c.effects;
  for (std::int32_t* v : {&f.exposure_cev, &f.contrast, &f.saturation, &f.temperature, &f.crop_l, &f.crop_t,
                          &f.crop_r, &f.crop_b, &f.rotation_cdeg})
    *v = d.i32();
  const std::uint64_t flips = d.u();
  f.flip_h = (flips & 1) != 0;
  f.flip_v = (flips & 2) != 0;
  for (auto& keys : c.keys) {
    keys.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumKeysPerParam)));
    for (Keyframe& k : keys) {
      k.at = d.s();
      k.value = d.i32();
      k.ease = d.u() != 0;
    }
  }
  c.markers.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumMarkers)));
  for (Marker& m : c.markers) m = d.marker();
  c.label = static_cast<std::uint8_t>(d.u());
  return c;
}

void encodeSnapshot(const Timeline& t, Encoder& e) {
  e.s(t.rate.num);
  e.s(t.rate.den);
  e.s(t.width);
  e.s(t.height);
  e.u(t.next_id);
  e.u(t.media.size());
  for (const Media& m : t.media) {
    e.u(m.id);
    e.str(m.path);
    e.s(m.duration);
    e.u((m.has_video ? 1u : 0u) | (m.has_audio ? 2u : 0u) | (m.title ? 4u : 0u));
    e.s(m.width);
    e.s(m.height);
    if (m.title) {
      e.str(m.title->text);
      e.str(m.title->font);
      e.s(m.title->size);
      e.u(m.title->rgba);
      e.u(static_cast<std::uint8_t>(m.title->align));
      e.u(static_cast<std::uint8_t>(m.title->place));
    }
  }
  e.u(t.markers.size());
  for (const Marker& m : t.markers) e.marker(m);
  e.u(t.tracks.size());
  e.end();
  for (const Track& track : t.tracks) {
    e.u(static_cast<std::uint8_t>(track.kind));
    e.u(track.id);
    const TrackFlags& f = track.flags;
    e.u((f.locked ? 1u : 0u) | (f.muted ? 2u : 0u) | (f.solo ? 4u : 0u) | (f.hidden ? 8u : 0u) |
        (f.sync_locked ? 16u : 0u));
    e.u(track.transitions.size());
    for (const Transition& tr : track.transitions) {
      e.u(tr.after);
      e.s(tr.duration);
    }
    e.u(track.clips.size());
    for (std::size_t i = 0; i < track.clips.size(); i += kClipsPerChunk) e.s(track.clips[i].start);
    e.end();
    for (std::size_t i = 0; i < track.clips.size(); ++i) {
      encodeClip(e, track.clips[i], i % kClipsPerChunk == 0 ? track.clips[i].start : track.clips[i - 1].start);
      if ((i + 1) % kClipsPerChunk == 0 || i + 1 == track.clips.size()) e.end();
    }
  }
}

void pushSnapshot(WamHistory* h, std::uint32_t stack, const Timeline& t) {
  Encoder e;
  encodeSnapshot(t, e);
  wam_history_push(h, stack, reinterpret_cast<const std::uint8_t*>(e.data.data()), e.data.size(), e.lens.data(),
                   e.lens.size());
}

// The top snapshot of `stack`, decoded.
Timeline topSnapshot(const WamHistory* h, std::uint32_t stack) {
  std::size_t next = 0;
  const auto chunk = [&]() {
    const std::uint8_t* data = nullptr;
    std::size_t len = 0;
    wam_history_chunk(h, stack, next++, &data, &len);
    return Decoder{data, data + len};
  };
  Timeline t;
  Decoder d = chunk();
  t.rate.num = d.s();
  t.rate.den = d.s();
  t.width = static_cast<int>(d.s());
  t.height = static_cast<int>(d.s());
  t.next_id = static_cast<std::uint32_t>(d.u());
  t.media.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumMedia)));
  for (Media& m : t.media) {
    m.id = static_cast<std::uint32_t>(d.u());
    m.path = d.str();
    m.duration = d.s();
    const std::uint64_t bits = d.u();
    m.has_video = (bits & 1) != 0;
    m.has_audio = (bits & 2) != 0;
    m.width = static_cast<int>(d.s());
    m.height = static_cast<int>(d.s());
    if ((bits & 4) != 0) {
      Title& title = m.title.emplace();
      title.text = d.str();
      title.font = d.str();
      title.size = static_cast<int>(d.s());
      title.rgba = static_cast<std::uint32_t>(d.u());
      title.align = static_cast<TitleAlign>(d.u());
      title.place = static_cast<TitlePlace>(d.u());
    }
  }
  t.markers.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumMarkers)));
  for (Marker& m : t.markers) m = d.marker();
  t.tracks.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumTracks)));
  for (Track& track : t.tracks) {
    d = chunk();
    track.kind = static_cast<TrackKind>(d.u());
    track.id = static_cast<std::uint32_t>(d.u());
    const std::uint64_t f = d.u();
    track.flags = {(f & 1) != 0, (f & 2) != 0, (f & 4) != 0, (f & 8) != 0, (f & 16) != 0};
    track.transitions.resize(static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumClips)));
    for (Transition& tr : track.transitions) {
      tr.after = static_cast<std::uint32_t>(d.u());
      tr.duration = d.s();
    }
    const auto clips = static_cast<std::size_t>(std::min<std::uint64_t>(d.u(), kMaximumClips));
    std::vector<Ticks> bases((clips + kClipsPerChunk - 1) / kClipsPerChunk);
    for (Ticks& base : bases) base = d.s();
    track.clips.reserve(clips);
    for (std::size_t i = 0; i < clips; ++i) {
      if (i % kClipsPerChunk == 0) d = chunk();
      track.clips.push_back(decodeClip(d, i % kClipsPerChunk == 0 ? bases[i / kClipsPerChunk] : track.clips[i - 1].start));
    }
  }
  return t;
}

}  // namespace

Project::History::History() : h_(wam_history_new(kHistoryDepth, kHistoryBytes)) {}
Project::History::~History() { wam_history_free(h_); }
Project::History::History(const History& other) : h_(wam_history_clone(other.h_)) {}
Project::History& Project::History::operator=(const History& other) {
  if (this != &other) {
    wam_history_free(h_);
    h_ = wam_history_clone(other.h_);
  }
  return *this;
}
// A moved-from Project has no history (every wam_history_* call takes null
// as empty) until it is assigned again.
Project::History::History(History&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
Project::History& Project::History::operator=(History&& other) noexcept {
  std::swap(h_, other.h_);
  return *this;
}

Project::Project(Timeline timeline) : timeline_(std::move(timeline)) {
  valid_ = validate(timeline_).empty();
  indexClips();
}

void Project::indexClips() {
  edited_track_.reset();
  positions_.clear();
  linked_tracks_.fill(false);
  if (!valid_) return;
  for (std::size_t t = 0; t < timeline_.tracks.size(); ++t) {
    const auto& clips = timeline_.tracks[t].clips;
    for (std::size_t i = 0; i < clips.size(); ++i) {
      positions_.emplace(clips[i].id, Timeline::ClipRef{t, i});
      if (clips[i].link) linked_tracks_[t] = true;
    }
  }
}

std::optional<Timeline::ClipRef> Project::findClip(std::uint32_t id) const {
  if (!valid_) return timeline_.findClip(id);
  const auto found = positions_.find(id);
  if (found == positions_.end()) return std::nullopt;
  return found->second;
}

const Clip* Project::clip(std::uint32_t id) const {
  const auto ref = findClip(id);
  return ref ? &timeline_.tracks[ref->track].clips[ref->index] : nullptr;
}

bool Project::simpleRipple(std::size_t track) const {
  return valid_ && !linked_tracks_[track] && timeline_.tracks[track].transitions.empty() &&
         std::none_of(timeline_.tracks.begin(), timeline_.tracks.end(),
                      [](const Track& t) { return t.flags.sync_locked; });
}

void Project::splice(Timeline& timeline, const Splice& edit) {
  auto& clips = timeline.tracks[edit.at.track].clips;
  auto it = clips.begin() + std::ptrdiff_t(edit.at.index);
  if (edit.erase && edit.value) {
    *it++ = *edit.value;
  } else if (edit.erase) {
    it = clips.erase(it);
  } else {
    it = std::next(clips.insert(it, *edit.value));
  }
  if (edit.shift)
    for (; it != clips.end(); ++it) it->start += edit.shift;
  timeline.next_id = edit.next_id;
}

// An empty first chunk tags a splice. A snapshot always has a nonempty
// project header, including one saved before an invalid Project was repaired.
static bool isSplice(const WamHistory* h, std::uint32_t stack) {
  const std::uint8_t* data = nullptr;
  std::size_t length = 0;
  return wam_history_chunk(h, stack, 0, &data, &length) && length == 0;
}

Project::Splice Project::readSplice(const WamHistory* h, std::uint32_t stack) {
  const std::uint8_t* data = nullptr;
  std::size_t length = 0;
  wam_history_chunk(h, stack, 1, &data, &length);
  Decoder d{data, data + length};
  Splice edit{{std::size_t(d.u()), std::size_t(d.u())}, bool(d.u()), {}, d.s(), std::uint32_t(d.u())};
  if (d.u()) edit.value = decodeClip(d, 0);
  return edit;
}

void Project::applySplice(const Splice& edit, std::uint32_t inverse_stack) {
  auto& clips = timeline_.tracks[edit.at.track].clips;
  Encoder inverse;
  inverse.u(edit.at.track);
  inverse.u(edit.at.index);
  inverse.u(edit.value.has_value());
  inverse.s(-edit.shift);
  inverse.u(timeline_.next_id);
  inverse.u(edit.erase);
  if (edit.erase) encodeClip(inverse, clips[edit.at.index], 0);
  const std::size_t length = inverse.data.size();
  const std::size_t chunks[] = {0, length};
  wam_history_push(history_.get(), inverse_stack, reinterpret_cast<const std::uint8_t*>(inverse.data.data()),
                   length, chunks, 2);

  if (edit.erase && !edit.value) positions_.erase(clips[edit.at.index].id);
  splice(timeline_, edit);
  if (edit.erase != edit.value.has_value())
    for (std::size_t i = edit.at.index; i < clips.size(); ++i)
      positions_[clips[i].id] = {edit.at.track, i};
  edited_track_ = edit.at.track;
  ++revision_;
}

bool Project::localEdit(const Splice& edit) {
  wam_history_clear(history_.get(), WAM_HISTORY_FUTURE);
  applySplice(edit, WAM_HISTORY_PAST);
  wam_history_trim(history_.get());
  return true;
}

std::optional<bool> Project::trimLocal(std::uint32_t id, Ticks value, bool ripple, bool head) {
  const auto ref = findClip(id);
  if (!valid_ || !ref) return std::nullopt;
  const Track& track = timeline_.tracks[ref->track];
  const Clip& was = track.clips[ref->index];
  if (was.link || !track.transitions.empty() || (ripple && !simpleRipple(ref->track))) return std::nullopt;
  if (value < -kMaximumTicks || value > kMaximumTicks || (!ripple && value < 0)) return false;
  Clip next = was;
  if (head) {
    next.in += was.toSource(ripple ? value : value - was.start);
    if (!ripple) next.start = value;
    if (next.in < 0 || (next.in == was.in && next.start == was.start) ||
        (ref->index && track.clips[ref->index - 1].end() > next.start)) return false;
  } else {
    next.out = ripple ? was.out + was.toSource(value) : was.in + was.toSource(value - was.start);
    if (next.out == was.out || next.out > timeline_.findMedia(was.media)->duration) return false;
  }
  if (next.out <= next.in) return false;
  const Ticks length = next.duration();
  const Ticks shift = ripple ? next.end() - was.end() : 0;
  if (length <= 0 || was.fade_in + was.fade_out > length || next.end() > kMaximumTicks ||
      (ripple && track.end() + shift > kMaximumTicks) ||
      (!ripple && ref->index + 1 < track.clips.size() && next.end() > track.clips[ref->index+1].start)) return false;
  const Ticks offset = next.in != was.in ? was.start - next.start : 0;
  auto adjust = [offset, length](auto& items) {
    for (auto& item : items) item.at += offset;
    std::erase_if(items, [length](const auto& item) { return item.at < 0 || item.at > length; });
  };
  for (auto& keys : next.keys) adjust(keys);
  adjust(next.markers);
  return localEdit({*ref, true, std::move(next), shift, timeline_.next_id});
}

template <typename Edit>
bool Project::apply(Edit&& edit) {
  Timeline next = timeline_;
  if (!edit(next)) return false;
  repairLinks(timeline_, next);
  fitKeys(timeline_, next);
  pruneTransitions(next);
  if (next == timeline_ || !validate(next).empty()) return false;
  wam_history_clear(history_.get(), WAM_HISTORY_FUTURE);
  pushSnapshot(history_.get(), WAM_HISTORY_PAST, timeline_);
  wam_history_trim(history_.get());
  timeline_ = std::move(next);
  valid_ = true;
  indexClips();
  ++revision_;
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
                                                 Ticks in, Ticks out, Ticks at, std::int32_t speed) {
  const auto ids = insertClips({track}, media, in, out, at, speed);
  return ids ? std::optional(ids->front()) : std::nullopt;
}

std::optional<std::vector<std::uint32_t>> Project::insertClips(const std::vector<std::size_t>& tracks,
                                                               std::uint32_t media, Ticks in, Ticks out, Ticks at,
                                                               std::int32_t speed) {
  if (tracks.size() == 1 && tracks[0] < timeline_.tracks.size() && simpleRipple(tracks[0])) {
    const auto& track = timeline_.tracks[tracks[0]];
    auto next = newClip(media, in, out, at, speed);
    const auto* source = timeline_.findMedia(media);
    if (!next || !source || out > source->duration || next->duration() <= 0 ||
        !(track.kind == TrackKind::Video ? source->has_video : source->has_audio) ||
        positions_.size() >= kMaximumClips || timeline_.next_id == UINT32_MAX) return std::nullopt;
    const auto it = std::lower_bound(track.clips.begin(), track.clips.end(), at,
                                     [](const Clip& c, Ticks t) { return c.start < t; });
    if (it == track.clips.begin() || std::prev(it)->end() <= at) {
      if (it != track.clips.end() && track.end() + next->duration() > kMaximumTicks) return std::nullopt;
      next->id = timeline_.next_id;
      localEdit({{tracks[0], std::size_t(it - track.clips.begin())}, false, next, next->duration(), next->id + 1});
      return std::vector<std::uint32_t>{next->id};
    }
  }
  std::vector<std::uint32_t> ids;
  const bool ok = apply([&](Timeline& t) {
    const auto clip = newClip(media, in, out, at, speed);
    if (!clip || !distinctTracks(t, tracks)) return false;
    std::vector<bool> seeds(t.tracks.size(), false);
    for (const std::size_t i : tracks) seeds[i] = true;
    rippleTime(t, rippleTracks(t, seeds, at), t.tracks.size(), at, clip->duration(), {});
    return placeNew(t, tracks, *clip, ids);
  });
  return ok ? std::optional(ids) : std::nullopt;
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
  if (const auto result = trimLocal(clip, start, false, true)) return *result;
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || !inRange(start)) return false;
    c->in += c->toSource(start - c->start);
    c->start = start;
    return true;
  });
}

bool Project::trimEnd(std::uint32_t clip, Ticks end) {
  if (const auto result = trimLocal(clip, end, false, false)) return *result;
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || !inRange(end)) return false;
    c->out = c->in + c->toSource(end - c->start);
    return true;
  });
}

bool Project::rippleDelete(std::uint32_t clip) { return removeClips({clip}, true); }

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
                                                    Ticks in, Ticks out, Ticks at, std::int32_t speed) {
  const auto ids = overwriteClips({track}, media, in, out, at, speed);
  return ids ? std::optional(ids->front()) : std::nullopt;
}

std::optional<std::vector<std::uint32_t>> Project::overwriteClips(const std::vector<std::size_t>& tracks,
                                                                  std::uint32_t media, Ticks in, Ticks out, Ticks at,
                                                                  std::int32_t speed) {
  std::vector<std::uint32_t> ids;
  const bool ok = apply([&](Timeline& t) {
    const auto clip = newClip(media, in, out, at, speed);
    if (!clip || !distinctTracks(t, tracks)) return false;
    const Ticks end = clip->end();
    for (const std::size_t i : tracks) {
      Track& target = t.tracks[i];
      // A clip spanning the whole range becomes two; then every clip is cut
      // back to whatever of it lies outside [at, end).
      splitInPlace(t, target, at);
      splitInPlace(t, target, end);
      std::erase_if(target.clips, [&](const Clip& c) { return c.start >= at && c.end() <= end; });
    }
    return placeNew(t, tracks, *clip, ids);
  });
  return ok ? std::optional(ids) : std::nullopt;
}

bool Project::removeClips(const std::vector<std::uint32_t>& requested, bool ripple) {
  if (valid_ && requested.size() == 1) {
    const auto ref = findClip(requested.front());
    if (!ref) return false;
    const auto& track = timeline_.tracks[ref->track];
    const auto& clip = track.clips[ref->index];
    if (!clip.link && track.transitions.empty() && (!ripple || simpleRipple(ref->track)))
      return localEdit({*ref, true, std::nullopt, ripple ? -clip.duration() : 0, timeline_.next_id});
  }
  // A clip goes with its linked partner.
  std::vector<std::uint32_t> expanded = requested;
  for (const std::uint32_t id : requested)
    if (const auto ref = timeline_.findClip(id))
      if (const std::uint32_t partner = timeline_.tracks[ref->track].clips[ref->index].link; partner != 0)
        expanded.push_back(partner);
  const auto clips = distinct(expanded);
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
      if (!ripple) continue;
      shiftFrom(track, c.end(), -c.duration());
      // Sync-locked tracks (and partners of what moved) close the same
      // span; a track holding another doomed clip there ripples for it.
      std::vector<bool> set = rippleTracks(t, std::vector<bool>(t.tracks.size(), false), c.start);
      for (const Clip& other : doomed)
        if (other.id != c.id && other.start < c.end() && other.end() > c.start)
          if (const auto ref = t.findClip(other.id)) set[ref->track] = false;
      if (!rippleTime(t, set, index, c.start, -c.duration(), {})) return false;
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
    const Ticks half = std::min({std::min(duration, kMaximumTransitionTicks) / 2, a.toTimeline(source->duration - a.out),
                                 b.toTimeline(b.in), a.duration() / 2, b.duration() / 2});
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
    t.tracks.insert(t.tracks.begin() + static_cast<std::ptrdiff_t>(at), Track{kind, {}, {}, t.next_id++, {}});
    return true;
  });
  return ok ? std::optional(at) : std::nullopt;
}

// Track switches are workspace state, not edits: whatever undo or redo
// restores, every track that still exists keeps its current switches.
void Project::carryTrackFlags(const Timeline& from) {
  for (Track& track : timeline_.tracks)
    for (const Track& current : from.tracks)
      if (current.id == track.id) track.flags = current.flags;
}

bool Project::canUndo() const { return wam_history_len(history_.get(), WAM_HISTORY_PAST) > 0; }
bool Project::canRedo() const { return wam_history_len(history_.get(), WAM_HISTORY_FUTURE) > 0; }

namespace {
// A timeline header spans multiple fields. A splice has an empty header.
constexpr char kWorkspaceTag = 'W';
void pushWorkspace(WamHistory* h, std::uint32_t stack, std::string_view payload) {
  std::string bytes(1, kWorkspaceTag);
  bytes.append(payload);
  const std::size_t lengths[] = {1, payload.size()};
  wam_history_push(h, stack, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), lengths, 2);
}
}

void Project::recordWorkspace(std::string_view inverse) {
  auto* h = history_.get();
  wam_history_clear(h, WAM_HISTORY_FUTURE);
  pushWorkspace(h, WAM_HISTORY_PAST, inverse);
  wam_history_trim(h);
}

std::optional<std::string_view> Project::workspaceRecord(bool redo) const {
  const auto stack = redo ? WAM_HISTORY_FUTURE : WAM_HISTORY_PAST;
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
  if (!wam_history_chunk(history_.get(), stack, 0, &data, &size) || size != 1 || data[0] != kWorkspaceTag)
    return std::nullopt;
  wam_history_chunk(history_.get(), stack, 1, &data, &size);
  return std::string_view(reinterpret_cast<const char*>(data), size);
}

void Project::finishWorkspaceStep(bool redo, std::string_view inverse) {
  auto* h = history_.get();
  pushWorkspace(h, redo ? WAM_HISTORY_PAST : WAM_HISTORY_FUTURE, inverse);
  wam_history_pop(h, redo ? WAM_HISTORY_FUTURE : WAM_HISTORY_PAST);
  wam_history_trim(h);
}

bool Project::undo() { return step(WAM_HISTORY_PAST, WAM_HISTORY_FUTURE); }
bool Project::redo() { return step(WAM_HISTORY_FUTURE, WAM_HISTORY_PAST); }

bool Project::step(std::uint32_t from, std::uint32_t to) {
  WamHistory* h = history_.get();
  if (wam_history_len(h, from) == 0 || workspaceRecord(from == WAM_HISTORY_FUTURE)) return false;
  if (isSplice(h, from)) {
    applySplice(readSplice(h, from), to);
    wam_history_pop(h, from);
    return true;
  }
  Timeline restored = topSnapshot(h, from);
  // Push before popping, so chunks the two share are never freed between.
  pushSnapshot(h, to, timeline_);
  wam_history_pop(h, from);
  const Timeline was = std::exchange(timeline_, std::move(restored));
  carryTrackFlags(was);
  valid_ = validate(timeline_).empty();
  indexClips();
  ++revision_;
  return true;
}

void Project::reset(Timeline timeline) {
  timeline_ = std::move(timeline);
  valid_ = validate(timeline_).empty();
  indexClips();
  wam_history_clear(history_.get(), WAM_HISTORY_PAST);
  wam_history_clear(history_.get(), WAM_HISTORY_FUTURE);
  ++revision_;
}

std::size_t Project::historyBytes() const { return wam_history_bytes(history_.get()); }

bool Project::squash(std::size_t steps) {
  WamHistory* h = history_.get();
  if (!steps || steps > wam_history_len(h, WAM_HISTORY_PAST)) return false;
  if (steps == 1) return true;
  if (wam_history_contains_tag(h, WAM_HISTORY_PAST, steps, kWorkspaceTag)) return false;
  // A group may contain both relative edits and absolute snapshots. Fold
  // it to the state at entry, preserving the current state and redo stack.
  Timeline before = timeline_;
  for (std::size_t i = 0; i < steps; ++i) {
    if (isSplice(h, WAM_HISTORY_PAST))
      splice(before, readSplice(h, WAM_HISTORY_PAST));
    else
      before = topSnapshot(h, WAM_HISTORY_PAST);
    wam_history_pop(h, WAM_HISTORY_PAST);
  }
  pushSnapshot(h, WAM_HISTORY_PAST, before);
  wam_history_trim(h);
  return true;
}

bool Project::setTrackFlags(std::size_t track, TrackFlags flags) {
  if (track >= timeline_.tracks.size() || timeline_.tracks[track].flags == flags) return false;
  timeline_.tracks[track].flags = flags;
  edited_track_ = track;
  ++revision_;
  return true;
}

bool Project::setClipSound(std::uint32_t clip, std::int32_t gain_cdb, Ticks fade_in, Ticks fade_out) {
  return apply([&](Timeline& t) {
    for (Track& track : t.tracks)
      for (Clip& c : track.clips)
        if (c.id == clip || (c.link == clip && clip != 0)) {
          c.gain_cdb = gain_cdb;
          c.fade_in = fade_in;
          c.fade_out = fade_out;
        }
    return t.findClip(clip).has_value();
  });
}

bool Project::setClipSpeed(std::uint32_t clip, std::int32_t speed) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    c->speed = speed;
    c->fade_in = std::min(c->fade_in, c->duration());
    c->fade_out = std::min(c->fade_out, c->duration() - c->fade_in);
    return true;  // the link follows (repairLinks)
  });
}

bool Project::setClipPlacement(std::uint32_t clip, std::int32_t pos_x, std::int32_t pos_y, std::int32_t scale,
                               std::int32_t opacity) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    c->pos_x = pos_x;
    c->pos_y = pos_y;
    c->scale = scale;
    c->opacity = opacity;
    return true;
  });
}

bool Project::setClipEffects(std::uint32_t clip, ClipEffects effects) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    c->effects = effects;
    return true;
  });
}

bool Project::slip(std::uint32_t clip, Ticks delta) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || delta == 0) return false;
    c->in += delta;
    c->out += delta;  // validate(): still within the source
    return true;
  });
}

// The clips touching `c` before and after on its track (null where none).
static std::pair<Clip*, Clip*> neighbours(Track& track, const Clip& c) {
  Clip* before = nullptr;
  Clip* after = nullptr;
  for (Clip& other : track.clips) {
    if (other.id != c.id && other.end() == c.start) before = &other;
    if (other.id != c.id && other.start == c.end()) after = &other;
  }
  return {before, after};
}

bool Project::slide(std::uint32_t clip, Ticks delta) {
  return apply([&](Timeline& t) {
    std::size_t track = 0;
    Clip* c = clipById(t, clip, &track);
    if (c == nullptr || delta == 0) return false;
    auto [before, after] = neighbours(t.tracks[track], *c);
    // The neighbours give and take the time; their far edges stay.
    if (before != nullptr) before->out += before->toSource(delta);
    if (after != nullptr) {  // its end stays: start and in point move
      after->in += after->toSource(delta);
      after->start += delta;
    }
    c->start += delta;
    sortTrack(t.tracks[track]);
    return true;  // validate(): handles exist, nothing overlaps
  });
}

bool Project::roll(std::uint32_t left, Ticks delta) {
  return apply([&](Timeline& t) {
    std::size_t track = 0;
    Clip* a = clipById(t, left, &track);
    if (a == nullptr || delta == 0) return false;
    Clip* b = neighbours(t.tracks[track], *a).second;
    if (b == nullptr) return false;
    a->out += a->toSource(delta);
    b->in += b->toSource(delta);
    b->start += delta;
    return true;
  });
}

bool Project::rippleTrimEnd(std::uint32_t clip, Ticks delta) {
  if (const auto result = trimLocal(clip, delta, true, false)) return *result;
  return apply([&](Timeline& t) {
    std::size_t track = 0;
    Clip* c = clipById(t, clip, &track);
    if (c == nullptr || delta == 0) return false;
    const Ticks old_end = c->end();
    c->out += c->toSource(delta);
    const Ticks moved = c->end() - old_end;
    const std::uint32_t partner = c->link;
    for (Clip& other : t.tracks[track].clips)
      if (other.id != clip && other.start >= old_end) other.start += moved;
    // The partner's track and sync-locked tracks open or close the same
    // time at the old end (the partner itself follows by its link).
    std::vector<bool> seeds(t.tracks.size(), false);
    if (const auto ref = t.findClip(partner)) seeds[ref->track] = true;
    const Ticks at = moved > 0 ? old_end : old_end + moved;
    return moved == 0 || rippleTime(t, rippleTracks(t, seeds, at), track, at, moved, {clip, partner});
  });
}

bool Project::rippleTrimStart(std::uint32_t clip, Ticks delta) {
  if (const auto result = trimLocal(clip, delta, true, true)) return *result;
  return apply([&](Timeline& t) {
    std::size_t track = 0;
    Clip* c = clipById(t, clip, &track);
    if (c == nullptr || delta == 0) return false;
    // The clip keeps its start; its head is trimmed (delta > 0) or extended
    // into the handle, and everything after it follows.
    const Ticks old_end = c->end();
    c->in += c->toSource(delta);
    const Ticks moved = c->end() - old_end;
    const std::uint32_t partner = c->link;
    for (Clip& other : t.tracks[track].clips)
      if (other.id != clip && other.start >= old_end) other.start += moved;
    // The partner's track and sync-locked tracks open or close the same
    // time at the old end (the partner itself follows by its link).
    std::vector<bool> seeds(t.tracks.size(), false);
    if (const auto ref = t.findClip(partner)) seeds[ref->track] = true;
    const Ticks at = moved > 0 ? old_end : old_end + moved;
    return moved == 0 || rippleTime(t, rippleTracks(t, seeds, at), track, at, moved, {clip, partner});
  });
}

bool Project::setMarker(Marker marker) {
  return apply([&](Timeline& t) {
    auto& ms = t.markers;
    const auto at = std::lower_bound(ms.begin(), ms.end(), marker.at, [](const Marker& m, Ticks w) { return m.at < w; });
    if (at != ms.end() && at->at == marker.at)
      *at = marker;
    else
      ms.insert(at, marker);
    return true;
  });
}

bool Project::removeMarker(Ticks at) {
  return apply([&](Timeline& t) {
    const auto it = std::find_if(t.markers.begin(), t.markers.end(), [at](const Marker& m) { return m.at == at; });
    if (it == t.markers.end()) return false;
    t.markers.erase(it);
    return true;
  });
}

bool Project::setClipMarker(std::uint32_t clip, Marker marker) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    auto& ms = c->markers;
    const auto at = std::lower_bound(ms.begin(), ms.end(), marker.at, [](const Marker& m, Ticks w) { return m.at < w; });
    if (at != ms.end() && at->at == marker.at)
      *at = marker;
    else
      ms.insert(at, marker);
    return true;
  });
}

bool Project::removeClipMarker(std::uint32_t clip, Ticks at) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    const auto it = std::find_if(c->markers.begin(), c->markers.end(), [at](const Marker& m) { return m.at == at; });
    if (it == c->markers.end()) return false;
    c->markers.erase(it);
    return true;
  });
}

bool Project::setClipLabel(std::uint32_t clip, std::uint8_t label) {
  if (valid_) {
    const auto ref = findClip(clip);
    if (!ref || label > 7) return false;
    Clip next = timeline_.tracks[ref->track].clips[ref->index];
    if (next.label == label) return false;
    next.label = label;
    return localEdit({*ref, true, std::move(next), 0, timeline_.next_id});
  }
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    c->label = label;
    return true;
  });
}

bool Project::removeTrack(std::size_t track) {
  return apply([&](Timeline& t) {
    if (track >= t.tracks.size()) return false;
    const TrackKind kind = t.tracks[track].kind;
    if (std::count_if(t.tracks.begin(), t.tracks.end(), [kind](const Track& tr) { return tr.kind == kind; }) < 2)
      return false;
    t.tracks.erase(t.tracks.begin() + static_cast<std::ptrdiff_t>(track));
    return true;  // links to its clips are dropped by repairLinks
  });
}

bool Project::moveTrack(std::size_t from, std::size_t to) {
  return apply([&](Timeline& t) {
    if (from >= t.tracks.size() || to >= t.tracks.size() || from == to) return false;
    if (t.tracks[from].kind != t.tracks[to].kind) return false;
    // Only among tracks of the same kind, so kinds stay grouped.
    const std::size_t lo = std::min(from, to), hi = std::max(from, to);
    for (std::size_t i = lo; i <= hi; ++i)
      if (t.tracks[i].kind != t.tracks[from].kind) return false;
    Track moved = std::move(t.tracks[from]);
    t.tracks.erase(t.tracks.begin() + static_cast<std::ptrdiff_t>(from));
    t.tracks.insert(t.tracks.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
    return true;  // validate(): placements still on allowed tracks
  });
}

bool Project::setKeyframe(std::uint32_t clip, KeyParam param, Keyframe key) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    auto& keys = c->keys[std::size_t(param)];
    const auto at = std::lower_bound(keys.begin(), keys.end(), key.at,
                                     [](const Keyframe& k, Ticks when) { return k.at < when; });
    if (at != keys.end() && at->at == key.at)
      *at = key;
    else
      keys.insert(at, key);
    return true;
  });
}

bool Project::removeKeyframe(std::uint32_t clip, KeyParam param, Ticks at) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    auto& keys = c->keys[std::size_t(param)];
    const auto it = std::find_if(keys.begin(), keys.end(), [at](const Keyframe& k) { return k.at == at; });
    if (it == keys.end()) return false;
    keys.erase(it);
    return true;
  });
}

bool Project::moveKeyframe(std::uint32_t clip, KeyParam param, Ticks from, Ticks to) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr) return false;
    auto& keys = c->keys[std::size_t(param)];
    const auto it = std::find_if(keys.begin(), keys.end(), [from](const Keyframe& k) { return k.at == from; });
    if (it == keys.end() || std::any_of(keys.begin(), keys.end(), [to](const Keyframe& k) { return k.at == to; }))
      return false;
    it->at = to;
    std::sort(keys.begin(), keys.end(), [](const Keyframe& a, const Keyframe& b) { return a.at < b.at; });
    return true;  // validate() refuses one off the clip
  });
}

bool Project::link(std::uint32_t video, std::uint32_t audio) {
  return apply([&](Timeline& t) {
    Clip* v = clipById(t, video);
    Clip* a = clipById(t, audio);
    if (v == nullptr || a == nullptr || v->link != 0 || a->link != 0) return false;
    v->link = audio;
    a->link = video;
    return true;  // validate() requires them aligned and of opposite kinds
  });
}

bool Project::unlink(std::uint32_t clip) {
  return apply([&](Timeline& t) {
    Clip* c = clipById(t, clip);
    if (c == nullptr || c->link == 0) return false;
    if (Clip* p = clipById(t, c->link)) p->link = 0;
    c->link = 0;
    return true;
  });
}

bool Project::relinkMedia(std::uint32_t media, std::string path, Ticks duration) {
  return apply([&](Timeline& t) {
    for (Media& m : t.media)
      if (m.id == media && !m.isTitle()) {
        m.path = std::move(path);
        m.duration = duration;  // validate() checks every clip still fits
        return true;
      }
    return false;
  });
}

std::optional<std::uint32_t> Project::addTitle(Title title, Ticks) {
  Media media;
  media.title = std::move(title);
  media.duration = kTitleSourceTicks;
  media.has_video = true;
  return addMedia(std::move(media));
}

bool Project::setTitle(std::uint32_t media, Title title) {
  return apply([&](Timeline& t) {
    for (Media& m : t.media)
      if (m.id == media && m.isTitle()) {
        m.title = std::move(title);
        return true;
      }
    return false;
  });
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
      const Ticks cut = start - clip.start;  // timeline ticks trimmed off the front
      for (Marker& m : clip.markers) m.at -= cut;
      clip.markers.erase(std::remove_if(clip.markers.begin(), clip.markers.end(),
                                        [&](const Marker& m) { return m.at < 0 || m.at > end - start; }),
                         clip.markers.end());
      for (auto& keys : clip.keys) {
        for (Keyframe& key : keys) key.at -= cut;
        keys.erase(std::remove_if(keys.begin(), keys.end(),
                                  [&](const Keyframe& key) { return key.at < 0 || key.at > end - start; }),
                   keys.end());
      }
      clip.in = clip.sourceAt(start);
      clip.out = clip.in + clip.toSource(end - start);
      clip.start = start - from;
      clip.fade_in = std::min(clip.fade_in, clip.duration());
      clip.fade_out = std::min(clip.fade_out, clip.duration() - clip.fade_in);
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
