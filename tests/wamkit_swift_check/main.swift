// Behavioural check of the WAMKitSwift overlay against real synthetic media.
// Usage: WAMKitSwiftCheck <av.mp4> <refused.m4a> <tracks.mp4> <tracks.mkv>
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
        try await player.open(URL(string: "https://example.invalid/a.mp4")!)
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

@MainActor func subtitleText(_ player: WAMKitPlayer, at seconds: Int64) async throws -> String? {
    try await player.seek(to: WAMTime(value: seconds, timescale: 10))
    return player.subtitle?.text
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
    expect(exact.image.width == 320 && exact.image.height == 180, "MP4 frame size")
    expect(exact.actualTime.map { $0.seconds < 0.05 } == true, "MP4 frame time \(String(describing: exact.actualTime))")
    let keyframe = try await WAMKitPlayer.frameImage(of: mkv, at: WAMTime(value: 2, timescale: 1))
    expect(keyframe.image.width == 320 && keyframe.actualTime == nil, "MKV keyframe")
    await rejects(.refused, .frameUnavailable) {
        _ = try await WAMKitPlayer.frameImage(of: mkv.appendingPathExtension("missing"), at: .zero)
    }
}

setvbuf(stdout, nil, _IOLBF, 0) // A killed or crashed run keeps its progress lines.
let arguments = CommandLine.arguments
guard arguments.count == 5 else { fail("usage: WAMKitSwiftCheck <av.mp4> <refused.m4a> <tracks.mp4> <tracks.mkv>") }
let app = NSApplication.shared
app.setActivationPolicy(.prohibited)
DispatchQueue.main.asyncAfter(deadline: .now() + 45) { fail("timed out") }
Task { @MainActor in
    do {
        try await run(media: URL(fileURLWithPath: arguments[1]), refused: URL(fileURLWithPath: arguments[2]))
        try await runTracks(mp4: URL(fileURLWithPath: arguments[3]), mkv: URL(fileURLWithPath: arguments[4]),
                            media: URL(fileURLWithPath: arguments[1]))
        print("WAMKitSwift checks passed: \(checks)")
        exit(0)
    } catch { fail("\(error)") }
}
app.run()
