# Native macOS video path

WAM's shipping macOS playback path is native: AVFoundation, VideoToolbox,
IOSurface, and CoreAnimation, with libmpv as the compatibility fallback for
anything the native path refuses. It is built under
`WAM_ENABLE_MACOS_NATIVE_VIDEO`, which defaults to `ON` on Apple platforms
and is unavailable elsewhere.

## Components

- `src/media/` — platform-neutral contracts and demuxers. The frozen
  `native_media_source.hpp` states the source contract (amendments are
  append-only and recorded in the local session handoff ledger); WAM's own
  Matroska/WebM and MPEG-TS demuxers live beside it.
- `src/platform/macos/avfoundation_media_source.mm`,
  `matroska_media_source.mm`, `mpegts_media_source.mm` — the three container
  backends, each producing CoreMedia sample buffers on the movie timeline.
- `src/platform/macos/avfoundation_cursor_reader.mm` — reads the
  pictures and AAC packets of an MP4 or MOV by sample cursor. An open still
  starts one `AVAssetReader` for a single packet, to see whether the reader
  keeps the AAC priming (admission depends on it); a seek starts none. The asset reader serves everything else: other audio
  codecs, audio-only files, media in another file, files cut short, and tracks
  with pictures past their edit's end. Both hand their samples to the same
  restatement code; `macos_avfoundation_seek` compares them.
- `src/platform/macos/video_toolbox_decoder.mm` — VideoToolbox sessions
  (hardware H.264/HEVC/VP9/AV1/ProRes; software MPEG-2, MPEG-4 Part 2, MJPEG)
  kept across seeks, except that a start on an H.264 recovery point gets a new
  one: it does not clear the old references (`macos_seek_pixels`),
  plus the libvpx VP8 stage in `software_vp8_decoder.mm`.
- `src/platform/macos/native_video_presenter.*` and
  `native_surface_budget.*` — retained `CVPixelBuffer` frame leases and the
  process-wide surface budget every decoded frame is charged against.
- `src/platform/macos/native_media_session.mm` and the audio session — the
  audio-authoritative exact-rational clock, seek commit, and the dispatcher
  that routes samples between lanes. The audio device runs on in silence
  through a seek, and for half a second after the last sound of a file.
- Presentation: `native_layer_video_output.mm`, an
  `AVSampleBufferDisplayLayer` composited by the WindowServer with no
  in-process render pass.

## The interface above the video

Qt Quick draws WAM's interface with the CPU (its software renderer, chosen in
`src/qt/main.cpp`). One GPU pass of any kind makes Apple's driver hold 170 to
400 MB for the process until about a second after the last one. That is not Qt:
clearing a 100x40 Metal layer does it. With the controls on screen something
changes every second, so WAM used to hold that memory for as long as they showed.
The QML has no layer, shader, blur, shadow or gradient, so nothing needed the
GPU, and only the rectangles that change are drawn again.

- **Do not add** `ShaderEffect`, `MultiEffect`, `layer.effect` or particles to the
  QML: the software renderer does not draw them.
- Use `AppText`, not `Text`. macOS thickens the strokes of text drawn without the
  GPU, by 12 to 18 % in light mode and up to 45 % in dark; `qml/AppText.qml` asks
  for a weight lighter by as much. Qt's own controls (checkboxes, menus, dialogs)
  inherit it from their window, but only from an `ApplicationWindow` whose `font`
  is an `AppText`'s, as in `Main.qml` and `PreferencesWindow.qml`; a plain `Window`
  hands nothing down. `ui_fonts` lists every text that misses it. The subtitle is
  the exception.
- Text edges (`Text.Outline` and the like) are one pixel wide, not one point. The
  subtitle draws its own (`edgeOffsets` in `qml/Main.qml`).
- A fractional `QT_SCALE_FACTOR` leaves unpainted lines. No Mac display has one.
  To see the interface at 1x on a Retina Mac, set `NSHighResolutionCapable` to
  false in a copy of the app.

mpv still renders with OpenGL, into IOSurfaces that a layer of its own shows
(`src/qt/macos/mpv_surface.mm`), so that memory is used only while mpv plays. The
layer sits where the native route's display layer does. mpv hands a picture over
up to 50 ms before it is due and would wait for that time on the GUI thread, so
WAM takes the picture at once (`MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME` is 0) and
shows it with a timer.

Redraws are paced by `src/qt/macos/frame_pacer.mm`, whose display link runs only
while something moves. Qt's own runs for as long as a window can be seen.

## Tests

The native suites run under `ctest` from the build directory. Fixture-backed
tests (`macos_video_toolbox_decoder` and the headless performance gate) need
`test-media/sample-h264.mp4` or the `WAM_NATIVE_VIDEO_TEST_FIXTURE` cache
variable; `WAM_NATIVE_VIDEO_10BIT_TEST_FIXTURE` adds real P010 decode
coverage. GUI-driving checks use the quiet launch seams described in
`docs/DEVELOPING.md`.
