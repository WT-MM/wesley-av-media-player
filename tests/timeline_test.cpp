// The timeline editor's project model: unit cases for each operation and the
// file format, then properties over random edit sequences.
#include "editor/timeline.hpp"
#include "editor/interchange.hpp"

#include "support/expect.hpp"
#include "support/property.hpp"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <string>

using namespace wam::editor;
using wam::test::Random;

namespace {

constexpr Ticks kSecond = kTicksPerSecond;
constexpr Ticks kFrame = kTicksPerSecond / 30;

Media media(const char* path, Ticks duration, bool video = true, bool audio = true) {
  Media m;
  m.path = path;
  m.duration = duration;
  m.has_video = video;
  m.has_audio = audio;
  m.width = video ? 320 : 0;
  m.height = video ? 180 : 0;
  return m;
}

Ticks contentOf(const Track& track) {
  Ticks sum = 0;
  for (const Clip& clip : track.clips) sum += clip.duration();
  return sum;
}

bool gapFree(const Track& track) {
  Ticks at = 0;
  for (const Clip& clip : track.clips) {
    if (clip.start != at) return false;
    at = clip.end();
  }
  return true;
}

void unitOperations() {
  Project p;
  const auto a = p.addMedia(media("/m/a.mp4", 10 * kSecond));
  const auto b = p.addMedia(media("/m/b b%.mp4", 4 * kSecond));
  REQUIRE(a && b);
  const auto c1 = p.appendClip(0, *a, 0, 10 * kSecond);
  const auto c2 = p.appendClip(0, *b, kSecond, 3 * kSecond);
  REQUIRE(c1 && c2);
  EXPECT(p.timeline().duration() == 12 * kSecond);

  // Split at 4 s: [0,4) [4,10) then b at 10.
  const auto right = p.split(*c1, 4 * kSecond);
  REQUIRE(right);
  const Track& v = p.timeline().tracks[0];
  EXPECT(v.clips.size() == 3);
  EXPECT(v.clips[0].out == 4 * kSecond && v.clips[1].in == 4 * kSecond && v.clips[1].start == 4 * kSecond);
  EXPECT(!p.split(*right, 4 * kSecond));  // on an edge: refused
  EXPECT(p.timeline().duration() == 12 * kSecond);

  // Ripple delete the middle piece: b moves from 10 s to 4 s.
  EXPECT(p.rippleDelete(*right));
  EXPECT(p.timeline().tracks[0].clips.size() == 2);
  EXPECT(p.timeline().tracks[0].clips[1].start == 4 * kSecond);
  EXPECT(p.timeline().duration() == 6 * kSecond);

  // Trims are bounded by the source and by the neighbours.
  EXPECT(!p.trimEnd(*c1, 5 * kSecond));               // would overlap b at 4 s
  EXPECT(p.trimEnd(*c1, 3 * kSecond));
  EXPECT(!p.trimStart(*c2, 2 * kSecond));             // b's in point would be -1 s
  EXPECT(p.trimStart(*c2, 3 * kSecond + kFrame));      // in point 1 s -> 1 frame
  EXPECT(p.timeline().tracks[0].clips[1].in == kFrame && p.timeline().tracks[0].clips[1].end() == 6 * kSecond);
  EXPECT(!p.trimEnd(*c2, 20 * kSecond));              // past the source's end

  // Move refuses overlap and kind mismatch, accepts free space.
  EXPECT(!p.move(*c2, 0, 2 * kSecond));
  EXPECT(!p.move(*c2, 1, 20 * kSecond));  // video clip onto the audio track
  EXPECT(p.move(*c2, 0, 8 * kSecond));
  EXPECT(p.timeline().tracks[0].clips[1].start == 8 * kSecond);

  // Reorder lifts and ripple-inserts.
  EXPECT(p.reorder(*c2, 0));
  EXPECT(p.timeline().tracks[0].clips[0].id == *c2 && p.timeline().tracks[0].clips[0].start == 0);
  EXPECT(p.timeline().tracks[0].clips[1].start == 3 * kSecond - kFrame);

  // Insert into the middle of a clip splits it.
  const auto inserted = p.insertClip(0, *b, 0, kSecond, kSecond);
  REQUIRE(inserted);
  EXPECT(p.timeline().tracks[0].clips.size() == 4);
  EXPECT(p.timeline().tracks[0].clips[1].id == *inserted);
  EXPECT(p.timeline().tracks[0].clips[2].start == 2 * kSecond);
  EXPECT(validate(p.timeline()).empty());

  // Undo everything back to an empty project, then redo it all.
  const Timeline last = p.timeline();
  int steps = 0;
  while (p.undo()) ++steps;
  EXPECT(p.timeline() == emptyTimeline());
  while (p.redo()) --steps;
  EXPECT(steps == 0 && p.timeline() == last);

  // A refused edit records no history.
  Project q;
  EXPECT(!q.rippleDelete(42) && !q.canUndo());
}

void unitTransitions() {
  Project p;
  const auto a = p.addMedia(media("/m/a.mp4", 10 * kSecond));
  const auto b = p.addMedia(media("/m/b.mp4", 10 * kSecond));
  REQUIRE(a && b);
  const auto x = p.appendClip(0, *a, 0, 4 * kSecond);           // no handle after? a has 6 s after out
  const auto y = p.appendClip(0, *b, 2 * kSecond, 6 * kSecond); // 2 s before in
  REQUIRE(x && y);
  // 1 s dissolve: half a second of handle each side.
  EXPECT(p.addTransition(*x, kSecond));
  const Track& v = p.timeline().tracks[0];
  REQUIRE(v.transitions.size() == 1);
  EXPECT(v.transitions[0].after == *x && v.transitions[0].duration == kSecond);
  EXPECT(p.timeline().duration() == 8 * kSecond);  // a dissolve never changes the length
  // Clamped to the incoming clip's handle (2 s => at most 4 s dissolve) and lengths.
  EXPECT(p.addTransition(*x, 9 * kSecond));
  EXPECT(p.timeline().tracks[0].transitions[0].duration == 4 * kSecond);
  EXPECT(p.addTransition(*x, kSecond));  // back to 1 s (it replaces)
  // A split of the outgoing clip moves the dissolve to its right-hand piece.
  const auto right = p.split(*x, kSecond);
  REQUIRE(right);
  EXPECT(p.timeline().tracks[0].transitions.size() == 1 && p.timeline().tracks[0].transitions[0].after == *right);
  // Pulling the outgoing clip's end back leaves a gap: the dissolve goes,
  // the trim is not refused.
  EXPECT(p.trimEnd(*right, 3 * kSecond));
  EXPECT(p.timeline().tracks[0].transitions.empty());
  EXPECT(validate(p.timeline()).empty());
  // No neighbour, no dissolve; audio tracks take none.
  Project q;
  const auto m = q.addMedia(media("/m/c.mp4", 10 * kSecond));
  const auto only = q.appendClip(0, *m, kSecond, 3 * kSecond);
  EXPECT(!q.addTransition(*only, kSecond));
  const auto s1 = q.appendClip(1, *m, kSecond, 3 * kSecond);
  q.appendClip(1, *m, 4 * kSecond, 6 * kSecond);
  EXPECT(!q.addTransition(*s1, kSecond));
  // Tracks: a new video track goes above the video tracks, audio at the end.
  const auto v2 = q.addTrack(TrackKind::Video);
  const auto a2 = q.addTrack(TrackKind::Audio);
  EXPECT(v2 == 1u && a2 == 3u && q.timeline().tracks[1].kind == TrackKind::Video);

  // Upper video tracks take dissolves by the same rules: added, kept
  // through a track move, saved, undone, and pruned by an edit.
  const auto u = q.appendClip(*v2, *m, 0, 4 * kSecond);
  const auto w = q.appendClip(*v2, *m, 5 * kSecond, 8 * kSecond);
  REQUIRE(u && w);
  EXPECT(q.addTransition(*u, kSecond));
  REQUIRE(q.timeline().tracks[1].transitions.size() == 1);
  EXPECT(q.timeline().tracks[1].transitions[0].duration == kSecond && validate(q.timeline()).empty());
  const auto saved = parse(serialize(q.timeline()));
  EXPECT(saved && *saved == q.timeline());
  EXPECT(q.moveTrack(1, 0) && q.timeline().tracks[0].transitions.size() == 1);  // now on V1
  EXPECT(q.undo() && q.timeline().tracks[1].transitions.size() == 1);
  EXPECT(q.undo() && q.timeline().tracks[1].transitions.empty());
  EXPECT(q.redo() && q.timeline().tracks[1].transitions.size() == 1);
  EXPECT(q.trimEnd(*u, 3 * kSecond) && q.timeline().tracks[1].transitions.empty());  // the pair no longer touches
  EXPECT(validate(q.timeline()).empty());
}

void unitVersion3() {
  // Links: a picture and its sound move, trim, split and delete together.
  Project p;
  const auto m = p.addMedia(media("/m/talk.mp4", 10 * kSecond));
  const auto v = p.appendClip(0, *m, kSecond, 5 * kSecond);
  const auto a = p.appendClip(1, *m, kSecond, 5 * kSecond);
  REQUIRE(m && v && a);
  EXPECT(p.link(*v, *a));
  EXPECT(p.move(*v, 0, 2 * kSecond));
  const auto clipOf = [&p](std::uint32_t id) {
    const auto ref = p.timeline().findClip(id);
    return p.timeline().tracks[ref->track].clips[ref->index];
  };
  EXPECT(clipOf(*a).start == 2 * kSecond);
  EXPECT(p.trimEnd(*a, 5 * kSecond));
  EXPECT(clipOf(*v).out == 4 * kSecond && clipOf(*v).end() == 5 * kSecond);
  const auto right = p.split(*v, 3 * kSecond);
  REQUIRE(right);
  EXPECT(p.timeline().tracks[1].clips.size() == 2);
  EXPECT(clipOf(*right).link == p.timeline().tracks[1].clips[1].id);
  EXPECT(p.rippleDelete(*right));
  EXPECT(p.timeline().tracks[0].clips.size() == 1 && p.timeline().tracks[1].clips.size() == 1);
  EXPECT(p.unlink(*v) && clipOf(*a).link == 0);
  EXPECT(p.move(*a, 1, 6 * kSecond) && clipOf(*v).start == 2 * kSecond);  // unlinked: alone
  EXPECT(!p.link(*v, *a));  // no longer aligned
  EXPECT(validate(p.timeline()).empty());

  // The history's byte count follows every push, undo, redo and squash
  // (it is what bounds memory on a long project).
  {
    Project hb;
    const auto mm = hb.addMedia(media("/m/h.mp4", 10 * kSecond));
    for (int i = 0; i < 6; ++i) hb.appendClip(0, *mm, 0, kSecond);
    const std::size_t six = hb.historyBytes();
    EXPECT(six > 0);
    EXPECT(hb.undo() && hb.historyBytes() > 0 && hb.redo() && hb.historyBytes() == six);
    hb.reset(hb.timeline());
    EXPECT(hb.historyBytes() == 0);
  }

  // squash folds edits into one undo step.
  {
    Project sq;
    const auto mm = sq.addMedia(media("/m/s.mp4", 10 * kSecond));
    sq.appendClip(0, *mm, 0, kSecond);
    sq.appendClip(1, *mm, 0, kSecond);
    EXPECT(sq.squash(2) && !sq.squash(3));
    EXPECT(sq.undo() && sq.timeline().tracks[0].clips.empty() && sq.timeline().tracks[1].clips.empty());
    EXPECT(sq.undo() && sq.timeline().media.empty());
  }

  // A workspace inverse shares the bounded edit stack. Squash cannot
  // consume one, even when an ordinary edit sits above it.
  {
    Project sq;
    sq.recordWorkspace("previous selection");
    EXPECT(sq.addMedia(media("/m/s.mp4", kSecond)).has_value());
    EXPECT(!sq.squash(2));
    EXPECT(sq.undo() && sq.workspaceRecord(false) == "previous selection");
    sq.finishWorkspaceStep(false, "next selection");
    EXPECT(!sq.canUndo() && sq.workspaceRecord(true) == "next selection");
    sq.finishWorkspaceStep(true, "previous selection");
    EXPECT(sq.redo() && sq.timeline().media.size() == 1);
  }

  // Track switches survive undo and redo, and are not undo steps.
  TrackFlags muted;
  muted.muted = true;
  EXPECT(p.setTrackFlags(1, muted));
  EXPECT(p.undo());
  EXPECT(p.timeline().tracks[1].flags.muted);
  EXPECT(p.redo() && p.timeline().tracks[1].flags.muted);

  // Speed: half speed, twice as long; a split leaves no overlap.
  Project q;
  const auto n = q.addMedia(media("/m/n.mp4", 10 * kSecond));
  const auto c = q.appendClip(0, *n, 0, 3 * kSecond);
  EXPECT(q.setClipSpeed(*c, kSpeedUnity / 2));
  EXPECT(q.timeline().tracks[0].clips[0].duration() == 6 * kSecond);
  EXPECT(q.split(*c, 2 * kSecond + 7));
  EXPECT(validate(q.timeline()).empty());
  EXPECT(!q.setClipSpeed(*c, 300));  // out of range
  // Relink: a shorter file than the clips need is refused.
  EXPECT(!q.relinkMedia(*n, "/m/moved.mp4", kSecond));
  EXPECT(q.relinkMedia(*n, "/m/moved.mp4", 10 * kSecond));
  // Sound and placement.
  EXPECT(q.setClipSound(*c, -600, kFrame, kFrame));
  EXPECT(!q.setClipSound(*c, -600, 7 * kSecond, kFrame));  // fades longer than the clip
  EXPECT(!q.setClipPlacement(*c, 100, 0, kPlacementUnity, kPlacementUnity));  // V1 is the base
  const auto v2 = q.addTrack(TrackKind::Video);
  const auto up = q.appendClip(*v2, *n, 0, kSecond);
  EXPECT(up && q.setClipPlacement(*up, 2500, -2500, 5000, 8000));
  // Titles.
  Title t;
  t.text = "Hello,\nworld 100%";
  t.font = "Helvetica Neue";
  t.rgba = 0xffcc00ffu;
  t.align = TitleAlign::Left;
  t.place = TitlePlace::Top;
  const auto title = q.addTitle(t, 3 * kSecond);
  REQUIRE(title);
  const auto card = q.appendClip(*v2, *title, 0, 3 * kSecond);
  EXPECT(card.has_value());
  EXPECT(!q.appendClip(q.timeline().tracks.size() - 1, *title, 0, kSecond));  // a title has no sound
  const std::string text = serialize(q.timeline());
  EXPECT(text.rfind("wam-timeline 7\n", 0) == 0);
  const auto back = parse(text);
  EXPECT(back && *back == q.timeline());

  // Migration: version 1 and 2 files load, get track ids, save as version 3.
  const std::string v1 = "wam-timeline 1\nrate 30 1\nsize 1920 1080\nnext 9\n"
                         "media 1 3528000000 1 1 320 180 /a.mp4\ntrack video\nclip 2 1 0 705600000 0\ntrack audio\nend\n";
  const std::string v2text = "wam-timeline 2\nrate 30 1\nsize 1920 1080\nnext 9\n"
                             "media 1 3528000000 1 1 320 180 /a.mp4\ntrack video\n"
                             "clip 2 1 705600000 1411200000 0\nclip 3 1 1411200000 2116800000 705600000\n"
                             "dissolve 2 23520000\ntrack audio\nend\n";
  for (const std::string& old : {v1, v2text}) {
    std::string error;
    const auto loaded = parse(old, &error);
    REQUIRE_DETAIL(loaded.has_value(), error);
    EXPECT(loaded->tracks[0].id == 9 && loaded->tracks[1].id == 10 && loaded->next_id == 11);
    const std::string upgraded = serialize(*loaded);
    EXPECT(upgraded.rfind("wam-timeline 7\n", 0) == 0);
    EXPECT(parse(upgraded) == loaded);
  }
  // Effects (version 4): set, saved, refused on sound, refused out of range;
  // a version-3 file migrates and still refuses version-4 fields.
  {
    ClipEffects fx;
    fx.exposure_cev = 50;
    fx.saturation = 0;
    fx.crop_l = 1000;
    fx.rotation_cdeg = -9000;
    fx.flip_h = true;
    EXPECT(q.setClipEffects(*c, fx));
    EXPECT(!q.setClipEffects(q.timeline().tracks.back().clips.empty() ? 0 : q.timeline().tracks.back().clips[0].id, fx));
    ClipEffects bad = fx;
    bad.crop_r = 5000;
    EXPECT(!q.setClipEffects(*c, bad));
    const auto again = parse(serialize(q.timeline()));
    EXPECT(again && *again == q.timeline());
    const std::string v3 = "wam-timeline 3\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n"
                           "track video 5 -\nclip 2 1 0 705600000 0 gain=-300\ntrack audio 6 m\nend\n";
    const auto migrated = parse(v3);
    REQUIRE(migrated.has_value());
    EXPECT(migrated->tracks[0].clips[0].effects == ClipEffects{});
    EXPECT(serialize(*migrated).rfind("wam-timeline 7\n", 0) == 0);
    EXPECT(!parse("wam-timeline 3\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n"
                  "track video 5 -\nclip 2 1 0 705600000 0 sat=0\ntrack audio 6 -\nend\n"));
  }
  // Interchange: an EDL keeps V1 and A1 cuts (and V1 dissolves), FCPXML
  // keeps every track's cuts; both round-trip exactly at whole frames.
  {
    Project x;
    const auto m = x.addMedia(media("/m/One Take.mp4", 20 * kSecond));
    const auto n = x.addMedia(media("/m/b&c.mp4", 20 * kSecond));
    const auto a = x.appendClip(0, *m, kSecond, 4 * kSecond);
    x.insertClip(0, *n, 2 * kSecond, 5 * kSecond, 3 * kSecond);  // abuts: 3-6 s
    x.insertClip(0, *m, 10 * kSecond, 11 * kSecond, 8 * kSecond);  // after a 2 s gap
    REQUIRE(a && x.addTransition(*a, 10 * kFrame));
    x.appendClip(x.timeline().tracks.size() - 1, *n, 0, 6 * kSecond);
    const auto v2 = x.addTrack(TrackKind::Video);
    x.insertClip(*v2, *n, kSecond, 2 * kSecond, 4 * kSecond);
    const auto spans = [](const Timeline& t, TrackKind kind, std::size_t nth) {
      std::vector<std::tuple<Ticks, Ticks, Ticks, std::string>> out;
      std::size_t seen = 0;
      for (const Track& track : t.tracks)
        if (track.kind == kind && seen++ == nth)
          for (const Clip& c : track.clips) out.emplace_back(c.start, c.in, c.out, t.findMedia(c.media)->path);
      return out;
    };
    const std::string edl = toEdl(x.timeline(), "Cut");
    EXPECT(edl.find("FCM: NON-DROP FRAME") != std::string::npos && edl.find("* FROM CLIP NAME: b&c.mp4") != std::string::npos);
    EXPECT(edl.find(" D    010 ") != std::string::npos);  // the dissolve, 10 frames
    Dropped dropped{"stale"};
    const auto back = fromEdl(edl, x.timeline(), x.timeline().rate, &dropped);
    REQUIRE(back.has_value());
    EXPECT(dropped.empty());
    EXPECT(spans(*back, TrackKind::Video, 0) == spans(x.timeline(), TrackKind::Video, 0));
    EXPECT(spans(*back, TrackKind::Audio, 0) == spans(x.timeline(), TrackKind::Audio, 0));
    EXPECT(back->tracks[0].transitions.size() == 1 && back->tracks[0].transitions[0].duration == 10 * kFrame);
    Timeline empty = x.timeline();
    empty.media.clear();
    for (Track& track : empty.tracks) track.clips.clear(), track.transitions.clear();
    // No sources: V1 3 + A1 1 skipped, and said.
    EXPECT(fromEdl(edl, empty, x.timeline().rate, &dropped) &&
           dropped == Dropped{"4 event(s) with no matching source (One Take.mp4, b&c.mp4)"});

    const std::string xml = toFcpxml(x.timeline(), "Cut <1>");
    EXPECT(xml.find("<fcpxml version=\"1.10\">") != std::string::npos && xml.find("Cut &lt;1&gt;") != std::string::npos);
    EXPECT(xml.find("file:///m/One%20Take.mp4") != std::string::npos && xml.find("<gap ") != std::string::npos);
    Timeline fresh = emptyTimeline();
    const auto round = fromFcpxml(xml, fresh);
    REQUIRE(round.has_value());
    EXPECT(round->rate == x.timeline().rate && round->media.size() == 2);
    EXPECT(spans(*round, TrackKind::Video, 0) == spans(x.timeline(), TrackKind::Video, 0));
    EXPECT(spans(*round, TrackKind::Video, 1) == spans(x.timeline(), TrackKind::Video, 1));
    EXPECT(spans(*round, TrackKind::Audio, 0) == spans(x.timeline(), TrackKind::Audio, 0));
    const auto nope = fromFcpxml("<fcpxml><sequence><spine><asset-clip ref=\"nope\" offset=\"0s\" duration=\"1s\"/>"
                                 "</spine></sequence></fcpxml>", fresh, &dropped);
    EXPECT(nope && nope->tracks[0].clips.empty() && dropped == Dropped{"1 clip(s) with no matching source"});
  }
  // FCPXML depth: speed, placement and opacity with keyframes, gain and
  // fades with keyframes, titles and links come back as they went out.
  // Exact for everything written, with two documented exceptions: a
  // retimed clip's source out point comes back as the least tick giving the
  // same timeline length (they differ only when (out - in) * 64 is not a
  // multiple of the speed, by under speed/64 ticks); and position X and Y
  // keyed at different times are written at the union of their times (one
  // 2-D parameter in FCPXML), so they come back keyed there -- the same
  // motion where no eased segment is split -- and at a shared time they
  // share one ease (either eased makes both eased).
  {
    Project x;
    const auto m = x.addMedia(media("/m/a.mp4", 60 * kSecond));
    const auto v = x.appendClip(0, *m, 2 * kSecond, 6 * kSecond);
    const auto s = x.insertClip(1, *m, 2 * kSecond, 6 * kSecond, 0);
    REQUIRE(v && s && x.link(*v, *s) && x.setClipSpeed(*v, 128));  // 2x: 2 s long
    const auto b = x.appendClip(0, *m, 10 * kSecond, 13 * kSecond);
    REQUIRE(b && x.setClipSpeed(*b, 48));  // 0.75x: 4 s long
    const auto odd = x.appendClip(0, *m, 20 * kSecond, 22 * kSecond + 1);  // one tick past a frame...
    REQUIRE(odd && x.setClipSpeed(*odd, 128));                            // ...at 2x: half a tick lost
    REQUIRE(x.setClipSound(*s, -350, 10 * kFrame, 5 * kFrame));
    REQUIRE(x.setKeyframe(*s, KeyParam::Gain, {0, -350, false}) &&
            x.setKeyframe(*s, KeyParam::Gain, {kSecond, -1200, true}));
    const auto v2 = x.addTrack(TrackKind::Video);
    const auto c = x.insertClip(*v2, *m, 20 * kSecond, 25 * kSecond, kSecond);
    REQUIRE(c && x.setClipPlacement(*c, 2500, -1250, 7500, 8000));
    REQUIRE(x.setKeyframe(*c, KeyParam::PosX, {0, 2500, true}) && x.setKeyframe(*c, KeyParam::PosX, {2 * kSecond, -1000, false}) &&
            x.setKeyframe(*c, KeyParam::PosY, {0, -1250, true}) && x.setKeyframe(*c, KeyParam::PosY, {2 * kSecond, 3000, false}) &&
            x.setKeyframe(*c, KeyParam::Scale, {kSecond, 5000, false}) && x.setKeyframe(*c, KeyParam::Scale, {3 * kSecond, 12000, true}) &&
            x.setKeyframe(*c, KeyParam::Opacity, {0, 0, false}) && x.setKeyframe(*c, KeyParam::Opacity, {kSecond, 10000, false}));
    // Only X keyed: Y comes back static (its keys at the static value fold).
    const auto d = x.insertClip(*v2, *m, 0, 2 * kSecond, 10 * kSecond);
    REQUIRE(d && x.setClipPlacement(*d, 0, 1000, kPlacementUnity, kPlacementUnity) &&
            x.setKeyframe(*d, KeyParam::PosX, {0, 0, false}) && x.setKeyframe(*d, KeyParam::PosX, {kSecond, 5000, false}));
    const auto v3 = x.addTrack(TrackKind::Video);
    const auto hello = x.addTitle(Title{"Hello & <world>\nline 2", "Avenir Next", 96, 0x336699ccu, TitleAlign::Left, TitlePlace::Top}, 3 * kSecond);
    const auto plain = x.addTitle(Title{"Plain", "", 72, 0xffffffffu, TitleAlign::Centre, TitlePlace::Middle}, 3 * kSecond);
    const auto t1 = x.insertClip(*v3, *hello, 0, 3 * kSecond, 2 * kSecond);
    const auto t2 = x.insertClip(*v3, *plain, 0, 2 * kSecond, 6 * kSecond);
    REQUIRE(t1 && t2 && x.setClipSound(*t1, 0, 15 * kFrame, 15 * kFrame) &&
            x.setClipPlacement(*t1, 0, 500, 10000, 9000));
    const Timeline& before = x.timeline();
    REQUIRE(validate(before).empty());

    Dropped dropped{"stale"};
    const std::string xml = toFcpxml(before, "Depth", &dropped);
    EXPECT(dropped.empty());
    // FCPXML's own vocabulary, in its own units.
    EXPECT(xml.find("<timept time=\"2s\" value=\"2s\" interp=\"linear\"/>") != std::string::npos);
    // 2500/10000 of 1920 px = 480 px = 44.444444 % of 1080; 1250/10000 down = 12.5 % up.
    EXPECT(xml.find("<adjust-transform position=\"44.444444 12.5\" scale=\"0.75 0.75\">") != std::string::npos);
    EXPECT(xml.find("<adjust-blend amount=\"0.8\">") != std::string::npos);
    EXPECT(xml.find("<adjust-volume amount=\"-3.5dB\">") != std::string::npos);
    EXPECT(xml.find("<fadeIn type=\"linear\" duration=\"1/3s\"/>") != std::string::npos);
    EXPECT(xml.find("interp=\"ease\" curve=\"linear\"") != std::string::npos);
    EXPECT(xml.find("name=\"Basic Title\"") != std::string::npos && xml.find("Hello &amp; &lt;world&gt;") != std::string::npos);
    EXPECT(xml.find("font=\"Avenir Next\" fontSize=\"96\" fontColor=\"0.2 0.4 0.6 0.8\" alignment=\"left\"") != std::string::npos);
    EXPECT(xml.find(" lane=\"2\"") != std::string::npos && xml.find(" lane=\"-1\"") != std::string::npos);

    Timeline fresh = emptyTimeline();
    const auto round = fromFcpxml(xml, fresh, &dropped);
    REQUIRE(round.has_value());
    EXPECT(dropped.empty());
    // Every clip, with ids and media ids aside (they are renumbered).
    const auto normal = [](const Timeline& t, const Clip& clip) {
      Clip n = clip;
      n.id = 0;
      n.link = clip.link != 0;
      n.media = 0;
      const Media* src = t.findMedia(clip.media);
      return std::pair{n, src->isTitle() ? src->title->text : src->path};
    };
    const auto clips = [&](const Timeline& t) {
      std::vector<std::vector<std::pair<Clip, std::string>>> out;
      for (const Track& track : t.tracks) {
        out.emplace_back();
        for (const Clip& clip : track.clips) out.back().push_back(normal(t, clip));
      }
      return out;
    };
    auto want = clips(before);
    want[0][2].first.out -= 1;  // the half tick: see above
    // Y of `d` was keyed only by sampling; it folds back to the static field.
    EXPECT(clips(*round) == want);
    EXPECT(round->tracks.size() == before.tracks.size());
    for (std::size_t i = 0; i < before.tracks.size(); ++i) EXPECT(round->tracks[i].kind == before.tracks[i].kind);
    for (const std::uint32_t id : {*hello, *plain}) {
      const Media& in = *before.findMedia(id);
      EXPECT(std::any_of(round->media.begin(), round->media.end(), [&](const Media& m) { return m == Media{m.id, in.path, in.duration, in.has_video, in.has_audio, in.width, in.height, in.title}; }));
    }

    // What FCPXML cannot say, said: effects, markers, dissolves.
    Project y(before);
    ClipEffects fx;
    fx.saturation = 50;
    fx.crop_l = 100;
    REQUIRE(y.setClipEffects(*c, fx) && y.setMarker({kSecond, 1, "m"}) && y.setClipLabel(*b, 3));
    (void)toFcpxml(y.timeline(), "Depth", &dropped);
    EXPECT((dropped == Dropped{"1 clip(s) with effects (colour, crop)", "1 clip colour label(s)", "1 timeline marker(s)"}));
    // And what an EDL cannot (the linked picture carries its sound's gain).
    (void)toEdl(y.timeline(), "Depth", &dropped);
    const auto has = [&dropped](const std::string& line) {
      return std::find(dropped.begin(), dropped.end(), line) != dropped.end();
    };
    EXPECT(has("4 retimed clip(s), written as their source range") && has("2 clip(s) with gain or fades") &&
           has("4 clip(s) on tracks other than V1 and A1 (V2, V3)") && has("1 timeline marker(s)") &&
           has("1 clip colour label(s)") && dropped.size() == 6);
    EXPECT(std::any_of(dropped.begin(), dropped.end(), [](const std::string& l) { return l.find("clip(s) with keyframes (gain)") != std::string::npos; }));
  }
  // Import of what the editor does not have: each kind listed once, counted.
  {
    const std::string xml = R"(<?xml version="1.0"?><fcpxml version="1.10"><resources>
<format id="f" frameDuration="1/25s" width="1280" height="720"/>
<effect id="blur" name="Gaussian Blur" uid="x"/>
<asset id="s" start="0s" duration="100s" hasVideo="1" hasAudio="1"><media-rep kind="original-media" src="file:///m/src.mov"/></asset>
</resources><library><event><project name="p"><sequence format="f" tcStart="3600s"><spine>
 <asset-clip ref="s" offset="3600s" start="10s" duration="4s">
   <adjust-transform position="10 0" rotation="15"/>
   <asset-clip ref="s" lane="1" offset="11s" start="50s" duration="2s">
     <adjust-crop mode="trim"><trim-rect left="5"/></adjust-crop>
     <adjust-transform position="10 -5" scale="0.5 0.5"/>
     <filter-video ref="blur" name="Gaussian Blur"><param name="Amount" value="10"/></filter-video>
   </asset-clip>
   <marker start="11s" value="m"/>
 </asset-clip>
 <transition name="Cross Dissolve" offset="3604s" duration="1s"/>
 <asset-clip ref="missing" offset="3604s" duration="2s"/>
 <foo/>
 <sync-clip offset="3606s" duration="2s"><asset-clip ref="s" duration="2s"/></sync-clip>
</spine></sequence></project></event></library></fcpxml>)";
    Dropped dropped;
    const auto t = fromFcpxml(xml, emptyTimeline(), &dropped);
    REQUIRE(t.has_value());
    EXPECT((dropped == Dropped{"2 picture-and-sound clip(s), read as picture only", "1 rotation(s)",
                               "1 clip adjustment(s) (adjust-crop)", "1 video effect(s) (Gaussian Blur)", "1 marker(s)",
                               "1 transition(s), read as cuts (Cross Dissolve)", "1 clip(s) with no matching source",
                               "1 unknown element(s) (<foo>)",
                               "1 compound, synchronized, multicam or caption item(s) (<sync-clip>)",
                               "1 placement or opacity on V1 clip(s)"}));
    EXPECT(t->rate == (FrameRate{25, 1}) && t->width == 1280 && t->height == 720);
    REQUIRE(t->tracks.size() == 3 && t->tracks[0].clips.size() == 1 && t->tracks[1].clips.size() == 1);
    const Clip& base = t->tracks[0].clips[0];
    EXPECT(base.start == 0 && base.in == 10 * kSecond && base.out == 14 * kSecond && base.pos_x == 0);
    // Anchored at the parent's local 11 s = timeline 1 s; 10 % of 720 px = 72 px = 562.5/10000 of 1280.
    const Clip& up = t->tracks[1].clips[0];
    EXPECT(up.start == kSecond && up.in == 50 * kSecond && up.pos_x == 563 && up.pos_y == 500 && up.scale == 5000);
  }
  // EDL import: the same, for what CMX3600 can say and the editor cannot.
  {
    Project x;
    x.addMedia(media("/m/One Take.mp4", 20 * kSecond));
    const std::string edl =
        "TITLE: x\nFCM: NON-DROP FRAME\n\n"
        "001  AX       V     C        00:00:01:00 00:00:03:00 00:00:00:00 00:00:02:00\n* FROM CLIP NAME: One Take.mp4\n"
        "002  AX       B     C        00:00:00:00 00:00:01:00 00:00:02:00 00:00:03:00\n* FROM CLIP NAME: One Take.mp4\n"
        "003  AX       V     W001 010 00:00:05:00 00:00:06:00 00:00:02:00 00:00:03:00\n* FROM CLIP NAME: One Take.mp4\n"
        "M2   AX       050.0                00:00:05:00\n"
        "004  AX       A     C        00:00:00:00 00:00:01:00 00:00:03:00 00:00:04:00\n* FROM CLIP NAME: nowhere.mov\n"
        "005  AX       V     C        00:00:00:00 00:00:01:00 00:00:03:00 00:00:04:00\n";
    Dropped dropped;
    const auto t = fromEdl(edl, x.timeline(), x.timeline().rate, &dropped);
    REQUIRE(t.has_value());
    EXPECT((dropped == Dropped{"1 event(s) on channels other than V and A (B)",
                               "1 wipe or key transition(s), read as cuts (W001)", "1 speed change(s) (M2 lines)",
                               "1 event(s) with no FROM CLIP NAME", "1 event(s) with no matching source (nowhere.mov)"}));
    EXPECT(t->tracks[0].clips.size() == 2);
  }

