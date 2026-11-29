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
  their count and total length. Then its effects, each an undoable edit
  that export honours: **Sound** (gain −60…+12 dB, fade in, fade out),
  **Speed** (25–400 %, constant, pitch kept), **Picture** on V2 and above
  (position X/Y, scale, opacity), **Link** (linked to its picture/sound, or
  Link/Unlink), and for a title its **look** (text, font, size, colour,
  alignment, top/middle/bottom).
- **Timeline** (bottom ~45%). A tool strip — Selection (V), Blade (B/C),
  Snapping (S), Ripple/Overwrite (what a drop from the bin does), Split,
  Ripple Delete, Undo, Redo; timecode, zoom out/in, a zoom slider, Fit (\).
  Track headers (V2 above V1, then A1…) with lock, visibility (video) or
  mute/solo (audio), and a drag-to-resize bottom edge; right-click a header
  to add a track. A ruler with ticks that adapt to the zoom (only the
  visible span is drawn), the In/Out range shaded, and a playhead with a
  draggable head. Clips are rounded blocks — video in blue with a filmstrip,
  sound in green with its waveform — with name and length overlaid; the
  selection is outlined in the accent; titles are violet; a linked clip's
  name starts with ∞ and a retimed one with its speed; clips with sound
  (and titles) draw their fades as shaded ramps with a square handle to
  drag each fade's length; trim handles light up on hover, and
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
| Linked sound | a source with picture and sound lands with its sound on the first unlocked audio track, linked: they select, move, trim, split, retime and delete together. Clip > Unlink / Link |
| Fades, gain, speed, placement | the inspector, or drag a fade handle on the clip |
| Title | ⌘T: a 3 s title (½ s fades) at the playhead on the top video track (one is added over V1 if needed); edit its look in the inspector |
| Track switches | lock, hide, mute, solo in the track header: saved with the project, never undo steps, and kept across undo/redo |
| Missing files | File > Relink Missing Media… (opens by itself when a project has some); File > Collect Files… copies every source into a folder |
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
Hidden video tracks show nothing; muted tracks (or, while any track is
soloed, unsoloed ones) are silent.

**Autosave.** Every 20 s with unsaved edits the project is written to
`~/Library/Application Support/WAM/Editor Autosave/` (with the path of the
project it came from); saving removes it. If the editor finds one at launch
— the last session ended with unsaved work, crashed or not — it offers to
recover it, unsaved, or discard it.

## What it is made of

| Piece | Where | Tested by |
| --- | --- | --- |
| Project model: tracks, clips, ripple insert, overwrite, split, trim, ripple delete / lift (many), move (many), reorder, dissolves, add track, range extraction, undo/redo | `src/editor/timeline.{hpp,cpp}` (C++, no Qt) | `timeline` (unit + properties) |
| Project file (`.wamedit`), validated on load | same | `timeline` |
| Export planner and ffprobe parsing | `src/editor/export_plan.{hpp,cpp}` (C++, no Qt) | `timeline_export_plan`, `timeline_export_e2e` |
| Audio peaks, waveform drawing, cache keys and LRU eviction; fade/gain curve, peak dBFS and meter ballistics, placement rectangles | `src/editor/rust` (Rust, std only, C ABI) | `wam_editor_core_rust`, `wam_editor_core_rust_lint` |
| Filmstrips and waveforms (FFmpeg processes, Rust compute, disk cache) | `src/qt/editor_media_art.{hpp,cpp}` | `ui_editor*` (visually) |
| Editor model for QML: imports, edits, selection, marks, tracks, preview, titles, meter, relink, autosave, export | `src/qt/editor_controller.{hpp,cpp}` | `ui_editor`, `ui_editorgestures`, `ui_editorviewer`, `ui_editortracks`, `ui_editorcuts`, `ui_editorv3`, `ui_editora11y` |
| UI | `qml/Editor*.qml`, `MediaBin`, `ProgramMonitor`, `InspectorPanel`, `TimelinePanel`, `TimelineClip`, `ExportSheet` | same |
| Seams | `src/qt/test_seams.cpp` (`editor*` verbs, `openseek`) | same |

