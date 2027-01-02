import AppKit
import NaturalLanguage
import SwiftUI
import Translation

// The Swift side of wam_translation.h. Nothing here downloads a language
// except prepare, which shows Apple's own question first.

public typealias Cancelled = @convention(c) (UnsafeMutableRawPointer?) -> Int32
public typealias Text = @convention(c) (UnsafeMutableRawPointer?, Int32, UnsafePointer<CChar>?) -> Void

private final class Box<Value>: @unchecked Sendable { var value: Value? }

// Runs `body` while the calling worker waits. After a cancel it is told to stop
// and not waited for.
private func wait<Value>(_ cancelled: () -> Bool, _ body: @escaping @Sendable () async -> Value) -> Value? {
    let done = DispatchSemaphore(value: 0), box = Box<Value>()
    let task = Task.detached { box.value = await body(); done.signal() }
    while done.wait(timeout: .now() + .milliseconds(20)) == .timedOut {
        if cancelled() { task.cancel(); return nil }
    }
    return box.value
}

private func language(_ code: UnsafePointer<CChar>) -> Locale.Language { .init(identifier: String(cString: code)) }

@_cdecl("wam_translation_readiness_v1")
public func readiness(_ from: UnsafePointer<CChar>, _ to: UnsafePointer<CChar>,
                      _ context: UnsafeMutableRawPointer?, _ cancelled: Cancelled) -> Int32 {
    guard #available(macOS 26, *) else { return 0 }
    let source = language(from), target = language(to)
    // A lookup of milliseconds. Now and then the system service does not answer
    // at all, and does when it is asked again.
    for _ in 0..<3 where cancelled(context) == 0 {
        let deadline = Date(timeIntervalSinceNow: 3)
        switch wait({ cancelled(context) != 0 || Date() > deadline }, { await LanguageAvailability().status(from: source, to: target) }) {
        case .installed: return 2
        case .supported: return 1
        case nil: continue
        default: return 0
        }
    }
    return -1
}

@_cdecl("wam_translation_identify_v1")
public func identify(_ text: UnsafePointer<CChar>, _ context: UnsafeMutableRawPointer?, _ give: Text) {
    guard let language = NLLanguageRecognizer.dominantLanguage(for: String(cString: text)) else { return }
    language.rawValue.withCString { give(context, 0, $0) }
}

@_cdecl("wam_translation_translate_v1")
public func translate(_ from: UnsafePointer<CChar>, _ to: UnsafePointer<CChar>,
                      _ texts: UnsafePointer<UnsafePointer<CChar>?>, _ count: Int32,
                      _ context: UnsafeMutableRawPointer?, _ cancelled: Cancelled, _ give: Text) {
    guard #available(macOS 26, *) else { return "Translation needs macOS 26.".withCString { give(context, -1, $0) } }
    let source = language(from), target = language(to)
    let requests = (0..<Int(count)).map {
        TranslationSession.Request(sourceText: texts[$0].map { String(cString: $0) } ?? "", clientIdentifier: String($0))
    }
    nonisolated(unsafe) let batch = requests
    let answer = wait({ cancelled(context) != 0 }) { () -> Result<[TranslationSession.Response], Error> in
        nonisolated(unsafe) let session = TranslationSession(installedSource: source, target: target)
        do {
            return .success(try await withTaskCancellationHandler {
                try await session.translations(from: batch)
            } onCancel: { session.cancel() })
        } catch { return .failure(error) }
    }
    switch answer {
    case .success(let responses):
        for response in responses {
            guard let index = response.clientIdentifier.flatMap({ Int32($0) }) else { continue }
            response.targetText.withCString { give(context, index, $0) }
        }
    case .failure(let error): error.localizedDescription.withCString { give(context, -1, $0) }
    case nil: break
    }
}

@available(macOS 26, *)
private struct Question: View {
    let configuration: TranslationSession.Configuration
    let done: @MainActor () -> Void
    var body: some View {
        Color.clear.translationTask(configuration) { session in
            try? await session.prepareTranslation()
            await done()
        }
    }
}

@_cdecl("wam_translation_prepare_v1")
public func prepare(_ view: UnsafeMutableRawPointer, _ from: UnsafePointer<CChar>, _ to: UnsafePointer<CChar>,
                    _ context: UnsafeMutableRawPointer?, _ done: @escaping @convention(c) (UnsafeMutableRawPointer?) -> Void) {
    let parent = Unmanaged<NSView>.fromOpaque(view).takeUnretainedValue()
    let configuration = (language(from), language(to))
    nonisolated(unsafe) let owner = context
    guard #available(macOS 26, *) else { return done(owner) }
    MainActor.assumeIsolated {
        let host = Box<NSView>()
        host.value = NSHostingView(rootView: Question(configuration: .init(source: configuration.0, target: configuration.1)) {
            guard let shown = host.value else { return }
            host.value = nil
            shown.removeFromSuperview()
            done(owner)
        })
        // The question needs a view in the window; this one shows nothing.
        host.value!.frame = NSRect(x: 0, y: 0, width: 1, height: 1)
        parent.addSubview(host.value!)
    }
}