  // Editing depth (version 6): slip, slide, roll, ripple trims, markers,
  // labels, track remove/reorder.
  {
    Project e;
    const auto m = e.addMedia(media("/m/e.mp4", 20 * kSecond));
    const auto a = e.appendClip(0, *m, 2 * kSecond, 5 * kSecond);  // 0-3
    const auto b = e.appendClip(0, *m, 8 * kSecond, 10 * kSecond); // 3-5
    const auto c = e.appendClip(0, *m, 12 * kSecond, 14 * kSecond);// 5-7
    REQUIRE(a && b && c);
    const auto at = [&e](std::uint32_t id) {
      const auto ref = e.timeline().findClip(id);
      return e.timeline().tracks[ref->track].clips[ref->index];
    };
    EXPECT(e.slip(*b, kSecond) && at(*b).in == 9 * kSecond && at(*b).start == 3 * kSecond && at(*b).duration() == 2 * kSecond);
    EXPECT(!e.slip(*b, 20 * kSecond));  // past the source
    EXPECT(e.slide(*b, kSecond / 2));
    EXPECT(at(*a).end() == at(*b).start && at(*b).end() == at(*c).start && at(*c).end() == 7 * kSecond &&
           at(*b).duration() == 2 * kSecond);
    EXPECT(e.roll(*a, -kSecond / 2) && at(*a).end() == 3 * kSecond && at(*b).start == 3 * kSecond &&
           at(*b).end() == 5 * kSecond + kSecond / 2);
    EXPECT(e.rippleTrimEnd(*a, -kSecond) && at(*a).end() == 2 * kSecond && at(*b).start == 2 * kSecond &&
           at(*c).end() == 6 * kSecond);
    EXPECT(e.rippleTrimStart(*b, kSecond / 2) && at(*b).start == 2 * kSecond && at(*c).start == at(*b).end());
    EXPECT(validate(e.timeline()).empty());
    EXPECT(e.setMarker({kSecond, 2, "Beat"}) && e.setMarker({3 * kSecond, 0, ""}) && e.timeline().markers.size() == 2);
    EXPECT(e.setClipMarker(*c, {kSecond / 2, 4, "cue"}) && e.setClipLabel(*c, 3));
    EXPECT(!e.setClipLabel(*c, 9));
    const auto right = e.split(*c, at(*c).start + kSecond / 4);
    EXPECT(right && at(*c).markers.empty() && at(*right).markers.size() == 1);
    const auto v2 = e.addTrack(TrackKind::Video);
    const auto a2 = e.addTrack(TrackKind::Audio);
    REQUIRE(v2 && a2);
    EXPECT(e.moveTrack(*v2, 0));            // V2 below V1 (no placements/dissolves to break)
    EXPECT(!e.moveTrack(0, *a2));           // across kinds: refused
    EXPECT(e.removeTrack(0) && e.timeline().tracks[0].clips.size() == 4);  // the empty one went
    EXPECT(!e.removeTrack(0));              // the last video track stays
    const auto saved = parse(serialize(e.timeline()));
    EXPECT(saved && *saved == e.timeline());
    EXPECT(!parse("wam-timeline 5\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n"
                  "track video 5 -\ntrack audio 6 -\nmarker 0 1 -\nend\n"));
  }

