# WAMKit roadmap

Survey of `origin/main` at v0.4.50, written from a host-app developer's point
of view: what can I adopt today, what do I hit first, and what is next.

## What the public API offers today

**C ABI v1** ([WAMKit.h](../../src/wamkit/include/WAMKit/WAMKit.h), 18
functions in [exports.txt](../../src/wamkit/exports.txt)): create/retain/release
a player; open an absolute local file at an exact rational position; pause/play;
accurate rational seek; gain 0–4 and mute; rate 16–256 per 64 with
preserve-pitch; stop (reusable) and close (terminal, Completed or Quarantined);
one callback for ordered main-queue events (state, request result, refusal,
metrics, first frame); a copied snapshot; optional 250 ms metrics; the borrowed
presentation `NSView`; ABI version, capability and refusal-name queries. Every
command is asynchronous and returns a request id whose single terminal result
arrives as an event. Refusals carry a stable numeric code, the exact native
name, bounded detail and related names.

**Caption ABI v1** ([WAMCaption.h](../../src/wamkit/include/WAMKit/WAMCaption.h),
7 functions): an independent on-device transcription session.

**Objective-C** ([WAMKitObjC.h](../../src/wamkit/include/WAMKit/WAMKitObjC.h)):
`WAMPresentationView` and a `@MainActor` `WAMPlayer` with open, pause, seek and
close only.

**Packaging**: a relocatable, versioned `WAMKit.framework` with its private
FFmpeg/libvpx closure, notices and corresponding source; `build_wamkit_swift.py`
wraps it in an arm64 `WAMKit.xcframework`, stages a SwiftPM package with a
binary target, and builds the SwiftUI sample `WAMKitSwiftHost`.

**Checks already in CTest**: `wamkit_abi` (exported symbols equal
exports.txt), `wamkit_headers` (C11/ObjC/Swift import without Qt or C++ paths),
`wamkit_host_*` and `wamkit_swift_*` (real playback, exact seek, refusal,
quarantine, replacement and API checks through both sample hosts),
`wamkit_dogfooding` (Qt boundary audit).

## What a host developer hits first

1. **No Swift API.** Swift code drives the raw C ABI: `wam_player_t` handles,
   `Unmanaged` callback contexts, tuple-typed `char[128]` strings, request ids
   matched by hand to result events. The sample host is ~200 lines of this.
   DESIGN.md calls for "a thin wrapper over the same ABI, with `@MainActor`,
   typed errors, observation tokens, and async conveniences"; it was never built.
2. **No "await the result".** Every command's real outcome (completed,
   superseded, cancelled, failed) arrives later as an event. Without async
   conveniences, each host rewrites the same request-id bookkeeping.
3. **No SwiftUI view.** Each host writes its own `NSViewRepresentable`.
4. **No quick-start that is known to work.** The README shows Objective-C
   fragments; nothing checks they compile, and there is no minimal consumer
   that depends on the package from outside.
5. **ABI layout is not frozen by a test.** `wamkit_abi` pins symbol names, not
   struct sizes, field offsets or enum values, which are what actually break
   binary clients. Each header is not checked for self-containment on its own.
   There is no written versioning policy.
6. **The Objective-C facade is partial**: no volume, mute, rate, stop or
   snapshot, and its `NSError` codes mix refusal codes (init) with status codes
   (commands) in one domain.
7. **Distribution is a local path package only.** No zipped XCFramework with a
   checksum for a `binaryTarget(url:checksum:)` manifest.

Deliberately absent by design and requiring engine work under `src/platform`
and `src/media` (out of scope here; see DESIGN.md): track selection,
subtitles, thumbnails/frame export, network URLs, preview scrubbing.

## Ranked plan

