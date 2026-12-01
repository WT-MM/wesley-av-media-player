#pragma once

#include <cstddef>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>

struct WamHistory;  // src/editor/rust/include/wam_editor_core.h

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

// A title card's look. Its pixels are rasterized once by the app and the
// same bitmap is shown in preview and laid over the export, so the two are
// identical by construction (docs/EDITOR.md, "Titles").
enum class TitleAlign : std::uint8_t { Left, Centre, Right };
enum class TitlePlace : std::uint8_t { Top, Middle, Bottom };
struct Title {
  std::string text;   // UTF-8, may contain newlines (escaped in the file)
  std::string font;   // family name; empty = the system UI font
  int size = 72;      // pixels at the project's output height
  std::uint32_t rgba = 0xffffffffu;
  TitleAlign align = TitleAlign::Centre;
  TitlePlace place = TitlePlace::Bottom;
  bool operator==(const Title&) const = default;
};

// A title source's length: long enough that a title clip can be any length.
inline constexpr Ticks kTitleSourceTicks = Ticks{3600} * kTicksPerSecond;

// One source in the media bin: a file (`path` absolute UTF-8), or a title
// card (path empty, `title` set; it has a picture and no sound, and any
// duration up to the limit).
struct Media {
  std::uint32_t id = 0;
  std::string path;
  Ticks duration = 0;
  bool has_video = false;
  bool has_audio = false;
  int width = 0;
  int height = 0;
  std::optional<Title> title;
  [[nodiscard]] bool isTitle() const { return title.has_value(); }
  bool operator==(const Media&) const = default;
};

// Clip speeds are k/64 of real time, 16..256 (25%..400%): exactly the native
// engine's rate grid, so the preview plays a clip at its export speed.
inline constexpr int kSpeedUnity = 64;
inline constexpr int kMinimumSpeed = 16;
inline constexpr int kMaximumSpeed = 256;
// Picture placement on upper video tracks, in 1/10000 units.
inline constexpr int kPlacementUnity = 10000;

// A picture's effect stack, applied in this fixed order: crop, flip, rotate,
// then colour. Each field's default is "no effect"; colour is one 3D LUT
// computed by the Rust core (src/editor/rust/src/color.rs) from the four
// colour fields, so every consumer applies the same numbers.
struct ClipEffects {
  std::int32_t exposure_cev = 0;    // centi-EV, -400..400
  std::int32_t contrast = 100;      // percent, 0..200
  std::int32_t saturation = 100;    // percent, 0..200
  std::int32_t temperature = 0;     // -100 (cool) .. 100 (warm)
  // Crop from each edge, 1/10000 of the source (0..4500 each).
  std::int32_t crop_l = 0, crop_t = 0, crop_r = 0, crop_b = 0;
  std::int32_t rotation_cdeg = 0;   // clockwise, -18000..18000
  bool flip_h = false;
  bool flip_v = false;
  [[nodiscard]] bool colour() const {
    return exposure_cev != 0 || contrast != 100 || saturation != 100 || temperature != 0;
  }
  [[nodiscard]] bool transform() const {
    return crop_l != 0 || crop_t != 0 || crop_r != 0 || crop_b != 0 || rotation_cdeg != 0 || flip_h || flip_v;
  }
  [[nodiscard]] bool any() const { return colour() || transform(); }
  bool operator==(const ClipEffects&) const = default;
};

// Keyframes animate a clip property over the clip. `at` is clip-relative
// timeline time; between two keys the value moves linearly, or -- `ease` on
// the earlier key -- along smoothstep (3p^2 - 2p^3); before the first and
// after the last it holds. The Rust core's keyframe evaluation
// (src/editor/rust/src/keys.rs) is the definition the preview samples and
// the export's ffmpeg expressions transcribe.
enum class KeyParam : std::uint8_t { Opacity, PosX, PosY, Scale, Gain };
inline constexpr std::size_t kKeyParams = 5;
inline constexpr std::size_t kMaximumKeysPerParam = 64;
struct Keyframe {
  Ticks at = 0;
  std::int32_t value = 0;  // the property's own units (Clip fields)
  bool ease = false;
  bool operator==(const Keyframe&) const = default;
};

