#include "editor/interchange.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <map>
#include <numeric>
#include <sstream>

namespace wam::editor {
namespace {

using Wide = __int128;

std::string baseName(const std::string& path) {
  const auto slash = path.rfind('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Non-drop timecode at an integer frame rate (the EDL's FCM line says so).
std::string timecode(Ticks t, FrameRate rate) {
  const std::int64_t fps = std::max<std::int64_t>(1, (rate.num + rate.den / 2) / rate.den);
  const std::int64_t frames = std::int64_t((Wide{t} * rate.num + Wide{kTicksPerSecond} * rate.den / 2) /
                                           (Wide{kTicksPerSecond} * rate.den));
  char out[16];
  std::snprintf(out, sizeof out, "%02lld:%02lld:%02lld:%02lld", (long long)(frames / (fps * 3600)),
                (long long)(frames / (fps * 60) % 60), (long long)(frames / fps % 60), (long long)(frames % fps));
  return out;
}

std::optional<Ticks> parseTimecode(std::string_view tc, FrameRate rate) {
  if (tc.size() != 11) return std::nullopt;
  int parts[4];
  for (int i = 0; i < 4; ++i) {
    const char* begin = tc.data() + i * 3;
    if (std::from_chars(begin, begin + 2, parts[i]).ec != std::errc()) return std::nullopt;
  }
  const std::int64_t fps = std::max<std::int64_t>(1, (rate.num + rate.den / 2) / rate.den);
  const std::int64_t frames = ((std::int64_t(parts[0]) * 60 + parts[1]) * 60 + parts[2]) * fps + parts[3];
  return frames * rate.frameTicks();
}

const Track* firstOf(const Timeline& t, TrackKind kind) {
  for (const Track& track : t.tracks)
    if (track.kind == kind) return &track;
  return nullptr;
}

// Seconds as an exact FCPXML rational ("n/ds"), reduced.
std::string rational(Ticks t) {
  if (t == 0) return "0s";
  const std::int64_t g = std::gcd(t, kTicksPerSecond);
  const std::int64_t n = t / g, d = kTicksPerSecond / g;
  return d == 1 ? std::to_string(n) + "s" : std::to_string(n) + "/" + std::to_string(d) + "s";
}

std::optional<Ticks> parseRational(std::string_view v) {
  if (v.empty() || v.back() != 's') return std::nullopt;
  v.remove_suffix(1);
  const auto slash = v.find('/');
  std::int64_t n = 0, d = 1;
  if (std::from_chars(v.data(), v.data() + (slash == std::string_view::npos ? v.size() : slash), n).ec != std::errc())
    return std::nullopt;
  if (slash != std::string_view::npos &&
      (std::from_chars(v.data() + slash + 1, v.data() + v.size(), d).ec != std::errc() || d <= 0))
    return std::nullopt;
  return std::int64_t(Wide{n} * kTicksPerSecond / d);
}

std::string escape(const std::string& text) {
  std::string out;
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string unescape(std::string_view text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '&') {
      out += text[i];
      continue;
    }
    for (const auto& [code, ch] : {std::pair{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}}) {
      const std::string_view c(code);
      if (text.substr(i, c.size()) == c) {
        out += ch;
        i += c.size() - 1;
        break;
      }
    }
  }
  return out;
}

std::string fileUrl(const std::string& path) {
  std::string out = "file://";
  static constexpr char kHex[] = "0123456789ABCDEF";
  for (const unsigned char c : path) {
    if (std::isalnum(c) || std::string_view("/-_.~").find(char(c)) != std::string_view::npos)
      out += char(c);
    else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    }
  }
  return out;
}

std::string fromFileUrl(std::string_view url) {
  if (url.substr(0, 7) == "file://") url.remove_prefix(7);
  std::string out;
  for (std::size_t i = 0; i < url.size(); ++i) {
    if (url[i] == '%' && i + 2 < url.size()) {
      int v = 0;
      if (std::from_chars(url.data() + i + 1, url.data() + i + 3, v, 16).ec == std::errc()) {
        out += char(v);
        i += 2;
        continue;
      }
    }
    out += url[i];
  }
  return out;
}

// One XML element's start tag: name and attributes. Enough for the shape
// toFcpxml writes; anything else is skipped.
struct Tag {
  std::string name;
  std::map<std::string, std::string> attributes;
  bool closing = false;
  bool selfClosing = false;
};

std::vector<Tag> tags(std::string_view xml) {
  std::vector<Tag> out;
  for (std::size_t at = xml.find('<'); at != std::string_view::npos; at = xml.find('<', at + 1)) {
    const std::size_t end = xml.find('>', at);
    if (end == std::string_view::npos) break;
    std::string_view body = xml.substr(at + 1, end - at - 1);
    if (body.empty() || body[0] == '?' || body[0] == '!') continue;
    Tag tag;
    if (body[0] == '/') {
      tag.closing = true;
      body.remove_prefix(1);
    }
    if (!body.empty() && body.back() == '/') {
      tag.selfClosing = true;
      body.remove_suffix(1);
    }
    std::size_t i = body.find_first_of(" \t\n\r");
    tag.name = std::string(body.substr(0, i));
    while (i != std::string_view::npos && i < body.size()) {
      const std::size_t key = body.find_first_not_of(" \t\n\r", i);
      if (key == std::string_view::npos) break;
      const std::size_t eq = body.find('=', key);
      if (eq == std::string_view::npos || eq + 1 >= body.size()) break;
      const char quote = body[eq + 1];
      const std::size_t close = body.find(quote, eq + 2);
      if (close == std::string_view::npos) break;
      tag.attributes[std::string(body.substr(key, eq - key))] = unescape(body.substr(eq + 2, close - eq - 2));
      i = close + 1;
    }
    out.push_back(std::move(tag));
  }
  return out;
}

}  // namespace

