// Behavioural check of the WAMKitSwift overlay against real synthetic media.
// Usage: WAMKitSwiftCheck <av.mp4> <refused.m4a> <tracks.mp4> <tracks.mkv> <origin> <partner>
// Run by tests/wamkit_swift_check_test.py with the muted seam environment.
import AppKit
import WAMKitSwift

@MainActor var checks = 0
@MainActor func expect(_ condition: Bool, _ message: @autoclosure () -> String,
                       line: Int = #line) {
    guard condition else { fail("line \(line): \(message())") }
    checks += 1
    print("ok line \(line)") // Progress, so a hang names the step after the last line.
}
func fail(_ message: String) -> Never {
    FileHandle.standardError.write(Data("WAMKitSwift check failed: \(message)\n".utf8))
    exit(1)
}
@MainActor func rejects(_ kind: WAMKitError.Kind, _ code: WAMKitError.Code? = nil, line: Int = #line,
                        _ body: () async throws -> Void) async {
    do {
        try await body()
        fail("line \(line): expected \(kind) but the call succeeded")
    } catch let error as WAMKitError {
        expect(error.kind == kind, "expected \(kind), got \(error)", line: line)
        if let code { expect(error.code == code, "expected code \(code.rawValue), got \(error)", line: line) }
    } catch { fail("line \(line): unexpected \(error)") }
}

// wait(until:) that logs every snapshot it sees, so a hang shows what the
// player was reporting instead of only where it stopped.
@MainActor func waitTraced(_ player: WAMKitPlayer, _ label: String,
                           _ predicate: @escaping (WAMKitPlayer.Snapshot) -> Bool) async throws {
    let began = ProcessInfo.processInfo.systemUptime
    func trace(_ s: WAMKitPlayer.Snapshot) {
        print(String(format: "trace %@ +%.3f state=%@ seconds=%.3f clock=%@ drawn=%llu gen=%llu", label,
                     ProcessInfo.processInfo.systemUptime - began, "\(s.state)", s.displaySeconds,
                     s.clockRate.map { "\($0)" } ?? "nil", s.drawnFrames, s.generation))
    }
    trace(player.snapshot)
    try await player.wait { trace($0); return predicate($0) }
}