  // Keyframes (version 5): kept on their content by split and trim, saved.
  {
    Project kp;
    const auto m = kp.addMedia(media("/m/k.mp4", 10 * kSecond));
    const auto base = kp.appendClip(0, *m, 0, 4 * kSecond);
    const auto v2 = kp.addTrack(TrackKind::Video);
    const auto c = kp.appendClip(*v2, *m, 0, 4 * kSecond);
    REQUIRE(base && c);
    EXPECT(kp.setKeyframe(*c, KeyParam::Opacity, {kSecond, 0, true}));
    EXPECT(kp.setKeyframe(*c, KeyParam::Opacity, {3 * kSecond, 10000, false}));
    EXPECT(!kp.setKeyframe(*base, KeyParam::Opacity, {kSecond, 0, false}));  // V1: no picture keys
    EXPECT(!kp.setKeyframe(*c, KeyParam::Opacity, {5 * kSecond, 0, false}));  // off the clip
    const auto right = kp.split(*c, 2 * kSecond);
    REQUIRE(right);
    const auto keysOf = [&kp](std::uint32_t id) {
      const auto ref = kp.timeline().findClip(id);
      return kp.timeline().tracks[ref->track].clips[ref->index].keys[std::size_t(KeyParam::Opacity)];
    };
    EXPECT(keysOf(*c).size() == 1 && keysOf(*c)[0].at == kSecond);
    EXPECT(keysOf(*right).size() == 1 && keysOf(*right)[0].at == kSecond);  // 3 s - 2 s
    EXPECT(kp.trimStart(*right, 2 * kSecond + kSecond / 2));
    EXPECT(keysOf(*right).size() == 1 && keysOf(*right)[0].at == kSecond / 2);  // same content
    const auto back = parse(serialize(kp.timeline()));
    EXPECT(back && *back == kp.timeline());
    const std::string v4 = "wam-timeline 4\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n"
                           "track video 5 -\nclip 2 1 0 705600000 0 sat=50\ntrack audio 6 -\nend\n";
    const auto migrated = parse(v4);
    EXPECT(migrated && migrated->tracks[0].clips[0].effects.saturation == 50);
    EXPECT(!parse("wam-timeline 4\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n"
                  "track video 5 -\nclip 2 1 0 705600000 0\nkey 2 gain 0 0 linear\ntrack audio 6 -\nend\n"));
  }
  // Version-3 syntax is refused in older files, and malformed fields always.
  const std::string head3 = "wam-timeline 3\nrate 30 1\nsize 1920 1080\nnext 9\nmedia 1 3528000000 1 1 320 180 /a.mp4\n";
  EXPECT(parse(head3 + "track video 5 -\nclip 2 1 0 705600000 0 gain=-300 fin=23520000\ntrack audio 6 m\nend\n").has_value());
  EXPECT(!parse(head3 + "track video 5 -\nclip 2 1 0 705600000 0 gain=-300 gain=1\ntrack audio 6 -\nend\n"));
  EXPECT(!parse(head3 + "track video 5 -\nclip 2 1 0 705600000 0 bogus=1\ntrack audio 6 -\nend\n"));
  EXPECT(!parse(head3 + "track video 5 x\ntrack audio 6 -\nend\n"));
  EXPECT(!parse(head3 + "track video 5 -\nclip 2 1 0 705600000 0 link=7\ntrack audio 6 -\nend\n"));
  EXPECT(!parse(head3 + "track video\ntrack audio\nend\n"));  // ids required
  EXPECT(!parse(v1.substr(0, v1.find("clip")) + "clip 2 1 0 705600000 0 gain=1\ntrack audio\nend\n"));
}

