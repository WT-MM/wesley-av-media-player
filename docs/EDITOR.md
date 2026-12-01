# Timeline editor

WAM's multi-clip editor: a small non-linear editor in the genre of Premiere
Pro, Final Cut and Resolve, with WAM's own look. Open it with **File >
Timeline Editor** (⇧⌘E). The editor opens in **Dark** by default.
Use **View > Appearance** to choose **Dark**, **Light**, or **Follow system**.
The editor remembers this choice independently of the player. Both palettes
keep the monitor matte black and reserve colour for clip types and edit cues.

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
- **Monitor** (top centre), two tabs. **Program** is the timeline's
  picture, embedded in the panel (see *The embedded viewer*), black and
  letterboxed, with optional action/title-safe guides. **Source** shows a
  bin item opened by double-clicking it (or Open in Source Monitor): its
  own player, a scrub bar with the source's In–Out shaded, and, beside the
  transport, **V** / **A** (take the picture, the sound), **Insert**,
  **Overwrite** and **Fit to Fill**. One tab plays at a time, and the
  transport keys (Space, J/K/L, arrows, Home/End) and I/O drive whichever
  shows. Under the picture: the position timecode (accent), Mark In/Out,
  Start, step back, play/pause, step forward, End, Loop (Program), and the
  duration (Program) or marked length (Source) and In/Out readouts, in a
  tabular monospaced face. While a roll or ripple trim is dragged, Program
  shows the cut **two-up**: the outgoing clip's last frame beside the
  incoming clip's first, labelled, live.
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
  Track headers (V2 above V1, then A1…) with target (T), lock, sync lock,
  visibility (video) or mute/solo (audio), and a drag-to-resize bottom edge; right-click a header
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

The resizable **View > Terminal** dock opens a login shell in the saved project folder. Its bundled `wamctl` command reads and edits the timeline. [Agent interface](EDITOR_AGENT.md)

### Working

