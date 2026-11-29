# WAMKit

WAMKit embeds WAM's native playback pipeline in a macOS AppKit host. The SDK exposes C and Objective-C, with a Clang module for `import WAMKit` in Swift. It owns one presentation view and one current media epoch per player. It never loads mpv or Qt.

The current SDK implements local-file open, play/pause, accurate rational seek, gain/mute, rate/pitch intent, state observation, optional metrics, and asynchronous stop/close. The [AppKit sample](../../examples/WAMKitHost/main.m) uses only AppKit and the public ABI.

## Build and install

Use the repository's locally provisioned native dependencies; configuration and packaging perform no downloads.

```sh
cmake -S . -B build-sdk -G Ninja \
  -DWAM_BUILD_APP=OFF -DWAM_BUILD_WAMKIT=ON \
  -DWAM_ENABLE_AVFORMAT_STAGE=ON -DWAM_ENABLE_AVCODEC_STAGE=OFF \
  -DWAMKIT_BUILD_HOST=ON -DWAMKIT_ENABLE_TEST_SUPPORT=OFF \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-sdk --parallel
cmake --install build-sdk --component WAMKit --prefix /path/to/sdk
```

`WAMKit.framework` installs under `Library/Frameworks`. The sample option defaults ON on macOS. `WAM_BUILD_APP=OFF` returns before Qt and mpv discovery. The normal WAM app remains enabled by default and uses the same extracted native owner through its Qt adapter.

For an external CMake consumer:

```cmake
project(PreviewHost LANGUAGES OBJC)
find_library(WAMKIT WAMKit REQUIRED
  PATHS "${WAMKIT_SDK}/Library/Frameworks" NO_DEFAULT_PATH)
add_executable(PreviewHost MACOSX_BUNDLE main.m)
target_compile_options(PreviewHost PRIVATE -fobjc-arc)
target_link_libraries(PreviewHost PRIVATE "${WAMKIT}" "-framework AppKit")
target_link_options(PreviewHost PRIVATE "LINKER:-rpath,@executable_path/../Frameworks")
```

Copy the complete framework into the host's `Contents/Frameworks` before signing. Do not copy only its main binary. In Xcode, add the framework to the target, select **Embed & Sign**, and include `@executable_path/../Frameworks` in Runpath Search Paths. Its module map supports `import WAMKit`; no bridging header is needed for Swift. The Objective-C `WAMPlayer` facade is imported as `@MainActor`.

The display route requires macOS 14+. This local arm64 package includes a libvpx binary whose load floor is macOS 26.0; its effective deployment floor is therefore 26.0. Rebuild that dependency at the intended floor and validate on that OS before advertising macOS 14 support. See the packaged `Resources/PackagingAudit.json` for every image's architecture and build-version commands.

## Swift quick start

The `WAMKitSwift` library is a thin Swift overlay over the C ABI: a `@MainActor` `WAMKitPlayer` whose commands are `async` and return when that request's terminal result arrives, typed `WAMKitError`s with stable codes and exact native names, exact rational `WAMTime`, an observable `snapshot`, an `events()` `AsyncStream`, and a SwiftUI `WAMVideoView`. It adds no binary ABI; `import WAMKitSwift` also re-exports `WAMKit`.

Build the framework and stage its Swift package, then build the [quick-start app](../../examples/WAMKitQuickStart), which depends on that package from outside the checkout. `wamkit_quickstart` in CTest runs this block (except the launch) and checks that the Swift below is the sample's source byte for byte.

<!-- quickstart:shell -->
```sh
BUILD=build   # your CMake build directory
cmake --build "$BUILD" --target WAMKitSwiftHost   # builds WAMKit, stages $BUILD/wamkit-swift-package
export WAMKIT_PACKAGE="$(cd "$BUILD" && pwd)/wamkit-swift-package"
swift build --package-path examples/WAMKitQuickStart --scratch-path "$BUILD/quickstart"
"$BUILD/quickstart/debug/WAMKitQuickStart"   # opens the window
```

In your own `Package.swift`, depend on the staged directory: `.package(path: "/path/to/wamkit-swift-package")` and `.product(name: "WAMKitSwift", package: "wamkit-swift-package")`. In Xcode, use **Add Local Package** on that directory and embed `WAMKit.framework` as described below.

To hand the SDK to another team, archive it into a self-contained package directory:

```sh
python3 scripts/archive_wamkit.py --xcframework "$BUILD/wamkit-swift-package/build/WAMKit.xcframework" --output "$BUILD/wamkit-dist/wamkit"
```