void unitFormat() {
  EXPECT((FrameRate{30000, 1001}.frameTicks() * 30000 == kTicksPerSecond * 1001));
  EXPECT((FrameRate{30, 1}.frameTicks() == kFrame));
  EXPECT((FrameRate{11, 1}.frameTicks() == 0));  // 1/11 s is not a whole tick count
  EXPECT(snapToFrame(1.0 / 30 * 7 + 0.001, FrameRate{}) == 7 * kFrame);
  EXPECT(snapToFrame(-3, FrameRate{}) == 0 && snapToFrame(0.0 / 0.0, FrameRate{}) == 0);

  Project p;
  const auto a = p.addMedia(media("/Volumes/My Disk/100%\tcut\x7f.mov", 5 * kSecond));
  REQUIRE(a);
  REQUIRE(p.appendClip(0, *a, kFrame, 2 * kSecond));
  REQUIRE(p.appendClip(1, *a, 0, kSecond));
  const std::string text = serialize(p.timeline());
  EXPECT(text.find("My%20Disk/100%25%09cut%7F.mov") != std::string::npos);
  std::string error;
  const auto back = parse(text, &error);
  EXPECT(back && *back == p.timeline());

  const auto rejects = [](std::string body, const char* why) {
    std::string error;
    const bool refused = !parse(body, &error).has_value();
    expect(refused && !error.empty(), std::string("parse must refuse: ") + why);
  };
  const std::string head = "wam-timeline 1\nrate 30 1\nsize 1920 1080\nnext 9\n";
  const std::string head2 = "wam-timeline 2\nrate 30 1\nsize 1920 1080\nnext 9\n";
  const std::string m = "media 1 3528000000 1 1 320 180 /a.mp4\n";
  rejects("", "empty");
  rejects("wam-timeline 8\nrate 30 1\nsize 1920 1080\nnext 9\nend\n", "future version");
  const std::string two = "clip 2 1 705600000 1411200000 0\nclip 3 1 1411200000 2116800000 705600000\n";
  EXPECT(parse(head2 + m + "track video\n" + two + "dissolve 2 23520000\ntrack audio\nend\n").has_value());
  rejects(head + m + "track video\n" + two + "dissolve 2 23520000\nend\n", "dissolve in a version-1 file");
  rejects(head2 + m + "track video\n" + two + "dissolve 3 23520000\nend\n", "dissolve with no next clip");
  rejects(head2 + m + "track video\n" + two + "dissolve 2 23520001\nend\n", "odd dissolve");
  rejects(head2 + m + "track video\n" + two + "dissolve 2 23520000\ndissolve 2 23520000\nend\n", "two dissolves at a cut");
  rejects(head2 + m + "track video\nclip 2 1 705600000 1411200000 0\nclip 3 1 0 705600000 705600000\ndissolve 2 23520000\nend\n",
          "dissolve without a handle before the incoming clip");
  rejects(head2 + m + "track video\ntrack audio\n" + two + "dissolve 2 23520000\nend\n", "dissolve on an audio track");
  EXPECT(parse(head2 + m + "track video\ntrack video\n" + two + "dissolve 2 23520000\ntrack audio\nend\n").has_value());
  rejects(head + m + "track video\nclip 2 1 0 705600000 0\n", "truncated");
  rejects(head + m + "track video\nclip 2 1 0 705600000 0\nend", "unterminated");
  rejects(head + "media 1 3528000000 1 1 320 180 a.mp4\ntrack video\nend\n", "relative path");
  rejects(head + "media 1 3528000000 1 1 320 180 /a%zz.mp4\ntrack video\nend\n", "bad escape");
  rejects(head + "media 1 3528000000 1 1 320 180 /a%2\ntrack video\nend\n", "short escape");
  rejects(head + m + "track video\nclip 2 1 0 705600000 0\nclip 3 1 0 705600000 0\nend\n", "overlap");
  rejects(head + m + "track video\nclip 2 1 -1 705600000 0\nend\n", "negative in");
  rejects(head + m + "track video\nclip 2 1 0 99999999999999999999 0\nend\n", "overflowing number");
  rejects(head + m + "track video\nclip 2 1 0 4000000000 0\nend\n", "out past the source");
  rejects(head + m + "track video\nclip 9 1 0 705600000 0\nend\n", "id not below next");
  rejects(head + m + "track video\nclip 1 1 0 705600000 0\nend\n", "clip id reuses a media id");
  rejects(head + m + "track video\nclip 2 7 0 705600000 0\nend\n", "missing media");
  rejects(head + "media 1 3528000000 0 1 0 0 /a.mp4\ntrack video\nclip 2 1 0 705600000 0\nend\n",
          "audio-only media on a video track");
  rejects(head + m + "track video\nend\nend\n", "content after end");
  rejects(head + m + "track video\nclip  2 1 0 705600000 0\nend\n", "double space");
  rejects(head + m + "track video\nclip +2 1 0 705600000 0\nend\n", "signed id");
  rejects(head + "track video\n" + m + "end\n", "media after a track");
  rejects("wam-timeline 1\nrate 30 0\nsize 1920 1080\nnext 9\ntrack video\nend\n", "zero denominator");
  rejects("wam-timeline 1\nrate 30 1\nsize 1921 1080\nnext 9\ntrack video\nend\n", "odd width");
  rejects(head + "end\n", "no tracks");
  rejects(head + m + "track video\nend\n" + std::string(1, '\0'), "NUL byte");
  EXPECT(parse(head + m + "track video\nclip 2 1 0 705600000 0\ntrack audio\nend\n").has_value());
}

