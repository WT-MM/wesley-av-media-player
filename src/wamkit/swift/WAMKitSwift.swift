// WAMKitSwift: the Swift overlay over WAMKit's C ABI v1.
//
// A thin source wrapper; it adds no binary ABI. Every call is @MainActor
// (the C ABI's own thread rule). Commands are async and resolve when the
// player reports that request's terminal result, so a host never matches
// request ids to events by hand.
import AppKit
import SwiftUI
@_exported import WAMKit

// MARK: - Time

/// An exact rational media time: `value / timescale` seconds.
public struct WAMTime: Hashable, Sendable, CustomStringConvertible {
    public var value: Int64
    public var timescale: Int32

    public init(value: Int64, timescale: Int32) {
        self.value = value
        self.timescale = timescale
    }

    /// Rounds `seconds` to the nearest `1 / timescale`. Prefer the exact
    /// initializer when the rational target is known (for example a frame
    /// boundary such as 1001/30000).
    public init(seconds: Double, timescale: Int32 = 90_000) {
        self.init(value: Int64((seconds * Double(timescale)).rounded()), timescale: timescale)
    }

    public static let zero = WAMTime(value: 0, timescale: 1)

    /// Approximate seconds, for display only.
    public var seconds: Double { Double(value) / Double(timescale) }
    public var description: String { "\(value)/\(timescale)" }

    var raw: wam_time_t { wam_time_t(value: value, timescale: timescale, reserved: 0) }
    /// nil for the ABI's "unknown" time (zero timescale).
    init?(_ raw: wam_time_t) {
        guard raw.timescale > 0 else { return nil }
        self.init(value: raw.value, timescale: raw.timescale)
    }
}

// MARK: - Errors

/// Every failure the overlay reports: a synchronous rejection of a command,
/// or the asynchronous terminal result of an accepted one.
public struct WAMKitError: Error, Hashable, Sendable, CustomStringConvertible {
    public enum Kind: Hashable, Sendable {
        // Synchronous: the command was not accepted (wam_status_t).
        case invalidArgument, wrongThread, closed, backpressure, refused
        // Asynchronous: the command was accepted, then did not complete.
        case failed, superseded, cancelled
    }