**Low-level code is Rust from here on.** The editor's new low-level
components live in `src/editor/rust` behind a narrow hand-written C ABI
(`include/wam_editor_core.h`; only `ffi.rs` may use `unsafe`), built by
`cmake/RustCrate.cmake` (`wam_add_rust_crate`, shared with WAMKit's crates,
MSYS2-aware) with cargo and checked by `cargo test`, `clippy -D warnings`
and `fmt --check` under ctest. The C++ model and planner predate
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
editor drives the program viewer through the topmost visible video clip
under the playhead — an upper track's clip takes over while it lasts —
cutting at clip boundaries and running gaps on wall-clock time. A cue that
changes source opens it **at** the frame (`PlayerController::openAt`, the
native engine's `open(source, start, paused)`), never open-then-seek; see
the defect below. Each clip plays at its speed (the rate grid is the
engine's 1/64, so preview speed is export speed).

**Gap-free cuts.** The viewer holds two sessions. While one plays, the
other is opened paused on the first frame after the next cut
(`preCueNext`); at the cut it is played and swapped in (`cutTo`), the old
one parked behind a collapsed video item. Measured with `cutMeasured`
(time from the cut until the new picture's position advances; the
`editorcuts` case, four 2 s clips, three sources) on this machine:
**34–45 ms with pre-cueing, 75–156 ms without** (`WAM_TEST_EDITOR_NO_PRECUE`,
single session, as before); the playback telemetry counts 0–1 late frames
per run either way. Every cut was taken by the waiting session.

**Sound.** Each audio track's clip under the playhead plays in its own
video-less player (up to four; each has a 1×1 confined video item, which
the native engine needs to start a session); the system mixes them with
the picture's own sound. A sound clip linked to the picture on screen is
heard through the picture's session — same file, same frame, so in sync by
construction. Gain and fades drive each player's volume through the Rust
core's curve (the export's: dB gain times linear ramps); muted and
unsoloed tracks are silent.

**Audio preview sync — the floor.** `editorsync` samples, at every lane
position update (every 1–8 ms), how far the sound is from where the
picture says it should be. A lane runs a **steady 35–38 ms behind** on a
quiet machine (78 ms under heavy load), without drift. That is a second
native session's start latency on its own clock and output unit. Two
corrections were built and measured: a start lead learned from the error,
and a rate servo on the 1/64 grid (65/64 and 63/64, with hysteresis). Both
were worse: they oscillated to ±100–200 ms, because a rate change itself
lands late. Within-a-frame sync for unlinked sound needs one clock for the
picture and every lane, which is an engine change (a mixer in the native
session). Linked sound, the common case, is already exact. Export mixes
sample-exactly.

**Titles** are drawn over the viewer from the export's own PNGs, at the
export's fade opacity. **Placement**: an upper-track clip with a position
or scale shows at its place in the frame on black (the Rust `place`, the
export's arithmetic). What lies beneath it, its opacity, and dissolves
preview as hard cuts; see *Compositing* for why and how.

**Meter.** The bar right of the program reads the cached 100-per-second
peaks of every clip heard at the playhead, at its gain and fades, summed
as amplitudes. That is a ceiling for the real mix, which can only be
quieter where sources cancel. It has instant attack and a 20 dB/s fall
(Rust). It is not the output signal, which the native engine does not
expose.

### Compositing (design; not built)

Live dissolves, opacity and an overlay over V1 need two video layers on
screen at once, blended. The parts exist: two sessions, each with its own
`NativeLayerHostView` confined by `setFrameInQtView`. What the layer-host
API lacks:

1. **Opacity**: a `setOpacity(float)` on the host view, applied to its
   `AVSampleBufferDisplayLayer`'s `opacity`. Core Animation then blends it
   in the window server, with no copies and no shader.
2. **Order**: a new host view is inserted on top of the others, so which
   session draws above is an accident of creation order. It needs
   `orderAbove(other)` (re-inserting the view with
   `addSubview:positioned:NSWindowAbove relativeTo:`), or a z index.
3. **Timing**: both sessions must present the same timeline instant. Two
   independently clocked sessions drift by a few ms. For a dissolve's
   0.5–2 s that is invisible; for a long overlay a slave session should
   follow the master's clock (rate nudges on the 1/64 grid, as measured for
   sound).

With those, a dissolve is session B pre-cued at the dissolve's start, the
two layers stacked and B's opacity ramped by the Rust fade curve at every
displayed frame. An overlay is V1 in A and V2 in B at its placement, at its
opacity. This is two small `src/platform` additions beyond the one allowed
here, so hard-cut preview stays until they are agreed. On the libmpv route
both FBOs are already in Qt's scene, so compositing there is a QML
`opacity` and z order with no platform change.

### Titles

A title is a bin source without a file (`title` line in the project).
**It is rasterised once, by Qt, into a transparent PNG at the output size,
and that one bitmap is both what the preview draws over the viewer and what
the export loops as a still and overlays** (`-loop 1`, alpha faded by
`fade=…:alpha=1`). The preview therefore cannot differ from the export.
FFmpeg's `drawtext` was rejected for three reasons:

- it shapes and rasterises with FreeType and fontconfig, so line breaks,
  kerning, fallback fonts and antialiasing would differ from anything Qt
  can show;
- its font lookup is not Qt's;
- the bundled LGPL FFmpeg is built without it.

Text is laid out inside the title-safe area (the central 80 %), with
wrapping, the chosen alignment and placement, and a soft shadow. PNGs are
cached by a hash of the look and the output size.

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
  samples) and mixed with `normalize=0`.