It contains `WAMKit.xcframework.zip` (made with `ditto`, keeping the framework's symlinks and signatures), its SwiftPM checksum, the `WAMKitSwift` source and a `Package.swift` whose binary target uses the zip; depend on the directory by path, or upload the zip and switch to the `binaryTarget(url:checksum:)` line printed in that manifest. `wamkit_distribution` builds the quick start against this directory alone and verifies the embedded framework's closure and strict signature. The archive is not Developer ID signed or notarized and is not published anywhere.

<!-- quickstart:swift examples/WAMKitQuickStart/Sources/WAMKitQuickStart/QuickStartApp.swift -->
```swift
import AppKit
import SwiftUI
import WAMKitSwift

@main
struct QuickStartApp: App {
    // Throws only where no presentation can be created (before macOS 14).
    @StateObject private var player = try! WAMKitPlayer()
    @State private var message = ""

    var body: some Scene {
        WindowGroup("WAMKit Quick Start") {
            VStack {
                WAMVideoView(player: player).frame(minWidth: 480, minHeight: 270)
                HStack {
                    Button("Open…", action: choose)
                    Button("Play") { run { try await player.play() } }
                    Button("Pause") { run { try await player.pause() } }
                    Button("Restart") { run { try await player.seek(to: .zero) } }
                    Text(message.isEmpty ? "\(player.state)" : message)
                }.padding(8)
            }
        }
    }

    private func choose() {
        let panel = NSOpenPanel()
        guard panel.runModal() == .OK, let url = panel.url else { return }
        run { try await player.open(url, paused: false) }
    }

    // Each command resolves with its own terminal result; a refusal arrives
    // as a WAMKitError carrying the stable code and the exact native name.
    private func run(_ command: @escaping @MainActor () async throws -> Void) {
        Task { @MainActor in
            do { try await command(); message = "" } catch { message = "\(error)" }
        }
    }
}
```

The rest of the overlay:

| Call | Completes when |
|---|---|
| `open(_ url:at:paused:)` | the item is prepared; throws `.failed` with the native refusal, or `.superseded` by a newer open |
| `play()`, `pause()`, `setPaused(_:)` | the native session applied the run state |
| `seek(to:) -> SeekCompletion` | the accurate seek committed; returns the exact requested target, audio start and covering video interval |
| `setVolume(_:)` (0–4), `setMuted(_:)`, `setRate(_:preservesPitch:) -> Double` | the intent is published; rate is quantized to 1/64 and the quantized value returned |
| `stop()` | the player is reusable and `.empty` |
| `close() -> CloseOutcome` | `.completed` (everything retired) or `.quarantined` (deadline passed, retirement pending); later commands throw `.closed` |
| `tracks`, `audioTracks`, `subtitleTracks`; `select(_:)`, `selectDefaultAudio()`, `turnOffSubtitles()` | tracks are complete when `open` returns; an audio selection reopens at the current position and completes once the session reports that track; a subtitle selection completes once its cues are loaded |
| `subtitle` (`.subtitle` event) | the text, or the bitmap `CGImage` with its frame and canvas size, that should be on screen now; nil when nothing is |
| `WAMKitPlayer.frameImage(of:at:keyframeOnly:)` | the frame of a local file presented at a time, off the main actor; `isExact` and `actualTime` say which frame it is |
| `events()`, `wait(until:)`, `snapshot`, `lastRefusal`, `metricsEnabled` | observation; the stream finishes once the player has closed and retired |

Cancelling the Swift task awaiting a command does not cancel the command. A newer command of the same kind supersedes an outstanding one (`.superseded`); open, stop and close cancel outstanding seeks (`.cancelled`). `WAMKitError.kind` distinguishes synchronous rejections (`invalidArgument`, `wrongThread`, `closed`, `backpressure`, `refused`) from asynchronous outcomes (`failed`, `superseded`, `cancelled`); `code` is the stable `wam_refusal_t`; match unlisted native refusals (`.nativeDetail`) by `name`. `wamkit_swift_check` exercises every call above against synthetic MP4 and HE-AAC media.

## Swift Package and SwiftUI sample

The root [Package.swift](../../Package.swift) vends `WAMKit` as a local binary target. First build the framework, then assemble the arm64 XCFramework and build the sample:

```sh
cmake --build build --parallel
cmake --build build --target WAMKitSwiftHost --parallel
```

[build_wamkit_swift.py](../../scripts/build_wamkit_swift.py) invokes `xcodebuild -create-xcframework` on the CMake-built framework, writes `build/WAMKit.xcframework`, and invokes `swift build` with local caches and no remote dependencies. It packages the executable at `build/examples/WAMKitSwiftHost/WAMKitSwiftHost.app`, preserving and signing the embedded framework closure. This first package is arm64 only and declares the actual macOS 26 deployment floor of the supplied libvpx binary.

Add this checkout as a local Swift package after assembly:

```swift
// In your Package.swift:
dependencies: [.package(path: "/path/to/wam")],
// In your target:
dependencies: [.product(name: "WAMKit", package: "wam")]
```

The package identity in the product dependency is the checkout directory's lowercased basename; adjust `wam` to that name. An Xcode app can add the checkout with **Add Local Package** and select the WAMKit library product. Preserve the whole embedded framework and its notices when packaging your consumer.

[WAMKitSwiftHost.swift](../../examples/WAMKitSwiftHost/WAMKitSwiftHost.swift) is a SwiftUI consumer with an AppKit-owned window. `NSHostingView` hosts the controls; `NSViewRepresentable` embeds `WAMPresentationView`. Its `@MainActor` observable model uses the public C API for open/play/pause/rational seek/close, ordered state events and metrics. The presentation view remains retained through close. The host owns file panels and reports named refusals directly. A measured background launch constructs its window explicitly, avoiding SwiftUI's automatic scene-opening behavior for direct executable launches.

CTest registers `wamkit_swift_build` when Swift and a working full Xcode toolchain are present on arm64. With private test support enabled, MP4, Matroska and refusal tests depend on that build and run the same embedding checker as the Objective-C host. The generated XCFramework is local build output, not checked-in binary content.

## Offline signing preparation

[sign_release.sh](../../scripts/sign_release.sh) signs fresh copies of the framework, both sample hosts and WAM.app inside-out. It signs all nested Mach-O images, including the dynamically loaded FFmpeg closure, then nested bundles and their enclosing applications, with hardened runtime. It verifies each top-level input using `codesign --verify --deep --strict`, records `spctl --assess` results, and creates `WAM-notarization-input.zip` with a SHA-256 receipt.

```sh
# Local verification without a Developer ID identity:
sh scripts/sign_release.sh --ad-hoc --output build/signing-local

# Offline preparation with an installed identity and a fully bundled app:
sh scripts/sign_release.sh --identity YOUR_CERTIFICATE_SHA1 --app stage/WAM.app
```

Output must be a new directory under `build/` or the dedicated WAMKit scratch directory. Source bundles are not re-signed in place. `--app` should select the fully deployed Qt app for distribution; the default build app is suitable for local signature verification but may still reference development-machine Qt libraries.

The entitlement policy is unchanged: WAM, WAMKit and the sample hosts receive no hardened-runtime exceptions. Playback does not request microphone access. Quick Look extensions retain the existing `com.apple.security.app-sandbox=true` entitlement required by their sandboxed extension execution. Library validation remains enabled; distribution must include and sign the complete non-system closure with the host's team identity. No JIT, unsigned-executable-memory, debugging or library-validation exception is added.

The script performs no network operation and never submits notarization. It explicitly uses `--timestamp=none`; its archive is preparation material, **not a notarized distribution**. Gatekeeper rejection is retained in `signing-report.json`, and `distribution_ready` remains false. On this machine the hardened ad-hoc sample copies also fail before startup with dyld’s different-Team-IDs library-validation rejection. Their strict signatures are valid, but they are not runnable distribution proofs; no library-validation exception is used to bypass this. The owner must obtain Apple Developer Program membership and a **Developer ID Application certificate with its matching private key**, install them in an unlocked signing keychain, then arrange an authorized online release pass for trusted timestamps, notarization credentials/submission and stapling. Developer ID identity and Gatekeeper validation remain unproven on this machine, which has zero valid signing identities.

The macOS CI workflow invokes `--if-identity` after app deployment. It is a no-op without the `WAM_MACOS_CODESIGN_IDENTITY` secret. When supplied, that secret selects an identity whose certificate/private key must already be provisioned in the runner keychain; a certificate fingerprint alone cannot sign. The existing protected release workflow remains responsible for online notarization.

## Embed a player

```objc
#import <WAMKit/WAMKitObjC.h>

NSError *error = nil;
WAMPlayer *player = [[WAMPlayer alloc] initWithError:&error];
WAMPresentationView *video = player.presentationView;
video.frame = container.bounds;
video.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
[container addSubview:video];
player.eventHandler = ^(const wam_event_t *event) {
    if (event->kind == WAM_EVENT_REFUSAL)
        NSLog(@"Native refusal: %s", event->error.name);
};
[player openFileURL:url initialPosition:(wam_time_t){0, 1, 0}
             paused:YES error:&error];
```

Enable transport controls after the open request completes. A Play action calls `[player setPaused:NO error:&error]`; Pause passes `YES`. A seek action calls `[player seekToTime:(wam_time_t){1001, 30000, 0} error:&error]`. On teardown, call `[player closeWithError:&error]` and observe its terminal result. The BOOL return reports command acceptance, not completed playback or retirement. `WAMPlayer` also offers `setVolume:error:`, `setMuted:error:`, `setRateUnitsPer64:preservePitch:error:`, `stopWithError:`, `setMetricsEnabled:error:` and a copied `snapshot`. Its `NSError` code is the refusal code from `-initWithError:` but the `wam_status_t` from commands (unchanged for compatibility); read `WAMKitStatusKey`, `WAMKitRefusalCodeKey` and `WAMKitRefusalNameKey` from `userInfo` for either unambiguously.

Retain the player until its close result if the host needs confirmation. The host owns its window, constraints, activation policy and file authorization. Hold any security-scoped file access through retirement; the SDK does not acquire bookmarks or show file pickers. The player retains the view, and the view does not retain the player. Resize, hide, remove and reparent it on main. Removing it does not stop audio. Do not replace its internal layers or enqueue/flush renderer samples.

## C ABI version 1

The authoritative declarations are [WAMKit.h](../../src/wamkit/include/WAMKit/WAMKit.h) and [WAMKitObjC.h](../../src/wamkit/include/WAMKit/WAMKitObjC.h). The [export list](../../src/wamkit/exports.txt) admits exactly twenty-seven C functions (eighteen from framework 1.0, nine added in 1.1) and the class/metaclass symbols for `WAMPlayer` and `WAMPresentationView`.

| Functions | Contract |
|---|---|
| `wam_abi_version`, `wam_copy_capabilities`, `wam_refusal_name` | ABI version, compiled stages, fixed budgets/current charged admissions, symbolic code names. Thread-safe. |
| `wam_player_create`, `wam_player_retain`, `wam_player_release` | Main-thread handle ownership. Final release invalidates delivery and initiates asynchronous retirement. |
| `wam_player_observe` | Replace the callback/context; NULL cancels delivery. Registration never calls back synchronously. |
| `wam_player_open_file` | Copy an absolute UTF-8 path and exact initial position; asynchronous native admission. |
| `wam_player_set_paused`, `wam_player_seek` | Requested transport intent; accurate seek retains exact target/generation/frame coverage. |
| `wam_player_set_volume`, `wam_player_set_muted`, `wam_player_set_rate` | Gain 0–4, independent mute, rate 16–256 units per 64 and preserve-pitch flag. Configuration completion means intent was published; clock/state observations describe application. |
| `wam_player_stop`, `wam_player_close` | Stop returns to reusable Empty. Close permanently rejects new commands, then reports Completed or Quarantined. |
| `wam_player_copy_snapshot`, `wam_player_set_metrics_enabled` | Copy the latest observation cache; explicitly enable/disable the coalesced 250 ms sampler. |
| `wam_player_presentation_view` | Borrowed `NSView *` through `void *`; valid while its owning player is retained. |
| `wam_player_copy_tracks`, `wam_player_select_track` (1.1) | The item's audio and subtitle tracks; select an audio track (reopen at the current position) or a subtitle track (cue load), each with one terminal result. |
| `wam_player_copy_subtitle`, `wam_player_copy_subtitle_bitmap` (1.1) | What the selected subtitle shows now, after each `WAM_EVENT_SUBTITLE`: UTF-8 text, or a bitmap with canvas geometry and BGRA pixels. |
| `wam_player_open_url`, `wam_player_copy_network_status` (1.1) | Open a progressive http(s) file through the Range-request reader; read its buffering and transfer state after `WAM_EVENT_NETWORK`. |
| `wam_copy_frame_image` (1.1) | The frame of a local file presented at a time (or, with `WAM_FRAME_KEYFRAME`, the preceding keyframe), as a +1 `CGImageRef`. Any thread, blocking and bounded. |

Public types: `wam_player_t`, `wam_request_id_t`, `wam_status_t`, `wam_state_t`, `wam_result_t`, `wam_event_kind_t`, `wam_refusal_t`, `wam_time_t`, `wam_error_t`, `wam_snapshot_t`, `wam_event_t`, `wam_capabilities_t`, `wam_event_callback_t`, `WAMPlayer`, `WAMPresentationView`.

Initialize snapshot/capability `struct_size` to `sizeof` before copying. Initialize reserved fields to zero. All strings are UTF-8. Callback event/error strings are inline arrays; copying the complete event extends its lifetime. ABI v1 layouts and explicit numeric values are fixed; unknown future event kinds must be ignored. No public header imports Qt, C++ containers, native source contracts or decoder types.

## Versioning

- **ABI version** (`wam_abi_version()`, `WAM_CAPTION_*_v1`) changes only for a binary-incompatible change: a removed or re-signatured function, a changed struct layout, or a renumbered constant. Such a change ships as a new major framework version (`Versions/B`, `SOVERSION 2`) with new symbol names; v1 symbols are never silently repurposed.
- **Additive changes stay v1:** new functions (added to `exports.txt` in the same change), new enum values, new event kinds (hosts already ignore unknown kinds), new fields appended to `struct_size`-versioned structs, and new Objective-C methods. The framework's minor version moves (`VERSION 1.x.0`).
- **Framework 1.1** added seven functions (tracks, subtitles, frames, network), three event kinds, ten refusal codes and the `wam_track_t`, `wam_subtitle_t`, `wam_frame_info_t`, `wam_network_options_t` and `wam_network_status_t` structs. All are frozen in the layout file alongside v1; `wam_abi_version()` stays 1 because nothing existing changed.
- **Swift overlay** (`WAMKitSwift`) is source, compiled into the host; it follows Swift semantic versioning on its own and may add API freely. Its 1.1 surface added `Event.tracks` and `Event.subtitle`; a host that switches exhaustively over `Event` adds those cases. Renaming or removing public overlay API is a breaking source change and is listed in release notes.
- **Enforced in CTest:** `wamkit_abi` requires the exported symbol set to equal `exports.txt`; `wamkit_headers` requires each public header to compile alone in C11, C++17, Objective-C and Objective-C++ with `-Wall -Wextra -pedantic -Werror`, and compiles [wamkit_abi_layout.c](../../tests/wamkit_abi_layout.c), which freezes every v1 struct size, alignment, field offset, constant and function prototype. A failure there is an ABI break: revert it, or follow the major-version rule above. Never edit a frozen value to make it pass.

## Tracks, subtitles and frames (framework 1.1)

These reuse what the WAM app already does, beside playback rather than through it:

- **Listing** runs once per opened item on a background queue and completes before the open's result: AVFoundation enumerates MP4/MOV-family audio tracks (`track_ID`, language, title, enabled flag), the WAM Matroska EBML reader enumerates Matroska/WebM audio `TrackEntry`s, and the app's own subtitle inventories list MP4 tx3g and Matroska text, PGS and VobSub tracks. MPEG-TS audio streams come from the repo's PAT/PMT parser (the program the demuxer would choose; ids are PIDs), and files the libavformat stage plays (including MP4 needing an exact demux timeline) list libavformat's audio streams (ids are stream index + 1). Ids are the identities each native source accepts as its preferred audio track. Subtitle cues are loaded for MP4 tx3g and Matroska tracks only.
- **Audio selection** is a reopen at the current position with that preference, the transaction DESIGN.md calls for instead of live switching. It completes only when the new session's descriptor reports the requested track; otherwise it fails `TrackUnavailable` and plays the container default. `item` guards against selecting a track of a replaced item.
- **Subtitles** use the app's native-route cue lane: the selected track's cues load on a worker with the same `src/media` readers, and are looked up against the same two position observations the app's overlay uses (each drawn frame's start, and the audio clock when there is no video or the transport is paused, plus every seek commit). WAMKit delivers cues; the host draws them, so it controls font, placement and accessibility. Bitmap cues are composited and placed in the track's canvas pixels; scale that canvas to the video rectangle.
- **Frames** are exact by default: `AVAssetImageGenerator` with zero tolerance for AVFoundation-readable files, and for Matroska and MPEG-TS the QuickLook extension's bounded pipeline decodes forward from the preceding keyframe to the frame presented at the time (on the file's own timeline). `WAM_FRAME_KEYFRAME` (Swift `keyframeOnly: true`) returns the preceding keyframe without decoding forward.