| | |
| --- | --- |
| Place media | drag from the bin to a track (ripple insert, or overwrite in Overwrite mode); Return appends; double-click opens it in the Source monitor |
| Three-point edits | in the Source monitor mark In/Out (I, O); on the timeline mark In and/or Out (or not: the playhead); `,` inserts, `.` overwrites onto the targeted tracks (T). Any three of the four points decide the fourth (a timeline Out alone backtimes); four points that disagree are refused with a message, or ⇧F fits the source to the range by retiming it; V / A take only the picture or the sound; drag the Source picture to a track to place its marked range there. The playhead then waits after the edit and the timeline marks are used up |
| Sync lock | the sync switch in a track header: ripple edits elsewhere (insert, ripple delete, ripple trim) open or close the same time on that track too, splitting through a clip to open time and refusing to close time over one |
| Two-up trim | drag a cut with the Roll tool (N), or ⌘-drag an edge (ripple): Program shows outgoing last frame / incoming first frame |
| Zoomed out | above 64 clips in view a lane is an overview: click a block to select it (⇧ adds, ⌘ toggles), double-click to zoom to it; selected blocks are drawn in the accent, and a badge names the overview and the selection |
| Select | click; ⇧-click adds; ⌘-click toggles; drag on empty track space for a rubber band (⇧ adds); ⌘A / ⇧⌘A |
| Move | drag a clip (every selected clip moves together); ⌥← ⌥→ swaps it with its neighbour |
| Trim | drag a clip's edge |
| Cut | Blade tool and click, or ⌘K at the playhead |
| Delete | ⌫ ripple delete, ⇧⌫ delete leaving a gap |
| Dissolve | ⌘D at the cut after the selected clip, on any video track (1 s, clamped to the handles); right-click a marker to remove |
| Slip / Slide / Roll | Y, U, N tools: drag a clip's content under it, a clip between its neighbours, or a cut; ⌘-drag an edge with the Selection tool for a ripple trim |
| Markers | M at the playhead, ⇧M on the selected clip, ⇧⌘← ⇧⌘→ between them, Sequence > Markers… to list, rename, delete; snapping catches them |
| Labels, tracks | right-click a clip for a colour Label; right-click a track header to move it up or down or delete it |
| Effects | the inspector's Colour (exposure, contrast, saturation, temperature) and Transform (crop, rotation, flip) |
| Keyframes | the diamond beside Gain, Position, Scale or Opacity adds or removes a key at the playhead; Ease shapes it; diamonds on the clip drag in time |
| Finder | drop files on a track to import and place them there (anywhere else: into the bin) |
| Layout | drag the splitters (remembered); \` maximises the panel under the pointer; View > Small / Medium / Large Tracks; fold inspector groups by their headers |
| Targets | the T switch in a track header: Insert, Overwrite, Append and a picture's sound go there |
| Interchange | File > Export / Import Edit List… (CMX3600 `.edl` or `.fcpxml`); File > Archive Project…; whatever the format cannot carry is named in the status line, and after an import also in a list |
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

## User guide

**Getting started.** An empty editor shows a short overlay with the first
steps; it goes away once there is a clip, and **Help > Getting Started**
(or the ? button in the title band) brings it back:
1. Import media: ⌘I, or drop files on the window. Drop them on a track to
   place them there.
2. Put clips on the timeline: drag from the bin, or select a bin item and
   press Return; or double-click it to open it in the Source monitor, mark
   In and Out (I, O) and press `,` to insert it at the playhead.
3. Play with Space. Cut with ⌘K at the playhead or the Blade tool. Trim by
   dragging a clip's edges.
4. Shape clips in the inspector: sound, speed, picture, colour and
   keyframes.
5. Export with ⌘E. Exports queue, so you can add more while one renders.

**Shortcuts.** Generated from the command registry (`EditorActions.all`).
`ui_editordocs` fails if this table and the registry differ.

<!-- shortcuts:begin (generated from EditorActions.all; ui_editordocs checks it) -->
| Shortcut | Command |
| --- | --- |
| Space | Play |
| J | Shuttle Back (steps one second; reverse play is not supported) |
| K | Stop |
| L | Shuttle Forward (again: faster) |
| ← | Step Back One Frame |
| → | Step Forward One Frame |
| ⇧← | Back One Second |
| ⇧→ | Forward One Second |
| ↑ | Go to Previous Edit |
| ↓ | Go to Next Edit |
| Home | Go to Start |
| End | Go to End |
| ⌘L | Loop Playback |
| I | Mark In |
| O | Mark Out |
| ⇧I | Go to In |
| ⇧O | Go to Out |
| ⌥X | Clear In and Out |
| ⌘1 | Source Monitor |
| ⌘2 | Program Monitor |
| , | Insert (source In–Out at the timeline In or playhead) |
| . | Overwrite |
| ⇧F | Fit to Fill (retime the source In–Out onto the timeline In–Out) |
| V | Selection Tool |
| B or C | Blade Tool |
| Y | Slip Tool (drag a clip to change its content, not its place) |
| U | Slide Tool (drag a clip between its neighbours) |
| N | Rolling Edit Tool (drag a cut) |
| M | Add Marker |
| ⇧M | Add Clip Marker |
| ⇧⌘→ | Go to Next Marker |
| ⇧⌘← | Go to Previous Marker |
| S | Snapping |
| ⌘K | Split at Playhead |
| ⌫ | Ripple Delete |
| ⇧⌫ | Delete, Leaving a Gap |
| ⌘A | Select All |
| ⇧⌘A | Deselect All |
| ⌥← | Move Clip Earlier |
| ⌥→ | Move Clip Later |
| ⌘D | Add Cross-Dissolve |
| ⌘T | Add Title |
| ⌘Z | Undo |
| ⇧⌘Z | Redo |
| ⌘I | Import Media… |
| ⌘S | Save Project |
| ⇧⌘S | Save Project As… |
| ⌘E | Export… |
| + | Zoom In |
| - | Zoom Out |
| \ | Zoom to Fit |
| \` | Maximise Panel Under Pointer |
| Ctrl+\` | Terminal |
<!-- shortcuts:end -->

## What it is made of

| Piece | Where | Tested by |
| --- | --- | --- |
| Project model: tracks, clips, ripple insert, overwrite, split, trim, ripple delete / lift (many), move (many), reorder, dissolves, add track, range extraction, undo/redo | `src/editor/timeline.{hpp,cpp}` (C++, no Qt; undo snapshots stored in the Rust core) | `timeline` (unit + properties) |
| Project file (`.wamedit`), validated on load | same | `timeline` |
| Export planner and ffprobe parsing | `src/editor/export_plan.{hpp,cpp}` (C++, no Qt) | `timeline_export_plan`, `timeline_export_e2e` |
| Audio peaks, waveform drawing, cache keys and LRU eviction; fade/gain curve, peak dBFS and meter ballistics, placement rectangles; the undo history's shared chunk store | `src/editor/rust` (Rust, std only, C ABI) | `wam_editor_core_rust`, `wam_editor_core_rust_lint` |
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
export's fade opacity. **Placement**: an upper-track clip with a position,
scale or opacity is composited live over the clip beneath it at its place
(the Rust `place`, the export's arithmetic), and dissolves play as
dissolves; see *Compositing*.

**Meter.** The bar right of the program reads the cached 100-per-second
peaks of every clip heard at the playhead, at its gain and fades, summed
as amplitudes. That is a ceiling for the real mix, which can only be
quieter where sources cancel. It has instant attack and a 20 dB/s fall
(Rust). It is not the output signal, which the native engine does not
expose.

### Compositing

Two live layers in the program monitor: a cross-dissolve, and an upper-track
clip that does not cover the frame (placed, translucent or keyed) over the
clip beneath it. A dissolve on an upper track plays as a dissolve when both
its clips cover the frame (nothing beneath shows); a placed or translucent
upper pair previews as a cut at its edit, over the clip beneath, since the
two sessions are taken by the pair and none is left for that clip. The
export dissolves it either way. The two sessions that make cuts gap-free make this too:
- **The base** plays in the program session and drives the playhead. Through
  a dissolve it plays on into its handle until the dissolve ends.
- **The top** plays in the second session. It is usually pre-cued on that
  very frame, and is raised above the base at its place and opacity. Both
  sessions hold the same instant while paused.
- **At the end**, a dissolve swaps the sessions (the incoming clip is
  already playing) and an overlay parks its session.
- **Sound** crossfades linearly through a dissolve, as the export's
  `acrossfade` does.

**Platform additions** (authorised; additive, and defaults leave every host
exactly as before, so player windows are unchanged):
`NativeLayerHostView::setOpacity` fades the picture and its black backing together
in the window compositor.
`setOnTop` keeps the upper clip directly beneath Qt even when the base
clip finishes opening later. `QtGlVideoItem` carries both to later hosts, and `MpvVideoItem`
exposes them as `layerOpacity` and `layerOnTop`. On the libmpv route a
confined picture below full opacity is drawn as a premultiplied textured
quad instead of the blit, and its z order is QML's.

**Checked** by `ui_editorlayers`. On libmpv, half-opacity blue over red reads
(128, 0, 128); the export's mid-dissolve reads (125, 0, 125). The
composite's state is checked on both routes. Playing through the dissolve
and the overlay counted **0 late frames, 0–13 discarded late frames** per
run on a machine with load average in the tens. The native route's pixels
need a window-server capture, which a locked screen does not give; that leg
reports itself skipped then, and `ui_editorviewer` does the same.

**Ceilings:**
- Two layers at most: a third visible track is not previewed, and a placed
  or translucent dissolve on an upper track previews as a cut.
- Effects and keyframes compose with compositing (the top's transform and
  LUT are its own); a dissolve shows each clip's effects.
- The top session runs on its own clock and is re-seeked past a 120 ms
  slip.
- A libmpv base under a native-route top would composite in the wrong
  order, because native layers sit beneath Qt. It does not occur with one
  route per project's sources.

### Preview audio on one clock (design; not built)

A sound clip unlinked from the picture plays in its own native session, on
its own audio clock, and holds a steady 35–38 ms behind it. Linked sound is
exact, because it plays through the picture's own session. Two ways to put
every lane on one clock:
- **Mix in the picture's session.** Add a secondary sound input to the
  native session: decoded PCM from another source, scheduled in the same
  render callback against the same host-time clock. Seeks and rate changes
  are already that session's. This needs a second demux/decode pipeline
  inside the session and a mixer stage before `NativeAudioOutput`.
- **A slave start.** A second session's `NativeAudioOutput` starts its unit
  at an explicit host time: the master's clock mapping of the media instant
  it should play, from the published latency. A rate servo then holds it.
  This needs a "start at host time" entry in the audio output and the
  session interface.

Neither fits behind the existing session interfaces as a small additive
change: the first is a new pipeline, the second a new lifecycle state. So
the measured floor and this design stand, and the second is the smaller
next step.

### Effects

A picture's effect stack is applied in a fixed order: crop, flips,
rotation, then colour (exposure, contrast, saturation, temperature). There
is **one definition, shown live and exported identically**:
- **Colour** is the Rust core's `color.rs`. Exposure and warmth work in
  linear light; contrast pivots about mid-grey and saturation about Rec.709
  luma, in the encoded values. It is sampled as a 33³ LUT. The export
  applies it with `lut3d`. The preview applies the same LUT: CoreImage's
  `CIColorCubeWithColorSpace` on the native video layer uses CoreMedia’s
  SDR Rec.709 encoding. The libmpv draw uses a 3D texture.
- **Transforms** are the export's `crop`, `hflip`/`vflip` and
  `rotate(ow=rotw)` filters, then the fit. The Rust core's `view.rs` turns
  them into the 2D transform, plus crop mask, that moves a player's default
  picture to where the export puts it. The native layer's container takes
  it as a `sublayerTransform` with a mask; the libmpv draw takes it as an
  inverse-matrix lookup. A cropped or rotated clip on an upper track
  composites over what is beneath, as the export's transparent corners do.

**Platform additions** (authorised; additive and off by default):
`NativeLayerHostView::setColorCube` and `setContentTransform`.

`ui_editorfxagree` compares four interior points of a 4:3 split-colour
fixture against export for the identity grade, grade and flip, greyscale
and exposure, crop and rotation, and low contrast. Both preview backends
fit the clip inside the project frame. The maximum allowed difference is
eight 8-bit levels per channel, accounting for LUT interpolation and YUV
rounding. The pillarbox must stay black in every case.

The test waits for a paused draw at the requested source time. It reads
the actual capture dimensions and converts native screenshots from the
display profile to video RGB before comparing them with the export. A
window-server refusal due to screen lock is recorded as a skipped pixel
check.

### Keyframes

Keyframes animate opacity, position, scale and gain: keys at clip-relative
times, moving linearly or easing (smoothstep) into the next, and holding
outside. One definition serves both sides. The Rust core's `keys.rs`
evaluates them for the preview every frame, and writes the export's FFmpeg
expression from the same segments; a unit test evaluates that text against
the evaluator at 121 instants. In the export:
- `overlay` x/y and `scale` w/h use `eval=frame`;
- alpha goes through `geq`;
- gain is a per-frame `volume` in dB.

The end-to-end test checks a keyed fade and a keyed slide on pixels.
Expressions were chosen over `sendcmd` or pre-rendered parameter tracks:
they are evaluated at exactly the export's frame times, with nothing to keep
in step.

### Export presets and the render queue

Besides the player's four (H.264, HEVC, VP9, MKV copy):
- **YouTube 1080p and 4K**: H.264 High through VideoToolbox, 12 / 45 Mbps,
  a half-second GOP, AAC 384 k, conformed to the output size (placements are
  fractions, so the composition scales).
- **ProRes 422 HQ**: `prores_ks`, 10-bit 4:2:2, PCM, `.mov`.
- **Audio only**: AAC (`.m4a`) or WAV.
- **GIF**: 15 fps, 640 wide, `palettegen`/`paletteuse`, refused past 30 s.

`timeline_export_e2e` exports a 2 s, 30 fps project with every preset and
probes each one: codec, frame size, exact frame count (60, or 30 for the
GIF), duration within one audio packet, and no picture for the audio
presets.

Every export joins a queue: a snapshot of the project, its preset and its
range, run one at a time. The export sheet lists the queue with progress,
per-job Cancel and Clear Finished, and offers *Add to Queue* while one
renders. `ui_editorqueue` checks the order, a cancelled waiting job, and the
containers written.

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
- the FFmpeg the app ships (the build machine's, e.g. Homebrew's) has no
  `drawtext` at all.

Text is laid out inside the title-safe area (the central 80 %), with
wrapping, the chosen alignment and placement, and a soft shadow. PNGs are
cached by a hash of the look and the output size.

### Interchange

`src/editor/interchange.cpp`, Qt-free. A **CMX3600 EDL** carries V1 and A1
cuts and V1 dissolves (`D` events). **FCPXML 1.10** carries every track —
V1 is the spine (with gaps), every other clip is anchored to the spine item
under its start at that item's local time, upper video on lanes 1, 2…,
sound on −1, −2… (`srcEnable` says which half of an A/V source a clip is) —
and these, each in FCPXML's own element:

| Model | FCPXML | Units |
| --- | --- | --- |
| speed (64ths) | `<timeMap>`, two `linear` `<timept>`s, (in, in) and (in + 64k, in + speed·k) | both on whole ticks, so every denominator fits FCPXML's 32 bits |
| position (1/10000 of width, height; +y down) | `<adjust-transform position="x y">` | percent of the frame **height** on both axes, +y up (the DTD's animation example); x to 6 decimals |
| scale (1/10000) | `adjust-transform scale="s s"` | factor; FCP's default conform is *fit*, as the model's |
| opacity (0..10000) | `<adjust-blend amount>` | 0..1 |
| gain (centi-dB), fades | `<adjust-volume amount="-3.5dB">`, `<param name="amount">` with `<fadeIn type="linear">` / `<fadeOut>` | a title's fades go on its `adjust-blend` instead |
| keyframes (clip-relative ticks) | `<param><keyframeAnimation><keyframe>` on position, scale, amount | time = the clip's local start + `at`; `curve="linear"`, `interp="ease"` for an eased key |
| title | `<title>` on the Basic Title effect: `<text><text-style>`, a `<text-style-def>` (font, fontSize, fontColor, alignment) and a `Position` param (±⅓ of the height for top / bottom) | fontSize = the model's pixels at the output height |

Numbers are written with integer arithmetic (no locale) and read by hand,
and every one written rounds back to itself: a round trip through
`toFcpxml`/`fromFcpxml` is exact (`tests/timeline_test.cpp`) except that a
sped-up clip's out point comes back as the least source tick giving the
same timeline length (it differs only when (out − in)·64 is not a multiple
of the speed, by under speed/64 ticks), position X and Y keyed at different
times come back keyed at the union of their times (FCPXML's position is one
2-D parameter; the same motion unless that splits an eased segment), and
at a shared time they share one ease. Links are not written: an import
links a picture and a sound of one source that line up exactly, which is
what a link is.

Everything else is **reported**: export and import each fill a list, one
line per kind with a count and details — "1 clip(s) with effects (colour,
crop)", "1 transition(s), read as cuts (Cross Dissolve)", "1 unknown
element(s) (<foo>)", "2 event(s) with no matching source (a.mov)". The
status line shows it after Export or Import Edit List; after an import that
left something out the window also opens *Not Carried by the Edit List*
with the whole list (`EditorController::interchangeDropped`).
`ui_editorinterchange` checks that the editor's own EDL and FCPXML come back
with nothing dropped and that a hand-written FCPXML lists its effect and
unknown element.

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
  is letterboxed. Clips joined by dissolves on an upper track are one run:
  each is placed on a full transparent frame (its handles included, as on
  the base), the frames are `premultiply`ed so `xfade` blends colour and
  coverage alike, A·(1−t) + B·t, then `unpremultiply`ed and the run laid
  over once. Straight alpha would dim wherever only one clip covers, and
  fading two overlays separately would let the track beneath show through
  by t(1−t). Upper-track sound and audio-track clips are delayed (in
  samples) and mixed with `normalize=0`; a run's sound crossfades with
  linear ramps over each dissolve.
- **Per clip**: speed is `setpts=(PTS-STARTPTS)*64/speed` on the picture
  and an `atempo` chain (each 0.5–2) on the sound; gain is `volume`, fades
  `afade curve=tri` at sample positions; a linked picture contributes no
  sound of its own (its sound clip does); upper-track clips fit a box
  `scale` × the frame and are placed by `overlay x/y`, their alpha scaled
  by `colorchannelmixer` for opacity; titles are the PNG above. Stream
  copy is refused for any of these, and for hidden or muted tracks. The output always has exactly
  `round(duration / frame)` frames (a property); the end-to-end test also
  checks the colours of a red-to-blue dissolve and a picture-in-picture,
  and of a red-to-blue dissolve on V2 over green: full frame (124, 1, 122)
  mid-way; into a quarter-size box, (124, 1, 122) inside it and
  (123, 63, 2) where only the outgoing clip covers; both boxed, green
  (1, 126, 0) outside the box.

## Project file format (version 7)

UTF-8 text, one record per line, `\n`-terminated, single spaces. Times are
integer **ticks** of 1/705,600,000 s.

```
wam-timeline 7                   (1-6 are still read, then migrate)
rate <num> <den>                 project frame rate, e.g. 30000 1001
size <width> <height>            output size, even, 16..8192
next <id>                        next unused id
media <id> <duration> <video 0|1> <audio 0|1> <width> <height> <path>
title <id> <size> <rrggbbaa> <l|c|r> <t|m|b> <font|-> <text|->     (v3)
...
track video|audio <id> <switches>   switches: any of l m s h y, or -  (v3; y v7)
clip <id> <media> <in> <out> <start> [key=value ...]
key <clip> <opacity|x|y|scale|gain> <at> <value> <linear|ease>       (v5)
cmarker <clip> <at> <colour> <name|->                                (v6)
...
dissolve <clip> <duration>       at the cut after <clip> (any video track)
...
marker <at> <colour> <name|->    timeline markers                    (v6)
end
```

- Clip fields, each at most once, only where not the default:
  - **v3:** `gain=` (centi-dB, −6000…1200), `fin=` / `fout=` (fade ticks),
    `link=` (partner clip id), `speed=` (64ths, 16…256), `x=` / `y=` (centre
    offset, 1/10000 of the frame), `scale=` (1/10000), `opacity=` (0…10000);
  - **v4:** `exp=` (centi-EV), `con=` / `sat=` (percent), `temp=`, `cropl=` /
    `cropt=` / `cropr=` / `cropb=` (1/10000), `rot=` (centi-degrees),
    `fliph=` / `flipv=`;
  - **v6:** `label=` (0…7).
  - **v7:** the track switch `y` (sync lock).

  A clip lasts `(out − in) · 64 / speed`. A key or clip marker follows its
  clip; key and marker times are clip-relative.
- Names, paths, fonts and title text are written with bytes `<= 0x20`,
  `0x7F` and `%` as `%XX`.
- **Migration**: each version's lines and fields are refused in older
  files, and older files load unchanged. Versions 1 and 2 get track ids from
  `next`. `timeline` tests every migration, the round trip and the
  refusals.
- **The loader is a trust boundary.** It refuses oversized files, NUL
  bytes, too many of anything, unknown or repeated fields and non-strict
  integers, then runs the `validate()` every edit must pass. That covers ids,
  kinds, ranges, overlaps, fades, placements and keys only where they apply,
  effects only on pictures, links mutual and aligned, markers sorted and in
  range, and dissolves with their handles. A property test feeds it
  thousands of damaged files.
- **Kept by the model**: links (a partner follows a move, trim or retime;
  splits and deletes take both); keyframes and clip markers on their content
  through split, trim-from-start and range extraction; track switches, which
  are workspace state carried across undo/redo.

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
with the seam verb `openseek:0:2.5:<file>`. **Fixed on main by #57** (the
pause made during an open now reaches its start, and the start no longer
races a seek; `ui_openseek` covers both routes). The editor still cues by
opening at the frame, which is one request instead of two either way.

## Measured

- **Scale** (`ui_editorscale`; a generated 2-hour, 2,000-clip, 6-track
  project):
  - open 48–80 ms and about 200 MB resident, down from 3.5 s and 2.3 GB;
  - autosave write 1.4 ms;
  - undo: all 200 steps in about 230 KB (it was about 0.5 MB per step,
    trimmed to about 120 steps by a 64 MB bound);
  - scroll/zoom over the zoomed-out view: mean 20 ms, p95 about 95 ms;
  - a click on an overview lane selects the clip under it, hit-tested
    against the model (`EditorController::clipAt`, a binary search), not
    against delegates, which the overview does not build; ⇧-click adds.

  The fixes: lanes build delegates only for the clips in the loaded span;
  above 64 in view a lane draws a scene-graph overview (selectable;
  zoom in to trim); one shared clip context menu instead of one per clip; the track
  list built once per change; and small computed properties (selected clip,
  selection length, counts) instead of bindings that walked every clip.
- **An edit at that size takes 4.8 ms** (500 scripted edits; it was about
  170 ms). Each track's clips reach QML through a `ClipLaneModel` that holds
  only the loaded span's clips and diffs an edit by clip id. A changed clip
  is one `dataChanged`, and an added, removed or moved one is one row change,
  so an edit touches the delegates it changed. The lanes come from track
  summaries, re-announced only when the tracks themselves change. Memory
  grew 23 MB over 500 edits past a 100-edit warm-up, with the undo history
  at its old 64 MB bound. `ui_editorscale` fails above 16 ms per edit or
  on unbounded growth.
- **Undo memory**: the history shares structure. Compound edits use a snapshot
  listing chunks -- the project header, each track's header, each run of
  32 clips -- in a content-addressed store in the Rust core
  (`src/editor/rust/src/history.rs`, `wam_history_*`), which keeps equal
  chunks once and counts them once in `historyBytes`. Clip starts are
  stored relative to their run, so a ripple changes the track header and
  one run, not the whole track. On the 2,000-clip project (`timeline`
  test, model only, Release):
  - the first step costs the encoded project, about 97 KB; a one-clip edit
    then costs under 1 KB, a ripple on the 600-clip track about 2.3 KB;
  - 200 steps hold in about 230 KB (whole-timeline copies took about
    0.5 MB each, so only about 120 fitted the 64 MB bound, which is kept as
    a backstop);
  - an edit takes 0.57 ms in the model (0.35 ms before: encoding the
    snapshot adds about 0.2 ms), an undo 0.3 ms (0.013 ms: it now decodes).
- **Smoothness** with a 600-clip project: mean frame 8.4–8.9 ms, p95
  8.9–10.3 ms.
- **Cuts while playing**: 34–45 ms with the pre-cued session; **live
  composites**: 0 late frames.
- **Audio lane offset**: a steady 35–38 ms behind the picture (78 ms under
  heavy load).

## The acceptance test

`ui_editoracceptance` builds a short edit through the editor's own seams,
the way an editor cuts — each source opened in the Source monitor, marked,
and placed by a three-point edit:
- four sources (dialogue with a 440 Hz tone, blue b-roll, 220 Hz music, a
  green cutaway);
- dialogue: source In 0 / Out 15, inserted at the playhead with its
  linked sound;
- b-roll: source In 1 / Out 10 (leaving a handle), inserted where the
  playhead waits after the first edit, and dissolved in;
- the cutaway: source In/Out and a timeline In, overwritten, then graded
  to grey;
- a picture-in-picture dragged from the Source monitor onto V2 with its
  marked range, then placed;
- a title with fades;
- music on A2 with a 3 s fade-out, ducked 18 dB under the dialogue by gain
  keyframes.

It is exported with the YouTube 1080p preset, then checked: H.264 at
1920×1080; the title's white pixels at 1.5 s and not at 8 s; the
picture-in-picture top right at 10 s; the dialogue picture before the
dissolve and the b-roll after it; the cutaway grey; and, band-filtered, the
music 16 dB lower under the dialogue than without it, fading at the end,
with the dialogue heard. Before the export it checks the edits themselves:
the clips' places, lengths and source In points, the linked dialogue
sound and no sound under the b-roll, and the playhead after the edit.

## Accessibility

The editor meets docs/ACCESSIBILITY.md's "Checking a new window" contract
as far as it applies before that branch lands, and `ui_editora11y` checks
it. `editoraxtree` dumps the window's tree in that branch's `axtree`
record shape, and the test runs `window_problems`' rules over it with the
clip, overlay and title inspectors open. The rules: every control named,
names unique in their container, values on steppers and sliders,
Increase/Decrease, value text on sliders, checkable switches, and Press on
buttons. It also checks that popups have no `Accessible` attached.

`ui_editortheme` opens the editor, changes appearance through the View menu
and relaunches it. It checks resolved text and clip colours at 4.5:1 and
focus rings at 3:1, including text over selected and hovered surfaces.

`ui_editorkeyboard` covers the keyboard. With full keyboard navigation on,
Tab must wrap, visit each control once per cycle under a unique name, and
reach the bin, transport, tools, zoom, track switches and the clip. Return on
the focused Export button must open the export sheet, and Escape must close
it with focus back on Export. The export sheet, the relink dialog and the
marker list return focus to their opener.

Focused buttons own Space and Return; macOS Increase Contrast (through
`appHost`, when present) steps text and separators up. Once the branches
meet, the editor's row in `tests/accessibility_test.py` (`WAM Editor`,
opened by `action:0:openEditor`) takes over from `editoraxtree`.

## Known limits

- **Not built:**
  - compound clips;
  - one clock for preview sound: unlinked sound stays 35–80 ms behind; see
    the design.
- **Preview:** at most two layers live (a placed or translucent dissolve
  on an upper track previews as a cut; the export dissolves it); the
  native route's effect and composite pixels are checked only while the
  screen is unlocked. The two-up trim view shows frames as cut, without
  their effects.
- **Source monitor:** a tab, not a second monitor beside Program (at
  1440×900 two monitors would leave neither a usable picture); titles do
  not open in it; its marks are remembered per source for the session,
  not saved with the project; like Program it has no reverse play (J
  steps back a second).
- **Sync lock:** off by default; a reorder (⌥←/→) and slide do not ripple
  locked tracks; closing time on a locked track is refused, never cut,
  when a clip lies in the span.
- **Overview lanes:** select only; trims, moves and fades need the clip's
  delegate, so zoom in (double-click a block).
- **Interchange:** EDL carries V1/A1 cuts and V1 dissolves only. FCPXML
  carries every track with speed, placement, opacity, gain, fades,
  keyframes and titles, but not effects (colour, crop, rotation, flip),
  dissolves, markers or labels; on import it reads asset-clips, titles and
  gaps (not compound, synchronized or multicam clips, secondary
  storylines, transitions or filters), reads an A/V clip in the spine as
  picture only, approximates smooth keyframe curves and eased fades as
  linear and a variable speed as constant, and title placement as top /
  middle / bottom. All of it is listed, never silent (see Interchange).
- **Meter:** a peak-cache estimate, not the output signal.
- **Retiming:** constant speed only, no reverse; cutting a retimed clip can
  round a piece by a tick.
- Simple trims, ripples and appends use inverse edit records. Compound edits
  can still encode the entire timeline and inserting in the middle of a track
  moves later clips. See the [20,000-clip performance measurements](EDITOR_PERF.md).

## Next steps

1. **Source monitor depth**: source marks saved with the project, a
   match frame, and replace/fit edits from the timeline's clip.
2. **One clock for preview sound**: the slave start in the design.
3. **Interchange breadth**: FCPXML dissolves (`<transition>` with handles),
   markers, crop and rotation (`adjust-crop`, `adjust-transform
   rotation`), an A/V spine clip read as a linked picture and sound, and
   EDL `M2` speed lines.
4. Compound clips, more transitions, proxies.