    /// The stable numeric refusal code (`wam_refusal_t`). Codes the ABI does
    /// not enumerate are `.nativeDetail`; match those by `name`.
    public struct Code: RawRepresentable, Hashable, Sendable {
        public let rawValue: UInt32
        public init(rawValue: UInt32) { self.rawValue = rawValue }
        public static let none = Code(rawValue: UInt32(WAM_REASON_NONE))
        public static let unsupportedSourceScheme = Code(rawValue: UInt32(WAM_REASON_UNSUPPORTED_SOURCE_SCHEME))
        public static let sourceAccessDenied = Code(rawValue: UInt32(WAM_REASON_SOURCE_ACCESS_DENIED))
        public static let unsupportedContainer = Code(rawValue: UInt32(WAM_REASON_UNSUPPORTED_CONTAINER))
        public static let decoderStageNotBuilt = Code(rawValue: UInt32(WAM_REASON_DECODER_STAGE_NOT_BUILT))
        public static let decoderUnavailable = Code(rawValue: UInt32(WAM_REASON_DECODER_UNAVAILABLE))
        public static let presentationRequiresMacOS14 = Code(rawValue: UInt32(WAM_REASON_PRESENTATION_REQUIRES_MACOS14))
        public static let presentationUnavailable = Code(rawValue: UInt32(WAM_REASON_PRESENTATION_UNAVAILABLE))
        public static let invalidTime = Code(rawValue: UInt32(WAM_REASON_INVALID_TIME))
        public static let timeOverflow = Code(rawValue: UInt32(WAM_REASON_TIME_OVERFLOW))
        public static let seekOutOfRange = Code(rawValue: UInt32(WAM_REASON_SEEK_OUT_OF_RANGE))
        public static let seekStalled = Code(rawValue: UInt32(WAM_REASON_SEEK_STALLED))
        public static let rateUnsupported = Code(rawValue: UInt32(WAM_REASON_RATE_UNSUPPORTED))
        public static let invalidVolume = Code(rawValue: UInt32(WAM_REASON_INVALID_VOLUME))
        public static let sessionBudgetExceeded = Code(rawValue: UInt32(WAM_REASON_SESSION_BUDGET_EXCEEDED))
        public static let retirementCapacityUnavailable = Code(rawValue: UInt32(WAM_REASON_RETIREMENT_CAPACITY_UNAVAILABLE))
        public static let audioOutputUnavailable = Code(rawValue: UInt32(WAM_REASON_AUDIO_OUTPUT_UNAVAILABLE))
        public static let internalProtocolViolation = Code(rawValue: UInt32(WAM_REASON_INTERNAL_PROTOCOL_VIOLATION))
        public static let heAacSbrDecoderDelayUnproven = Code(rawValue: UInt32(WAM_REASON_HE_AAC_SBR_DECODER_DELAY_UNPROVEN))
        public static let trackUnavailable = Code(rawValue: UInt32(WAM_REASON_TRACK_UNAVAILABLE))
        public static let frameUnavailable = Code(rawValue: UInt32(WAM_REASON_FRAME_UNAVAILABLE))
        public static let networkUnavailable = Code(rawValue: UInt32(WAM_REASON_NETWORK_UNAVAILABLE))
        public static let networkTimeout = Code(rawValue: UInt32(WAM_REASON_NETWORK_TIMEOUT))
        public static let httpStatus = Code(rawValue: UInt32(WAM_REASON_HTTP_STATUS))
        public static let rangeRequestsUnsupported = Code(rawValue: UInt32(WAM_REASON_RANGE_REQUESTS_UNSUPPORTED))
        public static let resourceChanged = Code(rawValue: UInt32(WAM_REASON_RESOURCE_CHANGED))
        public static let resourceTruncated = Code(rawValue: UInt32(WAM_REASON_RESOURCE_TRUNCATED))
        public static let redirectRefused = Code(rawValue: UInt32(WAM_REASON_REDIRECT_REFUSED))
        public static let networkResponseInvalid = Code(rawValue: UInt32(WAM_REASON_NETWORK_RESPONSE_INVALID))
        public static let tlsCertificateRefused = Code(rawValue: UInt32(WAM_REASON_TLS_CERTIFICATE_REFUSED))
        public static let nativeDetail = Code(rawValue: UInt32(WAM_REASON_NATIVE_DETAIL))
    }

    public let kind: Kind
    public let code: Code
    /// The exact native symbolic reason, e.g. "HeAacSbrDecoderDelayUnproven".
    /// Empty when the failure carries no refusal (closed, backpressure,
    /// superseded, cancelled).
    public let name: String
    /// Bounded backend context; diagnostic prose, never parse it.
    public let detail: String
    /// Further named refusals from the same native failure record.
    public let relatedNames: [String]

    public var description: String {
        name.isEmpty ? "WAMKit \(kind)" : detail.isEmpty ? "WAMKit \(kind): \(name)" : "WAMKit \(kind): \(name): \(detail)"
    }

    init(kind: Kind, _ error: wam_error_t) {
        var error = error
        self.kind = kind
        code = Code(rawValue: error.code)
        name = cString(&error.name)
        detail = cString(&error.detail)
        relatedNames = withUnsafeBytes(of: &error.related_names) { bytes in
            let row = bytes.count / 8
            return (0..<Int(min(error.related_count, 8))).map { index in
                String(decoding: bytes[(index * row)..<((index + 1) * row)].prefix { $0 != 0 }, as: UTF8.self)
            }
        }
    }

    init(status: wam_status_t, _ error: wam_error_t) {
        let kind: Kind
        switch Int(status) {
        case Int(WAM_WRONG_THREAD): kind = .wrongThread
        case Int(WAM_CLOSED): kind = .closed
        case Int(WAM_BACKPRESSURE): kind = .backpressure
        case Int(WAM_REFUSED): kind = .refused
        default: kind = .invalidArgument
        }
        self.init(kind: kind, error)
    }

    static let closed = WAMKitError(kind: .closed, wam_error_t())
}

private func cString<T>(_ field: inout T) -> String {
    withUnsafeBytes(of: &field) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
}

// MARK: - Player