// A random project built through Project's operations, checking the
// accounting rule of each operation as it goes.
// Rounding room for edits that cut retimed clips: two ticks per clip off
// unity speed (each cut piece is rounded to a whole tick).
Ticks retimedSlack(const Track& track) {
  Ticks n = 0;
  for (const Clip& c : track.clips) n += c.speed != kSpeedUnity ? 2 : 0;
  return n;
}

struct Walk {
  Project project;
  std::vector<std::uint32_t> media;
  bool accounting_held = true;
  int first_failed_op = -1;  // the op that first broke the accounting
  std::string trace;

  Ticks frameTime(Random& r, Ticks limit) {
    return r.range(0, std::max<Ticks>(limit / kFrame, 1)) * kFrame;
  }

  std::uint32_t someClip(Random& r) const {
    std::vector<std::uint32_t> ids;
    for (const Track& t : project.timeline().tracks)
      for (const Clip& c : t.clips) ids.push_back(c.id);
    return ids.empty() ? 0 : ids[static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(ids.size()) - 1))];
  }

  void step(Random& r) {
    const Timeline before = project.timeline();
    const Ticks horizon = before.duration() + 4 * kSecond;
    const auto op = r.range(0, 28);
    const std::size_t track = static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(before.tracks.size()) - 1));
    const std::uint32_t clip = someClip(r);
    trace += std::to_string(op) + ' ';
    const bool held_before = accounting_held;
    struct Note {
      Walk& w;
      bool held;
      std::int64_t op;
      ~Note() {
        if (held && !w.accounting_held && w.first_failed_op < 0) w.first_failed_op = int(op);
      }
    } note{*this, held_before, op};
    switch (op) {
      case 0:
      case 1: {  // insert (or append)
        const std::uint32_t m = media[static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(media.size()) - 1))];
        const Media* source = before.findMedia(m);
        if (source == nullptr) break;  // its addMedia was undone
        const Ticks in = frameTime(r, source->duration - kFrame);
        const Ticks out = std::min(source->duration, in + kFrame + frameTime(r, source->duration));
        const Ticks at = op == 0 ? frameTime(r, horizon) : before.tracks[track].end();
        if (project.insertClip(track, m, in, out, at)) {
          const Track& now = project.timeline().tracks[track];
          accounting_held &= contentOf(now) == contentOf(before.tracks[track]) + (out - in);
          accounting_held &= now.end() == std::max(before.tracks[track].end(), at) + (out - in) ||
                             (at > before.tracks[track].end() && now.end() == at + (out - in));
        }
        break;
      }
      case 2:
        if (const auto ref = before.findClip(clip)) {
          const Clip& c = before.tracks[ref->track].clips[ref->index];
          if (project.split(clip, c.start + frameTime(r, c.duration()))) {
            accounting_held &= std::abs(contentOf(project.timeline().tracks[ref->track]) -
                                        contentOf(before.tracks[ref->track])) <= retimedSlack(before.tracks[ref->track]);
            accounting_held &= project.timeline().duration() == before.duration();
          }
        }
        break;
      case 3:
        if (project.splitAll(frameTime(r, horizon)) > 0)
          accounting_held &= project.timeline().duration() == before.duration();
        break;
      case 4:
        if (const auto ref = before.findClip(clip)) {
          const Clip c = before.tracks[ref->track].clips[ref->index];
          if (project.rippleDelete(clip)) {
            const Track& was = before.tracks[ref->track];
            const Track& now = project.timeline().tracks[ref->track];
            accounting_held &= contentOf(now) == contentOf(was) - c.duration();
            if (gapFree(was)) accounting_held &= now.end() == was.end() - c.duration();
          }
        }
        break;
      case 5:
        if (const auto ref = before.findClip(clip)) {
          const Clip& c = before.tracks[ref->track].clips[ref->index];
          project.trimStart(clip, std::max<Ticks>(0, c.start + (r.range(-30, 30) * kFrame)));
        }
        break;
      case 6:
        if (const auto ref = before.findClip(clip)) {
          const Clip& c = before.tracks[ref->track].clips[ref->index];
          project.trimEnd(clip, std::max<Ticks>(0, c.end() + (r.range(-30, 30) * kFrame)));
        }
        break;
      case 7:
        project.move(clip, track, frameTime(r, horizon));
        break;
      case 8:
        if (const auto ref = before.findClip(clip)) {
          if (project.reorder(clip, static_cast<std::size_t>(r.range(0, 4)))) {
            const Track& was = before.tracks[ref->track];
            const Track& now = project.timeline().tracks[ref->track];
            accounting_held &= contentOf(now) == contentOf(was) && now.clips.size() == was.clips.size();
            if (gapFree(was)) accounting_held &= gapFree(now) && now.end() == was.end();
          }
        }
        break;
      case 9:
        project.undo();
        break;
      case 10:
        project.redo();
        break;
      case 11: {  // move a random subset together
        std::vector<std::uint32_t> ids;
        for (const Track& t : before.tracks)
          for (const Clip& c : t.clips)
            if (r.chance(1, 2)) ids.push_back(c.id);
        if (project.moveMany(ids, r.range(-40, 40) * kFrame)) {
          for (std::size_t i = 0; i < before.tracks.size(); ++i)
            accounting_held &= contentOf(project.timeline().tracks[i]) == contentOf(before.tracks[i]);
        }
        break;
      }
      case 12: {  // overwrite
        const std::uint32_t m = media[static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(media.size()) - 1))];
        const Media* source = before.findMedia(m);
        if (source == nullptr) break;
        const Ticks in = frameTime(r, source->duration - kFrame);
        const Ticks out = std::min(source->duration, in + kFrame + frameTime(r, source->duration));
        const Ticks at = frameTime(r, horizon);
        const bool fits = before.tracks[track].kind == TrackKind::Video ? source->has_video : source->has_audio;
        const auto id = project.overwriteClip(track, m, in, out, at);
        accounting_held &= id.has_value() == fits;  // overwrite never collides
        if (id) {
          // What lay inside [at, at + len) is gone, everything outside stays.
          const Ticks end = at + (out - in);
          Ticks covered = 0;
          for (const Clip& c : before.tracks[track].clips)
            covered += std::max<Ticks>(0, std::min(end, c.end()) - std::max(at, c.start));
          const Track& now = project.timeline().tracks[track];
          // (Splitting a clip off unity speed rounds each piece to whole
          // ticks: allow two per clip that is not at 64/64.)
          accounting_held &= std::abs(contentOf(now) - (contentOf(before.tracks[track]) - covered + (out - in))) <=
                             retimedSlack(before.tracks[track]);
          for (const Clip& c : now.clips)
            if (c.id != *id) accounting_held &= c.end() <= at || c.start >= end;
        }
        break;
      }
      case 14:  // dissolve at a clip's cut
        if (clip != 0) {
          const Ticks total = before.duration();
          if (project.addTransition(clip, r.range(1, 60) * kFrame))
            accounting_held &= project.timeline().duration() == total;
        }
        break;
      case 15:
        if (clip != 0) project.removeTransition(clip);
        break;
      case 16:
        if (before.tracks.size() < 6) project.addTrack(r.chance(1, 2) ? TrackKind::Video : TrackKind::Audio);
        break;
      case 17:  // sound
        if (clip != 0)
          project.setClipSound(clip, std::int32_t(r.range(-6000, 1200)), r.range(0, 20) * kFrame, r.range(0, 20) * kFrame);
        break;
      case 18:  // speed
        if (clip != 0) project.setClipSpeed(clip, std::int32_t(r.range(kMinimumSpeed, kMaximumSpeed)));
        break;
      case 19:  // placement
        if (clip != 0)
          project.setClipPlacement(clip, std::int32_t(r.range(-10000, 10000)), std::int32_t(r.range(-10000, 10000)),
                                   std::int32_t(r.range(500, 40000)), std::int32_t(r.range(0, 10000)));
        break;
      case 20: {  // link a clip to an aligned partner, or unlink it
        const std::uint32_t other = someClip(r);
        if (clip != 0 && !project.unlink(clip)) project.link(clip, other);
        break;
      }
      case 22: {  // an effect stack, sometimes out of range (refused)
        if (clip == 0) break;
        ClipEffects fx;
        fx.exposure_cev = std::int32_t(r.range(-450, 450));
        fx.contrast = std::int32_t(r.range(0, 210));
        fx.saturation = std::int32_t(r.range(0, 210));
        fx.temperature = std::int32_t(r.range(-100, 100));
        fx.crop_l = std::int32_t(r.range(0, 4600));
        fx.crop_r = std::int32_t(r.range(0, 4500));
        fx.rotation_cdeg = std::int32_t(r.range(-18000, 18000));
        fx.flip_h = r.chance(1, 2);
        fx.flip_v = r.chance(1, 3);
        project.setClipEffects(clip, fx);
        break;
      }
      case 23: {  // a keyframe (refused where its property does not apply)
        if (clip == 0) break;
        const auto ref = project.timeline().findClip(clip);
        const Ticks length = project.timeline().tracks[ref->track].clips[ref->index].duration();
        const auto param = KeyParam(r.range(0, 4));
        const std::int32_t value = param == KeyParam::Gain ? std::int32_t(r.range(-6000, 1200))
                                 : param == KeyParam::Scale ? std::int32_t(r.range(500, 40000))
                                 : param == KeyParam::Opacity ? std::int32_t(r.range(0, 10000))
                                                              : std::int32_t(r.range(-10000, 10000));
        project.setKeyframe(clip, param, {r.range(0, length), value, r.chance(1, 2)});
        break;
      }
      case 24:  // slip / slide / roll by a few frames
        if (clip != 0) {
          const Ticks d = r.range(-10, 10) * kFrame;
          switch (r.range(0, 2)) {
            case 0: project.slip(clip, d); break;
            case 1: project.slide(clip, d); break;
            default: project.roll(clip, d);
          }
        }
        break;
      case 25:  // ripple trims
        if (clip != 0) {
          if (r.chance(1, 2)) project.rippleTrimEnd(clip, r.range(-10, 10) * kFrame);
          else project.rippleTrimStart(clip, r.range(-10, 10) * kFrame);
        }
        break;
      case 26:  // markers and labels
        project.setMarker({r.range(0, 300) * kFrame, std::uint8_t(r.range(0, 7)), r.chance(1, 2) ? "m" : ""});
        if (clip != 0) project.setClipMarker(clip, {r.range(0, 30) * kFrame, std::uint8_t(r.range(0, 7)), "c d"});
        if (clip != 0) project.setClipLabel(clip, std::uint8_t(r.range(0, 7)));
        break;
      case 27:  // track remove / reorder
        if (r.chance(1, 2)) project.removeTrack(std::size_t(r.range(0, std::int64_t(before.tracks.size()) - 1)));
        else project.moveTrack(std::size_t(r.range(0, std::int64_t(before.tracks.size()) - 1)),
                               std::size_t(r.range(0, std::int64_t(before.tracks.size()) - 1)));
        break;
      case 21: {  // track switches: survive the next undo
        const std::size_t t = static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(before.tracks.size()) - 1));
        TrackFlags f;
        f.locked = r.chance(1, 2);
        f.muted = r.chance(1, 2);
        f.solo = r.chance(1, 3);
        f.hidden = r.chance(1, 3);
        project.setTrackFlags(t, f);
        const std::uint32_t id = project.timeline().tracks[t].id;
        if (project.undo()) {
          for (const Track& tr : project.timeline().tracks)
            if (tr.id == id) accounting_held &= tr.flags == f;
          project.redo();
        }
        break;
      }
      default: {  // remove a random subset, rippling or lifting
        std::vector<std::uint32_t> ids;
        Ticks removed = 0;
        for (const Track& t : before.tracks)
          for (const Clip& c : t.clips)
            if (r.chance(1, 3)) {
              ids.push_back(c.id);
              removed += c.duration();
            }
        const bool ripple = r.chance(1, 2);
        if (project.removeClips(ids, ripple)) {
          Ticks was = 0, now = 0;
          for (std::size_t i = 0; i < before.tracks.size(); ++i) {
            was += contentOf(before.tracks[i]);
            now += contentOf(project.timeline().tracks[i]);
            if (ripple && gapFree(before.tracks[i])) accounting_held &= gapFree(project.timeline().tracks[i]);
          }
          accounting_held &= now == was - removed;
        }
        break;
      }
    }
  }

  void seed(Random& r) {
    const int count = static_cast<int>(r.range(1, 3));
    for (int i = 0; i < count; ++i) {
      const bool video = i == 0 || r.chance(2, 3);
      const bool audio = !video || r.chance(1, 2);
      const auto id = project.addMedia(
          wam::editor::Media{0, "/synthetic/source " + std::to_string(i) + ".mp4",
                             (r.range(1, 120)) * kFrame * 5, video, audio, video ? 640 : 0, video ? 360 : 0});
      media.push_back(*id);
    }
  }
};

