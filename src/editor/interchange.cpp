#include "editor/interchange.hpp"

#include "editor/export_plan.hpp"  // keyedAt

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <sstream>
#include <tuple>

namespace wam::editor {
namespace {

using Wide = __int128;

// ---------------------------------------------------------------------------
// The dropped list: one line per kind of thing, with a count and the
// distinct details ("3 clip(s) with effects (colour, crop)").
class Notes {
 public:
  void add(const std::string& what, const std::string& detail = {}, int n = 1) {
    auto it = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.what == what; });
    if (it == entries_.end()) it = entries_.insert(entries_.end(), Entry{what, {}, 0});
    it->count += n;
    if (!detail.empty() && std::find(it->details.begin(), it->details.end(), detail) == it->details.end())
      it->details.push_back(detail);
  }
  void add(const std::string& what, const std::vector<std::string>& details) {
    add(what, details.empty() ? std::string() : details[0]);
    for (std::size_t i = 1; i < details.size(); ++i) add(what, details[i], 0);
  }
  void into(Dropped* out) const {
    if (out == nullptr) return;
    out->clear();
    for (const Entry& e : entries_) {
      std::string line = std::to_string(e.count) + ' ' + e.what;
      if (!e.details.empty()) {
        line += " (";
        for (std::size_t i = 0; i < e.details.size() && i < 8; ++i) line += (i ? ", " : "") + e.details[i];
        line += e.details.size() > 8 ? ", ...)" : ")";
      }
      out->push_back(std::move(line));
    }
  }

 private:
  struct Entry {
    std::string what;
    std::vector<std::string> details;
    int count;
  };
  std::vector<Entry> entries_;
};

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

// n / d rounded to nearest (half away from zero); d != 0.
std::int64_t roundDiv(Wide n, Wide d) {
  if (d < 0) n = -n, d = -d;
  return std::int64_t(n >= 0 ? (n + d / 2) / d : -((-n + d / 2) / d));
}

// Seconds as an exact FCPXML rational ("n/ds"), reduced. The denominator
// divides kTicksPerSecond, so it fits FCPXML's 32 bits.
std::string rational(Ticks t) {
  if (t == 0) return "0s";
  const std::int64_t g = std::gcd(t, kTicksPerSecond);
  const std::int64_t n = t / g, d = kTicksPerSecond / g;
  return d == 1 ? std::to_string(n) + "s" : std::to_string(n) + "/" + std::to_string(d) + "s";
}

// To the nearest tick (every common frame and sample duration is exact).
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
  const Wide ticks = Wide{n} * kTicksPerSecond;
  if (ticks / d > kMaximumTicks || ticks / d < -kMaximumTicks) return std::nullopt;
  return roundDiv(ticks, d);
}

// A fixed-point decimal: n / 10^places, trailing zeros dropped. Integer
// arithmetic only, so no locale can turn the point into a comma.
std::string fixed(std::int64_t n, int places) {
  std::uint64_t p = 1;
  for (int i = 0; i < places; ++i) p *= 10;
  const std::uint64_t u = n < 0 ? 0 - std::uint64_t(n) : std::uint64_t(n);
  std::string s = (n < 0 ? "-" : "") + std::to_string(u / p);
  if (const std::uint64_t f = u % p) {
    std::string digits = std::to_string(f);
    digits.insert(0, std::size_t(places) - digits.size(), '0');
    while (digits.back() == '0') digits.pop_back();
    s += '.' + digits;
  }
  return s;
}

// The decimal numbers at the start of a space-separated value ("0.5",
// "-12.5 3", "-6dB"), parsed by hand for the same reason.
std::vector<double> numbers(std::string_view v) {
  std::vector<double> out;
  std::size_t i = 0;
  while (i < v.size()) {
    while (i < v.size() && (v[i] == ' ' || v[i] == ',' || v[i] == '\t')) ++i;
    if (i == v.size()) break;
    double sign = 1, value = 0, scale = 1;
    if (v[i] == '-' || v[i] == '+') sign = v[i++] == '-' ? -1 : 1;
    bool digits = false, point = false;
    for (; i < v.size(); ++i) {
      if (v[i] >= '0' && v[i] <= '9') {
        digits = true;
        if (point) value += (v[i] - '0') * (scale /= 10);
        else value = value * 10 + (v[i] - '0');
      } else if (v[i] == '.' && !point) {
        point = true;
      } else {
        break;
      }
    }
    if (!digits) break;
    out.push_back(sign * value);
    if (i < v.size() && v[i] != ' ' && v[i] != ',' && v[i] != '\t') break;  // a unit ("dB")
  }
  return out;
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

void utf8(std::string& out, std::uint32_t c) {
  if (c < 0x80) out += char(c);
  else if (c < 0x800) out += char(0xc0 | c >> 6), out += char(0x80 | (c & 63));
  else if (c < 0x10000) out += char(0xe0 | c >> 12), out += char(0x80 | (c >> 6 & 63)), out += char(0x80 | (c & 63));
  else if (c < 0x110000)
    out += char(0xf0 | c >> 18), out += char(0x80 | (c >> 12 & 63)), out += char(0x80 | (c >> 6 & 63)),
        out += char(0x80 | (c & 63));
}

std::string unescape(std::string_view text) {
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '&') {
      out += text[i];
      continue;
    }
    bool matched = false;
    for (const auto& [code, ch] : {std::pair{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}}) {
      const std::string_view c(code);
      if (text.substr(i, c.size()) == c) {
        out += ch;
        i += c.size() - 1;
        matched = true;
        break;
      }
    }
    // Numeric references: &#10; &#x2014;
    if (!matched && text.substr(i, 2) == "&#") {
      const std::size_t semi = text.find(';', i);
      const bool hex = i + 2 < text.size() && (text[i + 2] == 'x' || text[i + 2] == 'X');
      std::uint32_t c = 0;
      const char* begin = text.data() + i + (hex ? 3 : 2);
      if (semi != std::string_view::npos && semi - i < 12 &&
          std::from_chars(begin, text.data() + semi, c, hex ? 16 : 10).ptr == text.data() + semi && c != 0) {
        utf8(out, c);
        i = semi;
        matched = true;
      }
    }
    if (!matched) out += '&';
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
  if (url.substr(0, 9) == "localhost") url.remove_prefix(9);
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

// One XML tag: name, attributes, and the character data after it up to the
// next tag. Enough for FCPXML (no CDATA or mixed-content subtleties).
struct Tag {
  std::string name;
  std::map<std::string, std::string> attributes;
  std::string text;
  bool closing = false;
  bool selfClosing = false;
  [[nodiscard]] std::string get(const std::string& key, const std::string& fallback = {}) const {
    const auto it = attributes.find(key);
    return it == attributes.end() ? fallback : it->second;
  }
  [[nodiscard]] bool has(const std::string& key) const { return attributes.count(key) != 0; }
};

std::vector<Tag> tags(std::string_view xml) {
  std::vector<Tag> out;
  for (std::size_t at = xml.find('<'); at != std::string_view::npos; at = xml.find('<', at + 1)) {
    if (xml.substr(at, 4) == "<!--") {
      const std::size_t close = xml.find("-->", at + 4);
      if (close == std::string_view::npos) break;
      at = close + 2;
      continue;
    }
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
    const std::size_t next = xml.find('<', end);
    tag.text = unescape(xml.substr(end + 1, (next == std::string_view::npos ? xml.size() : next) - end - 1));
    out.push_back(std::move(tag));
  }
  return out;
}

bool blank(const std::string& s) { return s.find_first_not_of(" \t\r\n") == std::string::npos; }

std::vector<std::string> effectKinds(const ClipEffects& fx) {
  std::vector<std::string> out;
  if (fx.colour()) out.emplace_back("colour");
  if (fx.crop_l || fx.crop_t || fx.crop_r || fx.crop_b) out.emplace_back("crop");
  if (fx.rotation_cdeg) out.emplace_back("rotation");
  if (fx.flip_h || fx.flip_v) out.emplace_back("flip");
  return out;
}

constexpr const char* kKeyParamNames[kKeyParams] = {"opacity", "position x", "position y", "scale", "gain"};

std::string trackName(const Timeline& t, const Track& track) {
  int n = 0;
  for (const Track& other : t.tracks) {
    if (other.kind == track.kind) ++n;
    if (&other == &track) break;
  }
  return (track.kind == TrackKind::Video ? "V" : "A") + std::to_string(n);
}

// What neither format says about a clip it does write.
void clipNotes(Notes& notes, const Clip& c) {
  if (c.effects.any()) notes.add("clip(s) with effects", effectKinds(c.effects));
  if (!c.markers.empty()) notes.add("clip marker(s)", "", int(c.markers.size()));
  if (c.label != 0) notes.add("clip colour label(s)");
}

// Links are not written; a picture and a sound of one source that line up
// exactly are linked on the way in, which restores every link the editor
// can make. KNOWN CEILING: a map over all sound clips, O(n log n).
void linkAligned(Timeline& t) {
  std::map<std::tuple<std::uint32_t, Ticks, Ticks, Ticks, std::int32_t>, Clip*> sounds;
  for (Track& track : t.tracks)
    if (track.kind == TrackKind::Audio)
      for (Clip& c : track.clips)
        if (c.link == 0) sounds.emplace(std::tuple{c.media, c.start, c.in, c.out, c.speed}, &c);
  for (Track& track : t.tracks)
    if (track.kind == TrackKind::Video)
      for (Clip& c : track.clips) {
        const auto it = sounds.find(std::tuple{c.media, c.start, c.in, c.out, c.speed});
        if (c.link != 0 || it == sounds.end()) continue;
        c.link = it->second->id;
        it->second->link = c.id;
        sounds.erase(it);
      }
}

}  // namespace