std::string toEdl(const Timeline& timeline, const std::string& title) {
  std::ostringstream out;
  out << "TITLE: " << title << "\nFCM: NON-DROP FRAME\n\n";
  int event = 1;
  const auto emit = [&](const Track* track, const char* kind) {
    if (track == nullptr) return;
    for (std::size_t i = 0; i < track->clips.size(); ++i) {
      const Clip& c = track->clips[i];
      const Media* m = timeline.findMedia(c.media);
      if (m == nullptr || m->isTitle()) continue;
      char head[64];
      std::snprintf(head, sizeof head, "%03d  AX       %-5s C        ", event++, kind);
      // A clip a dissolve leads into: a D event from the previous source.
      const Transition* into = i > 0 ? track->transitionAfter(track->clips[i - 1].id) : nullptr;
      if (into != nullptr) {
        char frames[8];
        std::snprintf(frames, sizeof frames, "%03lld", (long long)(into->duration / timeline.rate.frameTicks()));
        std::snprintf(head, sizeof head, "%03d  AX       %-5s D    %s ", event - 1, kind, frames);
      }
      out << head << timecode(c.in, timeline.rate) << ' ' << timecode(c.out, timeline.rate) << ' '
          << timecode(c.start, timeline.rate) << ' ' << timecode(c.end(), timeline.rate) << '\n'
          << "* FROM CLIP NAME: " << baseName(m->path) << "\n\n";
    }
  };
  emit(firstOf(timeline, TrackKind::Video), "V");
  emit(firstOf(timeline, TrackKind::Audio), "A");
  return out.str();
}