void properties() {
  // No two clips on a track overlap, every reference resolves, every source
  // range is in bounds -- after ANY sequence of operations, including undo
  // and redo -- and each operation's duration accounting holds.
  wam::test::forAll("timeline stays valid and accounted", 0x7100, 300, [](Random& r, std::ostream& describe) {
    Walk walk;
    walk.seed(r);
    const int steps = static_cast<int>(r.range(1, 80));
    for (int i = 0; i < steps; ++i) {
      walk.step(r);
      if (const std::string why = validate(walk.project.timeline()); !why.empty() || !walk.accounting_held) {
        describe << "ops " << walk.trace << "-> " << (why.empty() ? "accounting (op " + std::to_string(walk.first_failed_op) + ")" : why);
        return false;
      }
    }
    return true;
  });

  // undo then redo is the identity, and redo then undo is too.
  wam::test::forAll("undo/redo are inverses", 0x7200, 300, [](Random& r, std::ostream& describe) {
    Walk walk;
    walk.seed(r);
    const int steps = static_cast<int>(r.range(1, 60));
    for (int i = 0; i < steps; ++i) walk.step(r);
    const Timeline now = walk.project.timeline();
    if (walk.project.undo() && !(walk.project.redo() && walk.project.timeline() == now)) {
      describe << "undo;redo changed the timeline after " << walk.trace;
      return false;
    }
    if (walk.project.redo()) {
      const Timeline redone = walk.project.timeline();
      if (!(walk.project.undo() && walk.project.redo() && walk.project.timeline() == redone)) {
        describe << "redo;undo;redo changed the timeline after " << walk.trace;
        return false;
      }
    }
    // Under the history depth, undoing everything reaches the empty project.
    // (Track switches are not edits, so they stay.)
    while (walk.project.undo()) {}
    Timeline unswitched = walk.project.timeline();
    for (Track& track : unswitched.tracks) track.flags = {};
    if (!(unswitched == emptyTimeline())) {
      describe << "full undo did not reach the empty project after " << walk.trace;
      return false;
    }
    return true;
  });

  // A range of a timeline is a valid timeline holding exactly what lay in
  // that range, starting at zero.
  wam::test::forAll("extracted ranges hold what lay in them", 0x7600, 300, [](Random& r, std::ostream& describe) {
    Walk walk;
    walk.seed(r);
    for (int i = 0, n = static_cast<int>(r.range(1, 40)); i < n; ++i) walk.step(r);
    const Timeline& t = walk.project.timeline();
    const Ticks from = r.range(0, 200) * kFrame;
    const Ticks to = from + r.range(1, 200) * kFrame;
    const Timeline cut = extractRange(t, from, to);
    bool ok = validate(cut).empty() && cut.duration() <= to - from;
    for (std::size_t i = 0; i < t.tracks.size(); ++i) {
      Ticks inside = 0;
      for (const Clip& c : t.tracks[i].clips) inside += std::max<Ticks>(0, std::min(to, c.end()) - std::max(from, c.start));
      // A clip off normal speed may lose a tick at each cut end to rounding
      // between timeline and source time.
      const Ticks got = contentOf(cut.tracks[i]);
      const auto slack = static_cast<Ticks>(4 * cut.tracks[i].clips.size());  // up to 2 ticks per end
      if (got > inside || got + slack < inside) {
        describe << "track " << i << " holds " << got << " of " << inside << "; ";
        ok = false;
      }
    }
    if (const std::string why = validate(cut); !why.empty()) describe << why << "; ";
    if (!ok) describe << "range " << from << ".." << to << " after " << walk.trace;
    return ok;
  });

  // save -> load is exact.
  wam::test::forAll("project file round-trips", 0x7300, 300, [](Random& r, std::ostream& describe) {
    Walk walk;
    walk.seed(r);
    const int steps = static_cast<int>(r.range(0, 60));
    for (int i = 0; i < steps; ++i) walk.step(r);
    std::string error;
    const auto back = parse(serialize(walk.project.timeline()), &error);
    if (!back || !(*back == walk.project.timeline())) {
      describe << "round trip failed (" << error << ") after " << walk.trace;
      return false;
    }
    return true;
  });

  // The loader is a trust boundary: a damaged file is refused or yields a
  // timeline that still satisfies every invariant -- never a crash, never an
  // invalid model.
  wam::test::forAll("damaged project files never load invalid", 0x7400, 2000, [](Random& r, std::ostream& describe) {
    Walk walk;
    walk.seed(r);
    for (int i = 0; i < 20; ++i) walk.step(r);
    std::string text = serialize(walk.project.timeline());
    const int damage = static_cast<int>(r.range(1, 4));
    static const char kBytes[] = {'0', '9', '-', ' ', '\n', '%', '/', 'x', '\0', '\r', '1'};
    for (int i = 0; i < damage && !text.empty(); ++i) {
      const auto at = static_cast<std::size_t>(r.range(0, static_cast<std::int64_t>(text.size()) - 1));
      switch (r.range(0, 3)) {
        case 0: text[at] = r.pick(kBytes); break;
        case 1: text.insert(text.begin() + static_cast<std::ptrdiff_t>(at), r.pick(kBytes)); break;
        case 2: text.erase(at, 1); break;
        default: text.resize(at); break;
      }
    }
    const auto loaded = parse(text);
    if (loaded && !validate(*loaded).empty()) {
      describe << "loaded an invalid timeline";
      return false;
    }
    if (loaded && !(parse(serialize(*loaded)) == loaded)) {
      describe << "a loaded timeline did not round-trip";
      return false;
    }
    return true;
  });
}

