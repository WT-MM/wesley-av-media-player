import AppKit
import SwiftUI
import WAMKitSwift

// A SwiftUI host built on the WAMKitSwift overlay. The measured harness
// (tests/wamkit_embedding_test.py) reads the JSON rows it streams; their
// schema is the C event schema, rebuilt here from overlay results.
@MainActor
final class PlayerModel: ObservableObject {
    @Published var status = "Open a local media file"
    @Published var target = "1001/30000"
    let player: WAMKitPlayer
    private var closing = false
    private var started = false
    private var pendingWrites = 0
    private let writer = DispatchQueue(label: "WAMKitSwiftHost.metrics")
    private var metrics: FileHandle?
    private let env = ProcessInfo.processInfo.environment
    private var measured = false
    private var began = 0.0
    var terminationPending = false

    var state: WAMKitPlayer.State { player.state }
    var canTransport: Bool { !closing && [.ready, .playing, .paused, .seeking, .ended].contains(player.state) }
    var canOpen: Bool { !closing }

    init() {
        do { player = try WAMKitPlayer() } catch { fatalError("\(error)") }
        Task { @MainActor [weak self] in
            guard let stream = self?.player.events() else { return }
            for await event in stream { self?.receive(event) }
        }
    }

    func begin() {
        guard !started else { return }; started = true
        func hex(_ key: String) -> Bool {
            guard let value = env[key], value.count == 64 else { return false }
            return value.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
        }
        measured = env["WAM_NATIVE_BENCHMARK_TELEMETRY"] == "1"
            && UUID(uuidString: env["WAM_NATIVE_BENCHMARK_RUN_ID"] ?? "") != nil
            && hex("WAM_NATIVE_BENCHMARK_ASSET_SHA256") && hex("WAM_NATIVE_BENCHMARK_CANDIDATE_ID")
        guard measured else { return }
        rawSmoke()
        if let window = NSApp.windows.first {
            window.setFrame(NSRect(x: 2400, y: 1000, width: 480, height: 270), display: false)
            window.orderBack(nil)
        }
        guard let path = env["WAM_PLAYBACK_METRICS_PATH"] else { return }
        writer.async {
            FileManager.default.createFile(atPath: path, contents: nil)
            let handle = FileHandle(forWritingAtPath: path)
            DispatchQueue.main.async {
                self.metrics = handle
                self.began = ProcessInfo.processInfo.systemUptime
                self.player.metricsEnabled = true
                if CommandLine.arguments.count > 1 { self.open(URL(fileURLWithPath: CommandLine.arguments[1])) }
                DispatchQueue.main.asyncAfter(deadline: .now() + 4) { self.close() }
            }
        }
    }

    /// The one raw C ABI path left in this host, so the C surface stays
    /// exercised from Swift: create, observe, validate, release.
    private func rawSmoke() {
        var raw: wam_player_t?
        var error = wam_error_t()
        guard wam_abi_version() == 1, wam_player_create(&raw, &error) == WAM_OK, let raw else {
            fatalError("raw C ABI smoke: create failed")
        }
        var snapshot = wam_snapshot_t()
        snapshot.struct_size = UInt32(MemoryLayout<wam_snapshot_t>.size)
        let ok = wam_player_observe(raw, { _, _ in }, nil) == WAM_OK
            && wam_player_copy_snapshot(raw, &snapshot) == WAM_OK && snapshot.state == WAM_EMPTY
            && wam_player_set_volume(raw, 9, nil, &error) == WAM_INVALID_ARGUMENT
            && String(cString: wam_refusal_name(error.code)) == "InvalidVolume"
            && wam_player_observe(raw, nil, nil) == WAM_OK
            && wam_player_release(raw) == WAM_OK
        if !ok { fatalError("raw C ABI smoke failed") }
    }