## Network playback (framework 1.1)

`wam_player_open_url` (Swift: `open(_:)` with an http(s) URL, plus optional `NetworkOptions`) plays progressive HTTP(S) files: MP4/MOV (including `moov` after `mdat`), Matroska/WebM and MPEG-TS. HLS and DASH are not supported.

- **Reader.** [native_http_reader.mm](../../src/platform/macos/native_http_reader.mm) is a `SeekableByteReader` over `NSURLSession` Range requests with read-ahead (1 MiB) into a block cache capped at 32 MiB by default (`maximum_buffer_bytes`). The demuxers read through it exactly as they read a file: Matroska and MPEG-TS through their own demuxers, everything else through libavformat over a custom AVIO (FFmpeg keeps `--disable-network`), with the AAC edit-list proof served through an `AVAssetResourceLoader` over the same reader. AVFoundation's own reader is never used for network sources.
- **Hostile servers.** Every response must be `206` with a `Content-Range` that starts where asked, stays inside the request and names the original total length; bodies are capped at what was asked for; content encodings are refused. A `200` to a Range request is refused (`RangeRequestsUnsupported`) without downloading the file. The first response's `ETag` and `Last-Modified` must stay the same (`ResourceChanged`). Short bodies are `ResourceTruncated`; 3xx-to-non-http(s) and more than five redirects are `RedirectRefused`; 4xx/5xx are `HttpStatus` with `HTTP N` as detail; an idle request beyond the timeout (15 s default, `timeout_ms`) is `NetworkTimeout`. Credentials in the URL become a Basic `Authorization` header, and a host may add one credential header of its own (`credential_header`, Swift `NetworkOptions.credentialHeader`, e.g. an API key or bearer token); both are sent only to the URL's own origin and removed on any cross-origin redirect. NSURLSession already drops `Authorization` across origins on its own, so the test proves the stripping with a custom header it would forward. Cookies, the URL cache and credential storage are off.
- **HTTPS** gets the system's full certificate validation. A refused certificate fails with `TlsCertificateRefused`, its related name `CertificateExpired`, `CertificateHostMismatch` or `CertificateUntrusted`. Tests use a throwaway CA trusted only through `WAM_TEST_TRUSTED_CERTIFICATE`, an identity-gated seam compiled only into `WAMKIT_ENABLE_TEST_SUPPORT` builds that adds the CA beside the system roots (hostname and validity checks still apply).
- **Buffering.** A read that has waited 200 ms on the network announces `WAM_EVENT_NETWORK` with `buffering=1`, and again when it completes; `wam_player_copy_network_status` (Swift `network`, `isBuffering`) reports length, buffered and downloaded bytes, request count and the last HTTP status.
- **Tracks and subtitles** are listed over the reader for Matroska (audio and subtitles), MPEG-TS (audio) and MP4 (audio through libavformat, tx3g through the MP4 cue reader); cues load over the reader for Matroska and MP4. CEA-608 closed captions work on any route, local or network (below).
- **Frames:** `wam_copy_frame_image` accepts an http(s) URL in place of the path: Matroska and MPEG-TS go through the keyframe pipeline over the reader, MP4 through `AVAssetImageGenerator` on a resource-loader asset over the same reader. WAMKit exposes no preview/scrubbing API; in the app, scrubbing a network source previews through the same reader (see the app section).
- **Bookkeeping in Rust.** The strict `Content-Range` parser and the block cache (LRU under the byte cap, block-grid validation of every response) are the std-only [wamnet](../../src/wamkit/rust/wamnet) crate. [cmake/RustCrate.cmake](../../cmake/RustCrate.cmake)'s `wam_add_rust_crate(name dir)` builds any such crate with cargo `--offline` into the build tree as the INTERFACE target `wam_rust_<name>` and registers `<name>_rust` (`cargo test`) and `<name>_rust_lint` (`cargo fmt --check`, `cargo clippy -D warnings`); the macOS CI setup installs the toolchain pinned as `WAM_RUST_VERSION`. None of the crate's symbols is exported. The reader itself is `wam::macos::HttpReader` ([native_http_reader.mm](../../src/platform/macos/native_http_reader.mm)), shared by WAMKit and the app.
- **Cache cap.** `wamkit_http_reader` reads a 43 MB file at random offsets through a 2 MiB cache, compares every byte with the file, and requires the cache to stay within its cap and the process's resident memory to stay bounded while it downloads several times the file; the overlay check also seeks a network playback back and forth under a 2 MiB cap.
- **Tests.** `wamkit_swift_check` plays from two loopback servers its runner starts on 127.0.0.1 and shuts down ([wamkit_http_server.py](../../tests/support/wamkit_http_server.py)): Range playback of all three routes, audio selection and cues over the network, a slow server (buffering announced, playback continues), a stalled one (timeout), no-Range, truncated, contradictory `Content-Range`, a resource that changes mid-read, a redirect loop, an ftp redirect, 404 and 500, and a cross-origin redirect after which the runner checks that the credentials reached only their origin.