// ---------------------------------------------------------------------------
// EDL
// ---------------------------------------------------------------------------

std::string toEdl(const Timeline& timeline, const std::string& title, Dropped* dropped) {
  Notes notes;
  std::ostringstream out;
  out << "TITLE: " << title << "\nFCM: NON-DROP FRAME\n\n";
  int event = 1;
  const Track* v1 = firstOf(timeline, TrackKind::Video);
  const Track* a1 = firstOf(timeline, TrackKind::Audio);
  const auto emit = [&](const Track* track, const char* kind) {
    if (track == nullptr) return;
    for (std::size_t i = 0; i < track->clips.size(); ++i) {
      const Clip& c = track->clips[i];
      const Media* m = timeline.findMedia(c.media);
      if (m == nullptr) continue;
      if (m->isTitle()) {
        notes.add("title(s)");
        continue;
      }
      clipNotes(notes, c);
      if (c.speed != kSpeedUnity) notes.add("retimed clip(s), written as their source range");
      std::vector<std::string> keyed;
      for (std::size_t k = 0; k < kKeyParams; ++k)
        if (!c.keys[k].empty()) keyed.emplace_back(kKeyParamNames[k]);
      if (!keyed.empty()) notes.add("clip(s) with keyframes", keyed);
      if (c.gain_cdb != 0 || c.fade_in != 0 || c.fade_out != 0) notes.add("clip(s) with gain or fades");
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
  emit(v1, "V");
  emit(a1, "A");
  for (const Track& track : timeline.tracks)
    if (&track != v1 && &track != a1 && !track.clips.empty())
      notes.add("clip(s) on tracks other than V1 and A1", trackName(timeline, track), int(track.clips.size()));
  if (!timeline.markers.empty()) notes.add("timeline marker(s)", "", int(timeline.markers.size()));
  notes.into(dropped);
  return out.str();
}

std::optional<Timeline> fromEdl(std::string_view text, const Timeline& bin, FrameRate rate, Dropped* dropped,
                                std::string* error) {
  Notes notes;
  Timeline t = emptyTimeline();
  t.rate = rate;
  t.width = bin.width;
  t.height = bin.height;
  t.media = bin.media;
  t.next_id = std::max(t.next_id, bin.next_id);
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
    if (line.rfind("M2 ", 0) == 0) {
      notes.add("speed change(s) (M2 lines)");
      continue;
    }
    if (line.rfind("*", 0) == 0) {
      if (line.find("EFFECT") != std::string::npos) notes.add("effect(s) named in comments");
      continue;
    }
    // NNN REEL KIND TRANSITION [LENGTH] SRC-IN SRC-OUT REC-IN REC-OUT
    std::istringstream f(line);
    std::vector<std::string> field;
    for (std::string s; f >> s;) field.push_back(s);
    if (field.size() < 8 || field[0].size() < 3 || field[0].size() > 6 ||
        !std::all_of(field[0].begin(), field[0].end(), ::isdigit))
      continue;
    if (pending) notes.add("event(s) with no FROM CLIP NAME");
    pending.reset();
    const std::string& kind = field[2];
    const std::string& transition = field[3];
    Ticks v[4];
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
      const auto parsed = parseTimecode(field[field.size() - 4 + std::size_t(i)], rate);
      ok &= parsed.has_value();
      v[i] = parsed.value_or(0);
    }
    if (!ok) {
      notes.add("event(s) with unreadable timecode");
      continue;
    }
    if (kind != "V" && kind != "A") {
      notes.add("event(s) on channels other than V and A", kind);
      continue;
    }
    Ticks dissolve = 0;
    if (transition == "D" && field.size() >= 9) {
      if (kind == "A") notes.add("sound dissolve(s), read as cuts");
      else dissolve = std::int64_t(std::atoi(field[4].c_str())) * rate.frameTicks();
    } else if (transition != "C") {
      notes.add("wipe or key transition(s), read as cuts", transition);
    }
    pending = Event{kind == "A", v[0], v[1], v[2], dissolve};
  }
  if (pending) notes.add("event(s) with no FROM CLIP NAME");
  Project project;
  project.reset(t);
  for (const auto& [e, name] : events) {
    std::optional<std::uint32_t> media;
    for (const Media& m : t.media)
      if (!m.isTitle() && baseName(m.path) == name) media = m.id;
    if (!media) {
      notes.add("event(s) with no matching source", name);
      continue;
    }
    const std::size_t track = e.audio ? 1 : 0;
    const auto id = project.insertClip(track, *media, e.in, e.out, e.start);
    if (!id) {
      notes.add("event(s) outside their source or without its kind of stream", name);
      continue;
    }
    if (e.dissolve > 0) {
      const Track& v1 = project.timeline().tracks[0];
      const auto ref = project.timeline().findClip(*id);
      if (ref && ref->index > 0 && !project.addTransition(v1.clips[ref->index - 1].id, e.dissolve))
        notes.add("dissolve(s) without handles, read as cuts");
    }
  }
  Timeline result = project.timeline();
  linkAligned(result);
  notes.into(dropped);
  if (const std::string why = validate(result); !why.empty()) {
    if (error) *error = why;
    return std::nullopt;
  }
  return result;
}