- **Per clip**: speed is `setpts=(PTS-STARTPTS)*64/speed` on the picture
  and an `atempo` chain (each 0.5–2) on the sound; gain is `volume`, fades
  `afade curve=tri` at sample positions; a linked picture contributes no
  sound of its own (its sound clip does); upper-track clips fit a box
  `scale` × the frame and are placed by `overlay x/y`, their alpha scaled
  by `colorchannelmixer` for opacity; titles are the PNG above. Stream
  copy is refused for any of these, and for hidden or muted tracks. The output always has exactly
  `round(duration / frame)` frames (a property); the end-to-end test also
  checks the colours of a red-to-blue dissolve and a picture-in-picture.

## Project file format (version 3)

UTF-8 text, one record per line, `\n`-terminated, single spaces. Times are
integer **ticks** of 1/705,600,000 s.

```
wam-timeline 3                   (1 and 2 are still read, then migrate)
rate <num> <den>                 project frame rate, e.g. 30000 1001
size <width> <height>            output size, even, 16..8192
next <id>                        next unused id
media <id> <duration> <video 0|1> <audio 0|1> <width> <height> <path>
title <id> <size> <rrggbbaa> <l|c|r> <t|m|b> <font|-> <text|->
...
track video|audio <id> <switches>   switches: any of l m s h (lock,
                                    mute, solo, hide), or -
clip <id> <media> <in> <out> <start> [key=value ...]
...
dissolve <clip> <duration>       at the cut after <clip>
...
end
```

- Clip fields, each at most once, only where not the default: `gain=`
  (centi-dB, −6000…1200), `fin=` / `fout=` (fade ticks), `link=` (partner
  clip id), `speed=` (64ths, 16…256), `x=` / `y=` (centre offset, 1/10000
  of the frame, ±10000), `scale=` (1/10000, 500…40000), `opacity=`
  (0…10000). A clip lasts `(out − in) · 64 / speed`.
- Paths, title fonts and title text are written with bytes `<= 0x20`,
  `0x7F` and `%` as `%XX`.
- **Migration**: version 1 and 2 files have no track ids; they are
  assigned from `next` on load, and the file saves as version 3. Version-3
  syntax in an older file is refused. `timeline` tests both migrations and
  the round trip.
