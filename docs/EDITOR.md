# Timeline editor

WAM's multi-clip editor: a small non-linear editor in the genre of Premiere
Pro, Final Cut and Resolve, with WAM's own look. Open it with **File >
Timeline Editor** (⇧⌘E). Light is its primary look; dark follows the
system (or WAM's appearance setting) and mirrors every token deliberately.

## A tour

Read against the captures `editor-scratch/final-{1440,1920}-{light,dark}.png`
(made by the window-capture seam, `editorvideograb`):

- **Title band.** The project name (• when unsaved), Import, the Inspector
  toggle and the accent Export button, which turns into a progress bar while
  an export runs.
- **Media bin** (top left). Every imported source as a list — first-frame
  thumbnail, Name, Duration, Resolution, Codec — or as a thumbnail grid,
  with a search field. Drag an item onto a track to place it; double-click
  or Return appends it; right-click for Append / Insert at Playhead. Empty,
  it says *Drop media here*.
- **Program monitor** (top centre). The timeline's picture, embedded in the
  panel (see *The embedded viewer*), black and letterboxed, with optional
  action/title-safe guides. Under it: the playhead timecode (accent), Mark
  In/Out, Start, step back, play/pause, step forward, End, Loop, and the
  duration and In/Out readouts, all in a tabular monospaced face.
- **Inspector** (top right). The selected clip's track, start, end,
  duration, source in/out, format, codec and sound; with several selected,
  their count and total length. Speed, Volume, Position and Scale are shown
  disabled with a tooltip saying why: the model has no per-clip effects yet.
- **Timeline** (bottom ~45%). A tool strip — Selection (V), Blade (B/C),
  Snapping (S), Ripple/Overwrite (what a drop from the bin does), Split,
  Ripple Delete, Undo, Redo; timecode, zoom out/in, a zoom slider, Fit (\).
  Track headers (V2 above V1, then A1…) with lock, visibility (video) or
  mute/solo (audio), and a drag-to-resize bottom edge; right-click a header
  to add a track. A ruler with ticks that adapt to the zoom (only the
  visible span is drawn), the In/Out range shaded, and a playhead with a
  draggable head. Clips are rounded blocks — video in blue with a filmstrip,
  sound in green with its waveform — with name and length overlaid; the
  selection is outlined in the accent; trim handles light up on hover, and
  a drag or trim shows a live readout (new time, delta, new length) and a
  snap line when an edge catches. Cross-dissolves sit on their cuts as small
  bow-tie markers.
- **Status bar.** The last message, the project format and clip count.

### Working

| | |
| --- | --- |
| Place media | drag from the bin to a track (ripple insert, or overwrite in Overwrite mode); Return / double-click appends |
| Select | click; ⇧-click adds; ⌘-click toggles; drag on empty track space for a rubber band (⇧ adds); ⌘A / ⇧⌘A |
| Move | drag a clip (every selected clip moves together); ⌥← ⌥→ swaps it with its neighbour |
| Trim | drag a clip's edge |
| Cut | Blade tool and click, or ⌘K at the playhead |
| Delete | ⌫ ripple delete, ⇧⌫ delete leaving a gap |
| Dissolve | ⌘D at the cut after the selected V1 clip (1 s, clamped to the handles); right-click a marker to remove |
| Transport | Space; J back a second / K stop / L play, again for 2× and 4×; ← → a frame; ⇧← ⇧→ a second; ↑ ↓ edits; Home / End |
| Marks | I / O, ⇧I / ⇧O go to them, ⌥X clears; ⌘L loops between them (or the whole timeline) |
| Zoom | ⌘-wheel or pinch at the cursor, + / −, \ to fit; the view follows the playhead while playing |
| Project | ⌘S, ⇧⌘S, Open/New from the File menu, ⌘I import, ⌘E export |

While the editor has focus the menu bar shows its own Edit, Clip, Sequence
and View menus and its File items, from the same registry
(`qml/EditorActions.qml`). Bare keys stand down while the bin's search
field has focus. Every control has an accessible name and role, and clips,
toggles, the bin and the transport are keyboard-reachable.

**Export** opens a sheet: four presets (MP4 · H.264, MP4 · HEVC, WebM ·
VP9, MKV · Copy), the range (entire timeline, or In to Out), then a file.
Progress comes from FFmpeg's own `-progress` report; Cancel stops it.
Hidden video tracks and muted (or, when any is soloed, unsoloed) audio
tracks are left out.

## What it is made of

| Piece | Where | Tested by |
| --- | --- | --- |
| Project model: tracks, clips, ripple insert, overwrite, split, trim, ripple delete / lift (many), move (many), reorder, dissolves, add track, range extraction, undo/redo | `src/editor/timeline.{hpp,cpp}` (C++, no Qt) | `timeline` (unit + properties) |
| Project file (`.wamedit`), validated on load | same | `timeline` |
| Export planner and ffprobe parsing | `src/editor/export_plan.{hpp,cpp}` (C++, no Qt) | `timeline_export_plan`, `timeline_export_e2e` |
| Audio peaks, waveform drawing, cache keys and LRU eviction | `src/editor/rust` (Rust, std only, C ABI) | `editor_core_rust_{test,clippy,fmt}` |
| Filmstrips and waveforms (FFmpeg processes, Rust compute, disk cache) | `src/qt/editor_media_art.{hpp,cpp}` | `ui_editor*` (visually) |
| Editor model for QML: imports, edits, selection, marks, tracks, preview, export | `src/qt/editor_controller.{hpp,cpp}` | `ui_editor`, `ui_editorgestures`, `ui_editorviewer` |
| UI | `qml/Editor*.qml`, `MediaBin`, `ProgramMonitor`, `InspectorPanel`, `TimelinePanel`, `TimelineClip`, `ExportSheet` | same |
| Seams | `src/qt/test_seams.cpp` (`editor*` verbs, `openseek`) | same |

**Low-level code is Rust from here on.** The editor's new low-level
components live in `src/editor/rust` behind a narrow hand-written C ABI
(`include/wam_editor_core.h`; only `ffi.rs` may use `unsafe`), built by
`cmake/EditorRust.cmake` with cargo and checked by `cargo test`, `clippy -D
warnings` and `fmt --check` under ctest. The C++ model and planner predate
that rule and are well tested; they are the candidates for a later port.

### The embedded viewer

The program monitor plays inside the editor window. `MpvVideo` has an
opt-in `followsItemRect`; off (every player window) nothing changes. On:

- **Native layer route.** The video is an `AVSampleBufferDisplayLayer` in a
  host view beneath Qt's view that used to always cover its window.
  `NativeLayerHostView::setFrameInQtView` confines it to a rectangle — **the
  only `src/platform` change** (`native_layer_host_view.{hpp,mm}`).
  `QtGlVideoItem` keeps the presentation factory's host and applies the
  item's window rectangle to every new host before its first frame.
- **libmpv route.** libmpv's render API has no offset, so the render node
  renders into an item-sized framebuffer and blits it into place.

The editor window is transparent where the picture is, painted as bands
around that hole, under the player windows' full-size-content titlebar
(AppKit's standard titlebar mis-draws on a transparent window). It also has
a depth buffer of its own: WAM's surface has none, and in a dense scene Qt
then draws opaque items under the blended panels behind them.
`ui_editorviewer` captures the window as composited on both routes, in
light and dark, before and after a resize, and checks the picture fills
exactly the letterboxed panel.

### Preview

Paused, the monitor shows the exact frame under the playhead. Playing, the
editor drives its preview player through the topmost video clip under the
playhead — an upper track's clip takes over while it lasts — cutting at
clip boundaries (holding each clip's last frame for one frame) and running
gaps on wall-clock time. A cue that changes source opens it **at** the
frame (`PlayerController::openAt`, the native engine's
`open(source, start, paused)`), never open-then-seek; see the defect below.

The first audio track (A1) plays in a second, video-less preview player
(with a 1×1 confined video item, which the native engine needs to start a
session) whose sound the system mixes with V1's: two native audio sessions,
no engine change. It follows the playhead, opens at the right offset per
clip and is re-seeked only past 150 ms of drift, so it runs about 60–80 ms
behind the picture — preview-grade. Export mixes sample-exactly.

### How export is planned

`planExport()` is a pure function from (timeline, probe facts, preset) to
one FFmpeg argument list, never a shell string.

- **Stream copy** (MKV · Copy only) through the concat demuxer, when every
  clip can be copied exactly: one video track with clips and no gaps, no
  other track with clips, no dissolves, identical stream parameters
  starting at zero, every cut on a keyframe (B-frame-free sources where a
  cut ends mid-source). In points round up to the microsecond, out points
  down. Otherwise the plan names why and re-encodes to H.264 MKV.
- **Re-encode** through `filter_complex`. The first video track is the base
  sequence: each clip one seeked input (a quarter frame early, so the frame
  at the in point survives FFmpeg's accurate seek), conformed to the project
  size and rate, cut by exact frame and sample counts from shared
  boundaries; gaps are black and silence. A dissolve extends both its clips
  by half its length into their handles; runs without dissolves are
  `concat`enated and dissolves fold them with `xfade` and `acrossfade`
  (sample-exact `ns`). Every later video track is overlaid in order — each
  clip letterboxed on a transparent pad, held back to its start with
  transparent frames — so the top track covers those below except where it
  is letterboxed. Upper-track sound and audio-track clips are delayed (in
  samples) and mixed with `normalize=0`. The output always has exactly
  `round(duration / frame)` frames (a property); the end-to-end test also
  checks the colours of a red-to-blue dissolve and a picture-in-picture.

## Project file format (version 2)

UTF-8 text, one record per line, `\n`-terminated, single spaces. Times are
integer **ticks** of 1/705,600,000 s.

```
wam-timeline 2                   (1 is still read; it has no dissolves)
rate <num> <den>                 project frame rate, e.g. 30000 1001
size <width> <height>            output size, even, 16..8192
next <id>                        next unused id
media <id> <duration> <video 0|1> <audio 0|1> <width> <height> <path>
...
track video|audio
clip <id> <media> <in> <out> <start>
...
dissolve <clip> <duration>       version 2: at the cut after <clip>
...
end
```

- Paths are absolute; bytes `<= 0x20`, `0x7F` and `%` are written `%XX`.
- Headers appear once, in order; `media` precedes the first `track`;
  `clip` and `dissolve` lines belong to the `track` above them. `end` is
  mandatory, so a truncated file is detected.
- **The loader is a trust boundary.** It refuses files over 4 MiB, NUL
  bytes, over 16 tracks / 1000 media / 10000 clips, paths over 4096 bytes,
  and any non-strict integer, then runs the `validate()` every edit must
  pass: unique ids below `next`, clips of their track's kind, `0 <= in <
  out <= duration`, no overlaps, times under a week, a frame rate of whole
  ticks, and dissolves only on the first video track, at a cut between
  touching clips, even, no longer than either clip or 10 s, with half their
  length of handle on both sides. A property test feeds it thousands of
  damaged files: each is refused or loads as a valid, round-tripping
  timeline. Edits never break a dissolve: one an edit invalidates is
  dropped, and a split moves it to the right-hand piece.

**Why ticks.** 705,600,000 = 2⁹·3²·5⁵·7² divides by every common frame rate
(including the x/1001 rates) and sample rate: exact times with one fixed
denominator, so no edit, comparison or save rounds.

## A player defect found on the way

`open(url); pause();` and then, once the open has landed, `pause();
seekTo(t)` on a plain player window logs *"Native playback rejected an
internal lifecycle command"* and fails the native route. The router routes
the open's own start as `SetRunState{generation 1, paused=false, rate=1}`
— the pause made during the open is not carried into it — while the seek's
commit is pending; `NativeMediaSession::setRunState` returns `Invalid`
(`commitPendingLocked()`), and `NativePlaybackOwner::rejectNativeCommand`
raises `InternalProtocolViolation` → `onNativeFailed(Protocol)`. Reproduce
with the seam verb `openseek:0:2.5:<file>`. The editor avoids it (cues open
at the frame); the player itself is unchanged and should either defer that
start's run command past the commit or apply the pause to it.

## Measured

- **Smoothness**, `editorbench` on a generated 600-clip project (500 on V1,
  100 on A1), scrolling every 16 ms and zooming twice a second, art cached,
  on a 120 Hz display: mean frame 8.4–8.9 ms, p95 8.9–10.3 ms, worst 15–49
  ms. The first pass, while filmstrips decode, has one hitch of a few
  hundred ms. Delegates load pictures only within a quantized visible span
  (half a view either side, moved in half-view steps; filmstrip tiles in
  chunks of 16), which is what took scrolling from p95 25 ms to 9 ms.

## Known limits

- Dissolves preview as cuts, and only on V1; upper tracks have none.
- Preview audio is A1 only, about 60–80 ms behind the picture.
- Lock, visibility, mute and solo are not saved in the project, and reset
  when undo or redo changes the number of tracks (tracks have no identity).
- No titles, effects, speed or per-clip crop; no linked A/V clips (a video
  clip carries its own sound).
- Undo keeps whole-timeline snapshots (200 deep).
- Re-encode opens one decoder per clip; hundreds would want chunked renders.
- Absolute source paths; no relink.
- The bin's filmstrip for a source over two minutes comes from keyframes
  only, so its tiles can repeat where keyframes are sparse.

## Next steps

1. **Gap-free preview**: a second, pre-rolled program session cued to the
   next clip and swapped in at the cut; then dissolves and overlays in
   preview by compositing two sessions' layers.
2. **Fix the player's open/seek race** (above) so any caller can open and
   seek freely.
3. **Audio**: per-clip gain and fades, more audio tracks in preview, linked
   A/V clips, a sample-locked preview mix.
4. **Transitions and effects**: dip to black, wipes; per-clip crop (the
   Quick Edit rectangle exists), speed (the atempo chain exists), titles;
   transitions on upper tracks.
5. **Proxy media** for heavy sources, transcoded in the background.
6. Port the model and planner to the Rust core; relative paths and relink;
   autosave; saved track states.