@MainActor func run(media: URL, refused: URL) async throws {
    expect(WAMKitPlayer.abiVersion == 1, "ABI version")
    expect(WAMKitPlayer.capabilities().maximum_sessions > 0, "capabilities")

    let player = try WAMKitPlayer()
    expect(player.state == .empty, "fresh player is empty")
    var states: [WAMKitPlayer.State] = []
    var firstFrame: WAMTime?
    let observer = Task { @MainActor in
        for await event in player.events() {
            switch event {
            case .state(let snapshot): states.append(snapshot.state)
            case .firstFrame(let time, _): firstFrame = time
            default: break
            }
        }
    }

    // Synchronous validation surfaces as typed, coded errors.
    await rejects(.invalidArgument, .invalidTime) { try await player.seek(to: WAMTime(value: -1, timescale: 1)) }
    await rejects(.invalidArgument, .invalidVolume) { try await player.setVolume(5) }
    await rejects(.invalidArgument, .rateUnsupported) { try await player.setRate(8) }
    await rejects(.invalidArgument, .unsupportedSourceScheme) {
        try await player.open(URL(string: "rtsp://127.0.0.1/a.mp4")!)
    }

    // Open paused, then play: each await is that request's terminal result.
    try await player.open(media, paused: true)
    expect([.ready, .paused].contains(player.state), "opened state \(player.state)")
    expect((player.snapshot.duration?.seconds ?? 0) > 5, "duration \(String(describing: player.snapshot.duration))")
    player.metricsEnabled = true
    try await player.play()
    expect(player.state == .playing, "playing after play(), got \(player.state)")
    try await waitTraced(player, "position") { $0.displaySeconds >= 0.5 }
    // A rate change while running must be reported (it once kept naming 1.0).
    let running = try await player.setRate(1.25)
    try await waitTraced(player, "running rate") { $0.clockRate == running }

    // Exact off-grid seek: T = 1001/30000, A = ceil(T*48000)/48000 = 267/8000.
    let seek = try await player.seek(to: WAMTime(value: 1001, timescale: 30000))
    expect(seek.requested == WAMTime(value: 1001, timescale: 30000), "seek target \(seek.requested)")
    if let audio = seek.audioPresentationStart {
        expect(audio.value * 8000 == 267 * Int64(audio.timescale), "audio start \(audio)")
    } else { expect(false, "audio lane missing") }
    expect(seek.videoStart != nil, "video coverage missing")
    expect(firstFrame?.value == 0, "first frame PTS \(String(describing: firstFrame))")

    // A newer seek supersedes an outstanding one.
    let first = Task { @MainActor in try await player.seek(to: WAMTime(value: 2, timescale: 1)) }
    await Task.yield()
    // Lands early so the rate check below still has media to play at 1.5x.
    let second = try await player.seek(to: WAMTime(value: 1, timescale: 2))
    expect(second.requested == WAMTime(value: 1, timescale: 2), "second seek target")
    await rejects(.superseded) { _ = try await first.value }

    try await player.setVolume(0.5)
    try await player.setMuted(true)
    let rate = try await player.setRate(1.51)
    expect(rate == 97.0 / 64, "quantized rate \(rate)")
    try await waitTraced(player, "rate") { $0.clockRate == rate }
    try await player.pause()
    expect(player.state == .paused, "paused, got \(player.state)")

    try await player.stop()
    expect(player.state == .empty, "stop returns to empty, got \(player.state)")

    // A real native refusal arrives as a typed, named failure of the open.
    do {
        try await player.open(refused)
        fail("refused media opened")
    } catch let error as WAMKitError {
        expect(error.kind == .failed, "refusal kind \(error)")
        expect(error.code == .heAacSbrDecoderDelayUnproven, "refusal code \(error)")
        expect(error.name == "HeAacSbrDecoderDelayUnproven", "refusal name \(error)")
        expect(!error.relatedNames.contains(error.name), "related names exclude the primary \(error.relatedNames)")
        expect(player.lastRefusal == error, "lastRefusal \(String(describing: player.lastRefusal))")
    }

    let outcome = try await player.close()
    expect(outcome == .completed, "close outcome \(outcome)")
    let again = try await player.close()
    expect(again == .completed, "second close returns the first outcome")
    expect(player.state == .closed && !player.snapshot.retiring, "closed and retired")
    await rejects(.closed) { try await player.play() }
    await observer.value // The event stream finishes once the player retired.
    expect(states.first == .preparing && states.last == .closed, "ordered states \(states)")
}

// Mean absolute per-channel difference of two images drawn at 320x180.
func difference(_ a: CGImage, _ b: CGImage) -> Double {
    func pixels(_ image: CGImage) -> [UInt8] {
        var data = [UInt8](repeating: 0, count: 320 * 180 * 4)
        data.withUnsafeMutableBytes { bytes in
            let context = CGContext(data: bytes.baseAddress, width: 320, height: 180, bitsPerComponent: 8,
                                    bytesPerRow: 320 * 4, space: CGColorSpaceCreateDeviceRGB(),
                                    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)!
            context.draw(image, in: CGRect(x: 0, y: 0, width: 320, height: 180))
        }
        return data
    }
    let x = pixels(a), y = pixels(b)
    return Double(zip(x, y).reduce(0) { $0 + abs(Int($1.0) - Int($1.1)) }) / Double(x.count)
}

@MainActor func subtitleText(_ player: WAMKitPlayer, at seconds: Int64) async throws -> String? {
    try await player.seek(to: WAMTime(value: seconds, timescale: 10))
    return player.subtitle?.text
}

// Suspends until the subtitle satisfies `predicate`; returns the position then.
@MainActor func waitSubtitle(_ player: WAMKitPlayer, _ label: String,
                             _ predicate: @escaping (WAMKitPlayer.Subtitle?) -> Bool) async throws -> Double {
    if predicate(player.subtitle) { return player.snapshot.displaySeconds }
    for await event in player.events() {
        if case .subtitle(let shown) = event {
            print("trace \(label) subtitle=\(String(describing: shown?.text)) at \(player.snapshot.displaySeconds)")
            if predicate(shown) { return player.snapshot.displaySeconds }
        }
    }
    fail("\(label): the player closed first")
}

