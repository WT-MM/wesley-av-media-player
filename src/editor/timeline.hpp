#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The timeline editor's project model. Pure C++ with no Qt and no I/O: the
// Qt layer (src/qt/editor_controller.*) drives it, the export planner
// (export_plan.hpp) compiles it, and tests/timeline_test.cpp property-tests
// it. Every mutation goes through Project, which validates, applies and
// records it for undo, or refuses it and changes nothing.
namespace wam::editor {

// Media time is an exact rational number of seconds with ONE fixed
// denominator: Ticks / kTicksPerSecond. 705,600,000 = 2^9 * 3^2 * 5^5 * 7^2 is
// divisible by every common frame rate -- 24, 25, 30, 48, 50, 60, 90, 120 and
// the NTSC 24000/1001, 30000/1001, 60000/1001 -- and every common audio
// sample rate from 8 kHz to 192 kHz, so frame and sample boundaries are exact
// integers and adding, comparing and saving times never rounds. (The value
// is the "flick" of Facebook's 2018 proposal.) A fixed denominator rather
// than a general num/den pair keeps every operation total: no gcd, no
// overflow-checked lcm, nothing that can fail halfway through an edit.
using Ticks = std::int64_t;
inline constexpr Ticks kTicksPerSecond = 705'600'000;
// No time in a project may exceed this (one week). It keeps every sum of a
// few thousand clip durations far inside int64 without checking each add.
inline constexpr Ticks kMaximumTicks = Ticks{7} * 24 * 3600 * kTicksPerSecond;

// The project frame rate the UI snaps edits to, num/den frames per second.
struct FrameRate {
  std::int64_t num = 30;
  std::int64_t den = 1;
  // Ticks per frame, or 0 when the rate is not exactly representable.
  [[nodiscard]] Ticks frameTicks() const;
  bool operator==(const FrameRate&) const = default;
};

enum class TrackKind : std::uint8_t { Video, Audio };

// One source file in the media bin. `path` is an absolute UTF-8 path.
struct Media {
  std::uint32_t id = 0;
  std::string path;
  Ticks duration = 0;
  bool has_video = false;
  bool has_audio = false;
  int width = 0;
  int height = 0;
  bool operator==(const Media&) const = default;
};

// A clip plays source range [in, out) of `media` from timeline time `start`.
struct Clip {
  std::uint32_t id = 0;
  std::uint32_t media = 0;
  Ticks in = 0;
  Ticks out = 0;
  Ticks start = 0;
  [[nodiscard]] Ticks duration() const { return out - in; }
  [[nodiscard]] Ticks end() const { return start + duration(); }
  bool operator==(const Clip&) const = default;
};

// A cross-dissolve at the cut after clip `after` (which must end exactly
// where the next clip on its track starts). It is centred on the cut and
// takes duration/2 of extra source from each side -- the "handles" -- so the
// timeline's length never changes: the outgoing clip plays on past its out
// point while the incoming one fades in from before its in point.
struct Transition {
  std::uint32_t after = 0;
  Ticks duration = 0;
  bool operator==(const Transition&) const = default;
};

// Clips are kept sorted by start and never overlap. Transitions are sorted
// by the position of their clip and only on the first video track (the
// export's base sequence; upper video tracks are overlaid whole).
struct Track {
  TrackKind kind = TrackKind::Video;
  std::vector<Clip> clips;
  std::vector<Transition> transitions;
  [[nodiscard]] const Transition* transitionAfter(std::uint32_t clip) const {
    for (const Transition& t : transitions)
      if (t.after == clip) return &t;
    return nullptr;
  }
  [[nodiscard]] Ticks end() const {
    return clips.empty() ? 0 : clips.back().end();
  }
  bool operator==(const Track&) const = default;
};

struct Timeline {
  FrameRate rate;
  int width = 1920;
  int height = 1080;
  std::vector<Media> media;
  std::vector<Track> tracks;
  // The next id handed to a media entry or clip; ids are never reused.
  std::uint32_t next_id = 1;

  [[nodiscard]] Ticks duration() const;
  [[nodiscard]] const Media* findMedia(std::uint32_t id) const;
  // The clip and its track index, or nullopt.
  struct ClipRef {
    std::size_t track;
    std::size_t index;
  };
  [[nodiscard]] std::optional<ClipRef> findClip(std::uint32_t id) const;
  bool operator==(const Timeline&) const = default;
};

// A fresh project: one video track (V1) and one audio track (A1).
[[nodiscard]] Timeline emptyTimeline();

// Empty when every invariant holds, otherwise the first violation in words.
// Project keeps its timeline valid after every operation; the loader runs
// this on everything it reads.
[[nodiscard]] std::string validate(const Timeline& timeline);

// Limits the loader enforces, so a hostile file cannot make the editor
// allocate or iterate without bound.
inline constexpr std::size_t kMaximumProjectBytes = 4u << 20;
inline constexpr std::size_t kMaximumTracks = 16;
inline constexpr std::size_t kMaximumMedia = 1000;
inline constexpr std::size_t kMaximumClips = 10000;
inline constexpr std::size_t kMaximumPathBytes = 4096;
inline constexpr Ticks kMaximumTransitionTicks = Ticks{10} * kTicksPerSecond;

// The project file: a small line-oriented text format, version 2 (version 1,
// without transitions, still loads). See docs/EDITOR.md for the grammar.
// serialize() and parse() round-trip exactly.
[[nodiscard]] std::string serialize(const Timeline& timeline);
// Never throws. nullopt, with `error` set, for anything malformed, over a
// limit, or failing validate().
[[nodiscard]] std::optional<Timeline> parse(std::string_view text,
                                            std::string* error = nullptr);

// The undoable editing surface. Each operation returns false (or nullopt)
// and leaves the timeline untouched when it is refused.
class Project {
 public:
  Project() : timeline_(emptyTimeline()) {}
  explicit Project(Timeline timeline) : timeline_(std::move(timeline)) {}