// ---------------------------------------------------------------------------
// FCPXML
// ---------------------------------------------------------------------------

namespace {

constexpr const char* kBasicTitleUid =
    ".../Titles.localized/Bumper:Opener.localized/Basic Title.localized/Basic Title.moti";

// The model's centre offset (1/10000 of the frame's width / height, +y
// down) as FCPXML position: percent of the frame HEIGHT on both axes, +y up
// (the DTD's animation example: "-5 10" is 5 % of the height left, 10 %
// up). x is written to 6 decimals, which rounds back to the same 1/10000
// for any frame aspect up to 1:500.
std::string fcpPosition(const Timeline& t, std::int32_t x, std::int32_t y) {
  return fixed(roundDiv(Wide{x} * t.width * 1'000'000, Wide{100} * t.height), 6) + ' ' + fixed(-std::int64_t{y}, 2);
}
std::int32_t posXFrom(const Timeline& t, double x) { return std::int32_t(std::llround(x * 100 * t.height / t.width)); }
std::int32_t posYFrom(double y) { return std::int32_t(std::llround(-y * 100)); }

std::string colour(std::uint32_t rgba) {
  std::string out;
  for (int shift = 24; shift >= 0; shift -= 8)
    out += (shift == 24 ? "" : " ") + fixed(roundDiv(Wide((rgba >> shift) & 0xff) * 1'000'000, 255), 6);
  return out;
}

}  // namespace