std::optional<Timeline> fromEdl(std::string_view text, const Timeline& bin, FrameRate rate, int* missing,
                                std::string* error) {
  Timeline t = emptyTimeline();
  t.rate = rate;
  t.width = bin.width;
  t.height = bin.height;
  t.media = bin.media;
  t.next_id = std::max(t.next_id, bin.next_id);
  int lost = 0;
  struct Event {
    bool audio;
    Ticks in, out, start;
    Ticks dissolve = 0;
  };
  std::optional<Event> pending;
  std::vector<std::pair<Event, std::string>> events;
  std::istringstream lines{std::string(text)};
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("* FROM CLIP NAME:", 0) == 0 && pending) {
      std::string name = line.substr(17);
      name.erase(0, name.find_first_not_of(' '));
      events.emplace_back(*pending, name);
      pending.reset();
      continue;
    }
    std::istringstream f(line);
    std::string number, reel, kind, transition;
    if (!(f >> number >> reel >> kind >> transition) || number.size() != 3 ||
        !std::all_of(number.begin(), number.end(), ::isdigit))
      continue;
    std::string length;
    if (transition == "D") f >> length;
    std::string tc[4];
    if (!(f >> tc[0] >> tc[1] >> tc[2] >> tc[3])) continue;
    Ticks v[4];
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
      const auto parsed = parseTimecode(tc[i], rate);
      ok &= parsed.has_value();
      v[i] = parsed.value_or(0);
    }
    if (!ok || (kind != "V" && kind != "A")) continue;
    pending = Event{kind == "A", v[0], v[1], v[2],
                    transition == "D" ? std::int64_t(std::atoi(length.c_str())) * rate.frameTicks() : 0};
  }
  Project project;
  project.reset(t);
  for (const auto& [e, name] : events) {
    std::optional<std::uint32_t> media;
    for (const Media& m : t.media)
      if (!m.isTitle() && baseName(m.path) == name) media = m.id;
    if (!media) {
      ++lost;
      continue;
    }
    const std::size_t track = e.audio ? 1 : 0;
    const auto id = project.insertClip(track, *media, e.in, e.out, e.start);
    if (!id) {
      ++lost;
      continue;
    }
    if (e.dissolve > 0) {
      const Track& v1 = project.timeline().tracks[0];
      const auto ref = project.timeline().findClip(*id);
      if (ref && ref->index > 0) project.addTransition(v1.clips[ref->index - 1].id, e.dissolve);
    }
  }
  if (missing) *missing = lost;
  if (const std::string why = validate(project.timeline()); !why.empty()) {
    if (error) *error = why;
    return std::nullopt;
  }
  return project.timeline();
}

std::string toFcpxml(const Timeline& timeline, const std::string& title) {
  std::ostringstream x;
  const Ticks frame = timeline.rate.frameTicks();
  x << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE fcpxml>\n<fcpxml version=\"1.10\">\n  <resources>\n"
    << "    <format id=\"r1\" frameDuration=\"" << rational(frame) << "\" width=\"" << timeline.width << "\" height=\""
    << timeline.height << "\"/>\n";
  for (const Media& m : timeline.media) {
    if (m.isTitle()) continue;
    x << "    <asset id=\"a" << m.id << "\" name=\"" << escape(baseName(m.path)) << "\" start=\"0s\" duration=\""
      << rational(m.duration) << "\" hasVideo=\"" << (m.has_video ? 1 : 0) << "\" hasAudio=\"" << (m.has_audio ? 1 : 0)
      << "\" format=\"r1\">\n      <media-rep kind=\"original-media\" src=\"" << escape(fileUrl(m.path)) << "\"/>\n"
      << "    </asset>\n";
  }
  x << "  </resources>\n  <library>\n    <event name=\"" << escape(title) << "\">\n      <project name=\""
    << escape(title) << "\">\n        <sequence format=\"r1\" duration=\"" << rational(timeline.duration())
    << "\">\n          <spine>\n";
  const Track* v1 = firstOf(timeline, TrackKind::Video);
  // Every other track's clips connect to the spine at their own offset:
  // upper video lanes 1, 2..., audio lanes -1, -2...
  std::vector<std::pair<int, const Clip*>> connected;
  int up = 0, down = 0;
  for (const Track& track : timeline.tracks) {
    if (&track == v1) continue;
    const int lane = track.kind == TrackKind::Video ? ++up : -(++down);
    for (const Clip& c : track.clips) connected.emplace_back(lane, &c);
  }
  const auto clipXml = [&](const Clip& c, int lane, const std::string& indent) {
    const Media* m = timeline.findMedia(c.media);
    if (m == nullptr || m->isTitle()) return;
    x << indent << "<asset-clip ref=\"a" << c.media << "\" name=\"" << escape(baseName(m->path)) << "\" offset=\""
      << rational(c.start) << "\" start=\"" << rational(c.in) << "\" duration=\"" << rational(c.duration()) << "\"";
    if (lane != 0) x << " lane=\"" << lane << "\"";
    x << "/>\n";
  };
  Ticks at = 0;
  if (v1 != nullptr)
    for (const Clip& c : v1->clips) {
      if (c.start > at)
        x << "            <gap name=\"Gap\" offset=\"" << rational(at) << "\" duration=\"" << rational(c.start - at)
          << "\"/>\n";
      clipXml(c, 0, "            ");
      at = c.end();
    }
  // Connected clips are written after the spine's items, as siblings with a
  // lane -- a simplification FCP accepts on import as a gap-anchored lane.
  for (const auto& [lane, c] : connected) clipXml(*c, lane, "            ");
  x << "          </spine>\n        </sequence>\n      </project>\n    </event>\n  </library>\n</fcpxml>\n";
  return x.str();
}