/// One embedded native player and its presentation view.
///
/// Threading: main actor only, like the C ABI. Commands issued from an event
/// handler run on the next main-queue turn.
///
/// Async commands complete when the player reports that request's terminal
/// result. Cancelling the awaiting Swift task does not cancel the command;
/// a newer command of the same kind supersedes it instead (thrown as
/// `.superseded`), and open/stop/close cancel outstanding seeks.
///
/// Lifetime: call `close()` before dropping the player when the host needs
/// confirmation that playback resources retired. Dropping the last reference
/// without closing releases the native player, which retires asynchronously.
@MainActor
public final class WAMKitPlayer: ObservableObject {
    public enum State: UInt32, Sendable {
        case empty, preparing, ready, playing, paused, seeking, ended, stopping, failed, closed
    }

    public struct Snapshot: Sendable, Equatable {
        public let state: State
        public let requestedPaused: Bool
        public let generation: UInt64
        /// nil until the open completes.
        public let duration: WAMTime?
        /// The first physically presented frame's exact PTS, once drawn.
        public let firstPresentationTime: WAMTime?
        /// Approximate position, for display. Updated by metrics.
        public let displaySeconds: Double
        /// The native clock's requested rate when valid.
        public let clockRate: Double?
        public let drawnFrames: UInt64
        public let audioRenderedFrames: UInt64
        /// True while a closed or replaced session still holds resources.
        public let retiring: Bool

        init(_ raw: wam_snapshot_t) {
            state = State(rawValue: raw.state) ?? .failed
            requestedPaused = raw.requested_paused != 0
            generation = raw.generation
            duration = WAMTime(raw.duration)
            firstPresentationTime = WAMTime(raw.first_pts)
            displaySeconds = raw.display_seconds
            clockRate = raw.clock_valid != 0 ? raw.clock_rate : nil
            drawnFrames = raw.drawn_frames
            audioRenderedFrames = raw.audio_rendered_frames
            retiring = raw.retiring != 0
        }
    }

    /// The exact facts of a completed accurate seek.
    public struct SeekCompletion: Sendable, Equatable {
        public let requested: WAMTime
        /// nil when the item has no audio lane.
        public let audioPresentationStart: WAMTime?
        public let decodeStart: WAMTime?
        /// The half-open covering video frame interval; nil without video.
        public let videoStart: WAMTime?
        public let videoDuration: WAMTime?
        public let generation: UInt64
    }

    public enum CloseOutcome: Sendable, Equatable {
        /// Every native resource retired.
        case completed
        /// The ten-second close deadline passed with retirement still
        /// pending; resources stay charged until a later `.closed` snapshot
        /// with `retiring == false`.
        case quarantined
    }

    public enum Event: Sendable {
        case state(Snapshot)
        case refusal(WAMKitError, Snapshot)
        case metrics(Snapshot)
        case firstFrame(WAMTime, Snapshot)
        case tracks([Track])
        case subtitle(Subtitle?)
        case network(NetworkStatus)
    }

    /// Limits for a network source. Nil fields take WAMKit's defaults (15 s
    /// idle timeout per request, 32 MiB buffered).
    public struct NetworkOptions: Sendable, Equatable {
        public var timeout: TimeInterval?
        public var maximumBufferBytes: UInt64?
        /// One credential header (name, value), e.g. ("Authorization",
        /// "Bearer …") or an API key: sent to the URL's origin only.
        public var credentialHeader: (name: String, value: String)?
        public init(timeout: TimeInterval? = nil, maximumBufferBytes: UInt64? = nil,
                    credentialHeader: (name: String, value: String)? = nil) {
            self.timeout = timeout
            self.maximumBufferBytes = maximumBufferBytes
            self.credentialHeader = credentialHeader
        }
        public static func == (lhs: Self, rhs: Self) -> Bool {
            lhs.timeout == rhs.timeout && lhs.maximumBufferBytes == rhs.maximumBufferBytes
                && lhs.credentialHeader?.name == rhs.credentialHeader?.name
                && lhs.credentialHeader?.value == rhs.credentialHeader?.value
        }
    }

