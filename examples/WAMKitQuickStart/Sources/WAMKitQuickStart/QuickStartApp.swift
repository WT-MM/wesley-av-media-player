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