// The undo history against a reference: a naive history of whole timeline
// copies, kept beside the Project through random edits (touching every
// field the snapshot encoding stores), undos, redos, squashes and track
// switches. After every operation the two must agree exactly.
struct ReferenceHistory {
  std::vector<Timeline> past, future;
  static void carry(Timeline& into, const Timeline& from) {
    for (Track& track : into.tracks)
      for (const Track& current : from.tracks)
        if (current.id == track.id) track.flags = current.flags;
  }
  void edited(const Timeline& before) {
    past.push_back(before);
    future.clear();
    if (past.size() > Project::kHistoryDepth) past.erase(past.begin());
  }
  void step(std::vector<Timeline>& from, std::vector<Timeline>& to, Timeline& current) {
    if (from.empty()) return;
    to.push_back(current);
    Timeline restored = std::move(from.back());
    from.pop_back();
    carry(restored, current);
    current = std::move(restored);
  }
};

bool randomHistoryOp(Random& r, Project& p, ReferenceHistory& ref, Timeline& expected, std::string& trace) {
  const Timeline& t = p.timeline();
  std::vector<std::uint32_t> clips;
  for (const Track& track : t.tracks)
    for (const Clip& c : track.clips) clips.push_back(c.id);
  const auto anyClip = [&]() {
    return clips.empty() ? 0u : clips[static_cast<std::size_t>(r.range(0, std::int64_t(clips.size()) - 1))];
  };
  const auto anyTrack = [&]() { return static_cast<std::size_t>(r.range(0, std::int64_t(t.tracks.size()) - 1)); };
  const std::uint32_t source = t.media.empty() ? 0 : t.media[0].id;
  const auto op = r.range(0, 19);
  trace += std::to_string(op) + ' ';
  const Timeline before = t;
  bool edit = false;
  switch (op) {
    case 0: case 1: case 2:
      edit = p.appendClip(anyTrack(), source, r.range(0, 5) * kFrame, r.range(6, 90) * kFrame).has_value();
      break;
    case 3: {
      const std::uint32_t c = anyClip();
      const auto ref_ = t.findClip(c);
      if (ref_) {
        const Clip& clip = t.tracks[ref_->track].clips[ref_->index];
        edit = p.split(c, clip.start + r.range(1, 5) * kFrame).has_value();
      }
      break;
    }
    case 4: edit = p.rippleDelete(anyClip()); break;
    case 5: edit = p.setClipLabel(anyClip(), static_cast<std::uint8_t>(r.range(0, 7))); break;
    case 6: edit = p.setMarker({r.range(0, 100) * kFrame, static_cast<std::uint8_t>(r.range(0, 7)), "m\n" + std::to_string(r.range(0, 9))}); break;
    case 7: edit = p.addTrack(r.chance(1, 2) ? TrackKind::Video : TrackKind::Audio).has_value(); break;
    case 8: edit = p.removeTrack(anyTrack()); break;
    case 9: edit = p.moveTrack(anyTrack(), anyTrack()); break;
    case 10: {
      ClipEffects fx;
      fx.exposure_cev = int(r.range(-400, 400));
      fx.contrast = int(r.range(0, 200));
      fx.temperature = int(r.range(-100, 100));
      fx.crop_l = int(r.range(0, 2000));
      fx.crop_b = int(r.range(0, 2000));
      fx.rotation_cdeg = int(r.range(-18000, 18000));
      fx.flip_h = r.chance(1, 2);
      fx.flip_v = r.chance(1, 2);
      edit = p.setClipEffects(anyClip(), fx);
      break;
    }
    case 11:
      edit = p.setClipPlacement(anyClip(), int(r.range(-5000, 5000)), int(r.range(-5000, 5000)), int(r.range(500, 20000)),
                                int(r.range(0, 10000)));
      break;
    case 12:
      edit = p.setKeyframe(anyClip(), static_cast<KeyParam>(r.range(0, 4)),
                           {r.range(0, 5) * kFrame, int(r.range(0, 10000)), r.chance(1, 2)});
      break;
    case 13: edit = p.setClipMarker(anyClip(), {r.range(0, 5) * kFrame, 3, "clip marker"}); break;
    case 14: edit = p.setClipSound(anyClip(), int(r.range(-6000, 1200)), r.range(0, 2) * kFrame, r.range(0, 2) * kFrame); break;
    case 15: {
      Title title;
      title.text = "Title " + std::to_string(r.range(0, 99));
      title.font = r.chance(1, 2) ? "" : "Helvetica";
      title.align = static_cast<TitleAlign>(r.range(0, 2));
      title.place = static_cast<TitlePlace>(r.range(0, 2));
      title.rgba = static_cast<std::uint32_t>(r.next());
      edit = p.addTitle(title, r.range(1, 90) * kFrame).has_value();
      break;
    }
    case 16: {  // a track switch: not an edit, carried across undo/redo
      const std::size_t track = anyTrack();
      TrackFlags f{r.chance(1, 2), r.chance(1, 2), r.chance(1, 3), r.chance(1, 3)};
      if (p.setTrackFlags(track, f)) expected.tracks[track].flags = f;
      break;
    }
    case 17: {
      const auto steps = static_cast<std::size_t>(r.range(0, 4));
      const bool ok = p.squash(steps);
      if (ok != (steps != 0 && steps <= ref.past.size())) return false;
      if (ok) ref.past.erase(ref.past.end() - static_cast<std::ptrdiff_t>(steps) + 1, ref.past.end());
      break;
    }
    case 18: {
      const bool ok = p.undo();
      if (ok != !ref.past.empty()) return false;
      ref.step(ref.past, ref.future, expected);
      break;
    }
    default: {
      const bool ok = p.redo();
      if (ok != !ref.future.empty()) return false;
      ref.step(ref.future, ref.past, expected);
      break;
    }
  }
  if (edit) {
    ref.edited(before);
    expected = p.timeline();
  }
  return p.timeline() == expected && p.canUndo() == !ref.past.empty() && p.canRedo() == !ref.future.empty();
}

// A 2-hour, 6-track, 2,000-clip project: ui_editorscale's.
Timeline scaleTimeline() {
  Timeline t = emptyTimeline();
  t.tracks.clear();
  t.next_id = 100;
  t.media.push_back(media("/m/scale.mp4", 7300 * kSecond));
  t.media[0].id = 1;
  const std::pair<TrackKind, int> layout[] = {{TrackKind::Video, 600}, {TrackKind::Video, 300}, {TrackKind::Video, 100},
                                              {TrackKind::Audio, 500}, {TrackKind::Audio, 300}, {TrackKind::Audio, 200}};
  for (const auto& [kind, n] : layout) {
    Track track{kind, {}, {}, t.next_id++, {}};
    const Ticks span = 7200 * kSecond / n / kFrame * kFrame;
    for (int i = 0; i < n; ++i) {
      Clip c;
      c.id = t.next_id++;
      c.media = 1;
      c.out = span - kFrame;
      c.start = i * span;
      track.clips.push_back(c);
    }
    t.tracks.push_back(std::move(track));
  }
  return t;
}

