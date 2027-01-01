import QtQuick
import QtQuick.Window

// Every command a player window offers, defined once: label, key, enabled
// rule, check state and handler. The menu bar (AppMenuBar.qml), the window's
// key bindings (Main.qml), the transport buttons (FloatingControls.qml) and
// the test seam's verbs (src/qt/test_seams.cpp) all call trigger(), so a
// command does the same thing however it is reached.
//
// Bare keys are never NSMenu key equivalents: AppKit would deliver those
// app-wide, including into text fields (Quick Edit, Preferences), and eat
// normal typing. `scope` says how Main.qml binds the key instead: "window"
// is a window-scoped Shortcut, answered whatever holds focus; "stage" is the
// video stage's key filter, which runs only while no text field or control
// holds focus. Cmd-modified sequences are menu key equivalents and are set on
// the menu items themselves (AppMenuBar.qml).
//
// With `window` null (no window open) every command is disabled and unchecked
// and keeps its label, which is what the app-level menu bar shows then.
QtObject {
    id: actions

    required property var window
    readonly property bool hasWindow: window !== null && window !== undefined
    readonly property var controller: hasWindow ? window.controller : null
    readonly property bool mediaLoaded: hasWindow && controller.hasMedia
    readonly property bool fullScreen: hasWindow && window.visibility === Window.FullScreen
    // The window's play queue (src/qt/play_queue_controller.hpp).
    readonly property var queue: hasWindow ? window.queue : null

    component Command: QtObject {
        property string text
        // The Shortcut sequence ("window") or the key's name ("stage").
        property string key
        // The key as people call it, for tooltips.
        property string keyName: key
        // Shown after the menu label, for keys only the menu can teach.
        property bool keyInMenu: false
        property string scope
        property int keyCode: 0
        property bool autoRepeat: true
        property bool enabled: true
        property bool checkable: false
        property bool checked: false
        readonly property string menuText: keyInMenu ? text + "  " + key : text
        signal activated

        function trigger() {
            if (!enabled)
                return false;
            activated();
            return true;
        }
    }

    // "5" for a whole step, "2.5" otherwise.
    function formatSeconds(seconds) {
        return Number(seconds).toFixed(seconds % 1 === 0 ? 0 : 1);
    }

    function stepLabel(action) {
        if (!hasWindow)
            return action;
        const step = Number(appSettings.seekStepSeconds);
        return action + " " + formatSeconds(step) + (step === 1 ? " Second" : " Seconds");
    }

    readonly property Command playPause: Command {
        text: actions.mediaLoaded && actions.controller.playing ? "Pause" : "Play"
        key: "Space"
        scope: "window"
        autoRepeat: false
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.togglePlayPause();
            actions.window.revealControls();
        }
    }
    readonly property Command skipForward: Command {
        text: actions.stepLabel("Skip Forward")
        key: "Right"
        keyName: "Right Arrow"
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.skipForward();
            actions.window.revealControls();
        }
    }
    readonly property Command skipBack: Command {
        text: actions.stepLabel("Skip Back")
        key: "Left"
        keyName: "Left Arrow"
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.skipBackward();
            actions.window.revealControls();
        }
    }
    // "." / "," -- the editor convention (Premiere, Resolve, Final Cut, mpv).
    // Auto-repeat stays on: holding the key crawls through a passage.
    readonly property Command nextFrame: Command {
        text: "Next Frame"
        key: "."
        keyInMenu: true
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.stepFrame(1);
            actions.window.showPositionOsd();
            actions.window.revealControls();
        }
    }
    readonly property Command previousFrame: Command {
        text: "Previous Frame"
        key: ","
        keyInMenu: true
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.stepFrame(-1);
            actions.window.showPositionOsd();
            actions.window.revealControls();
        }
    }
    // One wheel notch (5%), the keys and the wheel being one control.
    readonly property Command volumeUp: Command {
        text: "Volume Up"
        key: "Up"
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: actions.window.nudgeVolume(0.05)
    }
    readonly property Command volumeDown: Command {
        text: "Volume Down"
        key: "Down"
        scope: "window"
        enabled: actions.mediaLoaded
        onActivated: actions.window.nudgeVolume(-0.05)
    }
    readonly property Command seekToStart: Command {
        text: "Seek to Start"
        enabled: actions.mediaLoaded
        onActivated: actions.controller.seekTo(0)
    }
    readonly property Command mute: Command {
        text: "Mute"
        key: "M"
        keyCode: Qt.Key_M
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded
        checkable: true
        checked: actions.hasWindow && actions.controller.muted
        onActivated: {
            actions.controller.toggleMute();
            actions.window.showVolumeOsd();
        }
    }
    readonly property Command captions: Command {
        text: "Subtitles"
        enabled: actions.hasWindow
        checkable: true
        checked: actions.hasWindow && actions.controller.captionsVisible
        onActivated: actions.controller.toggleCaptions()
    }
    readonly property Command loadSubtitles: Command {
        text: "Load Subtitle File…"
        enabled: actions.mediaLoaded
        onActivated: actions.window.showSubtitleDialog()
    }
    readonly property Command quickEdit: Command {
        text: "Quick Edit"
        key: "E"
        keyCode: Qt.Key_E
        scope: "stage"
        enabled: actions.hasWindow
        onActivated: actions.window.toggleQuickEdit()
    }
    // Escape unwinds one level at a time: Go to Time (whose own Escape needs
    // focus inside it), crop adjustment, then the sheet.
    // A stage key, so it never fires from inside one of the sheet's fields.
    readonly property Command dismissEdit: Command {
        key: "Escape"
        keyCode: Qt.Key_Escape
        scope: "stage"
        enabled: actions.hasWindow && (actions.window.goToTimeOpen || actions.window.cropMode || actions.window.quickEditOpen)
        onActivated: {
            if (actions.window.goToTimeOpen)
                actions.window.closeGoToTime();
            else if (actions.window.cropMode)
                actions.window.setCropMode(false);
            else
                actions.window.closeQuickEdit();
        }
    }
    readonly property Command fullScreenToggle: Command {
        text: actions.fullScreen ? "Exit Full Screen" : "Enter Full Screen"
        key: "F"
        keyCode: Qt.Key_F
        scope: "stage"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.window.visibility = actions.fullScreen ? Window.Windowed : Window.FullScreen;
            actions.window.revealControls();
        }
    }
    // Escape leaves full screen whatever holds focus: a focused button can
    // swallow a stage key, and being unable to leave full screen is not
    // cosmetic. It stands down while Quick Edit owns Escape.
    readonly property Command leaveFullScreen: Command {
        key: "Escape"
        scope: "window"
        enabled: actions.fullScreen && !actions.window.quickEditOpen && !actions.window.goToTimeOpen
        onActivated: {
            actions.window.visibility = Window.Windowed;
            actions.window.revealControls();
        }
    }
    readonly property Command actualSize: Command {
        text: "Actual Size"
        enabled: actions.mediaLoaded
        onActivated: actions.window.resizeToActualSize()
    }
    readonly property Command fitToScreen: Command {
        text: "Fit to Screen"
        enabled: actions.mediaLoaded
        onActivated: actions.window.resizeToFitScreen()
    }
    // Full screen owns the frame outright; padding underneath it would be
    // invisible and a frame AppKit would fight on the way out.
    readonly property Command fillScreenPadded: Command {
        text: "Fill Screen (Padded)"
        enabled: actions.mediaLoaded && !actions.fullScreen
        checkable: true
        checked: actions.hasWindow && actions.window.fillScreenPadded
        onActivated: actions.window.toggleFillScreenPadded()
    }
    readonly property Command windowHugsVideo: Command {
        text: "Window Hugs Video"
        enabled: actions.hasWindow
        checkable: true
        checked: appSettings.windowHugsVideo
        onActivated: appSettings.windowHugsVideo = !appSettings.windowHugsVideo
    }
    // Disabled for an HDR source: it already uses the display's extended
    // range, and a boost on top would only clip its highlights.
    readonly property Command vivid: Command {
        text: "Vivid Boost"
        key: "V"
        keyCode: Qt.Key_V
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded && actions.window.vividAvailable
        checkable: true
        checked: actions.hasWindow && actions.window.vividActive
        onActivated: actions.window.toggleVividBoost()
    }
    readonly property Command theater: Command {
        text: "Theater Dim"
        key: "T"
        keyCode: Qt.Key_T
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded
        checkable: true
        checked: actions.hasWindow && actions.window.theaterDimEnabled
        onActivated: actions.window.toggleTheaterDim()
    }
    // Pause every window, then hide the app; unhiding leaves them paused.
    readonly property Command hideAndPauseAll: Command {
        text: "Hide and Pause All"
        key: "H"
        keyCode: Qt.Key_H
        scope: "stage"
        enabled: actions.hasWindow
        onActivated: appHost.hideAndPauseAll()
    }
    // The titlebar's reveal chevron, as a command so it has a menu item and
    // keyboard route too (the chevron itself is in the Tab chain).
    readonly property Command showInFinder: Command {
        text: "Show in Finder"
        enabled: actions.mediaLoaded && actions.window.titleRevealable
        onActivated: actions.window.revealInFinder()
    }
    readonly property Command closeWindow: Command {
        text: "Close Window"
        enabled: actions.hasWindow
        onActivated: actions.window.close()
    }

    // Chapters (Playback > Chapters). Their keys are Cmd-Shift-Right/Left,
    // QuickTime's, set as menu key equivalents in AppMenuBar.qml. Both go
    // through seekTo, so both routes serve them; the OSD names where it went.
    readonly property bool hasChapters: actions.mediaLoaded && actions.controller.chapters.length > 0
    // AppKit delivers menu key equivalents even into text fields, where
    // Cmd-Shift-Left/Right select to the line's start/end: stand down while
    // one of the window's fields can have focus.
    readonly property bool chapterKeysFree: actions.hasChapters && !actions.window.goToTimeOpen
        && !actions.window.quickEditOpen && !actions.window.mediaInfoOpen
    readonly property Command nextChapter: Command {
        text: "Next Chapter"
        enabled: actions.chapterKeysFree
        onActivated: actions.window.showChapterOsd(actions.controller.nextChapter())
    }
    readonly property Command previousChapter: Command {
        text: "Previous Chapter"
        enabled: actions.chapterKeysFree
        onActivated: actions.window.showChapterOsd(actions.controller.previousChapter())
    }
    // Cmd-J, VLC's, as a menu key equivalent (AppMenuBar.qml).
    readonly property Command goToTime: Command {
        text: "Go to Time…"
        enabled: actions.mediaLoaded
        onActivated: actions.window.showGoToTime()
    }
    // Playback > Loop. "L" (free here; mpv's is lower-case l) cycles A -> B
    // -> cleared; the menu shows it beside the item it would do next.
    // Playback wraps to A at B on both routes (the controller seeks); a
    // manual seek outside the loop keeps it, as mpv does.
    readonly property bool loopHasStart: actions.hasWindow && actions.controller.loopStart >= 0
    readonly property bool loopActive: actions.hasWindow && actions.controller.loopEnd >= 0
    readonly property Command setLoopPoint: Command {
        key: "L"
        keyCode: Qt.Key_L
        scope: "stage"
        enabled: actions.mediaLoaded
        onActivated: actions.window.showLoopOsd(actions.controller.cycleAbLoop())
    }
    readonly property Command loopStart: Command {
        text: "Set Loop Start"
        key: "L"
        keyInMenu: !actions.loopHasStart
        enabled: actions.mediaLoaded
        onActivated: actions.setLoopEnd(false, actions.controller.position)
    }
    readonly property Command loopEnd: Command {
        text: "Set Loop End"
        key: "L"
        keyInMenu: actions.loopHasStart && !actions.loopActive
        enabled: actions.mediaLoaded
        onActivated: actions.setLoopEnd(true, actions.controller.position)
    }
    readonly property Command clearLoop: Command {
        text: "Clear Loop"
        key: "L"
        keyInMenu: actions.loopActive
        enabled: actions.loopHasStart
        onActivated: {
            actions.controller.clearAbLoop();
            actions.window.showLoopOsd(0);
        }
    }
    // Also the timeline's right-click menu, at the time clicked.
    function setLoopEnd(end, seconds) {
        window.showLoopOsd(controller.setLoopPoint(end, seconds));
    }
    readonly property Command loopChapter: Command {
        text: "Loop This Chapter"
        enabled: actions.hasChapters && actions.controller.currentChapter >= 0
        onActivated: {
            const c = actions.controller;
            const next = c.chapters[c.currentChapter + 1];
            actions.window.showLoopOsd(c.setLoop(c.chapters[c.currentChapter].start, next ? next.start : c.duration));
        }
    }
    readonly property Command loopSubtitle: Command {
        text: "Loop Current Subtitle Line"
        enabled: actions.mediaLoaded && (actions.controller.subtitleText.length > 0 || actions.controller.subtitleBitmapVisible)
        onActivated: actions.window.showLoopOsd(actions.controller.loopSubtitleLine())
    }
    // Subtitle delay, 100 ms a press within +-60 s. VLC's G/H would collide
    // with Hide and Pause All (H), so these are mpv's: Z earlier, X later.
    function subtitleDelayLabel(seconds) {
        const tenths = Math.round(seconds * 10) / 10;
        return (tenths > 0 ? "+" : tenths < 0 ? "−" : "") + Math.abs(tenths).toFixed(1) + " s";
    }
    readonly property Command subtitleDelayLater: Command {
        text: "Subtitle Delay +100 ms"
        key: "X"
        keyCode: Qt.Key_X
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.adjustSubtitleDelay(0.1);
            actions.window.showSubtitleDelayOsd();
        }
    }
    readonly property Command subtitleDelayEarlier: Command {
        text: "Subtitle Delay −100 ms"
        key: "Z"
        keyCode: Qt.Key_Z
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded
        onActivated: {
            actions.controller.adjustSubtitleDelay(-0.1);
            actions.window.showSubtitleDelayOsd();
        }
    }
    readonly property Command subtitleDelayReset: Command {
        text: actions.hasWindow && actions.controller.subtitleDelay !== 0
            ? "Reset Subtitle Delay (" + actions.subtitleDelayLabel(actions.controller.subtitleDelay) + ")"
            : "Reset Subtitle Delay"
        enabled: actions.mediaLoaded && actions.controller.subtitleDelay !== 0
        onActivated: {
            actions.controller.setSubtitleDelay(0);
            actions.window.showSubtitleDelayOsd();
        }
    }
    // Audio delay, 100 ms a press within +-10 s: K later, J earlier (VLC's
    // pair; free here). Only the compatibility route can shift audio; on the
    // native route the Audio menu says why instead.
    readonly property bool audioDelayAvailable: actions.mediaLoaded && actions.controller.audioDelayAvailable
    readonly property Command nextAudioTrack: Command {
        text: "Next Audio Track"
        key: "A"
        keyCode: Qt.Key_A
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded && !actions.controller.audioTrackSwitching && actions.controller.audioTracks.length > 1
        onActivated: {
            const c = actions.controller;
            const next = (c.activeAudioTrack + 1) % c.audioTracks.length;
            actions.window.chooseAudioTrack(next);
        }
    }
    readonly property Command nextSubtitleTrack: Command {
        text: "Next Subtitle Track"
        key: "S"
        keyCode: Qt.Key_S
        keyInMenu: true
        scope: "stage"
        enabled: actions.mediaLoaded && actions.controller.subtitleTracks.length > 0
        onActivated: {
            const c = actions.controller;
            const tracks = c.subtitleTracks;
            const next = tracks.findIndex(track => track.id === c.activeSubtitleTrack) + 1;
            const track = tracks[next];
            c.selectSubtitleTrack(track ? track.id : -1);
            actions.window.showSubtitleTrackOsd(track ? track.label : "Off");
        }
    }

    readonly property Command audioDelayLater: Command {
        text: "Audio Delay +100 ms"
        key: "K"
        keyCode: Qt.Key_K
        keyInMenu: true
        scope: "stage"
        enabled: actions.audioDelayAvailable
        onActivated: {
            actions.controller.adjustAudioDelay(0.1);
            actions.window.showAudioDelayOsd();
        }
    }
    readonly property Command audioDelayEarlier: Command {
        text: "Audio Delay −100 ms"
        key: "J"
        keyCode: Qt.Key_J
        keyInMenu: true
        scope: "stage"
        enabled: actions.audioDelayAvailable
        onActivated: {
            actions.controller.adjustAudioDelay(-0.1);
            actions.window.showAudioDelayOsd();
        }
    }
    readonly property Command audioDelayReset: Command {
        text: actions.hasWindow && actions.controller.audioDelay !== 0
            ? "Reset Audio Delay (" + actions.subtitleDelayLabel(actions.controller.audioDelay) + ")"
            : "Reset Audio Delay"
        enabled: actions.audioDelayAvailable && actions.controller.audioDelay !== 0
        onActivated: {
            actions.controller.setAudioDelay(0);
            actions.window.showAudioDelayOsd();
        }
    }
    // Next File / Previous File: ">" and "<", mpv's playlist keys, beside the
    // "." / "," frame step. Both are disabled at the queue's ends unless
    // Repeat All wraps. Previous File more than three seconds into a file
    // restarts it instead (PlayQueueController::kRestartThresholdSeconds).
    readonly property Command nextFile: Command {
        text: "Next File"
        key: ">"
        keyInMenu: true
        scope: "window"
        autoRepeat: false
        enabled: actions.hasWindow && actions.queue.canNext
        onActivated: {
            actions.queue.next();
            actions.window.revealControls();
        }
    }
    readonly property Command previousFile: Command {
        text: "Previous File"
        key: "<"
        keyInMenu: true
        scope: "window"
        autoRepeat: false
        enabled: actions.hasWindow && actions.queue.canPrevious
        onActivated: {
            actions.queue.previous();
            actions.window.revealControls();
        }
    }
    // This window's repeat mode, one or neither checked. It starts from
    // Preferences > "When a video ends", and choosing there again resets it
    // (PlayQueueController), so a mark here is what this window will do.
    readonly property Command loopVideo: Command {
        text: "Loop This Video"
        enabled: actions.hasWindow
        checkable: true
        checked: actions.hasWindow && actions.queue.repeatMode === 1
        onActivated: actions.queue.repeatMode = checked ? 0 : 1
    }
    readonly property Command repeatAll: Command {
        text: "Repeat All"
        enabled: actions.hasWindow
        checkable: true
        checked: actions.hasWindow && actions.queue.repeatMode === 2
        onActivated: actions.queue.repeatMode = checked ? 0 : 2
    }

    readonly property Command floatOnTop: Command {
        text: "Float on Top"
        enabled: actions.hasWindow
        checkable: true
        checked: actions.hasWindow && actions.window.floatOnTop
        onActivated: actions.window.toggleFloatOnTop()
    }

    // The frame on screen, without subtitles or controls. Menu key
    // equivalents (AppMenuBar.qml): Cmd-Option-S, VLC's, and Cmd-Option-C.
    readonly property bool hasVideo: actions.mediaLoaded && !actions.controller.loading
        && actions.controller.videoDisplaySize.width > 0
    // The native scene-graph presentation (WAM_PRESENTATION=scenegraph) keeps
    // no frame to read back, so there the commands are disabled and say why.
    readonly property bool screenshotUnavailable: actions.mediaLoaded && actions.controller.nativeRoute
        && !layerPresentation
    readonly property Command saveScreenshot: Command {
        text: actions.screenshotUnavailable ? "Save Screenshot (unavailable with scene-graph presentation)"
                                            : "Save Screenshot"
        enabled: actions.hasVideo && !actions.screenshotUnavailable
        onActivated: actions.controller.saveScreenshot()
    }
    readonly property Command copyScreenshot: Command {
        text: actions.screenshotUnavailable ? "Copy Screenshot (unavailable with scene-graph presentation)"
                                            : "Copy Screenshot"
        enabled: actions.hasVideo && !actions.screenshotUnavailable
        onActivated: actions.controller.copyScreenshot()
    }

    // The Media Info card (MediaInfoPanel.qml); Cmd-I in the menu.
    readonly property Command mediaInfo: Command {
        text: "Media Info"
        enabled: actions.mediaLoaded
        checkable: true
        checked: actions.hasWindow && actions.window.mediaInfoOpen
        onActivated: actions.window.toggleMediaInfo()
    }
    readonly property Command closeMediaInfo: Command {
        key: "Escape"
        keyCode: Qt.Key_Escape
        scope: "stage"
        enabled: actions.hasWindow && actions.window.mediaInfoOpen
        onActivated: actions.window.closeMediaInfo()
    }

    // The queue panel (QueuePanel.qml). Q is free here; View > Queue.
    readonly property Command queuePanel: Command {
        text: "Queue"
        key: "Q"
        keyCode: Qt.Key_Q
        keyInMenu: true
        scope: "stage"
        enabled: actions.hasWindow
        checkable: true
        checked: actions.hasWindow && actions.window.queuePanelOpen
        onActivated: actions.window.toggleQueuePanel()
    }

    // Text subtitle size and position, app-wide and persisted (AppSettings).
    // "=" / "-" are free stage keys; Shift-Up/Down are window keys that
    // stand down while a text field can have focus (they select text there).
    // Both routes draw text subtitles in Main.qml's subtitle layer, so these
    // act the same on each; bitmap subtitles keep their authored size and
    // place.
    readonly property bool subtitleFieldsClosed: actions.hasWindow && !actions.window.goToTimeOpen
        && !actions.window.quickEditOpen && !actions.window.mediaInfoOpen
    function stepSubtitleScale(steps) {
        appSettings.subtitleScale = appSettings.subtitleScale + steps * appSettings.subtitleScaleStep;
        actions.window.showSubtitleAppearanceOsd("size");
    }
    function stepSubtitleRaise(steps) {
        appSettings.subtitleRaise = appSettings.subtitleRaise + steps * appSettings.subtitleRaiseStep;
        actions.window.showSubtitleAppearanceOsd("position");
    }
    readonly property Command subtitleBigger: Command {
        text: "Bigger Subtitles"
        key: "="
        keyCode: Qt.Key_Equal
        keyInMenu: true
        scope: "stage"
        enabled: actions.hasWindow && appSettings.subtitleScale < appSettings.maximumSubtitleScale
        onActivated: actions.stepSubtitleScale(1)
    }
    readonly property Command subtitleSmaller: Command {
        text: "Smaller Subtitles"
        key: "-"
        keyCode: Qt.Key_Minus
        keyInMenu: true
        scope: "stage"
        enabled: actions.hasWindow && appSettings.subtitleScale > appSettings.minimumSubtitleScale
        onActivated: actions.stepSubtitleScale(-1)
    }
    readonly property Command subtitleSizeReset: Command {
        text: actions.hasWindow && appSettings.subtitleScale !== 100
            ? "Reset Subtitle Size (" + appSettings.subtitleScale + "%)" : "Reset Subtitle Size"
        enabled: actions.hasWindow && appSettings.subtitleScale !== 100
        onActivated: {
            appSettings.subtitleScale = 100;
            actions.window.showSubtitleAppearanceOsd("size");
        }
    }
    readonly property Command subtitleRaise: Command {
        text: "Raise Subtitles"
        key: "Shift+Up"
        keyName: "Shift-Up Arrow"
        keyInMenu: true
        scope: "window"
        enabled: actions.subtitleFieldsClosed && appSettings.subtitleRaise < appSettings.maximumSubtitleRaise
        onActivated: actions.stepSubtitleRaise(1)
    }
    readonly property Command subtitleLower: Command {
        text: "Lower Subtitles"
        key: "Shift+Down"
        keyName: "Shift-Down Arrow"
        keyInMenu: true
        scope: "window"
        enabled: actions.subtitleFieldsClosed && appSettings.subtitleRaise > 0
        onActivated: actions.stepSubtitleRaise(-1)
    }
    readonly property Command subtitlePositionReset: Command {
        text: "Reset Subtitle Position"
        enabled: actions.hasWindow && appSettings.subtitleRaise > 0
        onActivated: {
            appSettings.subtitleRaise = 0;
            actions.window.showSubtitleAppearanceOsd("position");
        }
    }

    // View > Rotate / Flip (QuickTime's keys, Cmd-L/Cmd-R and Cmd-Shift-H/V,
    // set in AppMenuBar.qml). Per window, reset when another file opens.
    // The native scene-graph presentation (WAM_PRESENTATION=scenegraph)
    // cannot turn its picture, so the commands say so there.
    readonly property bool transformUnavailable: actions.screenshotUnavailable
    function transformText(label) {
        return actions.transformUnavailable ? label + " (unavailable with scene-graph presentation)" : label;
    }
    readonly property bool canTransform: actions.hasVideo && !actions.transformUnavailable
    readonly property Command rotateLeft: Command {
        text: actions.transformText("Rotate Left")
        enabled: actions.canTransform
        onActivated: {
            actions.controller.rotateVideo(-1);
            actions.window.announceVideoTransform();
        }
    }
    readonly property Command rotateRight: Command {
        text: actions.transformText("Rotate Right")
        enabled: actions.canTransform
        onActivated: {
            actions.controller.rotateVideo(1);
            actions.window.announceVideoTransform();
        }
    }
    readonly property Command flipHorizontal: Command {
        text: actions.transformText("Flip Horizontal")
        enabled: actions.canTransform
        checkable: true
        checked: actions.hasWindow && actions.controller.videoFlipHorizontal
        onActivated: {
            actions.controller.flipVideo(true);
            actions.window.announceVideoTransform();
        }
    }
    readonly property Command flipVertical: Command {
        text: actions.transformText("Flip Vertical")
        enabled: actions.canTransform
        checkable: true
        checked: actions.hasWindow && actions.controller.videoFlipVertical
        onActivated: {
            actions.controller.flipVideo(false);
            actions.window.announceVideoTransform();
        }
    }
    readonly property Command resetTransform: Command {
        text: "Reset Rotation and Flip"
        enabled: actions.hasWindow && (actions.controller.videoRotation !== 0
            || actions.controller.videoFlipHorizontal || actions.controller.videoFlipVertical)
        onActivated: {
            actions.controller.resetVideoTransform();
            actions.window.announceVideoTransform();
        }
    }
    // mpv's deinterlacer on the compatibility route. The native route has
    // none (VideoToolbox decodes fields as they are), so it is disabled there
    // and says why.
    readonly property Command deinterlace: Command {
        text: actions.mediaLoaded && actions.controller.nativeRoute
            ? "Deinterlace (compatibility route only)" : "Deinterlace"
        enabled: actions.mediaLoaded && !actions.controller.nativeRoute
        checkable: true
        checked: actions.hasWindow && actions.controller.deinterlace
        onActivated: actions.controller.setDeinterlace(!actions.controller.deinterlace)
    }

    readonly property var all: [
        playPause, skipForward, skipBack, nextFrame, previousFrame, volumeUp, volumeDown,
        seekToStart, mute, captions, loadSubtitles, quickEdit, dismissEdit, fullScreenToggle,
        leaveFullScreen, actualSize, fitToScreen, fillScreenPadded, windowHugsVideo, vivid,
        theater, hideAndPauseAll, showInFinder, closeWindow,
        nextChapter, previousChapter, goToTime,
        loopVideo, setLoopPoint, loopStart, loopEnd, clearLoop, loopChapter, loopSubtitle,
        subtitleDelayLater, subtitleDelayEarlier, subtitleDelayReset,
        nextFile, previousFile, repeatAll,
        floatOnTop,
        saveScreenshot, copyScreenshot, mediaInfo, closeMediaInfo,
        nextAudioTrack, nextSubtitleTrack, audioDelayLater, audioDelayEarlier, audioDelayReset,
        queuePanel,
        subtitleBigger, subtitleSmaller, subtitleSizeReset, subtitleRaise, subtitleLower, subtitlePositionReset,
        rotateLeft, rotateRight, flipHorizontal, flipVertical, resetTransform, deinterlace
    ]
    readonly property var windowKeyed: all.filter(command => command.scope === "window")

    // The video stage's key filter. True when a stage command took the key.
    function triggerStageKey(keyCode) {
        for (const command of all) {
            if (command.scope === "stage" && command.keyCode === keyCode && command.trigger())
                return true;
        }
        return false;
    }
}