    /// The current network source's state; all zero for a local file.
    public struct NetworkStatus: Sendable, Equatable {
        public let isBuffering: Bool
        public let contentLength: UInt64
        public let bufferedBytes: UInt64
        public let downloadedBytes: UInt64
        public let requests: UInt64
        public let lastHTTPStatus: Int
    }

    /// A selectable audio or subtitle track of the current item.
    public struct Track: Sendable, Hashable, Identifiable {
        public enum Kind: Sendable, Hashable { case audio, subtitle }
        public let kind: Kind
        /// The container's track identity (MP4 track_ID, Matroska TrackNumber).
        public let trackID: UInt64
        /// The open that listed it; a track of a replaced item cannot be selected.
        public let item: UInt64
        public let language: String
        public let label: String
        public let codec: String
        public let isSelected: Bool
        public let isDefault: Bool
        public let isForced: Bool
        /// A subtitle drawn as an image (PGS, VobSub) rather than text.
        public let isBitmap: Bool
        public var id: String { "\(kind)-\(item)-\(trackID)" }

        init(_ raw: wam_track_t) {
            var raw = raw
            kind = raw.kind == WAM_TRACK_AUDIO ? .audio : .subtitle
            trackID = raw.id
            item = raw.item
            language = cString(&raw.language)
            label = cString(&raw.label)
            codec = cString(&raw.codec)
            isSelected = raw.selected != 0
            isDefault = raw.default_track != 0
            isForced = raw.forced != 0
            isBitmap = raw.bitmap != 0
        }
    }

    /// What the selected subtitle track shows now.
    public struct Subtitle: @unchecked Sendable, Equatable {
        public let trackID: UInt64
        public let start: WAMTime
        public let end: WAMTime
        /// Text cues (UTF-8, lines joined by newlines).
        public let text: String?
        /// Bitmap cues, with their placement in canvas pixels.
        public let image: CGImage?
        public let frame: CGRect
        public let canvasSize: CGSize

        public static func == (lhs: Subtitle, rhs: Subtitle) -> Bool {
            lhs.trackID == rhs.trackID && lhs.start == rhs.start && lhs.end == rhs.end
                && lhs.text == rhs.text && lhs.image === rhs.image && lhs.frame == rhs.frame
        }
    }

    /// One decoded frame of a file.
    public struct FrameImage: @unchecked Sendable {
        public let image: CGImage
        /// The returned frame's presentation time, when known.
        public let actualTime: WAMTime?
        /// The frame presented at the requested time, not a preceding keyframe.
        public let isExact: Bool
        public let displaySize: CGSize
    }

    /// The latest observation. Publishes on every state, refusal, metrics and
    /// first-frame event.
    @Published public private(set) var snapshot: Snapshot
    /// The most recent refusal; cleared by the next open.
    @Published public private(set) var lastRefusal: WAMKitError?
    public var state: State { snapshot.state }
    /// The current item's tracks; complete when `open` returns.
    @Published public private(set) var tracks: [Track] = []
    /// What the selected subtitle track shows now; nil when nothing is shown.
    @Published public private(set) var subtitle: Subtitle?
    /// The network source's state, refreshed when buffering starts or stops.
    @Published public private(set) var network = NetworkStatus(isBuffering: false, contentLength: 0, bufferedBytes: 0,
                                                               downloadedBytes: 0, requests: 0, lastHTTPStatus: 0)
    public var isBuffering: Bool { network.isBuffering }
    public var audioTracks: [Track] { tracks.filter { $0.kind == .audio } }
    public var subtitleTracks: [Track] { tracks.filter { $0.kind == .subtitle } }

    /// The player's single presentation view. Place it like any NSView (or use
    /// `WAMVideoView` in SwiftUI). Removing it does not stop audio.
    public let view: WAMPresentationView

    /// Enables the coalesced 250 ms metrics sampler (position, clock, draw
    /// counts). Off by default.
    public var metricsEnabled = false {
        didSet {
            if let handle { wam_player_set_metrics_enabled(handle, metricsEnabled ? 1 : 0) }
        }
    }

    public static var abiVersion: UInt32 { wam_abi_version() }