| # | Increment | Status |
|---|---|---|
| 1 | Swift overlay `WAMKitSwift`: `@MainActor WAMKitPlayer` with async commands resolved by request id, typed `WAMKitError` with stable codes, `WAMTime`, observable state, `AsyncStream` events, `WAMVideoView` SwiftUI representable; a behavioural check that runs it against synthetic media | done — `WAMKitSwift`, `wamkit_swift_check` |
| 2 | Minimal SwiftUI quick-start sample in `examples/WAMKitQuickStart`, an external package consumer; README quick-start that a test proves is byte-identical to the sample and builds it | done — `examples/WAMKitQuickStart`, `wamkit_quickstart` |
| 3 | ABI stability tooling: frozen struct layout and enum values test, per-header self-containment (C, C++, ObjC, pedantic), versioning policy | done — `tests/wamkit_abi_layout.c`, `wamkit_headers`, README "Versioning" |
| 4 | Distribution: zipped XCFramework plus checksum and a remote-style manifest snippet | done — `scripts/archive_wamkit.py`, `wamkit_distribution` (local zip binary target; remote URL form generated, not exercised) |
| 5 | Objective-C facade completeness (volume, mute, rate, stop, snapshot) | done — `wamkit_objc` |
| 6 | Second pass: `WAMKitSwiftHost` on the overlay, keeping one raw C ABI smoke | done — `wamkit_swift_mp4/mkv/refusal` |
| 7 | Audio and subtitle (text and bitmap) track listing and selection, cue delivery, frame-at-time capture (framework 1.1) | done — `wamkit_swift_check` against generated two-audio MP4 (tx3g) and Matroska (SRT + PGS) fixtures |
| 8 | Network URLs | done in the third pass for progressive HTTP(S) (see README "Network playback"); HLS/DASH out of scope |
| 9 | Third pass: rate-metric flake root cause, MPEG-TS/libavformat tracks, VobSub, cues while playing, exact Matroska/MPEG-TS frames, wamnet Rust crate | done |
| 10 | Fourth pass: HTTPS with TLS refusal codes, cache-cap stress, network MP4 cues, CEA-608 closed captions on every route, network frames, proven credential stripping, the app's native http(s) playback, a shared Rust crate helper and CI toolchain, the rate-metric fix split out to `fix/rate-metric` | done |

## Next, in order

1. Native scrub previews over the network: the app's previews are admitted
   but were not drawn within the test window (the commit seek is right);
   find out whether the preview cursor stalls on the shared reader.
2. Text subtitle tracks other than tx3g and Matroska text on the
   libavformat route (e.g. WebVTT in fragmented MP4), and DVB/teletext in
   MPEG-TS; CEA-608 captions already work everywhere.
3. Seamless (non-reopen) audio switching inside one session.
4. Clean-machine and macOS 14 validation of the package (currently arm64,
   macOS 26 floor from the bundled libvpx).

## Network URLs: the design (implemented for progressive HTTP(S) in the third pass)

Today a non-file URL is refused before any I/O: `wam_player_open_file` takes an
absolute path, the open preflight classifies anything else as `Network`, and the
owner reports `UnsupportedSourceScheme`. Every native source reads through
`SeekableByteReader`/`StableFileReader` (pread on one descriptor, checked for
identity before and after), and the pinned FFmpeg is built with
`--disable-network --disable-protocols --enable-protocol=file`.

Progressive HTTP(S) files (MP4, Matroska, WebM over a seekable server):

1. ABI: a new `wam_player_open_url(player, utf8_url, …)` (additive, 1.x) and a
   Swift `open(_:)` that stops rejecting non-file URLs. HTTP(S) only; no
   credentials in the URL; the host supplies headers/cookies through a
   callback if needed.
2. A `SeekableByteReader` over HTTP range requests: a bounded block cache,
   `ETag`/`Last-Modified` identity in place of the file identity check (a
   changed resource fails the read rather than splicing two versions), and
   reads that honour the existing `CancellationToken` so stop/close stay
   bounded. URLSession on a private delegate queue; no new dependency.
3. Routing: the preflight's `bufferedStorage` path already sends slow-media
   files through libavformat's buffered reader; network sources would either
   take that path with a custom AVIOContext over the reader above (FFmpeg keeps
   `--disable-network`), or feed the Matroska/MPEG-TS demuxers directly. The
   AVFoundation route needs an `AVAssetResourceLoader` delegate over the same
   reader, since `AVAssetReader` on a remote asset gives no bounded-I/O
   guarantee.
4. Policy and states: a `Buffering` state or event (stalls currently surface as
   `SeekStalled` and the close watchdog), host-visible download progress, and
   new refusals (`NetworkUnavailable`, `RangeRequestsUnsupported`,
   `ResourceChanged`). Close must cancel in-flight requests within the
   existing ten-second deadline.
5. Tests: a loopback HTTP server in the test (Python `http.server` with range
   support) serving the synthetic fixtures, plus a server that drops,
   stalls and changes the resource mid-play.

HLS/DASH are a separate project: playlists, variant switching and segment
timelines do not fit the single-reader model and would need either AVPlayer
(outside the native pipeline WAMKit exists to expose) or a segment-aware source.