- **The loader is a trust boundary.** It refuses files over 4 MiB, NUL
  bytes, over 16 tracks / 1000 media / 10000 clips, paths over 4096 bytes,
  unknown or repeated fields and any non-strict integer, then runs the
  `validate()` every edit must pass: unique ids below `next` (tracks
  included), clips of their track's kind, `0 <= in < out <= duration`, no
  overlaps, times under a week, speed/gain/placement in range, fades within
  the clip, placement only on upper video tracks, links mutual, of opposite
  kinds, same media and exactly aligned, dissolves only on the first video
  track with their handles. A property test feeds it thousands of damaged
  files: each is refused or loads as a valid, round-tripping timeline.
- **Links are kept by the model.** After every edit, a partner the edit
  moved, trimmed or retimed takes its clip along (`repairLinks`); a split
  splits both and links the right-hand pieces; deleting one deletes both.
- **Track switches are workspace state**: saved, never undo steps, and
  carried across undo/redo by track id.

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
  ms. Delegates load pictures only within a quantized visible span, which
  took scrolling from p95 25 ms to 9 ms.
- **Cuts while playing**: 34–45 ms from the cut to the new picture moving
  with the pre-cued session, 75–156 ms without; 0–1 late frames per run
  (above).
- **Audio lane offset**: a steady 35–38 ms behind the picture, 78 ms under
  heavy load; rate servo and start lead both measured worse (above).
- All measured on a heavily shared machine (load average often in the
  hundreds); GUI timings are load-sensitive, so tests assert behaviour
  (frames, positions, which session took a cut), not latency.

## Accessibility

The editor meets docs/ACCESSIBILITY.md's "Checking a new window" contract
as far as it applies before that branch lands, and `ui_editora11y` checks
it. `editoraxtree` dumps the window's tree in that branch's `axtree`
record shape, and the test runs `window_problems`' rules over it with the
clip, overlay and title inspectors open. The rules: every control named,
names unique in their container, values on steppers and sliders,
Increase/Decrease, value text on sliders, checkable switches, and Press on
buttons. The test also checks:

- every text token against every surface at 4.5:1, light and dark;
- no `Accessible` attached to a popup.

Focused buttons own Space and Return; macOS Increase Contrast (through
`appHost`, when present) steps text and separators up. Once the branches
meet, the editor's row in `tests/accessibility_test.py` (`WAM Editor`,
opened by `action:0:openEditor`) takes over from `editoraxtree`.

## Known limits

- Preview: dissolves are hard cuts; an overlay shows alone at its place
  (nothing beneath, no opacity). See *Compositing*.
- Unlinked sound previews 35–80 ms behind the picture (the floor above).
  Linked sound is exact. Four audio lanes at most in preview; export mixes
  every track.
- The meter is a peak-cache estimate, not the output signal.
- In preview, clip gain above about +6 dB is clamped by the players'
  volume ceiling (Preferences' maximum, 200 % by default). Export applies
  the full gain.
- Dissolves only on V1; constant speed only, and no reverse.
- Titles: one style (DemiBold with a shadow), no per-character styling and
  no animation beyond fades.
- Undo keeps whole-timeline snapshots (200 deep).
- Re-encode opens one decoder per clip; hundreds would want chunked renders.
- Collect Files copies on the UI thread (fine for a handful of sources).
- Tab order and Escape-returns-focus are designed in but not yet checked by
  a test (the accessibility branch's `focusreport` will do it).

## Next steps

1. **Compositing** (above): host-view opacity and ordering, then live
   dissolves and overlays in preview.
2. **One clock for preview sound**: mix audio lanes in the native session
   (or slave them to the picture's clock), to bring unlinked sound inside
   a frame.
3. **Fix the player's open/seek race** (another agent has it); then
   any caller can open and seek freely.
4. More transitions (dip to black, wipes) and transitions on upper tracks;
   per-clip crop (Quick Edit's rectangle exists).
5. Proxy media for heavy sources, transcoded in the background.
6. Port the model and planner to the Rust core.