std::string toFcpxml(const Timeline& timeline, const std::string& title, Dropped* dropped) {
  Notes notes;
  std::ostringstream x;
  const Ticks frame = timeline.rate.frameTicks();
  bool titles = false;
  for (const Track& track : timeline.tracks)
    for (const Clip& c : track.clips)
      if (const Media* m = timeline.findMedia(c.media); m != nullptr && m->isTitle()) titles = true;
  x << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE fcpxml>\n<fcpxml version=\"1.10\">\n  <resources>\n"
    << "    <format id=\"r1\" frameDuration=\"" << rational(frame) << "\" width=\"" << timeline.width << "\" height=\""
    << timeline.height << "\"/>\n";
  if (titles) x << "    <effect id=\"e1\" name=\"Basic Title\" uid=\"" << kBasicTitleUid << "\"/>\n";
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

  // A keyframed parameter: its fades and keys, at the clip's local time.
  using Key = std::tuple<Ticks, std::string, bool>;
  const auto param = [&](std::ostringstream& o, const std::string& ind, const char* name, Ticks local, Ticks fade_in,
                         Ticks fade_out, const std::vector<Key>& keys) {
    o << ind << "<param name=\"" << name << "\">\n";
    if (fade_in > 0) o << ind << "  <fadeIn type=\"linear\" duration=\"" << rational(fade_in) << "\"/>\n";
    if (fade_out > 0) o << ind << "  <fadeOut type=\"linear\" duration=\"" << rational(fade_out) << "\"/>\n";
    if (!keys.empty()) {
      o << ind << "  <keyframeAnimation>\n";
      for (const auto& [at, value, ease] : keys)
        o << ind << "    <keyframe time=\"" << rational(local + at) << "\" value=\"" << value << "\" interp=\""
          << (ease ? "ease" : "linear") << "\" curve=\"linear\"/>\n";
      o << ind << "  </keyframeAnimation>\n";
    }
    o << ind << "</param>\n";
  };
  const auto keysOf = [](const Clip& c, KeyParam p, auto&& format) {
    std::vector<Key> out;
    for (const Keyframe& k : c.keys[std::size_t(p)]) out.emplace_back(k.at, format(k.value), k.ease);
    return out;
  };
  const auto scaleText = [](std::int32_t s) { return fixed(s, 4) + ' ' + fixed(s, 4); };

  // Everything inside a clip's element but its anchored clips, in DTD order.
  const auto inner = [&](const Clip& c, const Media& m, const std::string& ind) {
    std::ostringstream o;
    const Ticks local = c.in;  // the clip's local time at its first frame
    if (m.isTitle()) {
      const Title& look = *m.title;
      if (look.place != TitlePlace::Middle)
        o << ind << "<param name=\"Position\" value=\"0 "
          << (look.place == TitlePlace::Top ? 1 : -1) * roundDiv(timeline.height, 3) << "\"/>\n";
      o << ind << "<text><text-style ref=\"ts" << c.id << "\">" << escape(look.text) << "</text-style></text>\n"
        << ind << "<text-style-def id=\"ts" << c.id << "\"><text-style";
      if (!look.font.empty()) o << " font=\"" << escape(look.font) << "\"";
      o << " fontSize=\"" << look.size << "\" fontColor=\"" << colour(look.rgba) << "\" alignment=\""
        << (look.align == TitleAlign::Left ? "left" : look.align == TitleAlign::Right ? "right" : "center")
        << "\"/></text-style-def>\n";
      if (c.speed != kSpeedUnity) notes.add("retimed title(s), written at normal speed");
    } else if (c.speed != kSpeedUnity) {
      // Local time = source time at the in point, then speed/64 of source
      // per tick: two points 64k ticks apart, both on whole ticks (so every
      // denominator stays within FCPXML's 32 bits), the second past the
      // clip's end.
      const Ticks k = (c.duration() + kSpeedUnity - 1) / kSpeedUnity;
      o << ind << "<timeMap>\n"
        << ind << "  <timept time=\"" << rational(c.in) << "\" value=\"" << rational(c.in) << "\" interp=\"linear\"/>\n"
        << ind << "  <timept time=\"" << rational(c.in + kSpeedUnity * k) << "\" value=\""
        << rational(c.in + Ticks{c.speed} * k) << "\" interp=\"linear\"/>\n"
        << ind << "</timeMap>\n";
    }
    const auto& kx = c.keys[std::size_t(KeyParam::PosX)];
    const auto& ky = c.keys[std::size_t(KeyParam::PosY)];
    const auto& ks = c.keys[std::size_t(KeyParam::Scale)];
    if (c.pos_x != 0 || c.pos_y != 0 || c.scale != kPlacementUnity || !kx.empty() || !ky.empty() || !ks.empty()) {
      o << ind << "<adjust-transform position=\"" << fcpPosition(timeline, c.pos_x, c.pos_y) << "\" scale=\""
        << scaleText(c.scale) << '"';
      if (kx.empty() && ky.empty() && ks.empty()) {
        o << "/>\n";
      } else {
        o << ">\n";
        if (!kx.empty() || !ky.empty()) {
          // FCPXML's position is one 2-D parameter: keys at the union of
          // the X and Y times, the other coordinate sampled where it has no
          // key of its own.
          std::vector<Ticks> times;
          for (const auto* list : {&kx, &ky})
            for (const Keyframe& k : *list) times.push_back(k.at);
          std::sort(times.begin(), times.end());
          times.erase(std::unique(times.begin(), times.end()), times.end());
          std::vector<Key> keys;
          for (const Ticks at : times) {
            const auto find = [at](const std::vector<Keyframe>& list) {
              const auto it = std::find_if(list.begin(), list.end(), [at](const Keyframe& k) { return k.at == at; });
              return it == list.end() ? nullptr : &*it;
            };
            const Keyframe* fx = find(kx);
            const Keyframe* fy = find(ky);
            const auto px = fx ? fx->value : std::int32_t(std::lround(keyedAt(c, KeyParam::PosX, at)));
            const auto py = fy ? fy->value : std::int32_t(std::lround(keyedAt(c, KeyParam::PosY, at)));
            keys.emplace_back(at, fcpPosition(timeline, px, py), (fx && fx->ease) || (fy && fy->ease));
          }
          param(o, ind + "  ", "position", local, 0, 0, keys);
        }
        if (!ks.empty()) param(o, ind + "  ", "scale", local, 0, 0, keysOf(c, KeyParam::Scale, scaleText));
        o << ind << "</adjust-transform>\n";
      }
    }
    const auto& ko = c.keys[std::size_t(KeyParam::Opacity)];
    const bool titleFades = m.isTitle() && (c.fade_in > 0 || c.fade_out > 0);
    if (c.opacity != kPlacementUnity || !ko.empty() || titleFades) {
      o << ind << "<adjust-blend amount=\"" << fixed(c.opacity, 4) << '"';
      if (ko.empty() && !titleFades) {
        o << "/>\n";
      } else {
        o << ">\n";
        param(o, ind + "  ", "amount", local, m.isTitle() ? c.fade_in : 0, m.isTitle() ? c.fade_out : 0,
              keysOf(c, KeyParam::Opacity, [](std::int32_t v) { return fixed(v, 4); }));
        o << ind << "</adjust-blend>\n";
      }
    }
    const auto& kg = c.keys[std::size_t(KeyParam::Gain)];
    if (!m.isTitle() && (c.gain_cdb != 0 || c.fade_in > 0 || c.fade_out > 0 || !kg.empty())) {
      o << ind << "<adjust-volume amount=\"" << fixed(c.gain_cdb, 2) << "dB\"";
      if (kg.empty() && c.fade_in == 0 && c.fade_out == 0) {
        o << "/>\n";
      } else {
        o << ">\n";
        param(o, ind + "  ", "amount", local, c.fade_in, c.fade_out,
              keysOf(c, KeyParam::Gain, [](std::int32_t v) { return fixed(v, 2) + "dB"; }));
        o << ind << "</adjust-volume>\n";
      }
    }
    return o.str();
  };

  // V1 as the spine (gaps between its clips, and one after them to the
  // timeline's end); every other track's clips anchored to the spine item
  // under their start, at that item's local time: upper video lanes 1,
  // 2..., audio lanes -1, -2...
  struct Anchored {
    int lane;
    const Clip* clip;
    TrackKind kind;
  };
  struct Item {
    Ticks offset, end;
    const Clip* clip;  // nullptr: a gap
    std::vector<Anchored> anchored;
  };
  const Track* v1 = firstOf(timeline, TrackKind::Video);
  std::vector<Item> spine;
  Ticks at = 0;
  if (v1 != nullptr) {
    for (const Clip& c : v1->clips) {
      if (c.start > at) spine.push_back({at, c.start, nullptr, {}});
      spine.push_back({c.start, c.end(), &c, {}});
      at = c.end();
    }
  }
  for (const Track& track : timeline.tracks)
    if (!track.transitions.empty()) notes.add("dissolve(s), written as cuts", "", int(track.transitions.size()));
  if (timeline.duration() > at) spine.push_back({at, timeline.duration(), nullptr, {}});
  int up = 0, down = 0;
  for (const Track& track : timeline.tracks) {
    if (&track == v1) continue;
    const int lane = track.kind == TrackKind::Video ? ++up : -(++down);
    for (const Clip& c : track.clips) {
      auto it = std::upper_bound(spine.begin(), spine.end(), c.start, [](Ticks t, const Item& i) { return t < i.offset; });
      if (it != spine.begin()) (it - 1)->anchored.push_back({lane, &c, track.kind});
    }
  }
  const auto element = [&](const Clip& c, TrackKind kind, int lane, Ticks offset, const std::string& ind,
                           const std::vector<Anchored>& children, Ticks parentStart, Ticks parentOffset,
                           const auto& self) -> void {
    const Media* m = timeline.findMedia(c.media);
    if (m == nullptr) return;
    clipNotes(notes, c);
    const char* name = m->isTitle() ? "title" : "asset-clip";
    if (m->isTitle()) {
      const std::string& text = m->title->text;
      x << ind << "<title ref=\"e1\" name=\"" << escape(text.substr(0, text.find('\n'))) << '"';
    } else {
      x << ind << "<asset-clip ref=\"a" << c.media << "\" name=\"" << escape(baseName(m->path)) << '"';
    }
    if (lane != 0) x << " lane=\"" << lane << "\"";
    x << " offset=\"" << rational(offset) << "\" start=\"" << rational(c.in) << "\" duration=\""
      << rational(c.duration()) << "\"";
    if (!m->isTitle() && m->has_video && m->has_audio)
      x << " srcEnable=\"" << (kind == TrackKind::Video ? "video" : "audio") << "\"";
    const std::string body = inner(c, *m, ind + "  ");
    if (body.empty() && children.empty()) {
      x << "/>\n";
      return;
    }
    x << ">\n" << body;
    for (const Anchored& a : children)
      self(*a.clip, a.kind, a.lane, parentStart + (a.clip->start - parentOffset), ind + "  ", {}, 0, 0, self);
    x << ind << "</" << name << ">\n";
  };
  const std::string ind = "            ";
  for (const Item& item : spine) {
    if (item.clip != nullptr) {
      element(*item.clip, TrackKind::Video, 0, item.offset, ind, item.anchored, item.clip->in, item.offset, element);
      continue;
    }
    x << ind << "<gap name=\"Gap\" offset=\"" << rational(item.offset) << "\" duration=\""
      << rational(item.end - item.offset) << "\"";
    if (item.anchored.empty()) {
      x << "/>\n";
      continue;
    }
    x << ">\n";
    for (const Anchored& a : item.anchored)
      element(*a.clip, a.kind, a.lane, a.clip->start - item.offset, ind + "  ", {}, 0, 0, element);
    x << ind << "</gap>\n";
  }
  x << "          </spine>\n        </sequence>\n      </project>\n    </event>\n  </library>\n</fcpxml>\n";
  if (!timeline.markers.empty()) notes.add("timeline marker(s)", "", int(timeline.markers.size()));
  notes.into(dropped);
  return x.str();
}

