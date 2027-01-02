pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Window

ApplicationWindow {
    id: root

    // `player` is supplied as a QML context property by the application host.
    readonly property var controller: player
    // This window's play queue (src/qt/play_queue_controller.hpp), also a
    // context property.
    readonly property var queue: playQueue
    // Every command this window offers; see PlayerActions.qml.
    readonly property PlayerActions actions: PlayerActions { window: root }

    // The test seam's way in (src/qt/test_seams.cpp): false for an unknown or
    // disabled command.
    function triggerAction(name) {
        const command = root.actions[name];
        return command !== undefined && command !== null && command.trigger !== undefined && command.trigger();
    }
    // The one derivation every window (and Preferences) shares.
    readonly property bool darkAppearance: appHost.darkAppearance
    // The Quick Edit sheet: "closed", "open", or "cropping" (the crop
    // overlay is up). Crop mode is per WINDOW and reachable only from the
    // open sheet, so it cannot outlive it: the overlay up with its own
    // controls gone would be a dead end. The rectangle itself lives on the
    // controller (also per window) and is reset there on every media change.
    property string editorState: "closed"
    readonly property bool quickEditOpen: editorState !== "closed"
    readonly property bool cropMode: editorState === "cropping"
    // 0 = free; otherwise the locked width/height ratio in displayed pixels.
    property real cropAspect: 0

    function setCropMode(enabled) {
        const next = enabled ? "cropping" : "open";
        if (!root.quickEditOpen || root.editorState === next)
            return;
        root.editorState = next;
        // Entering crop mode on an untouched frame would show a rectangle
        // exactly on the frame edge, with every handle half outside the
        // window and nothing to grab. Open at an inset instead, so the
        // gesture is immediately available -- and inset only, never a
        // different shape, so the starting rectangle still says "the whole
        // picture, roughly".
        if (enabled && !root.controller.cropActive)
            root.controller.setCrop(root.startingCrop.x, root.startingCrop.y, root.startingCrop.width, root.startingCrop.height);
    }
    readonly property rect startingCrop: Qt.rect(0.1, 0.1, 0.8, 0.8)
    // Left as it was put there, that rectangle is not a choice: however crop
    // mode ends, take it away again, or the export loses every edge.
    onCropModeChanged: {
        const crop = root.controller;
        if (!cropMode && [crop.cropX - startingCrop.x, crop.cropY - startingCrop.y, crop.cropWidth - startingCrop.width, crop.cropHeight - startingCrop.height].every(difference => Math.abs(difference) < 1e-6))
            crop.resetCrop();
    }
    property bool quickEditInstantiated: false
    readonly property real quickEditWidth: Math.min(340, root.width - 24)
    // Too narrow for the transport beside Quick Edit: the sheet carries one.
    readonly property bool quickEditCarriesTransport: quickEditOpen && width < 760
    readonly property real quickEditRightMargin: Math.max(16, SafeArea.margins.right + 16)
    // What open panels cover at each side, where enough of the picture is left
    // between them: subtitles and readouts are centred in that. Otherwise 0, and
    // the panels cover them.
    readonly property real leftPanelWidth: mediaInfoPanel.shown ? mediaInfoPanel.width + mediaInfoPanel.anchors.leftMargin : 0
    readonly property real rightPanelWidth: quickEditOpen ? quickEditWidth + quickEditRightMargin
        : queuePanel.shown ? queuePanel.width + queuePanel.anchors.rightMargin : 0
    readonly property bool roomBetweenPanels: width - leftPanelWidth - rightPanelWidth >= 280
    readonly property real coveredLeft: roomBetweenPanels ? leftPanelWidth : 0
    readonly property real coveredRight: roomBetweenPanels ? rightPanelWidth : 0
    // The chrome (titlebar band, floating transport, traffic lights) is in
    // exactly one of these states, and only setChromeState changes it:
    //   "empty"     no media: always shown, never fades
    //   "held"      a transport interaction holds it up
    //   "pinned"    the pointer is in the titlebar band (see titlebarBand
    //               below), so nothing fades out from under a cursor on its
    //               way to the close button; fadeTimer re-checks
    //   "countdown" shown; fadeTimer runs to the idle hide
    //   "hidden"
    property string chromeState: "empty"
    readonly property bool controlsRevealed: chromeState !== "hidden"
    readonly property bool titlebarPinned: chromeState === "pinned"
    // The chrome appears and disappears with no animation when the pointer
    // is not on the window at all (a window that has just gone inactive, or
    // one the pointer left) -- fading in chrome nobody is pointing at reads
    // as a glitch. FloatingControls takes the same flag as `instantHide`, so
    // the band, the floating transport and the native traffic lights all
    // move on one schedule.
    readonly property bool chromeInstantHide: !root.active
        || (!stageHover.hovered && !root.titlebarPinned)
    // "Fill Screen (Padded)" (View menu, Cmd-Shift-F): this window has been
    // blown up to its screen's whole visible frame and the video is
    // letterboxed/pillarboxed inside it with black bars. Per window, and
    // deliberately not persisted -- it is a way of looking at THIS window
    // right now, not a preference.
    //
    // The bars themselves are free: on the layer-presentation route the
    // AVSampleBufferDisplayLayer is already AVLayerVideoGravityResizeAspect
    // over a black layer background (see
    // src/platform/macos/native_layer_host_view.mm), and mpv paints its own. So
    // nothing is drawn for this mode that was not already being drawn, and a
    // padded window with its chrome hidden costs exactly what an unpadded one
    // does. The mode itself lives on the chrome bridge, which changes it only
    // when the frame change was really issued.
    readonly property bool fillScreenPadded: root.windowChrome ? root.windowChrome.fillScreenPadded : false

    // --- Vivid boost and Theater dim -------------------------------------
    //
    // Two independent viewing modes, both per window and both deliberately
    // NOT persisted, for the same reason Fill Screen (Padded) is not: they
    // are a way of looking at this window right now.
    //
    // They are separate toggles rather than one combined "Theater Mode"
    // because they answer different questions and are useful apart. Vivid is
    // about the picture (brighter than the desktop can go); Theater is about
    // everything that is not the picture (darker). A room with the blinds
    // already drawn wants Vivid alone; a laptop on a bright desk wants
    // Theater alone; a film at night wants both.
    property bool vividEnabled: false
    property bool theaterDimEnabled: false
    function returnFocus(item) {
        (item && item.enabled && item.visible ? item : stage).forceActiveFocus(Qt.PopupFocusReason);
    }
    // The picture has the keys whenever no control does. A control disabled
    // while it has focus (in the transport, once a scrub or an app switch is
    // followed by the fade) leaves focus on the window's root item, the one
    // with no parent, where no stage key is heard. Checked a turn later: a
    // bar enabled again as the window comes back gets its own focus back.
    onActiveFocusItemChanged: Qt.callLater(root.reclaimFocus)
    function reclaimFocus() {
        if (root.activeFocusItem && !root.activeFocusItem.parent)
            stage.forceActiveFocus(Qt.OtherFocusReason);
    }

    // Return focus to the control that opened this panel, including when
    // another panel was already open.
    property Item mediaInfoReturnItem: null
    property bool mediaInfoOpen: false
    function toggleMediaInfo() {
        if (root.mediaInfoOpen)
            root.closeMediaInfo();
        else {
            root.mediaInfoReturnItem = root.activeFocusItem;
            root.mediaInfoOpen = true;
        }
    }
    function closeMediaInfo() {
        root.mediaInfoOpen = false;
        root.returnFocus(root.mediaInfoReturnItem);
        root.mediaInfoReturnItem = null;
    }
    // The queue panel (QueuePanel.qml), per window. It gives way to Quick
    // Edit, which owns the same side of the window.
    property Item queuePanelReturnItem: null
    property bool queuePanelOpen: false
    function toggleQueuePanel() {
        if (root.queuePanelOpen)
            root.closeQueuePanel();
        else {
            root.queuePanelReturnItem = root.activeFocusItem;
            root.queuePanelOpen = true;
        }
    }
    function closeQueuePanel() {
        root.queuePanelOpen = false;
        root.returnFocus(root.queuePanelReturnItem);
        root.queuePanelReturnItem = null;
    }
    // The floating level is suspended while this window is full screen.
    property bool floatOnTop: false
    function toggleFloatOnTop() {
        root.floatOnTop = !root.floatOnTop;
        root.applyFloatOnTop();
    }
    function applyFloatOnTop() {
        if (root.windowChrome)
            root.windowChrome.setFloatOnTop(root.floatOnTop && root.visibility !== Window.FullScreen);
    }
    // Stated by the engine that demuxed the file (PlayerController::videoHdr).
    // HDR material already occupies the display's extended range, so the
    // boost is gated off for it rather than silently doing nothing: the
    // control reads as unavailable and says why.
    readonly property bool sourceIsHdr: root.controller ? root.controller.videoHdr : false
    readonly property bool vividAvailable: !root.sourceIsHdr
    readonly property bool vividActive: root.vividEnabled && root.vividAvailable
    // A fixed factor rather than a slider, stated as a choice: the applied
    // boost is clamped to the display's LIVE EDR headroom, which moves with
    // screen brightness and ambient light, so a user-set number would not
    // name a fixed amount of brightness anyway. 1.6x is a clear lift on an
    // XDR panel without pushing ordinary highlights into the clamp.
    readonly property real vividBoostFactor: 1.6
    // The boost the display actually took after that clamp, reported back by
    // the chrome bridge so the tooltip shows the real number.
    property real vividBoostApplied: 1
    // 70% black. Enough to take a bright desktop out of peripheral vision,
    // short of the total blackout that makes the surrounding windows
    // unfindable when the mode is switched off.
    readonly property real theaterDimOpacity: 0.7

    property bool transportUserPositioned: false
    property point transportPosition: Qt.point(0, 0)
    property Item dialogFocusReturnItem: null
    // Transient toast state for informational playback notices (fallback
    // continuation, native seeking unavailable). Deliberately not a native
    // or modal surface -- see NoticeToast.qml and showNotice() below.
    property string noticeText: ""
    // {text, run} for the notice's button, or null.
    property var noticeAction: null
    readonly property var noticeActions: ({
        startOver: { text: "Start Over", run: () => root.actions.seekToStart.trigger() },
        chooseSubtitle: { text: "Choose Another…", run: () => root.actions.loadSubtitles.trigger() },
        showScreenshot: revealInFinderSupported && root.windowChrome
            ? { text: "Show in Finder", run: () => root.windowChrome.revealInFinder(root.controller.lastScreenshot()) } : null
    })
    property bool noticeVisible: false
    // The window's real AppKit titlebar height, read from the NSWindow once
    // (32pt on macOS 26, 28pt before it) instead of assumed. 0 until the
    // native window exists; Qt's own safe-area inset stands in until then.
    property real nativeTitlebarHeight: 0
    readonly property real titlebarInteractionHeight: visibility === Window.FullScreen
        ? 0
        : (nativeTitlebarHeight > 0 ? nativeTitlebarHeight : SafeArea.margins.top)
    // The current video's displayed size, or (0, 0) for audio-only media.
    // Drives the native window's aspect-ratio lock, its aspect snap, its
    // double-click "Actual Size" and its fit-to-screen zoom.
    //
    // The size is PlayerController's (videoDisplaySize), stated by the engine
    // that demuxed the file. While a new open is still loading, the previous
    // video's size is held: dropping to (0, 0) for those few milliseconds
    // would take effectiveMinimumHeight back to 360 and visibly grow a short
    // cinemascope window before the new size snapped it back.
    readonly property size videoNaturalSize:
        (root.backendNaturalSize.width > 0 && root.backendNaturalSize.height > 0)
            ? root.backendNaturalSize
        : (root.controller && root.controller.loading) ? root.heldNaturalSize
        : Qt.size(0, 0)
    // Guarded for the window before `controller` exists, which QML does reach
    // during component construction.
    readonly property size backendNaturalSize: root.controller
        ? Qt.size(root.controller.videoDisplaySize.width, root.controller.videoDisplaySize.height)
        : Qt.size(0, 0)
    property size heldNaturalSize: Qt.size(0, 0)
    onBackendNaturalSizeChanged: {
        if (root.backendNaturalSize.width > 0 && root.backendNaturalSize.height > 0)
            root.heldNaturalSize = root.backendNaturalSize;
        root.snapToSourceAspectOnce();
    }
    // Whether the title band shows its reveal-in-Finder caret: only for media
    // Finder could actually show, which means a local file. `controller.source`
    // is always a fully-formed URL by the time QML sees it (PlayerController's
    // displayUrlForSource resolves bare paths to file: URLs before committing
    // them), so the scheme is the whole test -- a stream, and no media at all,
    // have no folder to reveal. The matching "and it is still on disk" half of
    // the test lives in MacWindowChrome::revealInFinder, deliberately not here:
    // it is a filesystem hit, and no binding would be re-evaluated if the file
    // were deleted mid-playback anyway.
    readonly property bool titleRevealable: revealInFinderSupported
        && controller.hasMedia
        && String(controller.source).startsWith("file:")
    // The source whose aspect ratio the window has already been snapped to,
    // so a re-open of the same file cannot resize the window a second time
    // (see onVideoNaturalSizeChanged).
    property url snappedSource: ""
    // True when the process was launched by the benchmark harness.
    readonly property bool benchmarkModeActive: root.windowChrome ? root.windowChrome.benchmarkMode : false
    // "window hugs the video" (QuickTime-style floating, no letterbox bars)
    // is only actually in effect windowed, with media loaded whose aspect is
    // known, and never under the benchmark harness -- which owns window
    // geometry outright and rejects any bounds change it did not make
    // itself. onWindowHugsVideoActiveChanged (below) is what schedules the
    // continuous re-snap, so every one of those gates has to live in this
    // single computed property rather than be re-checked ad hoc.
    readonly property bool windowHugsVideoActive: appSettings.windowHugsVideo
        && !root.benchmarkModeActive
        && root.controller.hasMedia
        && root.visibility !== Window.FullScreen
        // Padded fill is the explicit opposite of hugging: the user asked for
        // a screen-sized window with bars. It therefore overrides the setting
        // for as long as it is on, for THIS window only, and unticking is not
        // required (nor is the setting touched -- turning padding off hands
        // the window straight back to whatever hugging was already doing).
        && !root.fillScreenPadded
        && root.videoNaturalSize.width > 0
        && root.videoNaturalSize.height > 0
    // The default 360pt minimum height letterboxes a wide (e.g. cinemascope)
    // video pinned at minimumWidth: the window cannot shrink its height
    // below 360 even though the video itself needs less at that width. While
    // hugging is active, relax the floor to whatever height keeps the
    // minimum-width corner on-aspect, but never raise it above 360 -- a
    // portrait video's derived height is already well above 360, so the
    // ordinary floor stays put and does no harm there.
    readonly property real effectiveMinimumHeight: {
        if (!root.windowHugsVideoActive)
            return 360;
        const derived = root.minimumWidth / (root.videoNaturalSize.width / root.videoNaturalSize.height);
        return derived < 360 ? derived : 360;
    }
    readonly property bool nativeDialogVisible:
        (mediaDialogLoader.item && mediaDialogLoader.item.visible)
        || (exportDialogLoader.item && exportDialogLoader.item.visible)
        || (captionDialogLoader.item && captionDialogLoader.item.visible)
        || (subtitleDialogLoader.item && subtitleDialogLoader.item.visible)
        || (errorDialogLoader.item && errorDialogLoader.item.visible)
        || (jobDialogLoader.item && jobDialogLoader.item.visible)

    visible: true
    width: 1180
    height: 720
    minimumWidth: 560
    minimumHeight: root.effectiveMinimumHeight
    title: controller.hasMedia && controller.mediaTitle.length > 0 ? controller.mediaTitle + " — WAM" : "WAM"
    color: "transparent"

    // Inherited by Qt's own controls: the small menus and the dialogs.
    font: controlText.font
    AppText {
        id: controlText
        visible: false
        shown: true
    }

    // Native titlebar and window controls remain native. Content paints beneath them.
    // Qt ignores these hints on platforms that do not implement an expanded client area.
    flags: Qt.Window | Qt.WindowTitleHint | Qt.WindowSystemMenuHint | Qt.WindowMinMaxButtonsHint | Qt.WindowCloseButtonHint | Qt.ExpandedClientAreaHint | Qt.NoTitleBarBackgroundHint

    function clampTransportX(candidate) {
        const left = Math.max(12, SafeArea.margins.left + 10);
        const right = Math.max(left, stage.width - SafeArea.margins.right - transport.width - 12);
        return Math.max(left, Math.min(right, candidate));
    }

    function clampTransportY(candidate) {
        const top = Math.max(12, SafeArea.margins.top + 10);
        const bottom = Math.max(top, stage.height - SafeArea.margins.bottom - transport.height - 12);
        return Math.max(top, Math.min(bottom, candidate));
    }

    function defaultTransportX() {
        const editorOffset = quickEditOpen && !transport.suppressed
            ? -(quickEditWidth + quickEditRightMargin) / 2
            : 0;
        return clampTransportX((stage.width - transport.width) / 2 + editorOffset);
    }

    function defaultTransportY() {
        return clampTransportY(stage.height - Math.max(12, SafeArea.margins.bottom + 10) - transport.height);
    }

    function moveTransportTo(candidateX, candidateY) {
        transportUserPositioned = true;
        transportPosition = Qt.point(clampTransportX(candidateX), clampTransportY(candidateY));
    }

    // Where the pointer physically is, which is not something the QML scene
    // can answer for the titlebar band on its own: the traffic lights are
    // AppKit views stacked above the scene, so Qt reports a hover *exit* the
    // instant the cursor touches one -- exactly when the chrome has to stay
    // up. MacWindowChrome::pointerInTitlebarBand reads the real pointer
    // position from AppKit instead (src/qt/macos_window_chrome.mm).
    function pointerInTitlebar() {
        if (visibility === Window.FullScreen)
            return false;
        if (!root.windowChrome)
            return titlebarHover.hovered;
        return root.windowChrome.pointerInTitlebarBand();
    }

    // The one transition function: also owns fadeTimer, which runs exactly in
    // the two states that end in a re-check.
    function setChromeState(next) {
        chromeState = controller.hasMedia ? next : "empty";
        if (chromeState === "countdown" || chromeState === "pinned")
            fadeTimer.restart();
        else
            fadeTimer.stop();
    }

    // With media loaded, the chrome belongs to the pointer: it shows while
    // the pointer is on this window (video surface or titlebar band) and
    // stays hidden otherwise, so background playback and property changes
    // cannot flash it onto an idle screen.
    // ---------------------------------------------------------------------
    // Subtitles for assistive technology.
    //
    // Each new line is spoken (a polite announcement) while an assistive
    // client is running and Preferences > Speak subtitles is on. A seek or
    // scrub lands on cues the listener did not watch arrive, so the first
    // line after any jump -- media time moving more than a second away from
    // wall time -- is skipped rather than read out, and so is every line
    // passed over during a scrub.
    readonly property bool speakingSubtitles: appHost.accessibilityActive && appSettings.speakSubtitles
    property real cueMediaTime: -1
    property real cueWallTime: 0

    function speakSubtitleLine() {
        const text = root.controller.subtitleText;
        const media = root.controller.position;
        const wall = Date.now() / 1000;
        const expected = root.cueMediaTime + (wall - root.cueWallTime) * (root.controller.playing ? root.controller.rate : 0);
        const jumped = root.cueMediaTime < 0 || Math.abs(media - expected) > 1;
        root.cueMediaTime = media;
        root.cueWallTime = wall;
        if (text.length === 0 || jumped || !root.controller.playing)
            return;
        subtitleText.Accessible.announce(text);
    }

    Connections {
        target: root.controller
        enabled: root.speakingSubtitles
        function onSubtitleTextChanged() {
            root.speakSubtitleLine();
        }
    }

    // "Prefer closed captions and SDH" (Accessibility > Captions): the
    // controller's default-track policy reads it (PlayerController).
    Binding {
        target: root.controller
        property: "preferAccessibleCaptions"
        value: appHost.captionAppearance.alwaysOn === true
    }

    Connections {
        target: root.controller
        function onSourceChanged() {
            root.cueMediaTime = -1;
        }
    }

    // Keyboard focus on the titlebar's Show in Finder holds the chrome the
    // way focus inside the transport does. A function, not a property: the
    // change handlers that ask must not read a binding not yet re-evaluated.
    function chromeHeld() {
        return transport.interactionActive || revealCaret.activeFocus;
    }

    function revealInFinder() {
        revealCaret.reveal();
    }

    function revealControls() {
        if (root.chromeHeld())
            setChromeState("held");
        else if (!root.active)
            setChromeState("hidden");
        else if (stageHover.hovered)
            setChromeState("countdown");
        else
            // Window activation comes through here, and the pointer can
            // already be resting in the band with no hover event to
            // announce it -- ask AppKit rather than assume it is not.
            setChromeState(pointerInTitlebar() ? "pinned" : "hidden");
    }

    // revealControls() for a gesture that IS the pointer being on this window.
    // The ordinary path asks "is the pointer actually here?" and refuses
    // otherwise, because property changes and background playback must not
    // flash chrome onto an idle screen. A wheel event answers that question by
    // existing -- it is delivered to the window under the cursor -- so this
    // variant skips the gate and still re-arms the idle fade rather than
    // pinning the chrome up.
    function revealControlsForPointerGesture() {
        setChromeState(transport.interactionActive ? "held" : "countdown");
    }

    // The idle timeout and a hover exit. Either is the moment the pointer's
    // real position decides something, so ask for it rather than trusting
    // the last hover event: a cursor parked in the band (over the close
    // button, say) keeps the whole chrome up -- a hover exit that lands
    // there is the pointer crossing from the QML scene onto the native strip
    // above it, not leaving -- and the timer then re-checks rather than pins.
    function hideControls() {
        if (root.chromeHeld())
            setChromeState("held");
        else
            setChromeState(root.active && pointerInTitlebar() ? "pinned" : "hidden");
    }

    function transportInteractionChanged() {
        if (root.chromeHeld())
            setChromeState("held");
        else
            revealControls();
    }

    // The empty player's own click, and the drag-and-drop-equivalent gesture:
    // whatever is chosen loads into THIS window.
    function openMedia() {
        showMediaDialog(false);
    }

    // File > Open and Cmd-O, routed here by WindowManager::openMedia(): the
    // chosen file goes back through appHost.openUrl(), which claims an empty
    // window if there is one and otherwise creates a new one. The dialog is
    // hosted by this (already existing) window on purpose -- opening a window
    // up front to receive the result would leave a blank player behind every
    // time the dialog was cancelled.
    function openMediaInNewWindow() {
        showMediaDialog(true);
    }

    function showMediaDialog(opensNewWindow) {
        mediaDialogLoader.opensNewWindow = opensNewWindow;
        rememberDialogFocus();
        if (mediaDialogLoader.item)
            mediaDialogLoader.item.open();
        else
            mediaDialogLoader.active = true;
    }

    // ".mp4" / ".webm" / ".mkv" / ".gif" for the current preset. Defensive
    // fallback because a controller seeded but not yet bound would otherwise
    // hand `undefined` to the dialog's suffix arithmetic.
    function exportSuffix() {
        const suffix = root.controller.exportFileSuffix ? root.controller.exportFileSuffix() : ".mp4";
        return suffix && suffix.length > 1 ? suffix : ".mp4";
    }

    function exportFilterLabel() {
        const suffix = root.exportSuffix();
        return suffix.substring(1).toUpperCase() + " (*" + suffix + ")";
    }

    function showExportDialog() {
        exportDialogLoader.suggestedFile = suggestedOutputUrl("-wam" + root.exportSuffix());
        rememberDialogFocus();
        if (exportDialogLoader.item) {
            // Not released yet since it last closed: its type is the preset's
            // from then.
            exportDialogLoader.item.defaultSuffix = root.exportSuffix().substring(1);
            exportDialogLoader.item.nameFilters = [root.exportFilterLabel()];
            if (exportDialogLoader.suggestedFile.toString().length > 0)
                exportDialogLoader.item.currentFile = exportDialogLoader.suggestedFile;
            exportDialogLoader.item.open();
        } else {
            exportDialogLoader.active = true;
        }
    }

    function showSubtitleDialog() {
        if (subtitleDialogLoader.item)
            subtitleDialogLoader.item.open();
        else
            subtitleDialogLoader.active = true;
    }

    function showCaptionDialog() {
        captionDialogLoader.suggestedFile = suggestedOutputUrl(".srt");
        rememberDialogFocus();
        if (captionDialogLoader.item) {
            if (captionDialogLoader.suggestedFile.toString().length > 0)
                captionDialogLoader.item.currentFile = captionDialogLoader.suggestedFile;
            captionDialogLoader.item.open();
        } else {
            captionDialogLoader.active = true;
        }
    }

    // `file` is the one that would not open, or "" for any other error.
    function showErrorDialog(message, file) {
        errorDialogLoader.pendingText = message;
        errorDialogLoader.pendingFile = file;
        rememberDialogFocus();
        if (errorDialogLoader.item) {
            errorDialogLoader.item.text = message;
            errorDialogLoader.item.file = file;
            errorDialogLoader.item.open();
        } else {
            errorDialogLoader.active = true;
        }
    }

    // Closing this window (or quitting) would stop `jobs` running exports or
    // caption jobs: WindowManager holds it back until this is answered.
    function askToStopJobs(quitting, jobs) {
        rememberDialogFocus();
        jobDialogLoader.active = true;
        const dialog = jobDialogLoader.item;
        const what = jobs > 1 ? jobs + " exports or caption jobs are still running."
                   : root.controller.translatingSubtitles ? "Subtitles are still being translated."
                   : root.controller.captioning ? "Captions are still being generated."
                                                : "An export is still running.";
        dialog.quitting = quitting;
        dialog.title = jobs > 1 ? "Stop the running jobs?"
                     : root.controller.translatingSubtitles ? "Stop translating?"
                     : root.controller.captioning ? "Stop generating captions?" : "Stop the export?";
        dialog.text = what + " If you " + (quitting ? "quit WAM" : "close this window") + " now, "
                    + (jobs > 1 ? "the unfinished files are not saved."
                       : root.controller.translatingSubtitles ? "the translation is lost."
                                                              : "the unfinished file is not saved.");
        dialog.open();
    }

    // Fallback-continuation and seek-unavailable notices: playback kept
    // going, so this never steals focus, never blocks, and needs no
    // acknowledgement -- just a brief toast that fades on its own.
    function showNotice(message, action) {
        if (noticeToast.actionFocused)
            root.returnFocus(null);
        noticeText = message;
        noticeAction = action || null;
        noticeVisible = true;
        noticeHideTimer.restart();
        // The toast fades on its own and never takes focus, so VoiceOver
        // would otherwise never learn it was there.
        noticeToast.Accessible.announce(action ? message + ". " + action.text + " is available." : message);
    }

    function dismissNotice() {
        if (noticeToast.actionFocused)
            root.returnFocus(null);
        noticeVisible = false;
        noticeHideTimer.stop();
    }

    // ---------------------------------------------------------------------
    // Volume OSD (qml/ValueOsd.qml).
    //
    // Driven IMPERATIVELY from the gestures that change the level -- the
    // scroll handler below, both of the transport's sliders and its mute
    // button, and the maximum-volume clamp -- rather than bound to
    // controller.volume. Two reasons, both real:
    //
    //   * A binding would fire for the seed value WindowManager pushes into
    //     every new controller (AppSettings::initialVolume), flashing a volume card onto
    //     a window the instant it opens.
    //   * A binding would keep re-laying-out the card's Text on every level
    //     change even while it is invisible, which is exactly the cost the
    //     component promises not to have once faded.
    //
    // Live updating is not lost by doing it this way: every one of those
    // gestures calls in on EVERY delta, so a continuous scroll or slider drag
    // updates the number in the card that is already up.
    function volumeOsdLine() {
        if (root.controller.muted)
            return "Muted";
        return Math.round(root.controller.volume * 100) + "%";
    }

    function showVolumeOsd() {
        if (!root.controller.hasMedia)
            return;
        volumeOsd.show(root.volumeOsdLine(), "volume");
    }

    // Millisecond resolution, not the transport's seconds: a frame step moves
    // the playhead by ~17-42 ms, and a seconds-only readout would sit
    // unchanged through a dozen presses and read as a broken control. No frame
    // NUMBER is shown, deliberately -- the app carries no frame rate anywhere
    // (see PlayerController::publishNativeFrameGeometry), and a frame index
    // derived from a nominal rate would be a lie on any VFR source.
    function positionOsdLine() {
        var seconds = root.controller.position;
        if (!isFinite(seconds) || seconds < 0)
            seconds = 0;
        const total = Math.floor(seconds);
        const millis = Math.floor((seconds - total) * 1000);
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const secs = total % 60;
        const body = (hours > 0 ? hours + ":" + String(minutes).padStart(2, "0") : String(minutes)) + ":" + String(secs).padStart(2, "0");
        return body + "." + String(millis).padStart(3, "0");
    }

    function showPositionOsd() {
        if (!root.controller.hasMedia)
            return;
        volumeOsd.show(root.positionOsdLine(), "position");
    }

    readonly property string transformDescription: [
        root.controller.videoRotation + "° rotation",
        root.controller.videoFlipHorizontal ? "flipped horizontally" : "",
        root.controller.videoFlipVertical ? "flipped vertically" : ""
    ].filter(part => part.length > 0).join(", ")

    function announceVideoTransform() {
        if (appHost.accessibilityActive)
            stage.Accessible.announce(root.transformDescription);
    }

    // The A-B loop's OSD line for what a loop command did (0 cleared, 1 start
    // set, 2 loop set, 3 too short, 4 a subtitle line whose end is not known).
    function showLoopOsd(outcome) {
        const c = root.controller;
        const lines = ["Loop cleared",
                       "Loop start " + transport.formatLoopTime(c.loopStart),
                       "Loop " + transport.formatLoopTime(c.loopStart) + " – " + transport.formatLoopTime(c.loopEnd),
                       "Loop too short",
                       "This line has no end time to loop to"];
        volumeOsd.show(lines[outcome] || "", "loop");
        root.revealControls();
    }

    function showSubtitleDelayOsd() {
        volumeOsd.show("Subtitle delay " + root.actions.subtitleDelayLabel(root.controller.subtitleDelay), "subdelay");
    }

    function showSubtitleAppearanceOsd(which) {
        volumeOsd.show(which === "size" ? "Subtitles " + appSettings.subtitleScale + "%"
                                        : "Subtitles raised " + appSettings.subtitleRaise + "%", "subappearance");
    }

    readonly property bool goToTimeOpen: goToTimeSheet.shown

    function showGoToTime() {
        root.revealControls();
        goToTimeSheet.open();
    }

    function closeGoToTime() {
        goToTimeSheet.close();
    }

    // The test seam's way in (the `gototime` verb): type and press Enter.
    function submitGoToTime(text) {
        return goToTimeSheet.submit(text);
    }

    // "Chapter 3: Title" after a chapter command; `index` is where it went
    // (-1: nowhere to go, nothing to say).
    function chapterLabel(index) {
        const list = root.controller.chapters;
        if (index < 0 || index >= list.length)
            return "";
        const title = list[index].title;
        return "Chapter " + (index + 1) + (title.length > 0 ? ": " + title : "");
    }

    function showAudioDelayOsd() {
        volumeOsd.show("Audio delay " + root.actions.subtitleDelayLabel(root.controller.audioDelay), "audiodelay");
    }

    function showSubtitleTrackOsd(label) {
        volumeOsd.show("Subtitles: " + label, "subtitles");
    }

    // "Audio: Track 2: French — AAC Stereo" once a chosen track is what plays:
    // a native switch re-opens the file, which takes a moment and can be
    // refused. audioTrackBefore is the track playing when the user chose
    // (-2: nothing chosen).
    property int audioTrackBefore: -2

    function chooseAudioTrack(index) {
        if (audioTrackBefore === -2)
            audioTrackBefore = root.controller.activeAudioTrack;
        slowAudioSwitchTimer.restart();
        root.controller.selectAudioTrack(index);
    }

    function settleAudioTrack() {
        if (audioTrackBefore === -2 || root.controller.audioTrackSwitching)
            return;
        const active = root.controller.activeAudioTrack;
        const changed = active !== audioTrackBefore;
        audioTrackBefore = -2;
        slowAudioSwitchTimer.stop();
        if (changed && active >= 0)
            volumeOsd.show("Audio: " + root.controller.audioTracks[active].label, "audio");
        else if (volumeOsd.owner === "audio")
            volumeOsd.owner = ""; // the controller's notice says why
    }

    Timer {
        id: slowAudioSwitchTimer
        interval: 400
        onTriggered: volumeOsd.show("Switching audio…", "audio")
    }

    function showChapterOsd(index) {
        const line = root.chapterLabel(index);
        if (line.length > 0)
            volumeOsd.show(line, "chapter");
        root.revealControls();
    }

    // ---------------------------------------------------------------------
    // "Fill Screen (Padded)" -- View menu, Cmd-Shift-F.
    //
    // Grows the window to its screen's whole visible frame and lets the video
    // letterbox inside it; toggling again puts the window back on the exact
    // frame it left (macos_window_chrome remembers the rectangle, per window).
    // Returns false when it could not act, so the caller knows the state did
    // not change.
    function toggleFillScreenPadded() {
        if (!root.windowChrome)
            return false;
        // Fullscreen owns the frame outright; padding underneath it would be
        // invisible now and a frame AppKit would fight on the way out.
        if (root.visibility === Window.FullScreen)
            return false;
        if (!root.windowChrome.setFillScreenPadded(!root.fillScreenPadded))
            return false;
        root.revealControls();
        return true;
    }

    // Pushes both viewing modes at the native chrome bridge. One function, so
    // there is exactly one place that decides what the window is actually
    // showing; every entry point (chrome button, View menu, key, source
    // change, HDR answer) goes through it rather than reaching for the bridge
    // itself.
    function applyViewingModes() {
        if (!root.windowChrome)
            return;
        root.vividBoostApplied =
            root.windowChrome.setVividBoost(root.vividActive ? root.vividBoostFactor : 1);
        root.windowChrome.setTheaterDim(root.theaterDimEnabled, root.theaterDimOpacity);
    }

    function toggleVividBoost() {
        if (!root.windowChrome)
            return false;
        // Refused rather than toggled for an HDR source: there is no headroom
        // left to move it into, and a toggle that reads as on while doing
        // nothing is worse than one that declines.
        if (!root.vividAvailable)
            return false;
        root.vividEnabled = !root.vividEnabled;
        root.applyViewingModes();
        root.revealControls();
        return true;
    }

    function toggleTheaterDim() {
        if (!root.windowChrome)
            return false;
        root.theaterDimEnabled = !root.theaterDimEnabled;
        root.applyViewingModes();
        root.revealControls();
        return true;
    }

    // Where keyboard focus goes back to when Quick Edit closes: whatever
    // held it when the sheet opened (the transport's Quick Edit button, or
    // the picture), as long as it can still take it.
    property Item quickEditReturnItem: null

    function showQuickEdit() {
        if (editorState === "closed") {
            quickEditReturnItem = root.activeFocusItem;
            editorState = "open";
        }
        revealControls();
    }

    function openQuickEdit() {
        if (!quickEditInstantiated) {
            // Loader.onLoaded completes the first open after the sheet has
            // been constructed in its hidden state, preserving its entrance.
            quickEditInstantiated = true;
            return;
        }
        showQuickEdit();
    }

    function closeQuickEdit() {
        // Ends crop mode too. The rectangle survives -- closing the sheet is
        // not "discard my crop", and reopening shows the same selection.
        editorState = "closed";
        const back = quickEditReturnItem;
        quickEditReturnItem = null;
        if (back && back.visible && back.enabled)
            back.forceActiveFocus(Qt.OtherFocusReason);
        else
            stage.forceActiveFocus();
        revealControls();
    }

    function toggleQuickEdit() {
        if (quickEditOpen)
            closeQuickEdit();
        else
            openQuickEdit();
    }

    // The macOS chrome bridge (src/qt/macos_window_chrome.hpp), or null where
    // there is none. WindowManager sets it once, right after creating the
    // window: the bridge cannot exist before the QQuickWindow it wraps.
    property var windowChrome: null

    // Adopt the bridge the moment it arrives: the real AppKit titlebar height
    // instead of Qt's safe-area inset, the interactive aspect lock, and any
    // viewing mode already set.
    onWindowChromeChanged: {
        if (!root.windowChrome)
            return;
        nativeTitlebarHeight = root.windowChrome.titlebarHeight();
        applyWindowAspectLock();
        applyViewingModes();
        revealControls();
    }

    function toggleMaximized() {
        if (visibility === Window.FullScreen)
            return;
        visibility = visibility === Window.Maximized
            ? Window.Windowed
            : Window.Maximized;
    }

    // QuickTime's View > Actual Size (AppMenuBar's View > Actual Size item).
    // Returns false (a no-op) without the native window bridge or until the
    // video's native pixel size has been probed.
    function resizeToActualSize() {
        if (!root.windowChrome)
            return false;
        if (root.videoNaturalSize.width <= 0 || root.videoNaturalSize.height <= 0)
            return false;
        root.windowChrome.resizeToActualSize(root.videoNaturalSize.width, root.videoNaturalSize.height);
        return true;
    }

    // QuickTime's zoom, reachable by double-clicking the video: fill the
    // screen's visible frame as far as the video's aspect ratio allows,
    // centered, and toggle back to the previous frame on a second
    // double-click. Deliberately not fullscreen -- that stays on F and the
    // transport's own button. Returns false when the native window bridge is
    // unavailable so the caller can fall back.
    function resizeToFitScreen() {
        if (!root.windowChrome)
            return false;
        if (visibility === Window.FullScreen)
            return false;
        root.windowChrome.resizeToFitScreen(root.videoNaturalSize.width, root.videoNaturalSize.height);
        return true;
    }

    // The half of "window hugs the video" that acts during
    // an interactive drag: macos_window_chrome's InteractiveAspectLock is what
    // keeps a mouse resize on-aspect between mouse-down and mouse-up, where a
    // programmatic re-snap must never interfere. It therefore has to follow
    // the setting live -- (0, 0) releases it, which is exactly what restores
    // the free-form resizing (bars allowed) the Preferences copy promises when
    // the box is unticked. Called from both the media-size change and the
    // setting change, so unticking takes effect on the very next drag rather
    // than at the next launch.
    function applyWindowAspectLock() {
        if (!root.windowChrome)
            return;
        if (root.windowHugsVideoActive)
            root.windowChrome.setContentAspectRatio(root.videoNaturalSize.width, root.videoNaturalSize.height);
        else
            root.windowChrome.setContentAspectRatio(0, 0);
    }

    // "window hugs the video": re-snap the windowed frame to the current
    // video's aspect ratio whenever something has left it off-aspect --
    // a programmatic/AX resize (the benchmark harness's own resizes are
    // excluded via windowHugsVideoActive's benchmarkModeActive gate), the
    // minimumHeight clamp engaging, or a media change to a different aspect.
    // Always called off hugsVideoResnapTimer's debounce, never directly from
    // a width/height change, so it only ever observes settled geometry.
    function maybeResnapToHugVideo() {
        if (!root.windowHugsVideoActive)
            return;
        if (!root.windowChrome)
            return;
        // The interactive drag itself is already aspect-locked by AppKit
        // (see macos_window_chrome.mm's InteractiveAspectLock), but a
        // programmatic snap issued mid-drag is exactly the kind of fight
        // this feature must never start.
        if (root.windowChrome.interactiveResizeActive())
            return;
        const aspect = root.videoNaturalSize.width / root.videoNaturalSize.height;
        if (!(aspect > 0))
            return;
        const expectedHeight = root.width / aspect;
        if (Math.abs(expectedHeight - root.height) <= 1)
            return;
        root.windowChrome.snapToVideoAspectRatio(root.videoNaturalSize.width, root.videoNaturalSize.height);
    }

    function rememberDialogFocus() {
        dialogFocusReturnItem = root.activeFocusItem || stage;
    }

    function restoreDialogFocus() {
        const target = dialogFocusReturnItem;
        dialogFocusReturnItem = null;
        if (target && target.visible !== false && target.enabled !== false)
            target.forceActiveFocus(Qt.PopupFocusReason);
        else
            stage.forceActiveFocus(Qt.PopupFocusReason);
    }

    function restoreDialogFocusAfterClose() {
        dialogFocusRestoreTimer.restart();
    }

    function suggestedOutputUrl(suffix) {
        if (!controller.source)
            return "";
        const sourceUrl = controller.source.toString();
        if (!sourceUrl.startsWith("file:"))
            return "";
        const slash = Math.max(sourceUrl.lastIndexOf("/"), sourceUrl.lastIndexOf("\\"));
        const dot = sourceUrl.lastIndexOf(".");
        const stemEnd = dot > slash ? dot : sourceUrl.length;
        return sourceUrl.slice(0, stemEnd) + suffix;
    }

    Component.onCompleted: {
        stage.forceActiveFocus();
        revealControls();
    }

    Timer {
        id: fadeTimer
        // QuickTime-feel idle timeout: 3s of no genuine pointer movement
        // fades the chrome. Started and stopped only by setChromeState.
        interval: 3000
        repeat: false
        onTriggered: root.hideControls()
    }

    Timer {
        id: hugsVideoResnapTimer
        // Debounced, not immediate: restarted from every width/height change
        // below, so a live drag (already aspect-locked by
        // root.windowChrome.setContentAspectRatio's interactive lock, and further
        // guarded by interactiveResizeActive() in maybeResnapToHugVideo) or
        // an in-flight zoom animation (resizeToFitScreen/resizeToActualSize,
        // ~240ms) keeps pushing this out instead of racing either one -- it
        // only actually runs once the frame has been still for 200ms.
        interval: 200
        repeat: false
        onTriggered: root.maybeResnapToHugVideo()
    }

    Timer {
        id: dialogFocusRestoreTimer
        // Native macOS sheets report hidden before their close animation has
        // returned key focus. Reapply after that handoff so it is not
        // overwritten by AppKit a moment later.
        interval: 250
        repeat: false
        onTriggered: {
            if (!root.nativeDialogVisible) {
                root.restoreDialogFocus();
                // Native dialogs are uncommon and can retain AppKit objects.
                // Release each closed instance after its sheet animation so
                // blank launch and settled playback pay no permanent cost.
                mediaDialogLoader.active = false;
                exportDialogLoader.active = false;
                captionDialogLoader.active = false;
                subtitleDialogLoader.active = false;
                errorDialogLoader.active = false;
                jobDialogLoader.active = false;
            }
        }
    }

    // The "window" scope commands' keys. Window-scoped, NOT
    // application-scoped: with N player windows open an application-scoped
    // Shortcut is registered N times over, and Qt refuses the whole ambiguous
    // set ("Ambiguous shortcut overload") rather than picking one. Window
    // scope is also the right semantics: the keys act on the window you are
    // looking at. A native dialog owns the keyboard while it is up.
    Instantiator {
        model: root.actions.windowKeyed
        delegate: Shortcut {
            required property var modelData
            sequence: modelData.key
            context: Qt.WindowShortcut
            autoRepeat: modelData.autoRepeat
            enabled: modelData.enabled && !root.nativeDialogVisible
            onActivated: modelData.trigger()
        }
    }

    // Several media files dropped at once become this window's queue, in drop
    // order, and the first plays. False for anything else, which the drop
    // handler then treats as before. Also the test seam's `drop` verb.
    function dropMediaUrls(urls) {
        return urls.length > 1 && root.queue.openUrls(urls);
    }

    // What a drop on the window does (the DropArea and the `drop:` test verb).
    // Two or more media files queue (subtitles among them attach to the video
    // they are named for, PlayQueueController::openUrls); otherwise the first media file opens and subtitle files attach
    // to it, or to what is playing -- see PlayerController::openDropped.
    function acceptDrop(urls) {
        if (root.dropMediaUrls(urls))
            return true;
        return urls.length > 0 && root.controller.openDropped(urls);
    }

    // A finished trackpad pinch (videoPinch): returns what it did.
    function pinchFinished(scale) {
        if (scale > 1.15) {
            if (root.visibility === Window.FullScreen)
                return "none";
            root.visibility = Window.FullScreen;
            root.revealControls();
            return "fullscreen";
        }
        if (scale < 0.87) {
            if (root.visibility === Window.FullScreen) {
                root.visibility = Window.Windowed;
                root.revealControls();
                return "windowed";
            }
            return root.resizeToActualSize() ? "actualsize" : "none";
        }
        return "none";
    }

    // Up/Down: one wheel notch, with the scroll gesture's OSD and flash.
    function nudgeVolume(delta) {
        // setVolume clamps to [0, the configured maximum].
        root.controller.setVolume(root.controller.volume + delta);
        transport.flashVolume();
        root.showVolumeOsd();
        root.revealControls();
    }

    Component {
        id: mediaDialogComponent

        FileDialog {
            title: "Open Media"
            fileMode: FileDialog.OpenFile
            nameFilters: [mediaFileNameFilter, "All files (*)"]
            onAccepted: {
                if (mediaDialogLoader.opensNewWindow)
                    appHost.openUrl(selectedFile);
                else
                    root.controller.open(selectedFile);
                root.revealControls();
                root.restoreDialogFocusAfterClose();
            }
            onRejected: root.restoreDialogFocusAfterClose()
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: mediaDialogLoader
        // Where this dialog's result goes: through the app-level opener that
        // may create a new window, or into this one.
        property bool opensNewWindow: false
        active: false
        sourceComponent: mediaDialogComponent
        onLoaded: item.open()
    }

    Component {
        id: exportDialogComponent

        FileDialog {
            title: "Export Selection"
            fileMode: FileDialog.SaveFile
            // Follows the chosen preset rather than being pinned to MP4: the
            // controller owns the preset-to-container mapping and hands it
            // over as a dotted suffix, so there is exactly one copy of it.
            defaultSuffix: root.exportSuffix().substring(1)
            nameFilters: [root.exportFilterLabel()]
            onAccepted: {
                root.controller.exportSelectionTo(selectedFile);
                root.restoreDialogFocusAfterClose();
            }
            onRejected: root.restoreDialogFocusAfterClose()
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: exportDialogLoader
        property url suggestedFile: ""
        active: false
        sourceComponent: exportDialogComponent
        onLoaded: {
            if (suggestedFile.toString().length > 0)
                item.currentFile = suggestedFile;
            item.open();
        }
    }

    Component {
        id: captionDialogComponent

        FileDialog {
            title: "Save Captions"
            fileMode: FileDialog.SaveFile
            defaultSuffix: "srt"
            nameFilters: ["SubRip captions (*.srt)"]
            onAccepted: {
                root.controller.generateCaptionsTo(selectedFile);
                root.restoreDialogFocusAfterClose();
            }
            onRejected: root.restoreDialogFocusAfterClose()
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: captionDialogLoader
        property url suggestedFile: ""
        active: false
        sourceComponent: captionDialogComponent
        onLoaded: {
            if (suggestedFile.toString().length > 0)
                item.currentFile = suggestedFile;
            item.open();
        }
    }

    Component {
        id: subtitleDialogComponent

        FileDialog {
            title: "Load Subtitle File"
            fileMode: FileDialog.OpenFile
            nameFilters: [
                "Subtitle files (*.srt *.vtt *.ass *.ssa)",
                "SubRip (*.srt)",
                "WebVTT (*.vtt)",
                "SubStation Alpha (*.ass *.ssa)",
                "All files (*)"
            ]
            onAccepted: {
                root.controller.loadSubtitleFile(selectedFile);
                root.restoreDialogFocusAfterClose();
            }
            onRejected: root.restoreDialogFocusAfterClose()
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: subtitleDialogLoader
        active: false
        sourceComponent: subtitleDialogComponent
        onLoaded: item.open()
    }

    // The style's own title, but a long file name wraps instead of losing its end.
    component DialogTitle: Label {
        font.bold: true
        // Bold's own axes, or it takes the window font's (see AppText).
        font.variableAxes: ({ "wght": 700, "wdth": 100 })
        padding: 12
        wrapMode: Text.Wrap
        maximumLineCount: 3
        elide: Text.ElideRight
    }

    Component {
        id: errorDialogComponent

        // Deliberately a QML Dialog (QtQuick.Controls), not the native
        // QtQuick.Dialogs MessageDialog: on macOS that backs onto NSAlert,
        // whose modal session blocks QCoreApplication::quit() from ever
        // completing while it is open (aboutToQuit never fires). This stays
        // for genuine errors -- cases where playback did not continue -- so
        // it keeps the blocking, must-acknowledge presentation, but as an
        // ordinary Qt Quick popup that the app's own event loop owns, quit
        // closes it along with everything else instead of being vetoed by it.
        Dialog {
            id: errorDialog
            property alias text: errorMessage.text
            property string file: ""
            title: file.length > 0 ? "Could not open “" + file + "”" : "WAM"
            modal: true
            focus: true
            standardButtons: file.length > 0 ? Dialog.Ok | Dialog.Open : Dialog.Ok
            // Changing the set makes new buttons, with their stock labels.
            onStandardButtonsChanged: {
                const another = standardButton(Dialog.Open);
                if (another)
                    another.text = "Open Another File…";
            }
            Connections {
                target: errorDialog.footer
                function onClicked(button) {
                    if (button === errorDialog.standardButton(Dialog.Open))
                        root.openMedia();
                }
            }
            // Not `parent`: this Dialog is instantiated under a plain,
            // zero-sized Loader (errorDialogLoader), so centering on its
            // literal QML parent pins it to the Loader's origin instead of
            // the window. Overlay.overlay is the documented target for
            // centering a Popup/Dialog on the window it's shown in.
            anchors.centerIn: Overlay.overlay
            closePolicy: Popup.CloseOnEscape
            // Fixes the dialog's width instead of letting it derive from the
            // content Label's implicitWidth: with wrapMode active, that
            // default derivation is circular (Dialog.qml's own implicitWidth
            // binding depends on contentItem.implicitWidth, which here would
            // depend back on the width the Dialog just handed it) and Qt
            // reports it as a binding loop every time the dialog opens.
            implicitWidth: 360
            // VoiceOver: the message is spoken at once (it interrupts:
            // playback did not continue) and is the dialog's static text;
            // the keyboard starts on OK, and Return or Escape dismisses it.
            onOpened: {
                errorMessage.Accessible.announce((file.length > 0 ? title + ". " : "") + errorMessage.text, Accessible.Assertive);
                const ok = standardButton(Dialog.Ok);
                if (ok)
                    ok.forceActiveFocus(Qt.PopupFocusReason);
            }
            Shortcut {
                sequences: ["Return", "Enter"]
                enabled: errorDialog.visible
                onActivated: {
                    const another = errorDialog.standardButton(Dialog.Open);
                    if (another && another.activeFocus)
                        another.clicked();
                    else
                        errorDialog.accept();
                }
            }

            header: DialogTitle {
                text: errorDialog.title
                bottomPadding: 0
                color: errorDialog.palette.text
            }

            contentItem: Label {
                id: errorMessage
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                width: errorDialog.availableWidth
                wrapMode: Text.WordWrap
                // The Basic style's default Label color can end up too close
                // to the dialog's own background to read; the dialog's own
                // palette (which already tracks light/dark) is the
                // authoritative contrasting color here.
                color: errorDialog.palette.text
            }

            onAccepted: root.restoreDialogFocusAfterClose()
            onRejected: root.restoreDialogFocusAfterClose()
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: errorDialogLoader
        property string pendingText: ""
        property string pendingFile: ""
        active: false
        sourceComponent: errorDialogComponent
        onLoaded: {
            item.text = pendingText;
            item.file = pendingFile;
            item.open();
        }
    }

    Component {
        id: jobDialogComponent

        // Not a native alert either: a logout or shutdown must get through
        // while the question is up.
        Dialog {
            id: jobDialog
            property alias text: jobMessage.text
            property bool quitting: false
            modal: true
            focus: true
            anchors.centerIn: Overlay.overlay
            closePolicy: Popup.CloseOnEscape
            implicitWidth: 360

            header: DialogTitle {
                text: jobDialog.title
                color: jobDialog.palette.text
            }

            contentItem: Label {
                id: jobMessage
                width: jobDialog.availableWidth
                wrapMode: Text.WordWrap
                color: jobDialog.palette.text
            }

            footer: DialogButtonBox {
                Button {
                    objectName: "stopJobsButton"
                    text: jobDialog.quitting ? "Stop and Quit" : "Stop and Close"
                    DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                }
                Button {
                    // The default: Return, Enter, Space and Escape all keep
                    // the job.
                    id: keepJobsButton
                    objectName: "keepJobsButton"
                    text: "Keep Running"
                    highlighted: true
                    DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
                    Keys.onReturnPressed: jobDialog.reject()
                    Keys.onEnterPressed: jobDialog.reject()
                }
            }

            onOpened: keepJobsButton.forceActiveFocus(Qt.TabFocusReason)
            onAccepted: appHost.stopJobs(quitting ? null : root)
            onVisibleChanged: {
                if (!visible)
                    root.restoreDialogFocusAfterClose();
            }
        }
    }

    Loader {
        id: jobDialogLoader
        active: false
        sourceComponent: jobDialogComponent
    }

    // Belt and suspenders alongside the non-native Dialog above: an orderly
    // quit closes the error dialog itself rather than leaving it as the last
    // thing left standing when the window tears down.
    Connections {
        target: Qt.application
        function onAboutToQuit() {
            if (errorDialogLoader.item)
                errorDialogLoader.item.close();
        }
    }

    // ApplicationWindow automatically extends `background` to cover the whole
    // window -- including the transparent titlebar strip -- while ordinary
    // content children (the `stage` Item below) stay confined to the safe
    // area. The video has to live here, not under `stage`, or it stops at
    // the safe area's top edge and the titlebar reads as a solid strip
    // instead of video bleeding underneath it.
    background: Rectangle {
        id: videoBackdrop
        // On the layer presentation route the video is composited by
        // WindowServer from an AVSampleBufferDisplayLayer underneath Qt's view,
        // so this backdrop has to become a transparent hole once media is open
        // or it paints opaque black straight over the video. With no media it
        // stays opaque: there is no layer content to reveal.
        color: controller.hasMedia
               ? (layerPresentation ? "transparent" : "#000000")
               : root.darkAppearance ? "#111215" : "#f5f5f3"

        Behavior on color {
            ColorAnimation {
                duration: 160
            }
        }

        MpvVideo {
            id: video
            anchors.fill: parent
            controller: root.controller
            // The picture itself, for VoiceOver: what is open and whether it
            // is playing. Position is the scrubber's value, not repeated here.
            Accessible.role: Accessible.Graphic
            Accessible.name: "Video"
            Accessible.description: root.controller.mediaTitle + ", "
                + (root.controller.loading ? "opening" : root.controller.playing ? "playing" : "paused")
                + (root.controller.videoRotation || root.controller.videoFlipHorizontal || root.controller.videoFlipVertical
                   ? ", " + root.transformDescription : "")
            Accessible.ignored: !root.controller.hasMedia
        }

        Image {
            objectName: "trackSwitchPicture"
            anchors.fill: parent
            source: root.controller.trackSwitchPicture
            visible: status === Image.Ready
            fillMode: Image.PreserveAspectFit
            cache: false
            Accessible.ignored: true
        }

        // Bitmap subtitles (PGS, VobSub). A caption that is a picture, not a
        // line of text, so it gets its own layer rather than being forced
        // through the subtitle Text element: the stream ships pixels, a
        // palette and a position, and the only honest thing to do is draw
        // them.
        //
        // A CHILD OF THE VIDEO'S OWN ITEM, and deliberately not of `stage`.
        // The track states its coordinates against its own canvas, so the
        // overlay has to be measured against the picture -- and `stage` is
        // confined to the window's safe area while the video runs the full
        // height of the window underneath the transparent titlebar. Anchoring
        // to `stage` would put every caption a titlebar's worth of inset off.
        // Living here, the overlay shares the video's box by construction and cannot
        // drift from it. Declared after MpvVideo and before the titlebar band,
        // so it draws over the picture and under the chrome.
        Item {
            id: bitmapSubtitleLayer
            objectName: "bitmapSubtitleLayer"
            // View > Rotate / Flip, as the native layer applies them: this is
            // the untransformed box, turned first and then mirrored on screen.
            readonly property bool quarterTurned: root.controller.videoRotation % 180 !== 0
            anchors.centerIn: parent
            width: quarterTurned ? parent.height : parent.width
            height: quarterTurned ? parent.width : parent.height
            rotation: root.controller.videoRotation
            transform: Scale {
                origin.x: bitmapSubtitleLayer.width / 2
                origin.y: bitmapSubtitleLayer.height / 2
                xScale: root.controller.videoFlipHorizontal ? -1 : 1
                yScale: root.controller.videoFlipVertical ? -1 : 1
            }
            visible: root.controller.hasMedia
                     && root.controller.subtitleBitmapVisible
                     && root.controller.subtitleBitmapWidth > 0

            // The letterboxed picture inside this item. The video item fills
            // its parent and centres the picture inside itself, so this
            // repeats that arithmetic -- the same reason CropOverlay does.
            // videoDisplaySize already includes the turn, so a quarter turn
            // swaps it back.
            readonly property size displaySize: root.controller.videoDisplaySize
            readonly property size sourceSize: quarterTurned ? Qt.size(displaySize.height, displaySize.width) : displaySize
            readonly property real sourceAspect: sourceSize.height > 0 ? sourceSize.width / sourceSize.height : 0
            readonly property real boxAspect: height > 0 ? width / height : 0
            readonly property real videoWidth: sourceAspect <= 0 ? width : (sourceAspect > boxAspect ? width : height * sourceAspect)
            readonly property real videoHeight: sourceAspect <= 0 ? height : (sourceAspect > boxAspect ? width / sourceAspect : height)
            readonly property real videoX: (width - videoWidth) / 2
            readonly property real videoY: (height - videoHeight) / 2

            Image {
                id: bitmapSubtitleImage
                objectName: "bitmapSubtitleImage"
                source: root.controller.subtitleBitmapSource
                // The provider serves new pixels under a URL whose serial
                // changes per cue; caching would still hand back a previous
                // decode for a repeated serial, so it is off.
                cache: false
                asynchronous: false
                smooth: true
                fillMode: Image.Stretch
                x: bitmapSubtitleLayer.videoX + root.controller.subtitleBitmapX * bitmapSubtitleLayer.videoWidth
                y: bitmapSubtitleLayer.videoY + root.controller.subtitleBitmapY * bitmapSubtitleLayer.videoHeight
                width: root.controller.subtitleBitmapWidth * bitmapSubtitleLayer.videoWidth
                height: root.controller.subtitleBitmapHeight * bitmapSubtitleLayer.videoHeight
                // Of the system caption style only size and text opacity
                // mean anything for a picture: colour, edges and font are
                // baked into the pixels. Scaled about the cue's own bottom
                // centre, so a bottom caption grows upward and stays inside
                // the frame.
                readonly property var captionStyle: appHost.captionAppearance
                opacity: captionStyle.color !== undefined ? captionStyle.color.a : 1
                transform: Scale {
                    origin.x: bitmapSubtitleImage.width / 2
                    origin.y: bitmapSubtitleImage.height
                    xScale: bitmapSubtitleImage.captionStyle.scale !== undefined ? bitmapSubtitleImage.captionStyle.scale : 1
                    yScale: xScale
                }
                Accessible.role: Accessible.Graphic
                Accessible.name: "Subtitle picture"
                Accessible.ignored: !bitmapSubtitleLayer.visible
            }
        }

        // The QuickTime titlebar: one band across the top of the window
        // frame carrying the native traffic lights (AppKit draws those over
        // this rectangle) and the media's filename, revealed and faded on
        // exactly the schedule the floating transport and the traffic lights
        // use (setTitlebarControlsRevealed, src/qt/macos_window_chrome.mm)
        // so all three read as one motion.
        //
        // It lives here in `background`, not under `stage`, for the same
        // reason `video` does (see the comment on `background` above):
        // ordinary content children are confined to the safe area below the
        // titlebar, so a band anchored inside `stage` starts *below* the
        // traffic lights. `videoBackdrop` is the one layer Qt Quick Controls
        // extends to the window's true top edge, which is where the band has
        // to start for its top row of pixels to be the window's own.
        Rectangle {
            id: titlebarBand
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: root.titlebarInteractionHeight
            // Near-black at ~83% -- the same glass alpha FloatingControls
            // uses. The video underneath registers as a faint tint rather
            // than a picture: a lighter scrim lets bright content (colour
            // bars, a white shot) wash the band out and swallow both the
            // filename and the traffic lights.
            color: appHost.reduceTransparency ? "#121215" : "#d5121215"
            // Deliberately never `visible: false`: a hidden item takes no
            // hover or clicks, and this band still has to notice the pointer
            // arriving while the chrome is faded out -- that is what brings
            // the chrome back when the pointer enters over the titlebar.
            opacity: root.controller.hasMedia
                && (root.controlsRevealed || root.controller.loading)
                && root.visibility !== Window.FullScreen ? 1 : 0

            Behavior on opacity {
                NumberAnimation {
                    // Reveal stays a snappy 135ms; the idle fade-out is a
                    // smooth but quick 250ms -- both OutCubic, matching the
                    // floating transport's own Behavior on opacity so the
                    // band, the transport and the traffic lights (native,
                    // src/qt/macos_window_chrome.mm) read as one motion.
                    // The pointer-left-window path stays instant (0ms).
                    duration: root.chromeInstantHide ? 0 : (root.controlsRevealed ? 135 : 250)
                    easing.type: Easing.OutCubic
                }
            }

            AppText {
                id: titleLabel
                objectName: "titleLabel"
                anchors.centerIn: parent
                // The traffic lights occupy the leftmost ~71pt of the band;
                // reserving that much on both sides keeps the title centred
                // in the window (as macOS centres it) instead of centred in
                // the leftover space, and keeps long names off the buttons.
                width: Math.min(implicitWidth, Math.max(0, parent.width - 2 * 84))
                text: root.controller.hasMedia ? root.controller.mediaTitle : ""
                color: "#ffffff"
                // macOS draws window titles in the system UI font at 13pt,
                // semibold (NSFont.titleBarFont).
                font.family: ".AppleSystemUIFont"
                font.pixelSize: 13
                font.weight: Font.DemiBold
                elide: Text.ElideMiddle
                horizontalAlignment: Text.AlignHCenter
                // The window's native `title` already carries this text to
                // accessibility clients even with titleVisibility hidden;
                // this label is a sighted-only restatement of it, not a
                // second source of truth.
                Accessible.ignored: true
            }

            // Reveal in Finder: a small chevron sitting just off the end of
            // the filename, the same gesture macOS puts behind a document
            // window's proxy title.
            //
            // Anchored to the title's right edge rather than laid out with it
            // inside a centred Row, for two reasons: the filename keeps the
            // exact position macOS centres a window title at (the centring and
            // elide-width maths ignore the caret), and, because the caret comes
            // and goes with the source (local file yes, stream no), a Row would
            // slide the filename sideways on every such change. The group
            // therefore reads as "title, centred, with a caret hung off it"
            // rather than as a centred pair. On a 480pt-wide window the
            // filename-plus-caret pair centres 7pt right of the window centre
            // -- under 1.5% of the window's width, well below the offset at
            // which a title stops reading as centred.
            //
            // It inherits the band's opacity, so it fades in and out with the
            // filename and the traffic lights on one schedule; it adds no
            // timer and no animation that runs while the chrome is hidden.
            Item {
                id: revealCaret
                anchors.left: titleLabel.right
                // Negative because the margin is measured to the edge of the
                // hit box, not to the ink: the chevron is 9pt of ink centred
                // in a 22pt box, so it already starts 6.5pt inside. At +2 the
                // measured gap from the filename's last glyph to the caret's
                // first stroke was 10pt, which read as detached; -2 puts it
                // at 6pt, where it reads as belonging to the name.
                anchors.leftMargin: -2
                anchors.verticalCenter: titleLabel.verticalCenter
                // The hit target, not the glyph: a comfortable 22pt box
                // around ~9x4pt of ink.
                width: 22
                height: 22
                visible: root.titleRevealable
                // The band is deliberately never `visible: false` (see the
                // note on its opacity above) so it can still catch the
                // pointer arriving while the chrome is faded out. Without
                // this the caret would inherit that and take clicks while
                // invisible. Entering the band reveals the chrome first, so
                // this costs the user nothing.
                enabled: root.controlsRevealed || activeFocus
                // In the Tab chain like the transport's buttons (with Full
                // Keyboard Access); keyboard focus here holds the chrome up.
                activeFocusOnTab: true
                Keys.onSpacePressed: revealCaret.reveal()
                Keys.onReturnPressed: revealCaret.reveal()
                Keys.onEnterPressed: revealCaret.reveal()
                Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Space
                onActiveFocusChanged: root.transportInteractionChanged()
                Keys.onEscapePressed: stage.forceActiveFocus(Qt.OtherFocusReason)

                Accessible.role: Accessible.Button
                Accessible.name: "Show in Finder"
                Accessible.description: "Reveal " + root.controller.mediaTitle + " in Finder"
                Accessible.onPressAction: revealCaret.reveal()

                function reveal() {
                    if (root.windowChrome)
                        root.windowChrome.revealInFinder(root.controller.source);
                    // Finder takes activation from here, which fades this
                    // window's chrome out. Re-arming the idle timer keeps the
                    // band up for the moment the pointer is still on it.
                    root.revealControls();
                }

                // The same hover and pressed washes IconButton uses for the
                // floating transport's controls, at the same radius, so the
                // one control in the titlebar reacts exactly like the ones
                // below it.
                Rectangle {
                    anchors.centerIn: parent
                    width: 18
                    height: 18
                    radius: width / 2
                    color: revealTap.pressed
                        ? "#44ffffff"
                        : caretHover.hovered ? "#2dffffff" : "transparent"

                    Behavior on color {
                        ColorAnimation {
                            duration: 100
                        }
                    }
                }

                Rectangle {
                    anchors.centerIn: parent
                    width: 20
                    height: 20
                    radius: width / 2
                    color: "transparent"
                    border.width: revealCaret.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                    border.color: "#ffffff"
                }

                Canvas {
                    anchors.fill: parent
                    // Ink box [0.31, 0.69] x [0.415, 0.585] of the 22pt hit
                    // box: ~8.4pt wide, ~3.7pt tall, centred on (0.5, 0.5).
                    // Deliberately smaller and quieter than a transport icon
                    // -- it has to sit beside 13pt text without competing
                    // with it for the eye.
                    onPaint: {
                        const ctx = getContext("2d");
                        ctx.clearRect(0, 0, width, height);
                        // Soft white at ~65%: present next to the title's
                        // solid white, never louder than it.
                        ctx.strokeStyle = "#a6ffffff";
                        ctx.lineWidth = 1.5;
                        ctx.lineCap = "round";
                        ctx.lineJoin = "round";
                        ctx.beginPath();
                        ctx.moveTo(width * 0.31, height * 0.415);
                        ctx.lineTo(width * 0.5, height * 0.585);
                        ctx.lineTo(width * 0.69, height * 0.415);
                        ctx.stroke();
                    }
                }

                HoverHandler {
                    id: caretHover
                    cursorShape: Qt.PointingHandCursor
                }

                TapHandler {
                    id: revealTap
                    acceptedButtons: Qt.LeftButton
                    gesturePolicy: TapHandler.ReleaseWithinBounds
                    onTapped: revealCaret.reveal()
                }

                ChromeToolTip {
                    text: "Show in Finder"
                    // The band starts at the window's own top edge, so the
                    // ordinary above-the-button placement would put this
                    // outside the window entirely.
                    below: true
                    visible: caretHover.hovered && revealCaret.enabled
                }
            }

            // Hovering the band pins the whole chrome revealed. This handler
            // covers the band except where the traffic lights are: those are
            // AppKit views above the QML scene, so crossing onto one reads
            // here as a hover exit. titlebarPinProbe, not this exit, decides
            // when the pointer has really left -- see pointerInTitlebar().
            HoverHandler {
                id: titlebarHover
                onHoveredChanged: {
                    if (hovered)
                        root.revealControls();
                }
            }

            Timer {
                id: titlebarPinProbe
                interval: 180
                repeat: true
                // Runs only in the gap QML hover cannot see: pinned, but with
                // no QML hover to confirm it -- i.e. the pointer is on a
                // traffic light, or has just left the band entirely. Either
                // way it stops within one tick of the pointer leaving.
                running: root.titlebarPinned && !titlebarHover.hovered
                    && root.visibility !== Window.FullScreen
                onTriggered: {
                    if (!root.pointerInTitlebar())
                        root.revealControls();
                }
            }

            // Fallback for synthetic taps that do reach the QML band (real
            // mouse double-clicks arrive via the native monitor, see
            // onTitlebarDoubleClicked below).
            // Header double-click zooms to the largest screen fit, same as
            // the video area.
            TapHandler {
                acceptedButtons: Qt.LeftButton
                gesturePolicy: TapHandler.DragThreshold
                onDoubleTapped: {
                    if (!root.resizeToFitScreen())
                        root.toggleMaximized();
                    root.revealControls();
                }
            }
        }
    }

    Item {
        id: stage
        objectName: "videoStage"
        anchors.fill: parent
        focus: true

        Item {
            id: emptyState
            anchors.fill: parent
            visible: !root.controller.hasMedia

            Canvas {
                id: emptyMark
                anchors.centerIn: parent
                anchors.verticalCenterOffset: Math.max(0, SafeArea.margins.top / 2)
                width: 64
                height: 54
                opacity: emptyHover.hovered
                    ? (root.darkAppearance ? 0.28 : 0.18)
                    : (root.darkAppearance ? 0.18 : 0.11)
                Accessible.ignored: true

                Behavior on opacity {
                    NumberAnimation {
                        duration: 110
                        easing.type: Easing.OutCubic
                    }
                }

                onPaint: {
                    const ctx = getContext("2d");
                    ctx.clearRect(0, 0, width, height);

                    // An audiovisual frame: open corners suggest a visual canvas while
                    // the quiet waveform distinguishes it from a photo or play control.
                    ctx.strokeStyle = root.darkAppearance ? "#ffffff" : "#1b1c20";
                    ctx.lineCap = "round";
                    ctx.lineJoin = "round";
                    ctx.lineWidth = 1.6;

                    const left = 9.5;
                    const right = width - 9.5;
                    const top = 8.5;
                    const bottom = height - 8.5;
                    const arm = 8;

                    ctx.beginPath();
                    ctx.moveTo(left + arm, top);
                    ctx.lineTo(left + 2, top);
                    ctx.quadraticCurveTo(left, top, left, top + 2);
                    ctx.lineTo(left, top + arm);

                    ctx.moveTo(right - arm, top);
                    ctx.lineTo(right - 2, top);
                    ctx.quadraticCurveTo(right, top, right, top + 2);
                    ctx.lineTo(right, top + arm);

                    ctx.moveTo(left, bottom - arm);
                    ctx.lineTo(left, bottom - 2);
                    ctx.quadraticCurveTo(left, bottom, left + 2, bottom);
                    ctx.lineTo(left + arm, bottom);

                    ctx.moveTo(right, bottom - arm);
                    ctx.lineTo(right, bottom - 2);
                    ctx.quadraticCurveTo(right, bottom, right - 2, bottom);
                    ctx.lineTo(right - arm, bottom);
                    ctx.stroke();

                    ctx.lineWidth = 2;
                    const centerY = height / 2;
                    const bars = [5, 11, 17, 10, 6];
                    const startX = width / 2 - 10;
                    for (let index = 0; index < bars.length; ++index) {
                        const x = startX + index * 5;
                        const halfHeight = bars[index] / 2;
                        ctx.beginPath();
                        ctx.moveTo(x, centerY - halfHeight);
                        ctx.lineTo(x, centerY + halfHeight);
                        ctx.stroke();
                    }
                }

                Connections {
                    target: root
                    function onDarkAppearanceChanged() {
                        emptyMark.requestPaint();
                    }
                }
            }

            // Only while the pointer is over the window or the open action
            // has keyboard focus: at rest the empty player is the mark alone.
            AppText {
                objectName: "emptyHint"
                anchors.horizontalCenter: emptyMark.horizontalCenter
                anchors.top: emptyMark.bottom
                anchors.topMargin: 14
                text: "Click to open a file, or drop one here"
                color: root.darkAppearance ? "#f4f4f5" : "#17181b"
                font.pixelSize: 12
                opacity: !(emptyHover.hovered || openMediaTarget.activeFocus) ? 0
                    : appHost.increaseContrast ? 1 : root.darkAppearance ? 0.62 : 0.66
                // openMediaTarget already carries the name and description.
                Accessible.ignored: true

                Behavior on opacity {
                    NumberAnimation {
                        duration: 110
                        easing.type: Easing.OutCubic
                    }
                }
            }

            Item {
                id: openMediaTarget
                // Keep expanded native chrome available for window gestures;
                // the empty-player action starts below the titlebar inset.
                anchors.fill: parent
                anchors.topMargin: root.titlebarInteractionHeight

                Accessible.role: Accessible.Button
                Accessible.name: "Open media"
                Accessible.description: "Choose a video or audio file to play, or drop one on the window"
                Accessible.onPressAction: root.openMedia()
                // The empty window's one control, reachable by Tab (and Full
                // Keyboard Access) as well as by click and Cmd-O.
                activeFocusOnTab: true
                Keys.onSpacePressed: root.openMedia()
                Keys.onReturnPressed: root.openMedia()
                Keys.onEnterPressed: root.openMedia()
                Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Space

                Rectangle {
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: emptyMark.anchors.verticalCenterOffset - root.titlebarInteractionHeight / 2
                    width: emptyMark.width + 20
                    height: emptyMark.height + 20
                    radius: 12
                    color: "transparent"
                    border.width: openMediaTarget.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                    border.color: root.darkAppearance ? "#f4f4f5" : "#17181b"
                }

                TapHandler {
                    acceptedButtons: Qt.LeftButton
                    onTapped: root.openMedia()
                }

                HoverHandler {
                    id: emptyHover
                    cursorShape: Qt.PointingHandCursor
                }
            }
        }

        DropArea {
            anchors.fill: parent
            keys: ["text/uri-list"]
            onEntered: drag => drag.acceptProposedAction()
            onDropped: drop => {
                root.acceptDrop(drop.urls);
                root.revealControls();
            }
        }

        HoverHandler {
            id: stageHover
            // The cursor fades with the chrome, the way QuickTime hides it
            // over playing video: blank while the chrome is hidden, ordinary
            // arrow the moment any movement reveals the chrome again.
            cursorShape: (root.controller.hasMedia && !root.controlsRevealed)
                ? Qt.BlankCursor : Qt.ArrowCursor
            // Qt re-delivers a synthetic hover whenever the content under a
            // stationary cursor repaints -- which, over playing video, is
            // every frame. Only genuine pointer travel counts as activity,
            // or the idle fade can never fire while the video plays.
            property point lastActivityPos: Qt.point(-1e6, -1e6)
            onPointChanged: {
                const p = point.scenePosition;
                if (Math.abs(p.x - lastActivityPos.x) <= 2
                        && Math.abs(p.y - lastActivityPos.y) <= 2)
                    return;
                lastActivityPos = Qt.point(p.x, p.y);
                root.revealControls();
            }
            onHoveredChanged: {
                if (hovered)
                    root.revealControls();
                else
                    root.hideControls();
            }
        }

        TapHandler {
            acceptedButtons: Qt.LeftButton
            gesturePolicy: TapHandler.DragThreshold
            onTapped: root.revealControls()
            onDoubleTapped: {
                // The titlebar band is above this: `stage` (like all
                // ordinary content children of ApplicationWindow.background)
                // is confined to the safe area below it, so a double-click
                // reaching this handler is always over the video, never the
                // band -- titlebarBand's own TapHandler (background, above)
                // and onTitlebarDoubleClicked own the band's double-click.
                //
                // Double-clicking the video zooms the window to fit the
                // screen (and back), the way QuickTime's green button does.
                // It deliberately does not enter fullscreen; F, Escape and
                // the transport's fullscreen button own that.
                if (root.visibility === Window.FullScreen)
                    root.visibility = Window.Windowed;
                else if (!root.resizeToFitScreen())
                    root.toggleMaximized();
                root.revealControls();
            }
        }

        // Scroll gestures over the video, VLC/IINA style: vertical modulates
        // this window's volume, horizontal sweeps its timeline.
        //
        // A MouseArea rather than a WheelHandler on purpose. WheelHandler is
        // single-axis (its `orientation` property filters events), so two
        // handlers would be needed and the dominant-axis lock would have to
        // be coordinated across them; MouseArea delivers both axes in one
        // callback with the same QQuickWheelEvent payload, `inverted`
        // included. acceptedButtons: Qt.NoButton means it takes no press, no
        // drag and no hover -- stageHover and the TapHandlers above keep
        // every gesture they already own.
        //
        // It is declared BEFORE the transport, the notice toast and the Quick
        // Edit loader, so all of those sit above it and their own wheel
        // blockers get first refusal. Only a wheel genuinely over the picture
        // reaches here.
        //
        // Every field is forwarded untouched to PlayerController::
        // scrollGesture; the normalization lives in C++ (ScrollGestureModel)
        // where it is unit-tested, not in this file.
        MouseArea {
            id: videoScrollArea
            anchors.fill: parent
            acceptedButtons: Qt.NoButton
            enabled: root.controller.hasMedia
                && appSettings.scrollGesturesEnabled
            onWheel: wheel => {
                const outcome = root.controller.scrollGesture(
                    wheel.pixelDelta.x, wheel.pixelDelta.y,
                    wheel.angleDelta.x, wheel.angleDelta.y,
                    wheel.inverted, wheel.phase);
                if (outcome === 0) {
                    // Nothing was spent: the gesture is still deciding its
                    // axis, or gestures are off. Do not accept -- something
                    // else may still want it.
                    wheel.accepted = false;
                    return;
                }
                wheel.accepted = true;
                // Both outcomes are chrome interaction: the volume readout
                // and the timeline handle are the feedback, and the reveal
                // has to re-arm the idle fade rather than pin the chrome up.
                if (outcome === 1) {
                    transport.flashVolume();
                    // The level, VLC-style, while scrolling over the picture.
                    // Called per admitted delta, so the card that is already
                    // up simply updates.
                    root.showVolumeOsd();
                }
                root.revealControlsForPointerGesture();
            }
        }

        // Trackpad pinch over the video, behind the same preference as the
        // scroll gestures (two-finger horizontal scroll already sweeps the
        // timeline, so there is no separate swipe-to-seek). One decision per
        // pinch, made when the fingers lift: out (spread past 1.15x) enters
        // full screen; in (below 0.87x) leaves full screen, or, windowed,
        // returns the window to the video's actual size. QuickTime's rule.
        PinchHandler {
            id: videoPinch
            objectName: "videoPinch"
            target: null
            enabled: root.controller.hasMedia && appSettings.scrollGesturesEnabled
            property real lastScale: 1
            property string lastOutcome: ""
            onActiveScaleChanged: lastScale = activeScale
            onActiveChanged: {
                if (active) {
                    lastScale = 1;
                    return;
                }
                lastOutcome = root.pinchFinished(lastScale);
            }
        }

        // ------------------------------------------------------------------
        // Subtitles.
        //
        // ONE surface for every source: an embedded text track read by the
        // native route, a track mpv is timing on the compatibility route, the
        // captions whisper generated, or a file the user loaded. The
        // controller decides which of those is speaking; this only draws it,
        // so a line looks identical whichever engine is playing.
        //
        // Deliberately NOT chrome. It does not appear in interactionActive, it
        // never re-arms the idle fade. Reserve only the visible controls.
        Item {
            id: subtitleLayer
            objectName: "subtitleLayer"
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.leftMargin: 24 + Math.max(SafeArea.margins.left, root.coveredLeft)
            anchors.rightMargin: 24 + Math.max(SafeArea.margins.right, root.coveredRight)
            anchors.bottomMargin: Math.round(Math.min(Math.max(12, parent.height * 0.045,
                SafeArea.margins.bottom + 10,
                transport.visible && transport.opacity > 0.01 && !transport.suppressed
                    ? parent.height - transport.y + 8 : 0) + parent.height * subtitleLayer.userRaise,
                parent.height - height - Math.max(12, root.titlebarInteractionHeight + 8)))
            // The user's size and raise (Subtitles menu, Preferences), as one
            // multiplier and one offset: the system caption style's own scale
            // multiplies with userScale rather than replacing it.
            readonly property real userScale: appSettings.subtitleScale / 100
            readonly property real userRaise: appSettings.subtitleRaise / 100
            height: subtitleText.implicitHeight
            // No animation and no opacity binding on chrome state: the item is
            // simply present exactly while there is a line to show, so between
            // cue boundaries nothing in this subtree changes and the scene
            // graph is never dirtied by the overlay.
            visible: root.controller.hasMedia && subtitleText.text.length > 0
            z: 1

            // Qt keeps a picture of every letter it has drawn for as long as the
            // font is in use: after a film in Chinese or Japanese 100 MB, in a 4K
            // window 300. But it keeps those of a font's last four scales only, so
            // when the letters drawn at one scale would pass 8 MB, the text goes on
            // at a scale a ten-millionth larger. Measured: 50 to 70 MB.
            transformOrigin: Item.TopLeft
            scale: 1 + renewals % 5 * Math.pow(2, -23)
            property int renewals: 0
            property var letters: new Set()
            function keepLettersOf(text) {
                const size = subtitleText.font.pixelSize * Screen.devicePixelRatio;
                for (const letter of text)
                    letters.add(letter);
                if (letters.size * size * size * 5 <= 8 * 1024 * 1024)
                    return;
                letters = new Set(text);
                ++renewals;
            }

            // The system caption style (Accessibility > Captions), for the
            // parts the user said video may not override; absent keys keep
            // WAM's own look. Bitmap subtitles are pictures and keep theirs.
            readonly property var captionStyle: appHost.captionAppearance

            Rectangle {
                // "Window": the box behind the whole caption.
                visible: subtitleLayer.captionStyle.window !== undefined
                anchors.fill: subtitleText
                anchors.margins: -Math.round(subtitleText.font.pixelSize * 0.4)
                radius: 4
                color: visible ? subtitleLayer.captionStyle.window : "transparent"
            }

            Rectangle {
                // "Background": directly behind the characters.
                visible: subtitleLayer.captionStyle.background !== undefined
                anchors.centerIn: subtitleText
                width: subtitleText.contentWidth + Math.round(subtitleText.font.pixelSize * 0.3)
                height: subtitleText.contentHeight
                color: visible ? subtitleLayer.captionStyle.background : "transparent"
            }

            // Qt draws a text edge one point wide with the GPU, but one pixel
            // wide without it: half the width on a Retina display, where the
            // edge is all that keeps white text readable on a white shot. So
            // without the GPU the edge is these copies, one point off.
            Repeater {
                model: subtitleText.drawsOwnEdge ? subtitleText.edgeOffsets : []

                Text {
                    required property point modelData
                    x: subtitleText.x + modelData.x
                    y: subtitleText.y + modelData.y
                    width: subtitleText.width
                    horizontalAlignment: subtitleText.horizontalAlignment
                    wrapMode: subtitleText.wrapMode
                    textFormat: subtitleText.textFormat
                    text: subtitleText.text
                    font: subtitleText.font
                    lineHeight: subtitleText.lineHeight
                    color: subtitleText.styleColor
                    Accessible.ignored: true
                }
            }

            // Not an AppText: the scene graph drew text that has an edge heavier,
            // which is what macOS's thickening gives too.
            Text {
                id: subtitleText
                objectName: "subtitleText"
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(implicitWidth, parent.width)
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                // Line breaks inside a cue are the author's, so they are kept;
                // everything else about the payload is plain text by the time
                // it reaches here (ASS override tags stripped, WebVTT inline
                // tags stripped), which is why this is Text.PlainText and not
                // a rich-text surface that a subtitle file could inject into.
                textFormat: Text.PlainText
                text: root.controller.subtitleText
                onTextChanged: if (drawsOwnEdge) subtitleLayer.keepLettersOf(text)
                color: subtitleLayer.captionStyle.color !== undefined ? subtitleLayer.captionStyle.color : "#ffffff"
                font.pixelSize: Math.max(10, Math.round(Math.min(stage.width, stage.height * 1.6) * 0.032 * subtitleLayer.userScale
                    * (subtitleLayer.captionStyle.scale !== undefined ? subtitleLayer.captionStyle.scale : 1)))
                font.weight: Font.DemiBold
                font.family: subtitleLayer.captionStyle.font !== undefined ? subtitleLayer.captionStyle.font : subtitleFontMetrics.font.family
                // A soft dark shadow rather than a box: readable over both a
                // bright and a dark frame without covering the picture.
                readonly property int edge: {
                    switch (subtitleLayer.captionStyle.edge) {
                    case "none": return Text.Normal;
                    case "raised":
                    case "shadow": return Text.Raised;
                    case "depressed": return Text.Sunken;
                    default: return Text.Outline;
                    }
                }
                readonly property bool drawsOwnEdge: GraphicsInfo.api === GraphicsInfo.Software
                readonly property list<point> edgeOffsets: {
                    // They would show through letters the user wants translucent.
                    if (color.a < 1)
                        return [];
                    switch (edge) {
                    case Text.Normal: return [];
                    case Text.Raised: return [Qt.point(0, 1)];
                    case Text.Sunken: return [Qt.point(0, -1)];
                    default: return [Qt.point(0, 1), Qt.point(0, -1), Qt.point(1, 0), Qt.point(-1, 0)];
                    }
                }
                style: drawsOwnEdge ? Text.Normal : edge
                styleColor: "#c0000000"
                lineHeight: 1.15
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                Accessible.description: "Subtitle"
            }

            FontMetrics {
                id: subtitleFontMetrics
            }
        }

        // Declared before the transport so the first Tab from the picture
        // lands on the notice's action while there is one.
        NoticeToast {
            id: noticeToast
            anchors.horizontalCenter: stage.horizontalCenter
            anchors.bottom: stage.bottom
            // Above the transport's default resting place regardless of
            // where the user has dragged it -- see defaultTransportY().
            anchors.bottomMargin: stage.height - root.defaultTransportY() + 14
            availableWidth: stage.width - 24
            text: root.noticeText
            actionText: root.noticeAction ? root.noticeAction.text : ""
            shown: root.noticeVisible
            onDismissed: root.dismissNotice()
            onActionTriggered: {
                const action = root.noticeAction;
                root.dismissNotice();
                action.run();
            }
        }

        FloatingControls {
            id: transport
            // Read by the WAM_TEST_WINDOW_SCRIPT `report` verb so a scripted
            // round can prove the scroll gesture actually revealed the volume
            // feedback rather than infer it.
            objectName: "transport"
            x: root.transportUserPositioned ? root.clampTransportX(root.transportPosition.x) : root.defaultTransportX()
            y: root.transportUserPositioned ? root.clampTransportY(root.transportPosition.y) : root.defaultTransportY()
            width: root.quickEditOpen && !transport.suppressed ? Math.min(540, parent.width - root.quickEditWidth - root.quickEditRightMargin - SafeArea.margins.left - 24) : Math.min(680, parent.width - SafeArea.margins.left - SafeArea.margins.right - 24)
            height: width < 560 ? 98 : 90
            player: root.controller
            actions: root.actions
            revealed: root.controlsRevealed && !root.controller.loading
            onFocusReleaseRequested: {
                stage.forceActiveFocus(Qt.OtherFocusReason);
                root.revealControls();
            }
            instantHide: root.chromeInstantHide
            suppressed: (!root.active && root.controller.hasMedia) || root.quickEditCarriesTransport
            onInteraction: root.revealControls()
            onVolumeOsdRequested: root.showVolumeOsd()
            onInteractionActiveChanged: root.transportInteractionChanged()
            onMoveRequested: (targetX, targetY) => root.moveTransportTo(targetX, targetY)
            vividActive: root.vividActive
            vividAvailable: root.vividAvailable
            vividBoost: root.vividBoostApplied
            theaterActive: root.theaterDimEnabled
        }

        Timer {
            id: noticeHideTimer
            // Long enough to read, and to reach the action when there is one.
            interval: root.noticeAction ? 8000 : 4000
            onTriggered: {
                if (noticeToast.held)
                    restart();
                else
                    root.noticeVisible = false;
            }
        }

        // The volume OSD (also the frame-step position readout).
        //
        // Not inside the faded chrome and not reported into
        // transport.interactionActive: showing the volume must not pin the
        // transport and titlebar on screen. See qml/ValueOsd.qml.
        ValueOsd {
            id: volumeOsd
            objectName: "volumeOsd"
            // Upper-right, VLC's spot, clear of the traffic lights on the
            // left and below the titlebar band's interaction zone.
            anchors.right: stage.right
            anchors.rightMargin: 24 + root.coveredRight
            anchors.top: stage.top
            anchors.topMargin: Math.round(Math.max(20, root.titlebarInteractionHeight + 16))
            referenceWidth: stage.width
            referenceHeight: stage.height
            z: 2
        }

        // Go to Time (Cmd-J). Over the picture, above the transport.
        GoToTimeSheet {
            id: goToTimeSheet
            objectName: "goToTimeSheet"
            anchors.horizontalCenter: stage.horizontalCenter
            anchors.verticalCenter: stage.verticalCenter
            player: root.controller
            dark: root.darkAppearance
            // Above Media Info and the queue (3), which a narrow window puts
            // under it.
            z: 4
            onClosed: root.returnFocus(returnItem)
        }

        AppText {
            objectName: "loadingLabel"
            anchors.centerIn: parent
            visible: root.controller.loading && !root.controller.audioTrackSwitching
            text: "Opening…"
            color: "#b8b8bd"
            font.pixelSize: 14
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }

        // The crop surface. It lives in `stage`, not in `background` beside
        // the video item, because `background` is BELOW the content item in
        // Qt Quick Controls -- an overlay down there would align with the
        // picture perfectly and never receive a single click. `stage` is
        // anchors.fill of the same window, so the alignment is identical and
        // the events arrive.
        //
        // z: 1 puts it over the picture and under the OSD (z: 2) and the Quick
        // Edit sheet (z: 1, declared later), so the chrome a user needs in order
        // to LEAVE crop mode is never underneath the thing they are dragging.
        //
        // Loaded only once crop mode has been entered, and unloaded with it:
        // a window that never crops pays nothing for this.
        Loader {
            id: cropLoader
            anchors.fill: parent
            active: root.cropMode && root.controller.hasMedia
            visible: active
            z: 1
            sourceComponent: CropOverlay {
                player: root.controller
                sourceSize: root.controller.videoDisplaySize
                lockedAspect: root.cropAspect
                videoItem: video
            }
            // Crop mode hands the keyboard to the rectangle; leaving it hands
            // the keyboard back to the Quick Edit sheet.
            onLoaded: item.forceActiveFocus(Qt.OtherFocusReason)
            onActiveChanged: {
                if (!active && root.quickEditOpen && editorLoader.item)
                    editorLoader.item.forceActiveFocus(Qt.OtherFocusReason);
            }
        }

        Component {
            id: quickEditComponent

            QuickEditSheet {
                anchors.fill: parent
                player: root.controller
                actions: root.actions
                carriesTransport: root.quickEditCarriesTransport
                shown: root.quickEditOpen
                dark: root.darkAppearance
                onShownChanged: {
                    if (shown)
                        forceActiveFocus();
                }
                cropMode: root.cropMode
                cropAspect: root.cropAspect
                onCropModeRequested: enabled => root.setCropMode(enabled)
                onCropAspectRequested: aspect => root.cropAspect = aspect
                onCloseRequested: root.closeQuickEdit()
                Component.onCompleted: root.showQuickEdit()
            }
        }

        Loader {
            id: editorLoader
            objectName: "quickEditSheet"
            // Over the subtitles and the crop rectangle, which share this z and
            // are declared earlier.
            z: 1
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.topMargin: Math.max(16, SafeArea.margins.top + 10)
            anchors.rightMargin: root.quickEditRightMargin
            anchors.bottomMargin: Math.max(16, SafeArea.margins.bottom + 16)
            width: root.quickEditWidth
            active: root.quickEditInstantiated
            sourceComponent: quickEditComponent
        }

        MediaInfoPanel {
            id: mediaInfoPanel
            objectName: "mediaInfoPanel"
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.topMargin: Math.max(16, root.titlebarInteractionHeight + 8)
            anchors.leftMargin: 16
            height: Math.min(fitHeight, parent.height - anchors.topMargin - 16)
            z: 3
            player: root.controller
            shown: root.mediaInfoOpen && root.controller.hasMedia
            dark: root.darkAppearance
            onCloseRequested: root.closeMediaInfo()
        }

        // Right side, from under the titlebar to just above the transport's
        // resting place, so it never covers the controls.
        QueuePanel {
            id: queuePanel
            objectName: "queuePanel"
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.topMargin: Math.max(16, root.titlebarInteractionHeight + 8)
            anchors.rightMargin: Math.max(16, SafeArea.margins.right + 16)
            anchors.bottomMargin: stage.height - root.defaultTransportY() + 12
            width: Math.min(340, Math.max(240, parent.width * 0.4))
            z: 3
            queue: root.queue
            player: root.controller
            shown: root.queuePanelOpen && !root.quickEditOpen
            dark: root.darkAppearance
            onCloseRequested: root.closeQueuePanel()
        }
        // View > Rotate / Flip: the native layer's transform (the mpv route
        // takes it inside the controller), then the window follows a
        // quarter turn's new shape.
        Connections {
            target: root.controller
            function onVideoTransformChanged() {
                if (root.windowChrome)
                    root.windowChrome.setVideoTransform(root.controller.videoRotation,
                        root.controller.videoFlipHorizontal, root.controller.videoFlipVertical);
                root.applyWindowAspectLock();
                if (root.windowHugsVideoActive)
                    hugsVideoResnapTimer.restart();
            }
        }
        Connections {
            target: root.queue
            function onRestoredQueueDismissed() {
                root.closeQueuePanel();
            }
            function onRestored() {
                root.queuePanelOpen = true;
            }
        }

        // The "stage" scope commands' keys (PlayerActions.qml). This filter
        // only runs while no text field holds focus, so typing those letters
        // into Quick Edit or Preferences is unaffected.
        // A Cmd/Ctrl/Option chord whose menu item is disabled falls through
        // to here as its bare letter (Shift+Cmd+H would hide the app): stage
        // keys answer only bare or Shift-modified presses.
        Keys.onPressed: event => {
            // Tab from the picture reveals the chrome before Qt Quick walks
            // the focus chain, so the faded transport can take the focus
            // (it holds itself up while a control in it has keyboard focus).
            if ((event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab) && root.controller.hasMedia) {
                root.setChromeState("countdown");
                event.accepted = false;
                return;
            }
            if (!(event.modifiers & (Qt.ControlModifier | Qt.MetaModifier | Qt.AltModifier))
                    && root.actions.triggerStageKey(event.key))
                event.accepted = true;
        }
    }

    Connections {
        target: root.controller

        function onExportSelectionRequested() {
            root.showExportDialog();
        }

        function onGenerateCaptionsRequested() {
            root.showCaptionDialog();
        }

        function onLastErrorChanged() {
            if (root.controller.lastError.length === 0) {
                if (errorDialogLoader.item)
                    errorDialogLoader.item.close();
                return;
            }
            root.showErrorDialog(root.controller.lastError, root.controller.lastErrorFile);
        }

        // Later, because the controller also signals between ending a switch
        // and updating the active track.
        function onActiveAudioTrackChanged() {
            Qt.callLater(root.settleAudioTrack);
        }

        // An action was about the file just left, and so was a track choice.
        function onSourceChanged() {
            root.audioTrackBefore = -2;
            slowAudioSwitchTimer.stop();
            if (root.noticeAction)
                root.dismissNotice();
        }

        function onLastNoticeChanged() {
            if (root.controller.lastNotice.length === 0)
                return;
            root.showNotice(root.controller.lastNotice, root.noticeActions[root.controller.lastNoticeAction]);
        }

        // A boost that vanished because the maximum-volume preference was
        // lowered under it has a visible cause: the new level appears in the
        // OSD, in this window, at the instant it is applied.
        function onLoopRestored() {
            const c = root.controller;
            volumeOsd.show("Loop is on: " + transport.formatLoopTime(c.loopStart) + " – " + transport.formatLoopTime(c.loopEnd),
                           "keptLoop");
        }
        function onVolumeClamped() {
            root.showVolumeOsd();
        }

        // Keeps the number honest for the whole time the card is up, without
        // paying for a binding when it is not. Every gesture that opens the
        // card already sets the text, so this only catches a level that moved
        // underneath an open card -- and it early-returns (no property write,
        // no layout, no frame) whenever the card is down, which is almost
        // always.
        function onVolumeChanged() {
            if (volumeOsd.owner === "volume")
                volumeOsd.text = root.volumeOsdLine();
        }

        function onMutedChanged() {
            if (volumeOsd.owner === "volume")
                volumeOsd.text = root.volumeOsdLine();
        }

        // The same "keep the open card honest" rule, for the frame-step
        // readout. A step is a commit on the native route and a decode on the
        // compatibility route, so the new position arrives a few milliseconds
        // AFTER the keypress that opened the card -- this is what makes the
        // number land on the frame you actually stepped to rather than the one
        // you left. Same early-out: nothing happens while the card is down.
        function onPositionChanged() {
            if (volumeOsd.owner === "position")
                volumeOsd.text = root.positionOsdLine();
        }

        function onPlayingChanged() {
            root.revealControls();
        }

        function onHasMediaChanged() {
            root.revealControls();
        }
    }

    // The boost has to come off an HDR file even when the user left the toggle
    // on for the SDR one before it: vividActive already reads false, and this
    // is what makes the layer agree.
    onSourceIsHdrChanged: root.applyViewingModes()

    Connections {
        target: root.windowChrome

        // Real titlebar double-clicks arrive here, not through the band's
        // TapHandler: AppKit's titlebar drag region consumes them before the
        // QML scene sees them, so the native monitor forwards them (and
        // swallows AppKit's own titlebar-zoom default). Header double-click
        // zooms to the largest screen fit (and back), same as the video --
        // the user expects macOS's titlebar-zoom feel everywhere. Actual
        // Size is the View menu's item (resizeToActualSize()).
        function onTitlebarDoubleClicked() {
            if (!root.resizeToFitScreen())
                root.toggleMaximized();
            root.revealControls();
        }
    }

    // QuickTime snaps its window to a newly opened video's aspect ratio so
    // playback fills it edge to edge with no letterbox bars. Do the same here,
    // but strictly once per source: playback can re-open the same file
    // underneath us (the native decoder falling back to compatibility playback
    // does exactly that), and a second snap would yank the window out from
    // under a size the user -- or the benchmark harness -- had just chosen.
    // (0, 0) means no video track, so the window is left alone instead of
    // being resized.
    //
    // A function rather than the body of onVideoNaturalSizeChanged because it
    // has two triggers: that size, and the backend's own answer, which can
    // arrive equal to the size held from the previous file and so change
    // nothing visible.
    function snapToSourceAspectOnce() {
        if (!root.windowChrome)
            return;
        root.applyWindowAspectLock();
        // Only the backend's answer for THIS source snaps, never the size
        // held over from the previous one.
        if (root.backendNaturalSize.width <= 0 || root.backendNaturalSize.height <= 0)
            return;
        if (root.snappedSource.toString() === root.controller.source.toString())
            return;
        // POLICY: padded fill SURVIVES a media replacement. The window is a
        // screen-sized frame the user chose to look through, and the next
        // video simply letterboxes to its own shape inside it -- exactly what
        // "fill screen, padded" means. So the QuickTime aspect snap is
        // suppressed here rather than allowed to yank the frame back onto the
        // new video's ratio.
        //
        // The source is still recorded as snapped, on purpose: the snap is a
        // one-shot that belongs to the moment the media opened, and replaying
        // it later -- when padding is eventually switched off, whose whole
        // contract is "put the window back exactly where it was" -- would
        // resize the window to a video the user opened minutes ago.
        if (root.fillScreenPadded) {
            root.snappedSource = root.controller.source;
            return;
        }
        // The benchmark harness owns the window geometry for its runs and its
        // validity checks reject any bounds change it did not make itself.
        if (root.benchmarkModeActive)
            return;
        root.snappedSource = root.controller.source;
        root.windowChrome.snapToVideoAspectRatio(root.videoNaturalSize.width, root.videoNaturalSize.height);
    }

    onVideoNaturalSizeChanged: root.snapToSourceAspectOnce()

    // Continuous "window hugs the video" upkeep. Every one of these can leave
    // the frame off-aspect while hugging is active: a resize (drag, AX/
    // AppleScript, or this very re-snap settling), the setting being flipped
    // on with bars already showing, media changing to a different aspect, or
    // fullscreen exiting back into a stale windowed frame. All three route
    // through the same debounced check; see hugsVideoResnapTimer and
    // maybeResnapToHugVideo above.
    onWidthChanged: hugsVideoResnapTimer.restart()
    onHeightChanged: hugsVideoResnapTimer.restart()
    onWindowHugsVideoActiveChanged: {
        // Arm or release AppKit's interactive aspect lock first: unticking the
        // box has to loosen the very next drag, not only the debounced snap.
        root.applyWindowAspectLock();
        hugsVideoResnapTimer.restart();
    }

    onControlsRevealedChanged: {
        if (!root.windowChrome)
            return;
        // Same duration and curve as the band's and the transport's own
        // fades, so the traffic lights travel with them.
        root.windowChrome.setTitlebarRevealed(controlsRevealed, !root.chromeInstantHide);
        // stageHover's cursorShape binding cannot deliver a blank cursor by
        // itself on the layer route: nothing repaints while the chrome is
        // hidden, so Qt only applies the shape on the next pointer event --
        // and pointer movement is exactly what reveals the chrome again.
        // NSCursor's until-mouse-moves latch hides it NOW and hands control
        // back on the same movement that brings the chrome back.
        if (!controlsRevealed && stageHover.hovered && controller.hasMedia)
            root.windowChrome.hideCursorUntilMouseMoves();
    }

    onActiveChanged: {
        if (active)
            revealControls();
        else
            hideControls();
    }

    // FULLSCREEN TRANSITIONS.
    //
    // The traffic lights. macOS does not build a second set of window buttons
    // for fullscreen; it reparents the very NSButton instances the chrome
    // fade has been writing alphaValue onto into the auto-hiding fullscreen
    // titlebar accessory. AppKit's hover-reveal then animates that
    // accessory's POSITION and never touches their alpha -- so a window that
    // entered fullscreen with the chrome faded out (alpha 0) would slide three
    // invisible buttons down under the menu bar, leaving no way to click out
    // of fullscreen. setTitlebarRevealed pins them
    // opaque whenever the window is in fullscreen
    // (src/qt/macos_window_chrome.mm); re-asserting it here is what clears
    // the latch left by the last windowed fade on the way IN, and what
    // restores this window's real revealed state on the way OUT.
    //
    // Focus. F is a "stage" key (PlayerActions.qml), so it only works while
    // `stage` actually holds focus -- and a fullscreen transition is precisely the kind of
    // window-level event that can leave focus on whatever was last clicked.
    // Taking it back here is what makes "press F again to leave" reliable.
    onVisibilityChanged: {
        stage.forceActiveFocus();
        root.reassertTitlebarControls();
        // AppKit's own fullscreen transition animation outlives this signal.
        // One deferred re-assert after it has settled, so the final word on
        // the buttons' alpha is ours and not a state observed mid-transition.
        fullscreenSettleTimer.restart();
        root.applyFloatOnTop();
    }

    // Always the window's REAL revealed state, never a fullscreen special
    // case. Whether fullscreen overrides it is AppKit's question, not QML's,
    // and only the native side can answer it honestly: Qt's `visibility`
    // flips the instant something asks for fullscreen, while AppKit's own
    // NSWindowStyleMaskFullScreen flips when the transition actually
    // completes -- and the two can disagree for a long time (or
    // forever, if AppKit declines the transition, which it does for a window
    // whose application is not active). setTitlebarControlsRevealed reads the
    // style mask and pins the buttons opaque exactly while it is set, so a
    // window Qt merely *thinks* is fullscreen still fades its chrome
    // correctly.
    function reassertTitlebarControls() {
        if (!root.windowChrome)
            return;
        root.windowChrome.setTitlebarRevealed(root.controlsRevealed, false);
    }

    Timer {
        id: fullscreenSettleTimer
        // Comfortably past AppKit's ~0.5s fullscreen transition. Single-shot
        // and armed only by a visibility change, so nothing ticks in steady
        // state.
        interval: 700
        repeat: false
        onTriggered: root.reassertTitlebarControls()
    }
}
