// Behavioural check of the WAMKitSwift overlay against real synthetic media.
// Usage: WAMKitSwiftCheck <av.mp4> <refused.m4a>
// Run by tests/wamkit_swift_check_test.py with the muted seam environment.
import AppKit
import WAMKitSwift

@MainActor var checks = 0
@MainActor func expect(_ condition: Bool, _ message: @autoclosure () -> String,
                       line: Int = #line) {
    guard condition else { fail("line \(line): \(message())") }
    checks += 1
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
    try await player.wait { $0.displaySeconds >= 0.5 }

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
    let second = try await player.seek(to: WAMTime(value: 3, timescale: 1))
    expect(second.requested == WAMTime(value: 3, timescale: 1), "second seek target")
    await rejects(.superseded) { _ = try await first.value }

    try await player.setVolume(0.5)
    try await player.setMuted(true)
    let rate = try await player.setRate(1.51)
    expect(rate == 97.0 / 64, "quantized rate \(rate)")
    try await player.wait { $0.clockRate == rate }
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
    print("WAMKitSwift checks passed: \(checks)")
}

let arguments = CommandLine.arguments
guard arguments.count == 3 else { fail("usage: WAMKitSwiftCheck <av.mp4> <refused.m4a>") }
let app = NSApplication.shared
app.setActivationPolicy(.prohibited)
DispatchQueue.main.asyncAfter(deadline: .now() + 45) { fail("timed out") }
Task { @MainActor in
    do {
        try await run(media: URL(fileURLWithPath: arguments[1]), refused: URL(fileURLWithPath: arguments[2]))
        exit(0)
    } catch { fail("\(error)") }
}
app.run()