// A named point in time with one of eight colours: on the timeline
// (absolute), or on a clip (clip-relative, travelling with it).
struct Marker {
  Ticks at = 0;
  std::uint8_t colour = 0;  // 0..7
  std::string name;         // UTF-8, may be empty
  bool operator==(const Marker&) const = default;
};
inline constexpr std::size_t kMaximumMarkers = 1000;

// A clip plays source range [in, out) of `media` from timeline time
// `start`, at `speed`/64 of real time, so it lasts (out - in) * 64 / speed
// on the timeline (rounded down to a tick).
struct Clip {
  std::uint32_t id = 0;
  std::uint32_t media = 0;
  Ticks in = 0;
  Ticks out = 0;
  Ticks start = 0;
  // Sound: gain in hundredths of a dB, fades in timeline ticks.
  std::int32_t gain_cdb = 0;
  Ticks fade_in = 0;
  Ticks fade_out = 0;
  // The clip it is linked to (a video clip and its sound), or 0.
  std::uint32_t link = 0;
  std::int32_t speed = kSpeedUnity;
  // Upper video tracks: centre offset from the frame's centre as a fraction
  // of the frame, scale and opacity, all in 1/10000.
  std::int32_t pos_x = 0;
  std::int32_t pos_y = 0;
  std::int32_t scale = kPlacementUnity;
  std::int32_t opacity = kPlacementUnity;
  ClipEffects effects;  // pictures only
  // Per KeyParam, sorted by `at`, distinct times; empty = the static field.
  std::array<std::vector<Keyframe>, kKeyParams> keys;
  std::vector<Marker> markers;  // clip-relative, sorted
  std::uint8_t label = 0;       // colour label, 0 = none, 1..7
  [[nodiscard]] Ticks toTimeline(Ticks source) const { return source * kSpeedUnity / speed; }
  [[nodiscard]] Ticks toSource(Ticks timeline) const { return timeline * speed / kSpeedUnity; }
  [[nodiscard]] Ticks duration() const { return toTimeline(out - in); }
  [[nodiscard]] Ticks end() const { return start + duration(); }
  // The source time shown at timeline time `t`.
  [[nodiscard]] Ticks sourceAt(Ticks t) const { return in + toSource(t - start); }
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
// by the position of their clip and only on video tracks (sound has no
// transitions; its clips' fades are the crossfade).
//
// Tracks have an id (from the same counter as media and clips) so their
// switches survive undo: they are workspace state, not edits, and
// Project::undo/redo carry them across by id.
struct TrackFlags {
  bool locked = false;
  bool muted = false;
  bool solo = false;
  bool hidden = false;
  // Sync lock (v7): ripple edits on other tracks open or close the same
  // time here, so this track stays in step with them.
  bool sync_locked = false;
  bool operator==(const TrackFlags&) const = default;
};
struct Track {
  TrackKind kind = TrackKind::Video;
  std::vector<Clip> clips;
  std::vector<Transition> transitions;
  std::uint32_t id = 0;
  TrackFlags flags;
  [[nodiscard]] const Clip* clipAt(Ticks at) const;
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
  std::vector<Marker> markers;  // sorted by time, distinct times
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
inline constexpr std::size_t kMaximumTracks = 64;
inline constexpr std::size_t kMaximumMedia = 1000;
inline constexpr std::size_t kMaximumClips = 32768;
inline constexpr std::size_t kMaximumPathBytes = 4096;
inline constexpr Ticks kMaximumTransitionTicks = Ticks{10} * kTicksPerSecond;

// The project file: a small line-oriented text format, version 7 (versions
// 1 to 6 still load and migrate). See docs/EDITOR.md for the grammar.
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
  explicit Project(Timeline timeline);
  [[nodiscard]] const Clip* clip(std::uint32_t id) const;
  [[nodiscard]] std::optional<Timeline::ClipRef> findClip(std::uint32_t id) const;

  [[nodiscard]] const Timeline& timeline() const { return timeline_; }

