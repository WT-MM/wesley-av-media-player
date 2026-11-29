# Everyday-player feature gaps

What a daily user expects from a modern Mac video player, against what WAM
has. Surveyed on main at f8fc179 (v0.4.50): README, docs/PRODUCT.md, the
command registry (qml/PlayerActions.qml, qml/AppMenuBar.qml), Preferences,
src/qt/player_controller.*, subtitle sources, state_store, Quick Edit and the
test seams.

Status: **have** / **partial** / **missing**. Value is to a daily user; effort
and risk are for both playback routes (native VideoToolbox and the mpv
fallback). Rank = value ÷ (effort + risk), highest first. The last column
records what branch feat/player-features did about it.

| # | Feature | Before | Value | Effort / risk | This branch |
|---|---------|--------|-------|---------------|-------------|
| 1 | Play queue: auto-advance to the next sibling file (natural sort), Next/Previous File, drop several files to queue them, repeat | missing (every open is its own window; EOF just stops) | high | M / low (route-agnostic: drives `open`) | done: per-window queue, natural-sorted folder siblings (off-thread listing), Next/Previous File `>` `<`, Up Next menu, Repeat Off/One/All, multi-file drop, preference |
| 2 | Chapters: menu, next/previous chapter, marks on the scrubber, chapter title OSD | missing (the Matroska parser only *notices* chapters, to refuse ordered editions) | high | M / low (read on a side lane like subtitles; navigation is `seekTo`) | done: MKV/WebM, MP4/MOV (chapter track, chpl) read natively, mpv `chapter-list` otherwise; menu, ⌘⇧→/⌘⇧←, scrubber ticks, OSD |
| 3 | Now Playing / media keys / Control Center (MPNowPlayingInfoCenter, MPRemoteCommandCenter) | missing | high | M / medium (must not hijack media keys during tests) | done: MP centres behind a C++ adapter (recording fake in test launches), follows the last focused-or-started window, media keys drive play/pause/seek/skip/next/previous |
| 4 | External subtitles: drag-drop a subtitle file onto the video, auto-load a same-named sidecar | partial (Load Subtitle File… only; dropping an .srt tries to open it as media) | med-high | S / low | done: drop attaches .srt/.vtt/.ass/.ssa; `<stem>[.<tag>].<ext>` sidecars auto-attached (≤8), exact stem selected |
| 5 | Go to time | missing | med | S / low | done: Playback > Go to Time… (⌘J), h:m:s / m:s / seconds, clamped |
| 6 | Loop file and A–B loop | missing | med | S–M / low (`seekTo` on both routes) | done: A–B loop (L, Playback menu, scrubber band, OSD); loop file is Repeat One (row 1) |
| 7 | Subtitle delay | missing | med | S–M / low (native cues are looked up by the controller; mpv has `sub-delay`) | done: Z/X ±100 ms, reset, ±60 s, OSD, per window |
| 8 | Screenshot to file / clipboard | missing | med | M / medium (the native route presents outside the Qt scene) | done: File > Save / Copy Screenshot (⌥⌘S / ⌥⌘C), no subtitles, display size, never overwrites; native from the layer's newest admitted frame (exact when paused), mpv via screenshot-to-file |
| 9 | Media info inspector (codecs, size, bitrate, colour, HDR, audio layout, container, route and why) | missing (refusal reasons only reach the log/notice) | med | M / low | done: View > Media Info (⌘I), selectable card with Copy, rows from the playing engine, compatibility route names the native refusal |
| 10 | Always on top (float window) | missing | med | S / low | done: View > Float on Top, per window (NSFloatingWindowLevel), normal level in full screen |
| 11 | Open Recent | missing | med | S–M / low | done: File > Open Recent (10, newest first, missing files greyed, Clear Menu), persisted in the state store, also noted with macOS outside tests |
| 12 | Audio track selection | missing | high | L / high on native (the native pipeline admits one audio track at open; switching needs a re-open with a track preference through the dispatcher) | done: Audio menu (radio per track: number, title, language, codec, layout); mpv `aid`; native lists the file's tracks with the backend's own ids (side-lane reader) and re-opens at the same position and play state with `preferredAudio`, verified against the session descriptor (notice + mark back when not taken; a track no native engine plays moves the file to mpv at the same place) |
| 13 | Remember per-file audio/subtitle track and volume | missing (resume position only) | low-med | M / low | done: per-file memory in the state store (key = absolute path, 200 entries / 256 KiB, LRU, clamped on load, a corrupt record drops only cache data): audio track (native: `preferredAudio` at open, no second re-open; mpv: `aid`), subtitle track or Off (embedded by ordinal, sidecar by name, restored after sidecars attach), subtitle delay; volume and speed behind Preferences toggles (default off); the A–B loop is not kept |
| 14 | Queue panel with drag-to-reorder, shuffle | missing | low-med | M–L / low | not done: Up Next menu covers jump-to; a panel with reordering is its own UI project |
| 15 | Subtitle size / position | missing | low-med | S–M / low | not done |
| 16 | Audio delay | missing | low | S on mpv / L on native (audio is the master clock) | not done: one-route only (native audio is the master clock) |
| 17 | Audio output device selection | missing (follows the system default) | low-med | L / medium (native AudioUnit device binding) | not done |
| 18 | Video rotate / flip | missing (container rotation is honoured) | low | M / medium | not done |
| 19 | Deinterlace | missing on native; mpv could | low | M / medium | not done |
| 20 | Trackpad gestures beyond scroll (pinch to fit/full screen) | partial (scroll volume/seek) | low | S / low | not done |
| — | Playback-speed presets with pitch correction | **have** (0.25–4×, presets, Preferences toggle) | | | — |
| — | Resume position | **have** (state store, 200 entries) | | | — |
| — | Frame step, volume boost, scrub previews, full screen, multiple windows | **have** | | | — |
| — | Touch Bar | obsolete hardware | | | skipped |
| — | AirPlay (AVRoutePickerView) | missing | low | M / high (native audio is AudioUnit, not AVPlayer) | skipped |
| — | Equalizer | missing | low | L | skipped |

## Notes from building them

- Chapters, Go to Time, the A–B loop and subtitle delay all navigate through
  `seekTo`, so both routes serve them; chapter data is read by WAM's own
  parsers on a side lane (Matroska EBML; MP4 chapter text track and Nero
  `chpl`) and from mpv's `chapter-list` for containers those do not cover.
- The play queue drives `open`, so it crosses routes freely (a native file,
  then an mpv-only one, then native again).
- Screenshots: the native route reads the layer output's newest admitted
  frame (exact while paused); the scene-graph presentation path keeps no
  frame and reports so. "With subtitles" is not offered: WAM draws subtitles
  in its own overlay on both routes, so neither engine's frame has them.
- No new parser was needed (all chapter parsing extends the existing C++
  Matroska and MP4 readers), so no Rust component was added.
