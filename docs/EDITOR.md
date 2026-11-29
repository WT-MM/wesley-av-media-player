# Timeline editor

WAM's first multi-clip editor: a small, iMovie-sized timeline next to the
single-clip Quick Edit sheet. Open it with **File > Timeline Editor**
(⇧⌘E).

## What exists

| Piece | Where | Tested by |
| --- | --- | --- |
| Project model: video/audio tracks of clips, ripple insert, split, trim, ripple delete, move, reorder, undo/redo | `src/editor/timeline.{hpp,cpp}` (no Qt) | `timeline` (unit + properties) |
| Project file (`.wamedit`), validated on load | same | `timeline` |
| Export planner: concat stream copy or `filter_complex` re-encode, one ffmpeg argument list | `src/editor/export_plan.{hpp,cpp}` (no Qt) | `timeline_export_plan`, `timeline_export_e2e` |
| ffprobe parsing (stream facts, keyframes) | same | both of the above |
| Editor model for QML: imports, edits, save/open, export, preview driving | `src/qt/editor_controller.{hpp,cpp}` | `ui_editor` |
| Editor window, timeline view, command registry | `qml/EditorWindow.qml`, `qml/TimelineView.qml`, `qml/EditorActions.qml` | `ui_editor` |
| Test seams (`editor*` window-script verbs, import/export receipts) | `src/qt/test_seams.cpp` | `ui_editor` |

### Working in the editor

- **Media bin.** Import… (⌘I) or drop files on the window. Each file is
  probed with ffprobe; Append puts it at the end of the first track of its
  kind, Insert ripple-inserts it at the playhead (splitting a clip that
  straddles it).
- **Timeline.** V1 and A1, a ruler, a playhead. Drag a clip to move it (it
  refuses to overlap and springs back), drag its edges to trim (bounded by
  the source and its neighbours). Moves and trims snap to frames and, within
  8 px, to clip edges and the playhead. ⌘-wheel or pinch zooms; `=` `-` and
  ⇧Z (fit) too.
- **Keys** (all window shortcuts; EditorActions.qml is the list): Space play
  / pause, ← → one frame, ⇧← ⇧→ one second, ↑ ↓ previous/next edit, Home /
  End, ⌘K split at the playhead (the selected clip if it is under the
  playhead, otherwise every clip there), ⌫ ripple delete, ⌥← ⌥→ move the
  selected clip one place earlier/later, ⌘Z / ⇧⌘Z, ⌘S / ⇧⌘S, ⌘E export.
  Tab moves focus between clips; a focused clip is the selection. Clips,
  the bin and the transport carry accessible names.
- **Preview.** The picture plays in a **viewer** — a player window the
  editor drives. Paused, the viewer seeks to the exact frame under the
  playhead (the native accurate seek). Playing, it plays each clip's source
  and cuts to the next clip once the clip's last frame has been up for a
  frame; across gaps the playhead runs on wall-clock time. The viewer is
  never claimed by File > Open and never records resume positions.
- **Export.** MP4 · H.264, MP4 · HEVC, WebM · VP9, MKV · Copy — the Quick
  Edit presets and encoder settings (`appendEncoderArguments` in
  `src/jobs.cpp`), minus GIF. The job runs through `BackgroundJob` into a
  reserved staging file that is committed only on success, exactly like
  Quick Edit.

### How export is planned

`planExport()` is a pure function from (timeline, probe facts, preset) to one
ffmpeg argument list. Never a shell string.

- **Stream copy** (MKV · Copy only) through the concat demuxer, when every
  condition holds: one video track with clips and no gaps, no audio-track
  clips, every source with identical stream parameters (codec, profile, size,
  pixel format, SAR, frame rate, time base; audio likewise) starting at time
  zero, every in point on a keyframe, and every out point either the
  source's end or a keyframe of a source without B-frames (so the packet at
  the out point is the keyframe itself). In points round **up** to the
  microsecond and out points **down**, because the demuxer seeks backward
  from the in point and stops at the first packet reaching the out point.
  Otherwise the plan says why (`copy_refusal`, shown in the status line) and
  re-encodes to H.264 MKV.
- **Re-encode** through `filter_complex`. Each clip is its own input, seeked
  a quarter frame early (rounded down) so the frame *at* the in point
  survives FFmpeg's accurate seek even with millisecond source timestamps;
  the audio drops exactly that lead. Each segment is conformed (fps, scale +
  pad to the project size, SAR 1, yuv420p, 48 kHz stereo) and cut by **frame
  count and sample count**, both derived from the same timeline boundaries
  (`round(t / frame)`), so no rounding accumulates along the sequence;
  `tpad`/`apad` before the cut guarantee the count even when a source runs a
  frame short. Gaps are black (`color`) and silence (`anullsrc`). Segments
  are `concat`enated; audio-track clips are `adelay`ed to their start (in
  samples) and `amix`ed in with `normalize=0`. The output has exactly
  `round(duration / frame)` frames — a property the tests check.