  // Adds a bin entry (its id is assigned here). Undoable like any edit.
  std::optional<std::uint32_t> addMedia(Media media);
  // Ripple insert: clips at or after `at` move right by the clip's length;
  // a clip straddling `at` is split there first. `speed` (64ths) retimes the
  // new clip (fit-to-fill).
  std::optional<std::uint32_t> insertClip(std::size_t track,
                                          std::uint32_t media, Ticks in,
                                          Ticks out, Ticks at,
                                          std::int32_t speed = kSpeedUnity);
  // Insert at the track's end.
  // The same [in, out) of `media` ripple-inserted at `at` on each listed
  // track (distinct; a picture and a sound are linked) as one edit. Every
  // clip from `at` on moves right -- on those tracks, on sync-locked tracks,
  // and on the tracks of linked partners of anything that moves. Returns
  // the new ids in the order of `tracks`.
  std::optional<std::vector<std::uint32_t>> insertClips(const std::vector<std::size_t>& tracks,
                                                        std::uint32_t media, Ticks in, Ticks out, Ticks at,
                                                        std::int32_t speed = kSpeedUnity);
  // Overwrite on each listed track (nothing moves), linked likewise.
  std::optional<std::vector<std::uint32_t>> overwriteClips(const std::vector<std::size_t>& tracks,
                                                           std::uint32_t media, Ticks in, Ticks out, Ticks at,
                                                           std::int32_t speed = kSpeedUnity);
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
                                             Ticks out, Ticks at,
                                             std::int32_t speed = kSpeedUnity);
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

  // Sound of one clip: gain (centi-dB, -6000..1200) and fades (ticks; each
  // at most the clip's length, together too). Applied to its link as well.
  bool setClipSound(std::uint32_t clip, std::int32_t gain_cdb, Ticks fade_in, Ticks fade_out);
  // Speed in 64ths (16..256); the clip keeps its start and source in point,
  // so its length changes. Refused if it would overlap. Its link follows.
  bool setClipSpeed(std::uint32_t clip, std::int32_t speed);
  // Placement on an upper video track (see Clip).
  bool setClipPlacement(std::uint32_t clip, std::int32_t pos_x, std::int32_t pos_y, std::int32_t scale,
                        std::int32_t opacity);
  // A picture's effect stack (validated: ranges, crop leaving at least 10 %).
  bool setClipEffects(std::uint32_t clip, ClipEffects effects);
  // Trims that keep the timeline's other edges: slip moves the source
  // under a clip (in and out by `delta`, source ticks); slide moves a clip
  // between its touching neighbours, which give and take the time; roll
  // moves the cut after `left` (its end and the next clip's start); ripple
  // trims change a clip's length and shift every later clip on its track.
  bool slip(std::uint32_t clip, Ticks delta);
  bool slide(std::uint32_t clip, Ticks delta);
  bool roll(std::uint32_t left, Ticks delta);
  bool rippleTrimStart(std::uint32_t clip, Ticks delta);
  bool rippleTrimEnd(std::uint32_t clip, Ticks delta);
  // Markers (edits, so undoable). A timeline marker at an existing time
  // replaces it; removeMarker takes the marker at `at`.
  bool setMarker(Marker marker);
  bool removeMarker(Ticks at);
  bool setClipMarker(std::uint32_t clip, Marker marker);
  bool removeClipMarker(std::uint32_t clip, Ticks at);
  bool setClipLabel(std::uint32_t clip, std::uint8_t label);
  // Removes a track and its clips (not the last of its kind); moves a
  // track to another position among the tracks of its kind.
  bool removeTrack(std::size_t track);
  bool moveTrack(std::size_t from, std::size_t to);