namespace {

// One asset-clip or title as read, before it becomes a Clip.
struct RawKey {
  Ticks time;
  std::vector<double> value;
  bool ease;
};
struct RawClip {
  bool title = false;
  int lane = 0;
  bool sound = false;  // goes to an audio track
  Ticks offset = 0;    // timeline time of its first frame
  Ticks start = 0;     // local time of its first frame
  std::optional<Ticks> duration;
  std::uint32_t media = 0;
  Ticks asset_start = 0;
  std::vector<std::pair<Ticks, Ticks>> timepts;
  std::vector<double> position{0, 0}, scale{1, 1};
  double opacity = 1, gain_db = 0;
  std::vector<RawKey> pos_keys, scale_keys, opacity_keys, gain_keys;
  Ticks fade_in = 0, fade_out = 0;
  std::string effect, text, style_ref;
  std::map<std::string, std::map<std::string, std::string>> styles;
  std::optional<double> place_y;
};

}  // namespace

std::optional<Timeline> fromFcpxml(std::string_view text, const Timeline& bin, Dropped* dropped, std::string* error) {
  Notes notes;
  Timeline t = emptyTimeline();
  t.width = bin.width;
  t.height = bin.height;
  t.rate = bin.rate;
  t.media = bin.media;
  t.next_id = std::max(t.next_id, bin.next_id);

  struct Format {
    Ticks frame = 0;
    int width = 0, height = 0;
  };
  std::map<std::string, Format> formats;
  std::string first_format;
  std::map<std::string, std::string> effects;  // id -> name and uid
  struct Asset {
    std::uint32_t media = 0;
    Ticks start = 0;
    bool video = false, audio = false;
  };
  std::map<std::string, Asset> assets;
  std::string asset_id;
  Media pending;
  Ticks asset_start = 0;
  bool asset_resolved = false;

  std::vector<RawClip> raws;
  struct Frame {
    std::string name;
    int raw = -1;        // an asset-clip or title
    bool story = false;  // a spine, gap, asset-clip or title: has a local time
    bool spine = false;
    Ticks offset = 0, start = 0, cursor = 0;
    int lane = 0;
    std::string param;  // a param's name, a text-style-def's id
  };
  std::vector<Frame> stack;
  int skipping = 0;  // open elements inside a subtree being skipped
  bool sequence_seen = false;
  Ticks sequence_start = 0;

  const auto nearestRaw = [&]() -> RawClip* {
    for (auto it = stack.rbegin(); it != stack.rend(); ++it)
      if (it->raw >= 0) return &raws[std::size_t(it->raw)];
      else if (it->story) return nullptr;
    return nullptr;
  };
  const auto parentName = [&]() { return stack.empty() ? std::string() : stack.back().name; };
  const auto time = [](const Tag& tag, const char* key) { return parseRational(tag.get(key)); };

  for (const Tag& tag : tags(text)) {
    if (skipping > 0) {
      if (tag.closing) --skipping;
      else if (!tag.selfClosing) ++skipping;
      continue;
    }
    if (tag.closing) {
      while (!stack.empty()) {
        const std::string name = stack.back().name;
        stack.pop_back();
        if (name == tag.name) break;
      }
      if (tag.name == "asset") asset_id.clear();
      // Character data between text runs.
      if (!stack.empty() && stack.back().name == "text" && !blank(tag.text))
        if (RawClip* r = nearestRaw()) r->text += tag.text;
      continue;
    }
    const std::string& n = tag.name;
    Frame frame{n};
    const auto skip = [&](const std::string& what, const std::string& detail = {}) {
      if (!what.empty()) notes.add(what, detail);
      if (!tag.selfClosing) skipping = 1;
    };
    if (n == "fcpxml" || n == "resources" || n == "library" || n == "event" || n == "project" ||
        n == "import-options" || n == "option" || n == "metadata" || n == "md" || n == "array" || n == "string" ||
        n == "note" || n == "bookmark" || n == "keyword" || n == "rating" || n == "audio-channel-source" ||
        n == "audio-role-source" || n == "conform-rate" || n == "reserved" || n == "data" || n == "locator" ||
        n == "keyword-collection" || n == "keyframeAnimation" || n == "analysis-marker") {
      // Structure and metadata: nothing to carry.
    } else if (n == "smart-collection" || n == "collection-folder") {
      skip("");
      continue;
    } else if (n == "format") {
      Format f;
      f.frame = parseRational(tag.get("frameDuration")).value_or(0);
      f.width = std::atoi(tag.get("width").c_str());
      f.height = std::atoi(tag.get("height").c_str());
      formats[tag.get("id")] = f;
      if (first_format.empty()) first_format = tag.get("id");
    } else if (n == "effect") {
      effects[tag.get("id")] = tag.get("name") + ' ' + tag.get("uid");
    } else if (n == "asset") {
      asset_id = tag.get("id");
      pending = Media{};
      pending.duration = parseRational(tag.get("duration")).value_or(0);
      pending.has_video = tag.get("hasVideo") == "1";
      pending.has_audio = tag.get("hasAudio") == "1";
      asset_start = parseRational(tag.get("start", "0s")).value_or(0);
      asset_resolved = false;
    } else if (n == "media-rep") {
      if (!asset_id.empty() && !asset_resolved && tag.get("kind", "original-media") == "original-media") {
        asset_resolved = true;
        const std::string path = fromFileUrl(tag.get("src"));
        std::optional<std::uint32_t> id;
        for (const Media& m : t.media)
          if (!m.isTitle() && m.path == path) id = m.id;
        if (!id && (path.empty() || path.front() != '/' || path.size() > kMaximumPathBytes)) {
          notes.add("source(s) that are not local files", baseName(path));
        } else if (!id && (pending.duration <= 0 || pending.duration > kMaximumTicks ||
                           (!pending.has_video && !pending.has_audio))) {
          notes.add("source(s) with no duration or streams", baseName(path));
        } else if (!id && t.media.size() >= kMaximumMedia) {
          notes.add("source(s) over the bin's limit", baseName(path));
        } else if (!id) {
          pending.path = path;
          pending.id = t.next_id++;
          t.media.push_back(pending);
          id = pending.id;
        }
        if (id) {
          const Media& m = *std::find_if(t.media.begin(), t.media.end(), [&](const Media& e) { return e.id == *id; });
          assets[asset_id] = Asset{*id, asset_start, m.has_video, m.has_audio};
        }
      }
    } else if (n == "sequence") {
      if (sequence_seen) {
        skip("further project(s) in the file, not read");
        continue;
      }
      sequence_seen = true;
      sequence_start = time(tag, "tcStart").value_or(0);
      const auto f = formats.find(tag.has("format") ? tag.get("format") : first_format);
      if (f != formats.end() && f->second.frame > 0) {
        const Ticks g = std::gcd(f->second.frame, kTicksPerSecond);
        t.rate = {kTicksPerSecond / g, f->second.frame / g};
        if (f->second.width > 0) t.width = f->second.width;
        if (f->second.height > 0) t.height = f->second.height;
      }
    } else if (n == "spine") {
      if (parentName() != "sequence") {
        skip("secondary storyline(s)");
        continue;
      }
      frame.story = frame.spine = true;
    } else if (n == "asset-clip" || n == "title" || n == "gap") {
      Frame* parent = stack.empty() || !stack.back().story ? nullptr : &stack.back();
      if (parent == nullptr) {
        skip(n == "gap" ? "" : "clip(s) outside the project's timeline");
        continue;
      }
      const Ticks start = time(tag, "start").value_or(0);
      const auto duration = time(tag, "duration");
      const int lane = std::atoi(tag.get("lane", "0").c_str());
      Ticks offset;
      if (parent->spine) {
        offset = time(tag, "offset").value_or(parent->cursor + sequence_start) - sequence_start;
        if (lane == 0) parent->cursor = offset + duration.value_or(0);
      } else {
        offset = parent->offset + (time(tag, "offset").value_or(parent->start) - parent->start);
      }
      frame.story = true;
      frame.offset = offset;
      frame.start = start;
      frame.lane = parent->lane + lane;
      if (n != "gap") {
        RawClip r;
        r.title = n == "title";
        r.lane = frame.lane;
        r.offset = offset;
        r.start = start;
        r.duration = duration;
        if (r.title) {
          r.effect = effects.count(tag.get("ref")) ? effects.at(tag.get("ref")) : std::string();
          if (r.effect.find("Basic Title") == std::string::npos)
            notes.add("title(s) from other templates, read as Basic Titles");
        } else {
          const auto a = assets.find(tag.get("ref"));
          if (a == assets.end()) {
            skip("clip(s) with no matching source", tag.get("name"));
            continue;
          }
          r.media = a->second.media;
          r.asset_start = a->second.start;
          const std::string src = tag.get("srcEnable", "all");
          r.sound = src == "audio" || !a->second.video || (r.lane < 0 && src != "video");
          if (!r.sound && src == "all" && a->second.audio)
            notes.add("picture-and-sound clip(s), read as picture only");
          if (r.sound && !a->second.audio) {
            skip("picture clip(s) on sound lanes");
            continue;
          }
        }
        frame.raw = int(raws.size());
        raws.push_back(std::move(r));
      }
    } else if (n == "timeMap") {
      // Its timepts follow.
    } else if (n == "timept") {
      if (RawClip* r = nearestRaw(); r && !r->title) {
        const auto tm = time(tag, "time");
        const auto v = parseRational(tag.get("value"));
        if (tm && v) r->timepts.emplace_back(*tm, *v);
      }
    } else if (n == "adjust-transform") {
      if (RawClip* r = nearestRaw()) {
        if (const auto p = numbers(tag.get("position")); p.size() == 2) r->position = p;
        if (const auto s = numbers(tag.get("scale")); s.size() == 2) r->scale = s;
        if (const auto a = numbers(tag.get("rotation")); !a.empty() && a[0] != 0) notes.add("rotation(s)");
        if (const auto a = numbers(tag.get("anchor")); a.size() == 2 && (a[0] != 0 || a[1] != 0))
          notes.add("anchor point(s)");
        if (tag.has("tracking")) notes.add("tracked transform(s)");
      }
    } else if (n == "adjust-blend") {
      if (RawClip* r = nearestRaw()) {
        if (const auto a = numbers(tag.get("amount")); !a.empty()) r->opacity = a[0];
        if (const std::string mode = tag.get("mode"); !mode.empty() && mode != "0" && mode.find("Normal") != 0)
          notes.add("blend mode(s)", mode);
      }
    } else if (n == "adjust-volume") {
      if (RawClip* r = nearestRaw())
        if (const auto a = numbers(tag.get("amount")); !a.empty()) r->gain_db = a[0];
    } else if (n == "adjust-conform") {
      if (tag.get("type", "fit") != "fit") notes.add("spatial conform(s) other than fit", tag.get("type"));
    } else if (n == "param") {
      const std::string owner = parentName();
      const std::string name = tag.get("name");
      frame.param = owner + '/' + name;
      RawClip* r = nearestRaw();
      const auto v = numbers(tag.get("value"));
      if (r != nullptr && owner == "adjust-transform") {
        if (name == "position" && v.size() == 2) r->position = v;
        else if (name == "scale" && v.size() == 2) r->scale = v;
        else if (name != "position" && name != "scale") notes.add("transform parameter(s)", name);
      } else if (r != nullptr && owner == "adjust-blend" && name == "amount") {
        if (!v.empty()) r->opacity = v[0];
      } else if (r != nullptr && owner == "adjust-volume" && name == "amount") {
        if (!v.empty()) r->gain_db = v[0];
      } else if (r != nullptr && owner == "title" && name == "Position") {
        if (v.size() == 2) r->place_y = v[1];
      }
      // Other params (a title template's own, nested ones) carry nothing
      // the editor has; their keyframes are reported below.
    } else if (n == "keyframe" || n == "fadeIn" || n == "fadeOut") {
      const Frame* p = nullptr;
      for (auto it = stack.rbegin(); it != stack.rend() && p == nullptr; ++it)
        if (it->name == "param") p = &*it;
      RawClip* r = nearestRaw();
      if (p == nullptr || r == nullptr) {
        // Not on a clip parameter: nothing to carry.
      } else if (n == "keyframe") {
        const auto tm = time(tag, "time");
        RawKey key{tm.value_or(0), numbers(tag.get("value")), tag.get("interp").rfind("ease", 0) == 0};
        std::vector<RawKey>* into = p->param == "adjust-transform/position" ? &r->pos_keys
                                    : p->param == "adjust-transform/scale"  ? &r->scale_keys
                                    : p->param == "adjust-blend/amount"     ? &r->opacity_keys
                                    : p->param == "adjust-volume/amount"    ? &r->gain_keys
                                                                            : nullptr;
        if (into == nullptr) {
          notes.add("keyframe(s) on parameters the editor does not have", p->param.substr(p->param.find('/') + 1));
        } else if (!tm || key.value.empty()) {
          notes.add("keyframe(s) not understood");
        } else {
          if (tag.get("curve", "smooth") != "linear") notes.add("smooth keyframe curve(s), read as linear");
          if (tag.get("interp") == "easeIn" || tag.get("interp") == "easeOut")
            notes.add("one-sided eases, read as ease");
          into->push_back(std::move(key));
        }
      } else {
        const Ticks d = time(tag, "duration").value_or(0);
        const bool ours = p->param == "adjust-volume/amount" || (r->title && p->param == "adjust-blend/amount");
        if (!ours) {
          notes.add("fade(s) on parameters the editor does not fade", p->param.substr(p->param.find('/') + 1));
        } else {
          (n == "fadeIn" ? r->fade_in : r->fade_out) = d;
          if (tag.get("type", n == "fadeIn" ? "easeIn" : "easeOut") != "linear")
            notes.add("eased fade(s), read as linear");
        }
      }
    } else if (n == "text") {
      if (RawClip* r = nearestRaw(); r && r->title && !blank(tag.text)) r->text += tag.text;
    } else if (n == "text-style-def") {
      frame.param = tag.get("id");
    } else if (n == "text-style") {
      if (RawClip* r = nearestRaw(); r && r->title) {
        if (parentName() == "text") {
          r->text += tag.text;
          if (r->style_ref.empty()) r->style_ref = tag.get("ref");
        } else if (parentName() == "text-style-def") {
          r->styles[stack.back().param] = tag.attributes;
        }
      }
    } else if (n == "transition") {
      skip("transition(s), read as cuts", tag.get("name"));
      continue;
    } else if (n == "marker" || n == "chapter-marker") {
      skip("marker(s)");
      continue;
    } else if (n == "filter-video" || n == "filter-video-mask") {
      skip("video effect(s)", n == "filter-video" ? tag.get("name") : "mask");
      continue;
    } else if (n == "filter-audio") {
      skip("sound effect(s)", tag.get("name"));
      continue;
    } else if (n.rfind("adjust-", 0) == 0 || n == "object-tracker" || n == "mute") {
      skip("clip adjustment(s)", n);
      continue;
    } else if (n == "clip" || n == "sync-clip" || n == "ref-clip" || n == "mc-clip" || n == "audition" ||
               n == "video" || n == "audio" || n == "caption" || n == "multicam" || n == "media" ||
               n == "mc-angle") {
      skip("compound, synchronized, multicam or caption item(s)", "<" + n + ">");
      continue;
    } else {
      skip("unknown element(s)", "<" + n + ">");
      continue;
    }
    if (!tag.selfClosing) stack.push_back(std::move(frame));
  }

  // The raw clips onto tracks: lane 0 is V1, lane n > 0 the n-th video
  // track above it, sound on lane -n the n-th audio track (sound on a lane
  // >= 0 goes to A1).
  std::vector<std::vector<Clip>> video(1), audio(1);
  bool clamped = false;
  const auto clampTo = [&clamped](std::int64_t v, std::int64_t lo, std::int64_t hi) {
    if (v < lo || v > hi) clamped = true;
    return std::int32_t(std::clamp(v, lo, hi));
  };
  for (RawClip& r : raws) {
    if (r.title && r.lane < 0) {
      notes.add("title(s) below the spine");
      continue;
    }
    const std::size_t index = std::size_t(r.sound ? (r.lane < 0 ? -r.lane - 1 : 0) : r.lane);
    auto& lanes = r.sound ? audio : video;
    if (index >= lanes.size() && video.size() + audio.size() + (index + 1 - lanes.size()) > kMaximumTracks) {
      notes.add("clip(s) on lanes beyond the track limit");
      continue;
    }
    if (index >= lanes.size()) lanes.resize(index + 1);
    const bool upper = !r.sound && index > 0;

    Clip c;
    c.start = r.offset;
    if (r.title) {
      Title look;
      look.text = r.text;
      const auto style = r.styles.find(r.style_ref);
      if (style != r.styles.end()) {
        const auto& s = style->second;
        if (s.count("font")) look.font = s.at("font");
        if (const auto v = numbers(s.count("fontSize") ? s.at("fontSize") : ""); !v.empty())
          look.size = clampTo(std::llround(v[0]), 8, 1000);
        if (const auto v = numbers(s.count("fontColor") ? s.at("fontColor") : ""); v.size() >= 3) {
          std::uint32_t rgba = 0;
          for (std::size_t i = 0; i < 4; ++i)
            rgba = rgba << 8 | std::uint32_t(std::clamp<long long>(std::llround((i < v.size() ? v[i] : 1.0) * 255), 0, 255));
          look.rgba = rgba;
        }
        const std::string align = s.count("alignment") ? s.at("alignment") : "center";
        look.align = align == "left" ? TitleAlign::Left : align == "right" ? TitleAlign::Right : TitleAlign::Centre;
      }
      look.place = !r.place_y ? TitlePlace::Middle
                   : *r.place_y > t.height / 6.0 ? TitlePlace::Top
                   : *r.place_y < -t.height / 6.0 ? TitlePlace::Bottom
                                                  : TitlePlace::Middle;
      if (look.text.size() > 4096) look.text.resize(4096), clamped = true;
      if (look.font.size() > 256 || look.font.find_first_of(std::string_view("\0\n\r", 3)) != std::string::npos)
        look.font.clear();
      look.text.erase(std::remove(look.text.begin(), look.text.end(), '\0'), look.text.end());
      const auto same = std::find_if(t.media.begin(), t.media.end(),
                                     [&](const Media& m) { return m.isTitle() && *m.title == look; });
      if (same != t.media.end()) {
        c.media = same->id;
      } else if (t.media.size() >= kMaximumMedia) {
        notes.add("title(s) over the bin's limit");
        continue;
      } else {
        Media m;
        m.id = c.media = t.next_id++;
        m.title = look;
        m.duration = kTitleSourceTicks;
        m.has_video = true;
        t.media.push_back(std::move(m));
      }
      const Ticks d = r.duration.value_or(0);
      // A title's picture does not change, so its in point only matters to
      // fit the title source (FCP's generators start at an hour).
      c.in = r.start >= 0 && r.start + d <= kTitleSourceTicks ? r.start : 0;
      c.out = c.in + d;
    } else {
      c.media = r.media;
      const Media& m = *t.findMedia(r.media);
      Ticks in = r.start;
      if (r.timepts.size() >= 2) {
        const auto [t0, v0] = r.timepts.front();
        const auto [tn, vn] = r.timepts.back();
        const Wide dt = Wide{tn} - t0, dv = Wide{vn} - v0;
        if (dt <= 0 || dv <= 0) {
          notes.add("reversed or held speed(s), read at 100 %");
        } else {
          for (std::size_t i = 1; i + 1 < r.timepts.size(); ++i)
            if ((Wide{r.timepts[i].second} - v0) * dt != dv * (Wide{r.timepts[i].first} - t0)) {
              notes.add("variable speed(s), read as constant");
              break;
            }
          if (dv * kSpeedUnity % dt != 0) notes.add("speed(s) rounded to the editor's 1/64 steps");
          c.speed = clampTo(roundDiv(dv * kSpeedUnity, dt), kMinimumSpeed, kMaximumSpeed);
          in = v0 + roundDiv((Wide{r.start} - t0) * dv, dt);
        }
      } else if (!r.timepts.empty()) {
        notes.add("time map(s) not understood");
      }
      in -= r.asset_start;
      // The timeline length is what the file says; the source out point
      // is the least one that gives it at this speed (the model's length
      // is the source range * 64 / speed, rounded down to a tick).
      const Ticks d = r.duration.value_or(m.duration - in);
      c.in = in;
      c.out = in + Ticks((Wide{d} * c.speed + kSpeedUnity - 1) / kSpeedUnity);
      if (d <= 0) c.out = in;
    }
    const Media& m = *t.findMedia(c.media);
    if (c.in < 0 || c.out <= c.in || c.out > m.duration || c.start < 0 || c.end() > kMaximumTicks ||
        c.duration() <= 0) {
      notes.add("clip(s) outside their source or the timeline");
      continue;
    }
    const Ticks d = c.duration();

    // Placement and opacity (upper video tracks only), gain.
    c.pos_x = clampTo(posXFrom(t, r.position[0]), -kPlacementUnity, kPlacementUnity);
    c.pos_y = clampTo(posYFrom(r.position[1]), -kPlacementUnity, kPlacementUnity);
    if (r.scale[0] != r.scale[1]) notes.add("non-uniform scale(s), read as their mean");
    c.scale = clampTo(std::llround((r.scale[0] + r.scale[1]) / 2 * kPlacementUnity), 500, 4 * kPlacementUnity);
    c.opacity = clampTo(std::llround(r.opacity * kPlacementUnity), 0, kPlacementUnity);
    c.gain_cdb = clampTo(std::llround(r.gain_db * 100), -6000, 1200);
    const auto keys = [&](KeyParam p, const std::vector<RawKey>& raw, std::size_t component, auto&& convert,
                          std::int64_t lo, std::int64_t hi) {
      auto& out = c.keys[std::size_t(p)];
      for (const RawKey& k : raw) {
        const Ticks at = k.time - r.start;
        if (at < 0 || at > d) {
          notes.add("keyframe(s) off their clip");
        } else if (component < k.value.size() && (out.empty() || out.back().at < at)) {
          out.push_back({at, clampTo(convert(k.value[component]), lo, hi), k.ease});
        }
      }
      if (out.size() > kMaximumKeysPerParam) {
        notes.add("keyframe(s) over the editor's 64 per property", "", int(out.size() - kMaximumKeysPerParam));
        out.resize(kMaximumKeysPerParam);
      }
    };
    keys(KeyParam::PosX, r.pos_keys, 0, [&](double v) { return posXFrom(t, v); }, -kPlacementUnity, kPlacementUnity);
    keys(KeyParam::PosY, r.pos_keys, 1, posYFrom, -kPlacementUnity, kPlacementUnity);
    keys(KeyParam::Scale, r.scale_keys, 0, [](double v) { return std::llround(v * kPlacementUnity); }, 500,
         4 * kPlacementUnity);
    keys(KeyParam::Opacity, r.opacity_keys, 0, [](double v) { return std::llround(v * kPlacementUnity); }, 0,
         kPlacementUnity);
    keys(KeyParam::Gain, r.gain_keys, 0, [](double v) { return std::llround(v * 100); }, -6000, 1200);
    // Position is 2-D in FCPXML: a coordinate whose keys all sit at its
    // static value was not animated on its own.
    for (const auto [p, still] : {std::pair{KeyParam::PosX, c.pos_x}, std::pair{KeyParam::PosY, c.pos_y}}) {
      auto& list = c.keys[std::size_t(p)];
      if (std::all_of(list.begin(), list.end(), [still](const Keyframe& k) { return k.value == still; })) list.clear();
    }
    const bool placed = c.pos_x != 0 || c.pos_y != 0 || c.scale != kPlacementUnity || c.opacity != kPlacementUnity;
    bool keyed = false;
    for (const KeyParam p : {KeyParam::Opacity, KeyParam::PosX, KeyParam::PosY, KeyParam::Scale})
      keyed |= !c.keys[std::size_t(p)].empty();
    if (!upper && (placed || keyed)) {
      notes.add(r.sound ? "placement or opacity on sound clip(s)" : "placement or opacity on V1 clip(s)");
      c.pos_x = c.pos_y = 0;
      c.scale = c.opacity = kPlacementUnity;
      for (const KeyParam p : {KeyParam::Opacity, KeyParam::PosX, KeyParam::PosY, KeyParam::Scale})
        c.keys[std::size_t(p)].clear();
    }
    c.fade_in = r.fade_in;
    c.fade_out = r.fade_out;
    if (c.fade_in < 0 || c.fade_out < 0 || c.fade_in + c.fade_out > d) {
      notes.add("fades longer than their clip");
      c.fade_in = c.fade_out = 0;
    }
    c.id = t.next_id++;
    lanes[index].push_back(std::move(c));
  }
  if (clamped) notes.add("value(s) outside the editor's range, clamped");

  t.tracks.clear();
  for (auto* lanes : {&video, &audio})
    for (auto& clips : *lanes) {
      Track track{lanes == &video ? TrackKind::Video : TrackKind::Audio, {}, {}, t.next_id++, {}};
      std::stable_sort(clips.begin(), clips.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
      for (Clip& c : clips) {
        if (!track.clips.empty() && c.start < track.clips.back().end()) {
          notes.add("overlapping clip(s) on one lane");
          continue;
        }
        track.clips.push_back(std::move(c));
      }
      t.tracks.push_back(std::move(track));
    }
  std::size_t clips = 0;
  for (const Track& track : t.tracks) clips += track.clips.size();
  if (clips > kMaximumClips) {
    if (error) *error = "too many clips";
    return std::nullopt;
  }
  linkAligned(t);
  notes.into(dropped);
  if (const std::string why = validate(t); !why.empty()) {
    if (error) *error = why;
    return std::nullopt;
  }
  return t;
}

}  // namespace wam::editor