## Project file format (version 1)

UTF-8 text, one record per line, `\n`-terminated, single spaces between
fields. Times are integer **ticks** of 1/705,600,000 s (see below).

```
wam-timeline 1
rate <num> <den>                 project frame rate, e.g. 30000 1001
size <width> <height>            output size, even, 16..8192
next <id>                        next unused id
media <id> <duration> <video 0|1> <audio 0|1> <width> <height> <path>
...
track video|audio
clip <id> <media> <in> <out> <start>
...
end
```

- `path` is absolute; bytes `<= 0x20`, `0x7F` and `%` are written `%XX`.
- Header lines appear exactly once, in that order; all `media` lines precede
  the first `track`; `clip` lines belong to the `track` above them, sorted by
  `start`. `end` is mandatory, so a truncated file is detected.
- **The loader is a trust boundary.** It refuses files over 4 MiB, NUL bytes,
  more than 16 tracks / 1000 media / 10000 clips, paths over 4096 bytes,
  any integer that is not a strict decimal, and then runs the same
  `validate()` every edit must pass: positive unique ids below `next`, clips
  referring to existing media of their track's kind, `0 <= in < out <=
  duration`, no overlaps, every time under one week, a frame rate whose
  frame is a whole number of ticks. A property test feeds it thousands of
  damaged files: each is refused or loads as a valid, round-tripping
  timeline.

**Why ticks.** 705,600,000 = 2⁹·3²·5⁵·7² is divisible by every common frame
rate (24, 25, 30, 48, 50, 60, 120, and the NTSC x/1001 rates) and every
common sample rate (8 kHz–192 kHz) — Facebook's "flick". Times are exact
rationals with one fixed denominator, so edits, comparisons and saves never
round, and no operation needs overflow-checked arithmetic.

Opening a project re-probes every source (a file may have changed or gone;
missing ones are counted in the status line). Probe facts are not saved.

## Known limits

- **ffprobe is required for import** and is not yet in release bundles: the
  media closure builds it, but `scripts/bundle_macos.zsh` ships only
  `ffmpeg`. Development builds find Homebrew's. A packaged app reports
  "FFprobe not found" in the editor's status line.
- **The viewer is a separate window.** On the native layer route the video
  is an `AVSampleBufferDisplayLayer` covering its window's whole content view
  (`src/platform/macos/native_layer_host_view.mm`), so a second picture
  cannot sit inside the editor window without changing that platform code.
- **Preview is not gap-free.** Cuts between different sources reopen or
  re-seek the viewer, so there is a visible hitch at each boundary. Splits
  of one source play straight through.
- **Preview plays V1 with its own sound only.** Audio-track clips are mixed
  only on export.
- **One video track exports.** The model holds any number of tracks; the
  planner refuses a second video track with clips by name rather than drop
  it (compositing is not implemented). The UI shows V1 and A1.
- No transitions, titles, effects, speed changes or crop per clip. No
  linked audio/video: a video clip carries its source's audio.
- Undo keeps whole-timeline snapshots (200 deep) — trivial for hand-made
  projects, the stated ceiling for very large ones.
- Re-encode opens one decoder per clip at once; hundreds of clips would want
  chunked rendering.
- Source paths are absolute; moving a project and its media together breaks
  the links (no relink UI yet).
- The ruler draws every tick label (up to 4000); a very long timeline at high
  zoom would want a windowed range.

## Next steps

In the order I would take them:

1. **Ship ffprobe** in the bundle (closure already builds it), or probe with
   WAM's own demuxers, so the packaged app can import.
2. **Gap-free preview**: an embedded viewer (let the native layer host follow
   an item's rectangle, a `src/platform` change) and a second, pre-rolled
   player session that is cued to the next clip ahead of the cut and swapped
   in on the boundary.
3. **Audio mixing**: preview audio-track clips (a second muted-video player
   per audio track, or a native mixer), per-clip gain and fades, then
   linked/unlinked A/V clips.
4. **Transitions**: cross-dissolve and dip-to-black between adjacent clips
   (`xfade` / `acrossfade` in the planner; overlapping handles in the
   model), rendered for preview as proxies.
5. **Effects**: per-clip crop (the Quick Edit crop rectangle and its even-
   pixel rule already exist), speed (the `atempo` chain exists), titles; then
   a second video track with `overlay` for picture-in-picture.
6. **Proxy media**: background-transcode heavy sources to an edit-friendly
   intra-frame proxy for scrubbing; export always from originals.
7. Relative media paths and a relink dialog; recent projects; autosave.
