# WAM

A minimal macOS video player. Lighter than VLC, plays more formats than
QuickTime, with basic trim/export and caption generation built in.

![WAM playing a video with its transport visible](docs/media/wam-transport.png)

The UI fades out during playback:

![WAM with chrome faded away](docs/media/wam-video.png)

## Install

Download the latest `WAM-*.zip` from
[Releases](https://github.com/WT-MM/wesley-av-media-player/releases) and
unzip. The build is ad-hoc signed, so the first launch needs right-click →
Open, or:

```sh
xattr -d com.apple.quarantine WAM.app
```

Apple silicon only. To build from source, see
[docs/DEVELOPING.md](docs/DEVELOPING.md).

## Features

- Native playback of H.264 (through High 10, 4:2:2 and 8-bit 4:4:4),
  HEVC (8/10-bit, including 4:2:2), VP9 and AV1 (including 10-bit),
  MPEG-2, MPEG-4 SP, VP8, ProRes 422 and 4444/XQ (opaque; alpha is
  ignored), and Motion JPEG video, and AAC, AC-3/E-AC-3, ALAC, ADPCM,
  FLAC, MP3, Opus, Vorbis and WMA v2 audio, in MP4 (including fragmented
  and unfinished recordings), MOV, MKV, WebM, MPEG-TS, Ogg (Opus) and ASF
  containers, up to 4K. WMV3 (Simple/Main) video and WMA v2 audio are
  decoded by WAM's own decoders. Audio-only files work too, down to 8 kHz.
  Formats Apple hardware cannot decode (MPEG-4 ASP, DTS, TrueHD/MLP,
  VC-1 Advanced, RealMedia, Theora) fall back to a bundled mpv/FFmpeg
  engine; native software decoding of MPEG-4 ASP, Hi10P, 4:2:2, DTS and
  TrueHD/MLP is implemented but off by default pending the remaining
  qualification gates (see
  [docs/native-coverage/](docs/native-coverage/README.md)). Every native
  refusal names its reason before the fallback engages.
- HDR (PQ and HLG, including HLG BT.2020 H.264 with ambient viewing
  metadata) plays in MKV and MP4, and Dolby Vision profile 8 base layers
  play in MKV; portrait and rotated video, including portrait 4K,
  display at the right orientation; BT.601/SD colorimetry reads
  correctly instead of defaulting to HD.
- Subtitle and caption tracks read natively from the container: PGS and
  VobSub bitmap subtitles, MP4 timed text (tx3g), and CEA-608 closed
  captions. Off by default like other subtitle tracks; turn them on in
  the Subtitles menu.
- CPU, energy, and GPU usage on par with QuickTime (zero GPU work during
  playback), measured in [docs/DEVELOPING.md](docs/DEVELOPING.md#measured-performance).
  Playback stays smooth under heavy system load.
- 0.25–4× playback speed with pitch preservation (toggleable in Settings),
  volume up to 400%, and scroll-gesture volume/seek over the video.
- Live scrub previews, aspect-locked resizing, double-click to fit screen,
  Vivid mode (EDR luminance boost on capable displays), Theater mode
  (dims everything but the player), multiple windows, and playback
  continues when a window is unfocused or covered.
- Trim and retimed MP4 export, plus on-device captions in about 99 languages
  (Apple Speech or whisper.cpp) and their translation: into English everywhere,
  into 21 languages on macOS 26, which can also translate existing subtitles.

## Keys

| Action | Control |
| --- | --- |
| Open | ⌘O, click the empty player, or drop a file |
| Play/pause | Space |
| Seek | ←/→ (step configurable in Settings), or scroll horizontally over the video |
| Volume | Scroll vertically over the video |
| Speed | The `1×` control, presets or slider |
| Fit window to screen | Double-click the video or title bar |
| Fullscreen | F |
| Next / previous file in the folder or queue | > / < (Previous File more than 3 s in restarts the file) |
| Vivid mode | V |
| Theater mode | T |
| Quick Edit | E |
| Save / copy a screenshot of the frame (to the Desktop) | ⌥⌘S / ⌥⌘C |
| Media Info (codecs, size, colour, route) | ⌘I, Escape closes |
| Close window | ⌘W |
| Next / previous chapter | ⇧⌘→ / ⇧⌘← (Playback > Chapters) |
| Go to time | ⌘J (`1:02:03`, `2:03`, `93`) |
| Loop part of a video | L (set start, set end, clear), Playback > Loop (also the chapter or the subtitle line), or right-click the timeline. Drag either end on the timeline. Remembered per file |
| When a video ends | Preferences: stop on the last frame (default), play the next in the folder, or loop. Playback > Loop > Loop This Video for one window |
| Subtitle delay | Z / X (−/+100 ms) |
| Cycle audio / subtitle tracks | A / S, also in the Audio and Subtitles menus. Subtitles cycle through Off. Track choices and subtitle delay are remembered per file. |
| Audio delay | J / K (−/+100 ms; compatibility engine only, the Audio menu says when it is not available) |
| Output device | Audio > Output Device (System Default or a device, remembered) |
| Load subtitles | Drop a .srt/.vtt/.ass/.ssa on the video; same-named files next to the video load automatically; dropped with several videos, each attaches to the video it is named for |
| Subtitle size / height | = / − (bigger / smaller), ⇧↑ / ⇧↓ (raise / lower); also in Settings |
| Queue panel | Q (View > Queue): ↑/↓ select, Return plays, ⌥↑/⌥↓ or ⌘↑/⌘↓ move, Delete removes, drag to reorder |
| Rotate / flip | ⌘L / ⌘R (rotate left / right), ⇧⌘H / ⇧⌘V (flip horizontal / vertical). Every open starts upright, unless Preferences > Per-file memory > "Remember each file's rotation" is on |
| Pinch on the trackpad | Out: full screen; in: leave full screen, or Actual Size when windowed |

## Embedding (WAMKit)

The native player ships as `WAMKit.framework`: a C ABI with an
Objective-C facade and a Swift Package, so another app can create a
player, place a `WAMPresentationView` in its own window, and drive
open/play/pause/seek/close with state observation and named refusals.
The Qt app itself is a client of the same layer. Sample AppKit and
SwiftUI hosts live in `examples/`; the integration guide is
[docs/wamkit/README.md](docs/wamkit/README.md).

## Architecture

Demuxing is AVFoundation for MP4/MOV, custom Matroska and MPEG-TS
demuxers, and a lazily loaded LGPL libavformat for fragmented MP4, AVI,
FLV, Ogg, ASF, RealMedia and MPEG-PS. Decoding follows a fixed ladder:
VideoToolbox hardware, then VideoToolbox software, AudioToolbox, libvpx,
and libavcodec last, only where Apple cannot decode. An audio-driven
clock using exact rational arithmetic schedules frames, and decoded
output goes to an `AVSampleBufferDisplayLayer` composited by
WindowServer, so video never enters the UI toolkit's render loop.

More detail: [docs/DEVELOPING.md](docs/DEVELOPING.md),
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md),
[docs/native-coverage/README.md](docs/native-coverage/README.md),
[docs/PRODUCT.md](docs/PRODUCT.md)

## License

WAM is released under the [MIT License](LICENSE). The bundled third-party
components (Qt, the LGPL FFmpeg closure, mpv, libvpx, whisper.cpp and its
model) keep their own licenses; their notices ship inside the app bundle.