void undoHistory() {
  wam::test::forAll("undo history matches a whole-snapshot reference", 0x7700, 300, [](Random& r, std::ostream& describe) {
    Project p;
    p.addMedia(media("/m/ref.mp4", 100 * kSecond));
    ReferenceHistory ref;
    ref.past.push_back(emptyTimeline());
    Timeline expected = p.timeline();
    std::string trace;
    for (int i = 0, n = int(r.range(1, 120)); i < n; ++i)
      if (!randomHistoryOp(r, p, ref, expected, trace)) {
        describe << "diverged from the reference after ops " << trace;
        return false;
      }
    // A copy of the Project carries an independent history.
    Project copy = p;
    while (copy.undo()) {}
    if (!(p.timeline() == expected) || p.canUndo() != !ref.past.empty()) {
      describe << "undoing a copy changed the original after " << trace;
      return false;
    }
    return true;
  });

  // The depth holds at scale, in little memory: 250 one-clip edits on a
  // 2,000-clip project keep the newest 200, each undoable.
  const Timeline big = scaleTimeline();
  REQUIRE(validate(big).empty());
  Project p(big);
  const std::uint32_t first = big.tracks[0].clips[0].id;
  const int edits = 250;
  const auto t0 = std::chrono::steady_clock::now();
  std::size_t base = 0;
  for (int i = 0; i < edits; ++i) {
    REQUIRE(p.setClipLabel(first, static_cast<std::uint8_t>(1 + i % 7)));
    if (i == 0) base = p.historyBytes();
  }
  const auto t1 = std::chrono::steady_clock::now();
  const std::size_t bytes = p.historyBytes();
  int undone = 0;
  while (p.undo()) ++undone;
  const auto t2 = std::chrono::steady_clock::now();
  const double edit_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / edits;
  const double undo_ms = std::chrono::duration<double, std::milli>(t2 - t1).count() / std::max(undone, 1);
  std::cout << "undo at 2,000 clips: " << edit_ms << " ms per edit, " << undo_ms << " ms per undo, "
            << bytes / 1024 << " KiB for " << undone << " steps (the first " << base / 1024 << " KiB, then "
            << (bytes - base) / std::max(undone - 1, 1) << " B/step)\n";
  EXPECT(undone == static_cast<int>(Project::kHistoryDepth));
  EXPECT(bytes < (std::size_t{2} << 20));
  EXPECT(p.timeline().tracks[0].clips[0].label == 1 + (edits - 201) % 7);
  // Generous (a loaded CI machine, any build type): the UI's whole budget
  // per edit is 16 ms, and the model's part is well under 1 ms in Release.
  EXPECT(edit_ms < 8 && undo_ms < 8);
  while (p.redo()) {}
  EXPECT(p.timeline().tracks[0].clips[0].label == 1 + (edits - 1) % 7);
  // The worst common case: a ripple at the front of the longest track
  // shifts every later clip, so each step re-stores that whole track.
  Project rip(big);
  REQUIRE(rip.rippleTrimEnd(first, -kFrame));
  const std::size_t rip_base = rip.historyBytes();
  for (int i = 0; i < 20; ++i) REQUIRE(rip.rippleTrimEnd(first, -kFrame));
  const std::size_t rip_step = (rip.historyBytes() - rip_base) / 20;
  std::cout << "undo at 2,000 clips, a ripple on the 600-clip track: " << rip_step << " B/step\n";
  EXPECT(rip_step < 8 * 1024);
}

}  // namespace

// Placing on several tracks at once, and sync lock.
void syncLock() {
  {  // A ripple insert into a linked picture and sound keeps the pair whole.
    Project p;
    const auto m = *p.addMedia(media("/m/a.mp4", 8 * kSecond));
    const auto n = *p.addMedia(media("/m/b.mp4", 6 * kSecond));
    const auto first = p.insertClips({0, 1}, m, 0, 8 * kSecond, 0);
    EXPECT(first && first->size() == 2);
    const auto ids = p.insertClips({0, 1}, n, kSecond, 3 * kSecond + 15 * kFrame, 2 * kSecond);
    EXPECT(ids && ids->size() == 2);
    const Timeline& t = p.timeline();
    EXPECT(t.tracks[0].clips.size() == 3 && t.tracks[1].clips.size() == 3);
    EXPECT(t.tracks[0].clips[2].start == 4 * kSecond + 15 * kFrame && t.tracks[1].clips[2].start == 4 * kSecond + 15 * kFrame);
    EXPECT(t.tracks[0].clips[1].link == (*ids)[1] && t.tracks[1].clips[1].link == (*ids)[0]);
    EXPECT(t.tracks[0].clips[2].link == t.tracks[1].clips[2].id);  // the split pieces stay linked
    EXPECT(validate(t).empty());
    // Inserting on the picture alone still moves its sound.
    EXPECT(p.insertClip(0, n, 0, kSecond, 0));
    EXPECT(p.timeline().tracks[1].clips.front().start == kSecond && validate(p.timeline()).empty());
    // Overwrite on both, retimed (fit-to-fill's 2x).
    const auto fit = p.overwriteClips({0, 1}, n, 0, 2 * kSecond, 0, 128);
    EXPECT(fit && p.timeline().tracks[0].clips.front().duration() == kSecond &&
           p.timeline().tracks[1].clips.front().speed == 128);
  }
  {  // The v7 switch round-trips, and is refused in a v6 file.
    Project p;
    TrackFlags f;
    f.sync_locked = true;
    EXPECT(p.setTrackFlags(1, f));
    const auto back = parse(serialize(p.timeline()));
    EXPECT(back && back->tracks[1].flags.sync_locked);
    EXPECT(!parse("wam-timeline 6\nrate 30 1\nsize 1920 1080\nnext 9\ntrack video 1 y\nend\n"));
  }
  // Rippling V1 moves every sync-locked track by the same time at the same
  // point, and nothing else: clips wholly before the edit stay, clips after
  // it move with V1's, an unlocked track is untouched -- and a ripple that
  // would have to cut a locked track's clip is refused, changing nothing.
  wam::test::forAll("sync-locked tracks stay aligned", 0x7800, 400, [](Random& r, std::ostream& describe) {
    Project p;
    const auto m = *p.addMedia(media("/m/s.mp4", 60 * kSecond));
    p.addTrack(TrackKind::Video);  // V1, V2, A1, A2
    p.addTrack(TrackKind::Audio);
    const Timeline& t0 = p.timeline();
    // Random clips on every track, with gaps.
    for (std::size_t i = 0; i < t0.tracks.size(); ++i) {
      Ticks at = r.range(0, 30) * kFrame;
      for (int k = 0, n = int(r.range(0, 5)); k < n; ++k) {
        const Ticks len = r.range(1, 90) * kFrame;
        const Ticks in = r.range(0, 30) * kFrame;
        p.overwriteClip(i, m, in, in + len, at);
        at += len + r.range(0, 1) * r.range(1, 60) * kFrame;
      }
    }
    // Lock all but one track (random), never the edited one's choice.
    const std::size_t edited = std::size_t(r.range(0, std::int64_t(t0.tracks.size()) - 1));
    const std::size_t loose = std::size_t(r.range(0, std::int64_t(t0.tracks.size()) - 1));
    for (std::size_t i = 0; i < t0.tracks.size(); ++i) {
      TrackFlags f;
      f.sync_locked = i != loose && i != edited;
      p.setTrackFlags(i, f);
    }
    const Timeline before = p.timeline();
    const auto& clips = before.tracks[edited].clips;
    Ticks point = 0, delta = 0;  // the edit point (before) and its shift
    bool ok = false;
    const int op = int(r.range(0, 3));
    if (op == 0) {
      point = r.range(0, 200) * kFrame;
      const Ticks len = r.range(1, 60) * kFrame;
      delta = len;
      ok = p.insertClip(edited, m, 0, len, point).has_value();
    } else if (clips.empty()) {
      return true;
    } else {
      const Clip c = clips[std::size_t(r.range(0, std::int64_t(clips.size()) - 1))];
      if (op == 1) {
        point = c.end();
        delta = -c.duration();
        ok = p.rippleDelete(c.id);
      } else {
        const Ticks d = r.range(-20, 20) * kFrame;
        if (d == 0) return true;
        ok = op == 2 ? p.rippleTrimEnd(c.id, d) : p.rippleTrimStart(c.id, -d);
        point = c.end();
        if (ok) {
          const auto ref = p.timeline().findClip(c.id);
          delta = p.timeline().tracks[ref->track].clips[ref->index].end() - c.end();
        }
      }
    }
    const Timeline& after = p.timeline();
    if (!validate(after).empty()) {
      describe << "invalid: " << validate(after);
      return false;
    }
    if (!ok) {
      if (!(after == before)) {
        describe << "a refused edit changed the timeline (op " << op << ")";
        return false;
      }
      return true;
    }
    // Closing time: the span [point + delta, point) on the locked tracks.
    const Ticks low = delta < 0 ? point + delta : point;
    for (std::size_t i = 0; i < before.tracks.size(); ++i) {
      if (i == edited) continue;
      for (const Clip& c : before.tracks[i].clips) {
        const auto ref = after.findClip(c.id);
        const Clip* now = ref ? &after.tracks[ref->track].clips[ref->index] : nullptr;
        const bool locked = before.tracks[i].flags.sync_locked;
        if (!locked || c.end() <= low) {
          if (now == nullptr || !(*now == c)) {
            describe << "op " << op << ": track " << i << (locked ? " (locked)" : "") << " clip " << c.id
                     << " before the edit (or unlocked) changed";
            return false;
          }
        } else if (c.start >= point && (now == nullptr || now->start != c.start + delta)) {
          describe << "op " << op << ": locked track " << i << " clip " << c.id << " at " << c.start / kFrame
                   << " did not move by " << delta / kFrame << " frames (point " << point / kFrame << ")";
          return false;
        }
      }
    }
    return true;
  });
}

int main() {
  unitOperations();
  unitTransitions();
  unitVersion3();
  unitFormat();
  properties();
  undoHistory();
  syncLock();
  if (failures == 0) std::cout << "timeline: all checks passed\n";
  return failures == 0 ? 0 : 1;
}