// The second-pass routes: MPEG-TS and libavformat audio, VobSub, and cues
// arriving while playing rather than at seek targets.
@MainActor func runRoutes(fixtures: URL) async throws {
    let player = try WAMKitPlayer()
    try await player.open(fixtures.appendingPathComponent("tracks.ts"), paused: true)
    let ts = player.audioTracks
    expect(ts.map(\.trackID) == [0x101, 0x102] && ts.map(\.language) == ["eng", "fre"], "TS audio PIDs \(ts)")
    expect(ts.map(\.isSelected) == [true, false], "TS default selection \(ts)")
    try await player.select(ts[1])
    expect(player.audioTracks.map(\.isSelected) == [false, true], "TS PID 0x102 selected \(player.audioTracks)")

    // Fragmented MP4 is routed through libavformat: ids are stream index + 1.
    try await player.open(fixtures.appendingPathComponent("tracks-fragmented.mp4"), paused: true)
    let libav = player.audioTracks
    expect(libav.map(\.language) == ["eng", "fre"] && libav.map(\.trackID) == [2, 3], "libavformat audio \(libav)")
    try await player.select(libav[1])
    expect(player.audioTracks.map(\.isSelected) == [false, true], "libavformat French selected \(player.audioTracks)")

    try await player.open(fixtures.appendingPathComponent("vobsub.mkv"), paused: true)
    let vobsub = player.subtitleTracks
    expect(vobsub.count == 1 && vobsub[0].isBitmap && vobsub[0].codec == "VobSub", "VobSub track \(vobsub)")
    try await player.select(vobsub[0])
    try await player.seek(to: WAMTime(value: 15, timescale: 10))
    if let shown = player.subtitle, let image = shown.image {
        expect(shown.frame == CGRect(x: 40, y: 150, width: 16, height: 8), "VobSub frame \(shown.frame)")
        expect(image.width == 16 && image.height == 8, "VobSub image")
    } else { expect(false, "no VobSub cue at 1.5 s: \(String(describing: player.subtitle))") }

    // Unpaused: cues follow the drawn frames, entering and leaving on time.
    // displaySeconds is the 250 ms metrics sample, so it may lag the frame
    // that changed the cue by up to one sample; the windows allow 0.3 s.
    try await player.open(fixtures.appendingPathComponent("tracks.mp4"), paused: true)
    try await player.select(player.subtitleTracks[0])
    player.metricsEnabled = true
    try await player.play()
    let shownAt = try await waitSubtitle(player, "first") { $0?.text == "First cue" }
    expect(shownAt >= 0.7 && shownAt < 2.5, "first cue shown while playing at \(shownAt)")
    let clearedAt = try await waitSubtitle(player, "clear") { $0 == nil }
    expect(clearedAt >= 2.2 && clearedAt < 3.0, "first cue cleared at \(clearedAt)")
    let secondAt = try await waitSubtitle(player, "second") { $0?.text == "Second cue" }
    expect(secondAt >= 2.7 && secondAt < 4.5, "second cue shown at \(secondAt)")
    _ = try await player.close()
}

// Network playback against the two loopback origins the runner started.
struct TlsBases { let valid, expired, wrongHost, untrusted: String }

// CEA-608 captions from H.264 SEI on the MPEG-TS and libavformat routes.
@MainActor func runCaptions(fixtures: URL) async throws {
    let player = try WAMKitPlayer()
    player.metricsEnabled = true
    for name in ["captions.ts", "captions-fragmented.mp4"] {
        try await player.open(fixtures.appendingPathComponent(name), paused: false)
        try await player.wait { player in true }
        var listed: WAMKitPlayer.Track?
        for await event in player.events() {
            if case .tracks(let tracks) = event, let cc = tracks.first(where: { $0.codec == "CEA-608" }) { listed = cc; break }
        }
        guard let cc = listed else { fail("\(name): no closed-caption track") }
        try await player.select(cc)
        let shownAt = try await waitSubtitle(player, "\(name) cc") { $0?.text == "HI" }
        expect(shownAt >= 0.9 && shownAt < 3.0, "\(name) caption shown at \(shownAt)")
        let clearedAt = try await waitSubtitle(player, "\(name) cc clear") { $0 == nil }
        expect(clearedAt >= 2.7 && clearedAt < 3.6, "\(name) caption cleared at \(clearedAt)")
    }
    _ = try await player.close()
}