  [[nodiscard]] const Timeline& timeline() const { return timeline_; }

  // Adds a bin entry (its id is assigned here). Undoable like any edit.
  std::optional<std::uint32_t> addMedia(Media media);
  // Ripple insert: clips at or after `at` move right by the clip's length;
  // a clip straddling `at` is split there first.
  std::optional<std::uint32_t> insertClip(std::size_t track,
                                          std::uint32_t media, Ticks in,
                                          Ticks out, Ticks at);
  // Insert at the track's end.
  std::optional<std::uint32_t> appendClip(std::size_t track,
                                          std::uint32_t media, Ticks in,
                                          Ticks out);
  // Splits the clip at timeline time `at` (strictly inside it). Returns the
  // id of the new right-hand clip.
  std::optional<std::uint32_t> split(std::uint32_t clip, Ticks at);
  // Every clip under `at` on every track. Returns how many were split; one
  // undo step for all of them.
  std::size_t splitAll(Ticks at);
  // Moves the clip's left edge to timeline time `start`, keeping its right
  // edge: the source in point moves with it.
  bool trimStart(std::uint32_t clip, Ticks start);
  // Moves the clip's right edge to timeline time `end`.
  bool trimEnd(std::uint32_t clip, Ticks end);
  // Removes the clip and closes its span: later clips on its track move left
  // by its duration.
  bool rippleDelete(std::uint32_t clip);
  // Places the clip at `start` on `track` (same kind). Refused on overlap.
  bool move(std::uint32_t clip, std::size_t track, Ticks start);
  // Treats the track as a sequence: lifts the clip out (rippling), then
  // ripple-inserts it before the clip now at `index` (or at the end).
  bool reorder(std::uint32_t clip, std::size_t index);
  // Moves every listed clip by `delta` on its own track, as one edit.
  // Refused if any would start before zero or overlap a clip not moved.
  bool moveMany(const std::vector<std::uint32_t>& clips, Ticks delta);
  // Overwrite edit: clears [at, at + out - in) on the track -- trimming,
  // splitting or removing whatever is there -- and places the clip there.
  // Nothing else moves.
  std::optional<std::uint32_t> overwriteClip(std::size_t track,
                                             std::uint32_t media, Ticks in,
                                             Ticks out, Ticks at);
  // Removes the listed clips as one edit; with `ripple`, each one's span on
  // its track is closed (as rippleDelete), otherwise a gap is left (lift).
  bool removeClips(const std::vector<std::uint32_t>& clips, bool ripple);
  // A cross-dissolve at the cut after `clip`, `duration` long (clamped to
  // the handles and the two clips' lengths, a whole number of frames, even
  // so it centres on a frame boundary). Refused when there is no adjacent
  // next clip or no handle at all. Replaces one already there.
  bool addTransition(std::uint32_t clip, Ticks duration);
  bool removeTransition(std::uint32_t clip);
  // A new empty track of `kind`: a video track goes above the others (after
  // the last video track), an audio track after the last audio track.
  std::optional<std::size_t> addTrack(TrackKind kind);

  [[nodiscard]] bool canUndo() const { return !past_.empty(); }
  [[nodiscard]] bool canRedo() const { return !future_.empty(); }
  bool undo();
  bool redo();
  // Replaces the whole timeline (open / new) and clears history.
  void reset(Timeline timeline);

  // Undo depth. KNOWN CEILING: history holds whole timeline snapshots, so
  // memory is O(depth * project size) -- trivially small for hand-edited
  // projects. A project with thousands of clips would want command-based
  // (inverse-operation) history instead.
  static constexpr std::size_t kHistoryDepth = 200;

 private:
  // Runs `edit` on a copy, prunes transitions the edit left without an
  // adjacent pair or handles, and commits it (recording history) only when
  // it returned true and the result validates.
  template <typename Edit>
  bool apply(Edit&& edit);

  Timeline timeline_;
  std::vector<Timeline> past_;
  std::vector<Timeline> future_;
};

// The part of `timeline` between `from` and `to`, moved to start at zero:
// clips are trimmed to the range and those outside it dropped; media, ids
// and tracks are kept. For exporting between the In and Out marks.
[[nodiscard]] Timeline extractRange(const Timeline& timeline, Ticks from, Ticks to);

// Seconds <-> ticks for the UI boundary. snapToFrame rounds to the nearest
// frame of `rate` and clamps to [0, kMaximumTicks]; non-finite input is 0.
[[nodiscard]] Ticks snapToFrame(double seconds, FrameRate rate);
[[nodiscard]] double toSeconds(Ticks ticks);

}  // namespace wam::editor
