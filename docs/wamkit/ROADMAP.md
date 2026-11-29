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
| 1 | Swift overlay `WAMKitSwift`: `@MainActor WAMKitPlayer` with async commands resolved by request id, typed `WAMKitError` with stable codes, `WAMTime`, observable state, `AsyncStream` events, `WAMVideoView` SwiftUI representable; a behavioural check that runs it against synthetic media | planned |
| 2 | Minimal SwiftUI quick-start sample in `examples/WAMKitQuickStart`, an external package consumer; README quick-start that a test proves is byte-identical to the sample and builds it | planned |
| 3 | ABI stability tooling: frozen struct layout and enum values test, per-header self-containment (C, C++, ObjC, pedantic), versioning policy | planned |
| 4 | Distribution: zipped XCFramework plus checksum and a remote-style manifest snippet | planned |
| 5 | Objective-C facade completeness (volume, mute, rate, stop, snapshot) | planned |
| — | Track selection, subtitles, thumbnails, network URLs | not planned here (engine work) |