@MainActor func runNetwork(base: String, partner: String, tls: TlsBases) async throws {
    let player = try WAMKitPlayer()
    player.metricsEnabled = true
    func url(_ path: String) -> URL { URL(string: base + path)! }

    // Matroska over Range requests: tracks, audio reopen and cues all read
    // through the same cache.
    try await player.open(url("/range/tracks.mkv"), paused: true)
    expect(player.audioTracks.count == 2 && player.subtitleTracks.count == 2, "network MKV tracks \(player.tracks)")
    try await player.play()
    try await waitTraced(player, "network play") { $0.displaySeconds >= 0.6 }
    try await player.select(player.audioTracks[1])
    expect(player.audioTracks[1].isSelected, "network French selected")
    try await player.select(player.subtitleTracks[0])
    try await player.pause()
    expect(try await subtitleText(player, at: 15) == "First cue", "network SRT cue")
    let size = try FileManager.default.attributesOfItem(atPath: fixturesPath + "/tracks.mkv")[.size] as! UInt64
    expect(player.network.contentLength == size && player.network.requests > 1, "network status \(player.network)")

    // MP4 with its moov after mdat (no faststart), and MPEG-TS.
    for file in ["/range/av.mp4", "/range/tracks.ts", "/redirect/tracks.ts"] {
        try await player.open(url(file), paused: false)
        try await waitTraced(player, file) { $0.displaySeconds >= 0.5 }
        expect(player.state == .playing, "\(file) playing")
    }

    // A slow server: reads wait, buffering is announced, playback proceeds.
    var buffered = false
    let watcher = Task { @MainActor in
        for await event in player.events() { if case .network(let status) = event, status.isBuffering { buffered = true } }
    }
    try await player.open(url("/slow/av.mkv"), paused: false)
    try await waitTraced(player, "slow") { $0.displaySeconds >= 0.3 }
    expect(buffered, "slow server announced buffering")
    watcher.cancel()

    // Refusals, each named.
    let refusals: [(String, WAMKitError.Code, WAMKitPlayer.NetworkOptions)] = [
        ("/norange/av.mp4", .rangeRequestsUnsupported, .init()),
        ("/stall/av.mp4", .networkTimeout, .init(timeout: 1)),
        ("/truncated/av.mp4", .resourceTruncated, .init()),
        ("/badrange/av.mp4", .networkResponseInvalid, .init()),
        ("/loop/av.mp4", .redirectRefused, .init()),
        ("/ftp/av.mp4", .redirectRefused, .init()),
        ("/status/404", .httpStatus, .init()),
        ("/status/500", .httpStatus, .init()),
    ]
    for (path, code, options) in refusals {
        await rejects(.failed, code) { try await player.open(url(path), network: options) }
    }
    expect(player.lastRefusal?.detail == "HTTP 500", "status detail \(String(describing: player.lastRefusal))")
    await rejects(.invalidArgument, .unsupportedSourceScheme) {
        try await player.open(URL(string: "ftp://127.0.0.1/av.mp4")!)
    }

    // A resource that changes mid-read fails with ResourceChanged, whether
    // during the open or once playing.
    do {
        try await player.open(url("/changing/tracks.mkv"), paused: false)
        try await player.wait { $0.state == .failed }
    } catch let error as WAMKitError {
        expect(error.code == .resourceChanged, "changing resource \(error)")
    }
    expect(player.lastRefusal?.code == .resourceChanged, "changed refusal \(String(describing: player.lastRefusal))")

    // MP4 tx3g cues over the network, read through the reader.
    try await player.open(url("/range/tracks.mp4"), paused: true)
    let mp4Text = player.subtitleTracks.filter { $0.codec == "tx3g" }
    expect(mp4Text.count == 1, "network MP4 tx3g track \(player.subtitleTracks)")
    try await player.select(mp4Text[0])
    expect(try await subtitleText(player, at: 15) == "First cue", "network tx3g cue")

    // The cache cap under seeks back and forth over a file seven times its size.
    let cap: UInt64 = 2 << 20
    try await player.open(url("/range/long.mkv"), paused: false, network: .init(maximumBufferBytes: cap))
    for seconds: Int64 in [2, 20, 5, 18, 1, 22, 9] {
        try await player.seek(to: WAMTime(value: seconds, timescale: 1))
        let target = Double(seconds)
        try await waitTraced(player, "stress \(seconds)") { $0.displaySeconds >= target + 0.2 }
        expect(player.network.bufferedBytes <= cap, "cache within its cap: \(player.network)")
    }
    expect(player.network.downloadedBytes > 3 * cap, "the stress read well past the cap: \(player.network)")

    // HTTPS: a certificate from the test CA (trusted through the test-only
    // seam) plays; expired, wrong-host and untrusted ones are refused by name.
    try await player.open(URL(string: tls.valid + "/range/tracks.mkv")!, paused: true)
    expect(player.audioTracks.count == 2, "HTTPS playback")
    for (base, reason) in [(tls.expired, "CertificateExpired"), (tls.wrongHost, "CertificateHostMismatch"),
                           (tls.untrusted, "CertificateUntrusted")] {
        do {
            try await player.open(URL(string: base + "/range/tracks.mkv")!)
            fail("\(reason) certificate accepted")
        } catch let error as WAMKitError {
            expect(error.code == .tlsCertificateRefused && error.relatedNames.contains(reason), "\(reason): \(error)")
        }
    }

    // Frames over the network: exact, through the reader.
    let networkFrame = try await WAMKitPlayer.frameImage(of: url("/range/tracks.mkv"), at: WAMTime(value: 21, timescale: 10))
    expect(networkFrame.isExact && networkFrame.image.width == 320, "network Matroska frame")
    let networkMp4 = try await WAMKitPlayer.frameImage(of: url("/range/av.mp4"), at: WAMTime(value: 1001, timescale: 30000))
    expect(networkMp4.isExact && networkMp4.image.width == 320, "network MP4 frame")
    await rejects(.refused, .httpStatus) { _ = try await WAMKitPlayer.frameImage(of: url("/status/404"), at: .zero) }

    // A credential header the host set itself (no automatic stripping applies
    // to it) also stays on its origin (the runner checks the partner).
    try await player.open(url("/cross/tracks.mp4"), paused: true,
                          network: .init(credentialHeader: ("X-Api-Key", "test-key-123")))
    expect(player.audioTracks.count == 2, "cross-origin redirect with a credential header played")

    // URL credentials go to their origin only (the runner checks the servers).
    var credentialed = URLComponents(string: base + "/cross/tracks.mkv")!
    credentialed.user = "viewer"
    credentialed.password = "secret"
    try await player.open(credentialed.url!, paused: true)
    expect(player.audioTracks.count == 2, "cross-origin redirect played")
    _ = partner
    _ = try await player.close()
}