std::optional<Timeline> fromFcpxml(std::string_view text, const Timeline& bin, std::string* error) {
  Timeline t = emptyTimeline();
  t.width = bin.width;
  t.height = bin.height;
  t.rate = bin.rate;
  t.media = bin.media;
  t.next_id = std::max(t.next_id, bin.next_id);
  Project project;
  project.reset(t);
  std::map<std::string, std::uint32_t> assets;  // asset id -> media id
  std::string current_asset;
  Media pending;
  bool in_spine = false;
  for (const Tag& tag : tags(text)) {
    if (tag.name == "format" && !tag.closing) {
      if (const auto fd = tag.attributes.find("frameDuration"); fd != tag.attributes.end())
        if (const auto ticks = parseRational(fd->second); ticks && *ticks > 0) {
          Timeline rated = project.timeline();
          rated.rate = {std::int64_t(kTicksPerSecond / std::gcd(*ticks, kTicksPerSecond)), *ticks / std::gcd(*ticks, kTicksPerSecond)};
          if (const auto w = tag.attributes.find("width"); w != tag.attributes.end()) rated.width = std::atoi(w->second.c_str());
          if (const auto h = tag.attributes.find("height"); h != tag.attributes.end()) rated.height = std::atoi(h->second.c_str());
          project.reset(rated);
        }
    } else if (tag.name == "asset" && !tag.closing) {
      current_asset = tag.attributes.count("id") ? tag.attributes.at("id") : "";
      pending = Media{};
      pending.duration = parseRational(tag.attributes.count("duration") ? tag.attributes.at("duration") : "").value_or(0);
      pending.has_video = tag.attributes.count("hasVideo") && tag.attributes.at("hasVideo") == "1";
      pending.has_audio = tag.attributes.count("hasAudio") && tag.attributes.at("hasAudio") == "1";
    } else if (tag.name == "media-rep" && !current_asset.empty() && tag.attributes.count("src")) {
      const std::string path = fromFileUrl(tag.attributes.at("src"));
      std::optional<std::uint32_t> id;
      for (const Media& m : project.timeline().media)
        if (m.path == path) id = m.id;
      if (!id) {
        pending.path = path;
        id = project.addMedia(pending);
      }
      if (id) assets[current_asset] = *id;
      current_asset.clear();
    } else if (tag.name == "spine") {
      in_spine = !tag.closing;
    } else if (tag.name == "asset-clip" && in_spine && !tag.closing) {
      const auto ref = assets.find(tag.attributes.count("ref") ? tag.attributes.at("ref") : "");
      const auto offset = parseRational(tag.attributes.count("offset") ? tag.attributes.at("offset") : "");
      const auto start = parseRational(tag.attributes.count("start") ? tag.attributes.at("start") : "0s");
      const auto duration = parseRational(tag.attributes.count("duration") ? tag.attributes.at("duration") : "");
      if (ref == assets.end() || !offset || !start || !duration) continue;
      const int lane = tag.attributes.count("lane") ? std::atoi(tag.attributes.at("lane").c_str()) : 0;
      // Lanes to tracks: 0 is V1, n > 0 the n-th video track above it,
      // n < 0 the |n|-th audio track; missing tracks are added.
      const TrackKind kind = lane >= 0 ? TrackKind::Video : TrackKind::Audio;
      const std::size_t wanted = std::size_t(lane >= 0 ? lane : -lane - 1);
      std::vector<std::size_t> of_kind;
      for (std::size_t i = 0; i < project.timeline().tracks.size(); ++i)
        if (project.timeline().tracks[i].kind == kind) of_kind.push_back(i);
      while (of_kind.size() <= wanted) {
        const auto added = project.addTrack(kind);
        if (!added) break;
        of_kind.clear();
        for (std::size_t i = 0; i < project.timeline().tracks.size(); ++i)
          if (project.timeline().tracks[i].kind == kind) of_kind.push_back(i);
      }
      if (of_kind.size() <= wanted) continue;
      project.insertClip(of_kind[wanted], ref->second, *start, *start + *duration, *offset);
    }
  }
  if (const std::string why = validate(project.timeline()); !why.empty()) {
    if (error) *error = why;
    return std::nullopt;
  }
  return project.timeline();
}

}  // namespace wam::editor