**The WAM app uses the same reader.** An http(s) URL from Open, drag-drop or the command line whose path names a progressive container (mp4/m4v/mov/m4a, mkv/webm/mka, ts/m2ts/mts) is probed off the GUI thread ([native_playback_owner.mm](../../src/qt/native_playback_owner.mm)); a Range-capable server makes the open native through the reader, and anything refused, HLS/DASH and other URLs go to mpv as before. Network waits drive the existing loading indicator; network failures become the playback failure text on the existing notice path; scrubbing previews read through the reader. Resume positions cover http(s) URLs, keyed without credentials and, for a URL with a query, by its SHA-256 ([window_manager.cpp](../../src/qt/window_manager.cpp)). `ui_network` checks all of this headlessly against loopback servers. Caveat: in that test the scrub lands correctly but the native previews over the network were admitted without being drawn within the test window (see the roadmap).

## Closed captions

CEA-608 captions carried in H.264 SEI are read through the engine's live caption feed (the same one the app uses) on every route, local or network. The first time a caption byte is seen while playing, a subtitle track with codec `CEA-608` and label `Closed Captions` appears (`WAM_EVENT_TRACKS`); selecting it delivers the on-screen caption text as `WAM_EVENT_SUBTITLE` like any text track. Seeks resynchronise the caption stream at its next command.