// Tracks, subtitles and frames against the generated two-audio fixtures.
@MainActor func runTracks(mp4: URL, mkv: URL, media: URL) async throws {
    let player = try WAMKitPlayer()
    try await player.open(mp4, paused: true)
    let audio = player.audioTracks
    expect(audio.map(\.language) == ["eng", "fre"], "MP4 audio languages \(audio)")
    expect(audio.map(\.isSelected) == [true, false], "MP4 default audio selected \(audio)")
    expect(player.subtitleTracks.map(\.codec) == ["tx3g"], "MP4 tx3g track \(player.subtitleTracks)")
    let mp4Tracks = player.tracks

    try await player.select(audio[1])
    expect(player.audioTracks.map(\.isSelected) == [false, true], "French selected \(player.audioTracks)")
    expect([.ready, .paused].contains(player.state), "reopened paused, got \(player.state)")

    try await player.select(player.subtitleTracks[0])
    expect(try await subtitleText(player, at: 15) == "First cue", "tx3g cue at 1.5 s: \(String(describing: player.subtitle))")
    expect(try await subtitleText(player, at: 27) == nil, "no cue at 2.7 s")
    expect(try await subtitleText(player, at: 35) == "Second cue", "tx3g cue at 3.5 s")
    expect(player.subtitle?.start == WAMTime(value: 3_000_000_000, timescale: 1_000_000_000), "cue start")
    try await player.turnOffSubtitles()
    expect(player.subtitle == nil && !player.subtitleTracks[0].isSelected, "subtitles off")
    try await player.selectDefaultAudio()
    expect(player.audioTracks.map(\.isSelected) == [true, false], "default audio restored")

    try await player.open(mkv, paused: true)
    let mkvAudio = player.audioTracks
    expect(mkvAudio.map(\.label) == ["English", "French"] && mkvAudio[0].isSelected, "MKV audio \(mkvAudio)")
    expect(player.subtitleTracks.map(\.isBitmap) == [false, true], "MKV text then PGS \(player.subtitleTracks)")
    // A track from the replaced item is refused, not applied.
    await rejects(.failed, .trackUnavailable) { try await player.select(mp4Tracks[1]) }
    try await player.select(mkvAudio[1])
    expect(player.audioTracks[1].isSelected, "MKV French selected \(player.audioTracks)")
    try await player.select(player.subtitleTracks[0])
    expect(try await subtitleText(player, at: 15) == "First cue", "SRT cue at 1.5 s")
    try await player.select(player.subtitleTracks[1])
    try await player.seek(to: WAMTime(value: 15, timescale: 10))
    if let shown = player.subtitle, let image = shown.image {
        expect(shown.text == nil && shown.frame == CGRect(x: 40, y: 150, width: 16, height: 8), "PGS frame \(shown.frame)")
        expect(shown.canvasSize == CGSize(width: 320, height: 180), "PGS canvas \(shown.canvasSize)")
        expect(image.width == 16 && image.height == 8, "PGS image size")
    } else { expect(false, "no PGS cue at 1.5 s: \(String(describing: player.subtitle))") }
    _ = try await subtitleText(player, at: 30)
    expect(player.subtitle == nil, "PGS cleared at 3.0 s")
    _ = try await player.close()

    let exact = try await WAMKitPlayer.frameImage(of: media, at: WAMTime(value: 1001, timescale: 30000))
    expect(exact.image.width == 320 && exact.image.height == 180 && exact.isExact, "MP4 frame size")
    expect(exact.actualTime.map { $0.seconds < 0.05 } == true, "MP4 frame time \(String(describing: exact.actualTime))")
    // tracks.mkv and tracks.ts carry tracks.mp4's video bitstream. The exact
    // frame at 2.1 s is the latest one presented at or before 2.1 s on the
    // file's own timeline (the MPEG-TS timeline sits 21.3 ms after the MP4's),
    // pixel-identical to one of AVFoundation's frames, and not the keyframe.
    let at = WAMTime(value: 21, timescale: 10)
    var references: [CGImage] = []
    for hundredths in [200, 204, 208] {
        references.append(try await WAMKitPlayer.frameImage(of: mp4, at: WAMTime(value: Int64(hundredths), timescale: 100)).image)
    }
    for file in [mkv, mkv.deletingPathExtension().appendingPathExtension("ts")] {
        let forward = try await WAMKitPlayer.frameImage(of: file, at: at)
        let keyframe = try await WAMKitPlayer.frameImage(of: file, at: at, keyframeOnly: true)
        let time = forward.actualTime?.seconds ?? -1
        expect(forward.isExact && time <= 2.1 && time > 2.06, "\(file.lastPathComponent) exact time \(time)")
        let keytime = keyframe.actualTime?.seconds ?? 9
        expect(!keyframe.isExact && keytime < time - 0.03, "\(file.lastPathComponent) keyframe time \(keytime)")
        let matches = references.map { difference(forward.image, $0) }
        expect(matches.min()! < 0.5, "\(file.lastPathComponent) exact frame is a decoded frame: \(matches)")
        expect(difference(keyframe.image, references[0]) < 0.5 && difference(forward.image, keyframe.image) > 2,
               "\(file.lastPathComponent) keyframe is the 2.0 s frame and differs from the exact one")
    }
    await rejects(.refused, .frameUnavailable) {
        _ = try await WAMKitPlayer.frameImage(of: mkv.appendingPathExtension("missing"), at: .zero)
    }
}