    /// Compiled stages, fixed admission budgets and current charged sessions.
    public static func capabilities() -> wam_capabilities_t {
        var capabilities = wam_capabilities_t()
        capabilities.struct_size = UInt32(MemoryLayout<wam_capabilities_t>.size)
        wam_copy_capabilities(&capabilities)
        return capabilities
    }

    private var handle: wam_player_t?
    private let relay: Relay
    private var pending: [wam_request_id_t: CheckedContinuation<wam_event_t, Error>] = [:]
    private var subscribers: [UUID: AsyncStream<Event>.Continuation] = [:]
    private var closeTask: Task<CloseOutcome, Error>?

    /// Throws `.refused` with `presentationRequiresMacOS14` or
    /// `presentationUnavailable` when no presentation can be created.
    public init() throws {
        var raw: wam_player_t?
        var error = wam_error_t()
        let status = wam_player_create(&raw, &error)
        guard status == WAM_OK, let raw, let view = wam_player_presentation_view(raw) else {
            if let raw { wam_player_release(raw) }
            throw WAMKitError(status: status == WAM_OK ? UInt32(WAM_REFUSED) : status, error)
        }
        handle = raw
        self.view = Unmanaged<WAMPresentationView>.fromOpaque(view).takeUnretainedValue()
        var initial = wam_snapshot_t()
        initial.struct_size = UInt32(MemoryLayout<wam_snapshot_t>.size)
        wam_player_copy_snapshot(raw, &initial)
        snapshot = Snapshot(initial)
        relay = Relay()
        relay.player = self
        // The callback context is the relay, not self: it is released only
        // after the native handle, so a late callback never sees a freed
        // player (its weak reference is then nil).
        wam_player_observe(raw, { context, event in
            guard let context, let event else { return }
            let raw = event.pointee
            MainActor.assumeIsolated {
                Unmanaged<Relay>.fromOpaque(context).takeUnretainedValue().player?.receive(raw)
            }
        }, Unmanaged.passRetained(relay).toOpaque())
    }

    isolated deinit {
        for subscriber in subscribers.values { subscriber.finish() }
        if let handle { wam_player_release(handle) }
        Unmanaged.passUnretained(relay).release()
    }

    // MARK: Commands