  // Sets (adds or replaces at `at`) or removes one keyframe; values in the
  // property's units, validated like the static field.
  bool setKeyframe(std::uint32_t clip, KeyParam param, Keyframe key);
  bool removeKeyframe(std::uint32_t clip, KeyParam param, Ticks at);
  // Moves a keyframe in time (refused onto another key or off the clip).
  bool moveKeyframe(std::uint32_t clip, KeyParam param, Ticks from, Ticks to);
  // Links two clips -- one video, one sound, same media, same start, length
  // and in point -- so they move, trim, split and delete together; or
  // unlinks a clip from its partner.
  bool link(std::uint32_t video, std::uint32_t audio);
  bool unlink(std::uint32_t clip);
  // Points a source at another file (relinking a moved one). It must still
  // be long enough for every clip that uses it, and of the same kinds.
  bool relinkMedia(std::uint32_t media, std::string path, Ticks duration);
  // A title card in the bin.
  std::optional<std::uint32_t> addTitle(Title title, Ticks duration);
  bool setTitle(std::uint32_t media, Title title);

  // Folds the last `steps` edits into one undo step (a compound gesture,
  // such as dropping a picture with its linked sound). False if fewer exist.
  bool squash(std::size_t steps);

  // Track switches: not an edit (no undo step) and kept across undo/redo.
  bool setTrackFlags(std::size_t track, TrackFlags flags);

  [[nodiscard]] bool canUndo() const;
  [[nodiscard]] bool canRedo() const;
  bool undo();
  bool redo();
  // Workspace commands interleave with edits in the same byte/depth budget.
  // The controller supplies their inverse after it successfully restores one.
  void recordWorkspace(std::string_view inverse);
  [[nodiscard]] std::optional<std::string_view> workspaceRecord(bool redo) const;
  void finishWorkspaceStep(bool redo, std::string_view inverse);
  // Replaces the whole timeline (open / new) and clears history.
  void reset(Timeline timeline);

  // Local edits store inverse splices. Multi-track edits use complete,
  // chunk-deduplicated snapshots in the same byte-bounded Rust store.
  static constexpr std::size_t kHistoryDepth = 200;
  // And at most this much memory: a pathological history keeps the newest
  // steps that fit.
  static constexpr std::size_t kHistoryBytes = std::size_t{64} << 20;
  // Bumped by every change (edits, undo/redo, track switches): a cheap
  // "something changed" for autosave.
  [[nodiscard]] std::uint64_t revision() const { return revision_; }
  // A revision that changed only this lane can leave the other views intact.
  [[nodiscard]] std::optional<std::size_t> editedTrack() const { return edited_track_; }
  // The memory the undo/redo store holds, each shared chunk counted once.
  [[nodiscard]] std::size_t historyBytes() const;

 private:
  // Runs `edit` on a copy, prunes transitions the edit left without an
  // adjacent pair or handles, and commits it (recording history) only when
  // it returned true and the result validates.
  template <typename Edit>
  bool apply(Edit&& edit);

  // An inverse operation at a clip boundary. The suffix moves uniformly.
  struct Splice {
    Timeline::ClipRef at;
    bool erase;
    std::optional<Clip> value;
    Ticks shift;
    std::uint32_t next_id;
  };
  static void splice(Timeline& timeline, const Splice& edit);
  static Splice readSplice(const WamHistory* h, std::uint32_t stack);
  void applySplice(const Splice& edit, std::uint32_t inverse_stack);
  bool localEdit(const Splice& edit);
  bool simpleRipple(std::size_t track) const;
  std::optional<bool> trimLocal(std::uint32_t clip, Ticks value, bool ripple, bool head);
  void indexClips();
  std::unordered_map<std::uint32_t, Timeline::ClipRef> positions_;
  std::array<bool, kMaximumTracks> linked_tracks_{};
  bool valid_ = true;
  void carryTrackFlags(const Timeline& from);
  // Undo (from PAST to FUTURE) or redo (the reverse).
  bool step(std::uint32_t from, std::uint32_t to);

  // Owns the Rust store; copying a Project copies its history.
  class History {
   public:
    History();
    ~History();
    History(const History& other);
    History& operator=(const History& other);
    History(History&& other) noexcept;
    History& operator=(History&& other) noexcept;
    [[nodiscard]] WamHistory* get() const { return h_; }

   private:
    WamHistory* h_;
  };

  Timeline timeline_;
  History history_;
  std::optional<std::size_t> edited_track_;
  std::uint64_t revision_ = 0;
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