## Embedding checklist

1. **Package.** Use the archived package or the staged Swift package; embed the whole `WAMKit.framework` (Embed & Sign; `@executable_path/../Frameworks` in Runpath Search Paths). Keep its `Frameworks/` closure, notices and corresponding source.
2. **Floor.** Deploy at the package's macOS floor (26.0 with the bundled libvpx); a player refuses `PresentationRequiresMacOS14` below 14.
3. **Threads.** Create, command, observe and release on the main thread (Swift: `@MainActor`). Call `wam_copy_frame_image` / `frameImage` off main.
4. **Lifetime.** Keep the player until `close()` reports `.completed` if you need retirement confirmed; handle `.quarantined` (resources still charged until a later closed snapshot).
5. **Files.** Hold security-scoped access for the whole item; WAMKit never shows pickers or stores bookmarks.
6. **Network.** Only progressive http(s) with Range support plays; handle every `WAMKitError.Code` the network can produce, never send credentials in query strings you log, and set `credentialHeader` rather than a URL with secrets when you can.
7. **Errors.** Branch on `kind` and `code`; show `name`/`detail` only as diagnostics; ignore unknown event kinds.
8. **Tracks and subtitles.** Re-read tracks after every open; select with the `Track` you were given (its `item` guards against stale selections); draw subtitles yourself from `subtitle`.
9. **Power and audio policy.** WAMKit takes no power assertions and no audio-session policy; the host owns both.
10. **Tests.** Build with `WAMKIT_ENABLE_TEST_SUPPORT=OFF` for shipping; the shipping audit refuses test seams in the binary.