    /// Opens a local file URL, or a progressive http(s) URL (MP4,
    /// Matroska/WebM, MPEG-TS) read with Range requests. Completes when the
    /// item is prepared (state `.ready`, `.paused` or `.playing`); throws
    /// `.failed` with the native or network refusal when it cannot be played,
    /// or `.superseded` when another open replaced it. For a file, the host
    /// keeps any security-scoped access alive until the item is stopped,
    /// replaced or the player closed.
    public func open(_ url: URL, at position: WAMTime = .zero, paused: Bool = true,
                     network options: NetworkOptions = NetworkOptions()) async throws {
        if let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" {
            var raw = wam_network_options_t()
            raw.struct_size = UInt32(MemoryLayout<wam_network_options_t>.size)
            raw.timeout_ms = options.timeout.map { UInt32(min(max($0, 0.001), 3600) * 1000) } ?? 0
            raw.maximum_buffer_bytes = options.maximumBufferBytes ?? 0
            let header = options.credentialHeader.map { "\($0.name): \($0.value)" } ?? ""
            _ = try await submit { request, error in
                header.withCString { headerText in
                    raw.credential_header = header.isEmpty ? nil : headerText
                    return url.absoluteString.withCString {
                        wam_player_open_url(handle, $0, position.raw, paused ? 1 : 0, &raw, request, error)
                    }
                }
            }
            return
        }
        _ = try await submit { request, error in
            url.isFileURL
                ? url.withUnsafeFileSystemRepresentation {
                    wam_player_open_file(handle, $0, position.raw, paused ? 1 : 0, request, error)
                }
                : wam_player_open_file(handle, nil, position.raw, paused ? 1 : 0, request, error)
        }
    }

    public func play() async throws { try await setPaused(false) }
    public func pause() async throws { try await setPaused(true) }

    /// Completes once the native session applied the run state.
    public func setPaused(_ paused: Bool) async throws {
        _ = try await submit { wam_player_set_paused(handle, paused ? 1 : 0, $0, $1) }
    }

    /// Accurate seek to an exact rational target, strictly before the
    /// presentable end.
    @discardableResult
    public func seek(to target: WAMTime) async throws -> SeekCompletion {
        let event = try await submit { wam_player_seek(handle, target.raw, $0, $1) }
        return SeekCompletion(
            requested: WAMTime(event.requested_target) ?? target,
            audioPresentationStart: event.audio_absent != 0 ? nil : WAMTime(event.audio_presentation_start),
            decodeStart: WAMTime(event.decode_start),
            videoStart: event.video_absent != 0 ? nil : WAMTime(event.video_start),
            videoDuration: event.video_absent != 0 ? nil : WAMTime(event.video_duration),
            generation: event.snapshot.generation)
    }

    /// Linear gain 0...4. Persists across opens.
    public func setVolume(_ gain: Float) async throws {
        _ = try await submit { wam_player_set_volume(handle, gain, $0, $1) }
    }

    public func setMuted(_ muted: Bool) async throws {
        _ = try await submit { wam_player_set_muted(handle, muted ? 1 : 0, $0, $1) }
    }

    /// Requests `rate` (0.25...4), quantized to the native 1/64 grid, and
    /// returns the quantized rate that was requested natively.
    @discardableResult
    public func setRate(_ rate: Double, preservesPitch: Bool = true) async throws -> Double {
        let scaled = (rate * 64).rounded()
        // Out-of-range values become 0, which the ABI rejects as RateUnsupported.
        let units = scaled.isFinite && scaled >= 0 && scaled <= 4096 ? UInt32(scaled) : 0
        _ = try await submit { wam_player_set_rate(handle, units, preservesPitch ? 1 : 0, $0, $1) }
        return Double(units) / 64
    }

    /// Selects an audio track (reopening the item at the current position) or
    /// a subtitle track (loading its cues; they then arrive as `subtitle`).
    /// Throws `.failed` with `trackUnavailable` for a stale or unplayable track.
    public func select(_ track: Track) async throws {
        _ = try await submit { wam_player_select_track(handle, track.kind == .audio ? UInt32(WAM_TRACK_AUDIO) : UInt32(WAM_TRACK_SUBTITLE), track.item, track.trackID, $0, $1) }
    }

    /// Returns the audio to the container's default track.
    public func selectDefaultAudio() async throws {
        let item = tracks.first?.item ?? 0
        _ = try await submit { wam_player_select_track(handle, UInt32(WAM_TRACK_AUDIO), item, 0, $0, $1) }
    }

    public func turnOffSubtitles() async throws {
        let item = tracks.first?.item ?? 0
        _ = try await submit { wam_player_select_track(handle, UInt32(WAM_TRACK_SUBTITLE), item, 0, $0, $1) }
    }

    /// Decodes the frame of a local file (or progressive http(s) file, read
    /// through the same validated Range reader as playback) presented at `time`, off the main
    /// actor. `keyframeOnly` returns the keyframe at or before `time` instead,
    /// which skips decoding forward (faster, for coarse thumbnails).
    public nonisolated static func frameImage(of url: URL, at time: WAMTime,
                                              keyframeOnly: Bool = false) async throws -> FrameImage {
        try await Task.detached(priority: .userInitiated) {
            let flags = keyframeOnly ? UInt32(WAM_FRAME_KEYFRAME) : 0
            var image: UnsafeMutableRawPointer?
            var info = wam_frame_info_t()
            info.struct_size = UInt32(MemoryLayout<wam_frame_info_t>.size)
            var error = wam_error_t()
            let network = ["http", "https"].contains(url.scheme?.lowercased() ?? "")
            let status = url.isFileURL
                ? url.withUnsafeFileSystemRepresentation { wam_copy_frame_image($0, time.raw, flags, &image, &info, &error) }
                : network ? url.absoluteString.withCString { wam_copy_frame_image($0, time.raw, flags, &image, &info, &error) }
                : wam_copy_frame_image(nil, time.raw, flags, &image, &info, &error)
            guard status == WAM_OK, let image else { throw WAMKitError(status: status, error) }
            return FrameImage(image: Unmanaged<CGImage>.fromOpaque(image).takeRetainedValue(),
                              actualTime: WAMTime(info.actual), isExact: info.exact != 0,
                              displaySize: CGSize(width: info.display_width, height: info.display_height))
        }.value
    }

    /// Stops and returns to `.empty`; the player stays reusable.
    public func stop() async throws {
        _ = try await submit { wam_player_stop(handle, $0, $1) }
    }

    /// Permanently closes the player. Every later command throws `.closed`.
    /// Calling it again returns the first close's outcome.
    @discardableResult
    public func close() async throws -> CloseOutcome {
        if let closeTask { return try await closeTask.value }
        let task = Task { @MainActor in
            let event = try await self.submit { wam_player_close(self.handle, $0, $1) }
            return event.result == WAM_QUARANTINED ? CloseOutcome.quarantined : .completed
        }
        closeTask = task
        do { return try await task.value } catch {
            // A close that was never accepted (e.g. backpressure) may be retried.
            if let error = error as? WAMKitError, ![.failed, .superseded, .cancelled].contains(error.kind) { closeTask = nil }
            throw error
        }
    }

    /// A new ordered stream of every later event. It finishes when the player
    /// has fully closed and retired, or is deallocated.
    public func events() -> AsyncStream<Event> {
        let (stream, continuation) = AsyncStream.makeStream(of: Event.self, bufferingPolicy: .bufferingNewest(256))
        let id = UUID()
        subscribers[id] = continuation
        continuation.onTermination = { [weak self] _ in
            Task { @MainActor in self?.subscribers[id] = nil }
        }
        return stream
    }

    /// Suspends until `predicate(snapshot)` holds, checking now and after
    /// every event. Throws `.closed` if the player fully closes first.
    public func wait(until predicate: (Snapshot) -> Bool) async throws {
        if predicate(snapshot) { return }
        for await _ in events() where predicate(snapshot) { return }
        if !predicate(snapshot) { throw WAMKitError.closed }
    }

    // MARK: Delivery

    private func submit(_ command: (wam_player_t?, UnsafeMutablePointer<wam_request_id_t>,
                                    UnsafeMutablePointer<wam_error_t>) -> wam_status_t) async throws -> wam_event_t {
        guard let handle else { throw WAMKitError.closed }
        var request: wam_request_id_t = 0
        var error = wam_error_t()
        let status = command(handle, &request, &error)
        guard status == WAM_OK else { throw WAMKitError(status: status, error) }
        // The terminal result is delivered on a later main-queue turn, so the
        // continuation is registered before it can arrive.
        return try await withCheckedThrowingContinuation(isolation: MainActor.shared) { pending[request] = $0 }
    }

    private func submit(_ command: (UnsafeMutablePointer<wam_request_id_t>,
                                    UnsafeMutablePointer<wam_error_t>) -> wam_status_t) async throws -> wam_event_t {
        try await submit { _, request, error in command(request, error) }
    }

    private func copyNetwork() -> NetworkStatus {
        var raw = wam_network_status_t()
        raw.struct_size = UInt32(MemoryLayout<wam_network_status_t>.size)
        if let handle { wam_player_copy_network_status(handle, &raw) }
        return NetworkStatus(isBuffering: raw.buffering != 0, contentLength: raw.content_length,
                             bufferedBytes: raw.buffered_bytes, downloadedBytes: raw.downloaded_bytes,
                             requests: raw.requests, lastHTTPStatus: Int(raw.last_http_status))
    }

    private func copyTracks() -> [Track] {
        guard let handle else { return [] }
        var count: UInt32 = 0
        wam_player_copy_tracks(handle, nil, 0, &count)
        var raw = [wam_track_t](repeating: wam_track_t(), count: Int(count))
        wam_player_copy_tracks(handle, &raw, count, &count)
        return raw.prefix(Int(count)).map(Track.init)
    }

    private func copySubtitle() -> Subtitle? {
        guard let handle else { return nil }
        var raw = wam_subtitle_t()
        raw.struct_size = UInt32(MemoryLayout<wam_subtitle_t>.size)
        guard wam_player_copy_subtitle(handle, &raw) == WAM_OK, raw.visible != 0 else { return nil }
        var image: CGImage?
        if raw.bitmap != 0, raw.width > 0, raw.height > 0 {
            var pixels = [UInt32](repeating: 0, count: Int(raw.width) * Int(raw.height))
            if wam_player_copy_subtitle_bitmap(handle, &pixels, pixels.count) == WAM_OK,
               let provider = CGDataProvider(data: Data(bytes: pixels, count: pixels.count * 4) as CFData) {
                image = CGImage(width: Int(raw.width), height: Int(raw.height), bitsPerComponent: 8, bitsPerPixel: 32,
                                bytesPerRow: Int(raw.width) * 4, space: CGColorSpaceCreateDeviceRGB(),
                                bitmapInfo: CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.first.rawValue),
                                provider: provider, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
            }
        }
        return Subtitle(trackID: raw.track, start: WAMTime(raw.start) ?? .zero, end: WAMTime(raw.end) ?? .zero,
                        text: raw.bitmap == 0 ? cString(&raw.text) : nil, image: image,
                        frame: CGRect(x: Int(raw.x), y: Int(raw.y), width: Int(raw.width), height: Int(raw.height)),
                        canvasSize: CGSize(width: Int(raw.canvas_width), height: Int(raw.canvas_height)))
    }

    fileprivate func receive(_ event: wam_event_t) {
        let current = Snapshot(event.snapshot)
        snapshot = current
        let published: Event?
        switch Int(event.kind) {
        case Int(WAM_EVENT_STATE):
            if current.state == .preparing { lastRefusal = nil }
            published = .state(current)
        case Int(WAM_EVENT_REFUSAL):
            let refusal = WAMKitError(kind: .failed, event.error)
            lastRefusal = refusal
            published = .refusal(refusal, current)
        case Int(WAM_EVENT_METRICS): published = .metrics(current)
        case Int(WAM_EVENT_FIRST_FRAME):
            published = current.firstPresentationTime.map { .firstFrame($0, current) }
        case Int(WAM_EVENT_TRACKS):
            tracks = copyTracks()
            published = .tracks(tracks)
        case Int(WAM_EVENT_SUBTITLE):
            subtitle = copySubtitle()
            published = .subtitle(subtitle)
        case Int(WAM_EVENT_NETWORK):
            network = copyNetwork()
            published = .network(network)
        case Int(WAM_EVENT_RESULT):
            published = nil
            if let continuation = pending.removeValue(forKey: event.request_id) {
                switch Int(event.result) {
                case Int(WAM_COMPLETED), Int(WAM_QUARANTINED): continuation.resume(returning: event)
                case Int(WAM_SUPERSEDED): continuation.resume(throwing: WAMKitError(kind: .superseded, wam_error_t()))
                case Int(WAM_CANCELLED): continuation.resume(throwing: WAMKitError(kind: .cancelled, wam_error_t()))
                default: continuation.resume(throwing: WAMKitError(kind: .failed, event.error))
                }
            }
        default: published = nil // Unknown future kinds are ignored.
        }
        if let published { for subscriber in subscribers.values { subscriber.yield(published) } }
        if current.state == .closed && !current.retiring {
            for subscriber in subscribers.values { subscriber.finish() }
            subscribers.removeAll()
        }
    }
}

/// The callback context. Holds the player weakly so the C callback never
/// retains it and never reaches it after deallocation.
private final class Relay {
    weak var player: WAMKitPlayer?
}

// MARK: - SwiftUI

/// Embeds a player's presentation view in SwiftUI. The view is reparented
/// into whichever `WAMVideoView` was updated last; show one per player.
public struct WAMVideoView: NSViewRepresentable {
    public let player: WAMKitPlayer
    public init(player: WAMKitPlayer) { self.player = player }

    public func makeNSView(context: Context) -> NSView {
        let container = NSView()
        updateNSView(container, context: context)
        return container
    }

    public func updateNSView(_ container: NSView, context: Context) {
        let video = player.view
        guard video.superview !== container else { return }
        container.subviews.forEach { $0.removeFromSuperview() }
        video.removeFromSuperview()
        video.frame = container.bounds
        video.autoresizingMask = [.width, .height]
        container.addSubview(video)
    }

    public static func dismantleNSView(_ container: NSView, coordinator: ()) {
        container.subviews.forEach { $0.removeFromSuperview() }
    }
}