    func openPanel() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.begin { response in
            if response == .OK, let url = panel.url { self.open(url) }
        }
    }

    func open(_ url: URL) {
        run { try await self.player.open(url, paused: false) }
    }
    func pause(_ paused: Bool) {
        run { try await self.player.setPaused(paused) }
    }
    func seek() {
        let parts = target.split(separator: "/", omittingEmptySubsequences: false)
        guard parts.count == 2, let value = Int64(parts[0]), value >= 0,
              let scale = Int32(parts[1]), scale > 0 else {
            status = "Enter a nonnegative numerator and positive timescale"; return
        }
        run {
            let seek = try await self.player.seek(to: WAMTime(value: value, timescale: scale))
            self.row(kind: WAM_EVENT_RESULT, result: WAM_COMPLETED, extra: [
                "requested_value": seek.requested.value, "requested_timescale": seek.requested.timescale,
                "audio_start_value": seek.audioPresentationStart?.value ?? 0,
                "audio_start_timescale": seek.audioPresentationStart?.timescale ?? 0])
        }
    }
    func close() {
        guard !closing else { return }; closing = true
        Task { @MainActor in
            var outcome: WAMKitPlayer.CloseOutcome?
            do { outcome = try await player.close() } catch { status = "\(error)" }
            row(kind: WAM_EVENT_RESULT, result: outcome == .completed ? WAM_COMPLETED : WAM_QUARANTINED)
            let succeeded = outcome == .completed && !player.snapshot.retiring
            if measured {
                let handle = metrics
                writer.async {
                    try? handle?.close()
                    DispatchQueue.main.async { exit(succeeded ? 0 : 1) }
                }
            } else if terminationPending { NSApp.reply(toApplicationShouldTerminate: true) }
        }
    }

    private func run(_ command: @escaping @MainActor () async throws -> Void) {
        Task { @MainActor in
            do { try await command() } catch let error as WAMKitError where error.kind == .failed {
                status = error.description // Also reported through the refusal event.
            } catch { status = "\(error)" }
        }
    }

    private func receive(_ event: WAMKitPlayer.Event) {
        switch event {
        case .state(let snapshot):
            if player.lastRefusal == nil { status = "\(snapshot.state)".capitalized }
            row(kind: WAM_EVENT_STATE)
        case .refusal(let error, _):
            status = error.description
            row(kind: WAM_EVENT_REFUSAL, refusal: error)
        case .metrics(let snapshot):
            row(kind: WAM_EVENT_METRICS)
            if measured, env["WAM_TEST_SEEK_SCRIPT"] != nil, !sought, snapshot.displaySeconds >= 1 {
                sought = true; seek()
            }
        case .firstFrame:
            row(kind: WAM_EVENT_FIRST_FRAME)
        case .tracks, .subtitle, .network:
            break
        }
    }
    private var sought = false

    private func row(kind: Int, result: Int = 0, refusal: WAMKitError? = nil, extra: [String: Any] = [:]) {
        guard measured, let handle = metrics, pendingWrites < 64 else { return }
        let snapshot = player.snapshot
        let error = refusal ?? player.lastRefusal
        var row: [String: Any] = [
            "since_open": ProcessInfo.processInfo.systemUptime - began,
            "kind": kind, "state": snapshot.state.rawValue, "result": result,
            "generation": snapshot.generation, "drawn_frames": snapshot.drawnFrames,
            "clock_rate": snapshot.clockRate ?? 0, "clock_valid": snapshot.clockRate == nil ? 0 : 1,
            "position": snapshot.displaySeconds,
            "first_pts_value": snapshot.firstPresentationTime?.value ?? 0,
            "first_pts_timescale": snapshot.firstPresentationTime?.timescale ?? 0,
            "requested_value": 0, "requested_timescale": 0, "audio_start_value": 0, "audio_start_timescale": 0,
            "retiring": snapshot.retiring ? 1 : 0,
            "charged_sessions": WAMKitPlayer.capabilities().charged_sessions,
            "refusal": error?.name ?? "", "detail": error?.detail ?? "",
            "related_refusals": error?.relatedNames ?? [],
            "run_id": env["WAM_NATIVE_BENCHMARK_RUN_ID"]!, "asset_sha256": env["WAM_NATIVE_BENCHMARK_ASSET_SHA256"]!,
            "candidate_id": env["WAM_NATIVE_BENCHMARK_CANDIDATE_ID"]!]
        row.merge(extra) { $1 }
        pendingWrites += 1
        writer.async {
            if let data = try? JSONSerialization.data(withJSONObject: row, options: [.sortedKeys]) {
                handle.write(data); handle.write(Data([10]))
            }
            DispatchQueue.main.async { self.pendingWrites -= 1 }
        }
    }
}

struct PlayerContent: View {
    @ObservedObject var model: PlayerModel
    var body: some View {
        VStack(spacing: 8) {
            WAMVideoView(player: model.player).frame(maxWidth: .infinity, maxHeight: .infinity)
            HStack {
                Button("Open…", action: model.openPanel).disabled(!model.canOpen).keyboardShortcut("o")
                Button("Play") { model.pause(false) }.disabled(!model.canTransport)
                Button("Pause") { model.pause(true) }.disabled(!model.canTransport)
                TextField("Numerator/timescale", text: $model.target).frame(width: 110)
                    .accessibilityLabel("Seek target, numerator over timescale")
                Button("Seek", action: model.seek).disabled(!model.canTransport)
                Button("Close", action: model.close).disabled(!model.canOpen)
            }.controlSize(.small)
            Text(model.status).font(.caption).foregroundStyle(.secondary)
                .frame(maxWidth: .infinity, alignment: .leading).textSelection(.enabled)
        }.padding(10).frame(minWidth: 460, minHeight: 230)
            .onAppear { DispatchQueue.main.async { model.begin() } }
    }
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    let model = PlayerModel()
    private var window: NSWindow?
    func applicationWillFinishLaunching(_ notification: Notification) {
        if ProcessInfo.processInfo.environment["WAM_TEST_BACKGROUND"] == "1" {
            NSApp.setActivationPolicy(.prohibited)
        }
    }
    func applicationDidFinishLaunching(_ notification: Notification) {
        let window = NSWindow(contentRect: NSRect(x: 100, y: 100, width: 720, height: 450),
            styleMask: [.titled, .closable, .resizable], backing: .buffered, defer: false)
        window.title = "WAMKit Swift Host"
        window.contentView = NSHostingView(rootView: PlayerContent(model: model))
        self.window = window
        if ProcessInfo.processInfo.environment["WAM_TEST_BACKGROUND"] == "1" {
            window.setFrame(NSRect(x: 2400, y: 1000, width: 480, height: 270), display: false)
            window.orderBack(nil)
        } else { window.makeKeyAndOrderFront(nil) }
        model.begin()
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if model.state == .closed { return .terminateNow }
        model.terminationPending = true; model.close(); return .terminateLater
    }
}

@main
struct WAMKitSwiftHostApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var delegate
    var body: some Scene {
        Settings { EmptyView() }
    }
}