## Ordering, threads and time

Every player operation, view access, observation change and handle retain/release requires AppKit main. Wrong-thread calls return `WAM_WRONG_THREAD`. The three global query functions are the exception. Source work runs on bounded native workers; graph destruction/join runs off main, with AppKit cleanup returned to main.

Public callbacks run asynchronously on main, after engine locks are released. A callback may issue commands, replace/cancel observation, or release the player. Commands issued in callbacks execute on the next dispatch turn. Delivery is per-player ordered; state/metrics are coalesced. Up to 32 accepted requests may await terminal delivery; excess returns `WAM_BACKPRESSURE`. Cancellation or final release prevents later client callbacks, including the remainder of a queued batch.

An accepted open or seek has one terminal result: Completed, Superseded, Cancelled or Failed. Replacement open/stop/close cancel outstanding seek intent. Play/pause completion follows its applied run-state observation. Requested pause intent is separate from applied player state. Close has a ten-second main-queue deadline: Quarantined explicitly leaves `retiring=1` and resource admission charged. A later Closed state with `retiring=0` reports actual destruction, without a second close result.

A `wam_time_t` is a signed 64-bit numerator and positive 32-bit timescale. Zero timescale means unknown in observations and is invalid as an input target. Inputs are reduced using integer arithmetic. Negative targets and nonzero reserved bits fail validation. Seek targets must be strictly below the exact presentable ceiling.