setvbuf(stdout, nil, _IOLBF, 0) // A killed or crashed run keeps its progress lines.
let arguments = CommandLine.arguments
guard arguments.count == 11 else {
    fail("usage: WAMKitSwiftCheck <av.mp4> <refused.m4a> <tracks.mp4> <tracks.mkv> <origin> <partner> <https valid> <expired> <wrong host> <untrusted>")
}
let fixturesPath = URL(fileURLWithPath: arguments[1]).deletingLastPathComponent().path
let app = NSApplication.shared
app.setActivationPolicy(.prohibited)
DispatchQueue.main.asyncAfter(deadline: .now() + 170) { fail("timed out") }
Task { @MainActor in
    do {
        try await run(media: URL(fileURLWithPath: arguments[1]), refused: URL(fileURLWithPath: arguments[2]))
        try await runTracks(mp4: URL(fileURLWithPath: arguments[3]), mkv: URL(fileURLWithPath: arguments[4]),
                            media: URL(fileURLWithPath: arguments[1]))
        try await runRoutes(fixtures: URL(fileURLWithPath: arguments[3]).deletingLastPathComponent())
        try await runCaptions(fixtures: URL(fileURLWithPath: arguments[3]).deletingLastPathComponent())
        try await runNetwork(base: arguments[5], partner: arguments[6],
                             tls: TlsBases(valid: arguments[7], expired: arguments[8], wrongHost: arguments[9],
                                           untrusted: arguments[10]))
        print("WAMKitSwift checks passed: \(checks)")
        exit(0)
    } catch { fail("\(error)") }
}
app.run()