For `T=1001/30000` and decoded audio rate 48,000 Hz, `A=ceil(T*48000)/48000=267/8000`. Completion preserves `requested_target`, `audio_presentation_start`, `decode_start`, the half-open covering video interval and generation. Audio-only/video-only completion explicitly marks the absent lane. Existing app double entry points retain their compatibility semantics; rational requests use a separate private proof, never a fraction reconstructed from display seconds.

`display_seconds` is approximate. `clock_rate` is the native clock's requested rate, not a measured wall-clock advancement ratio. First PTS is retained from the first physically acknowledged renderer submission, before observation coalescing. Draw counters use WAM's existing renderer-acceptance semantics. Public compositor drop metrics are unavailable; the SDK build excludes the SPI metrics call. Counters are sampled only when metrics are enabled and retain their latest sampled values when disabled.

## Refusals

`wam_error_t.code` is a stable coarse code; `name` preserves the primary native symbolic reason and `detail` retains bounded backend context. `related_names[0..related_count)` preserves additional named refusal prefixes from the same native failure record. This transport reads the engine's failure fields; it never reconstructs causes from stderr. Hosts inspect names directly and need not parse diagnostic prose. Unlisted native names use `WAM_REASON_NATIVE_DETAIL` and remain available by their exact name.

The ABI names stable numeric codes for:

- `UnsupportedSourceScheme`, `SourceAccessDenied`, `UnsupportedContainer`
- `DecoderStageNotBuilt`, `DecoderUnavailable`
- `PresentationRequiresMacOS14`, `PresentationUnavailable`
- `InvalidTime`, `TimeOverflow`, `SeekOutOfRange`, `SeekStalled`
- `RateUnsupported`, `InvalidVolume`
- `SessionBudgetExceeded`, `RetirementCapacityUnavailable`
- `AudioOutputUnavailable`, `InternalProtocolViolation`
- `HeAacSbrDecoderDelayUnproven`

The refusal fixture proves primary `HeAacSbrDecoderDelayUnproven` and related `LibavformatAudioTimingUnproven`. Source/decode implementation refusals outside the coarse enumeration retain their own names. No fallback renderer or compatibility decoder is provided by WAMKit.

Admission limits remain 16 native graphs, 10 decoded surfaces / 384 MiB per session, and 160 surfaces / 6 GiB per engine image. These are ceilings, not performance promises. Charged admissions include preparation and retirement. Capability snapshots are advisory; actual admission is atomic. Do not co-load statically linked copies of the native engine alongside WAMKit in one process.

## Decoder closure and redistribution

`Versions/A/WAMKit` has install name `@rpath/WAMKit.framework/Versions/A/WAMKit`. Its private `Frameworks` directory contains libvpx and `libavformat-wamnative.63.dylib`, `libavcodec-wamnative.63.dylib`, `libavutil-wamnative.61.dylib`. FFmpeg remains lazily loaded from the framework image's own directory. No Homebrew search path is used at runtime. AVFormat ON / AVCodec stage OFF is the tested configuration; bundling avcodec as an avformat dependency does not enable its playback decoder adapters.

`Resources/ThirdPartyNotices` includes LGPL 2.1-or-later texts, native-stage notices, libvpx's license, configuration and build receipts. `Resources/CorrespondingSource` includes the pinned FFmpeg source archive, memory-reservation patch and scripts needed to reproduce it. Preserve and distribute these with the SDK/application. The native closure is separate from WAM's app-only export FFmpeg and mpv closures.

Keep the LGPL libraries dynamically replaceable. Rebuild ABI-compatible replacements from the included recipe, replace the `-wamnative` dylibs, and keep their dependency paths local to the framework's private directory. Runtime checks validate ABI/license/configuration compatibility, not the distributor's byte hashes. Sign nested dylibs first, the framework next, then the complete host with the host team's identity; notarize the resulting application. Local proof builds use ad-hoc signing. Do not disable library validation as an integration default. Preserve applicable user modification and debugging/reverse-engineering rights described by the included LGPL text.

WAM's own redistribution/license grant remains a maintainer decision. The FFmpeg notices do not license WAM's code. Clean-machine, macOS 14, additional architecture and Developer ID/notarization validation remain release work.

## Proofs and scope

[REPORT.md](REPORT.md) links the test, revert, replay and packaging receipts. `WAMKIT_ENABLE_TEST_SUPPORT=ON` enables private identity-gated quiet/stall seams for those tests; it defaults OFF and is not part of the public ABI. Normal events require no environment variables. The sample's measured harness streams `WAM_PLAYBACK_METRICS_PATH` on a bounded file-writing queue and uses the required benchmark identities, background geometry and output-copy mute. Fixtures are synthetic and reproducible with [generate_wamkit_fixtures.py](../../scripts/generate_wamkit_fixtures.py).

Deliberately absent: Qt types, STL types, source-contract headers, decoder handles, mpv fallback, access to the playing session's decoded frames, preview scrubbing, mirroring, live track switching, subtitle overlays, export/caption generation, network playback, file panels/bookmark persistence in the SDK, host activation/menu/preferences and power-activity policy. Network playback covers progressive HTTP(S) only; HLS and DASH are out of scope. The app consumes the extracted native owner through static archives. The `wamkit_dogfooding` audit restricts Qt to that shared owner, preflight and host-policy interface; session ownership and observation-bridge storage are private. Qt-specific presentation construction remains in the platform adapter. Migration to a single dynamic WAMKit image remains separate work.
