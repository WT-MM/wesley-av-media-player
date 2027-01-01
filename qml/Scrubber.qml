import QtQuick
import QtQuick.Controls

Slider {
    id: control

    property real mediaPosition: 0
    // The media the position belongs to; a change ends any wait for a seek
    // committed into the previous one.
    property url source
    property real previewPosition: 0
    //   "idle"      the handle shows mediaPosition
    //   "scrubbing" a pointer drag: previews are paced at frame cadence and
    //               the pacer fields below mean something only here
    //   "settling"  a seek was committed: the handle holds previewPosition
    //               until playback reaches it or seekSettleTimer gives up
    // Only setPhase changes it; it also owns seekSettleTimer.
    property string phase: "idle"
    // Pacer state, reset on entering "scrubbing"; -1 means no target.
    property real pendingSeek: -1
    property real lastPreviewSeek: -1
    property real previewCadenceElapsed: 0
    property color accentColor: "#f1f1f2"
    property string accessibleName: "Playback position"
    // The position in words ("1:05 of 3:20"), spoken as the slider's value
    // (AXValueDescription, see macos_window_chrome.hpp) instead of seconds
    // to two decimals.
    property string accessibleValueText: ""
    // PlayerController.chapters: [{start, title}], ascending. Each start after
    // the first gets a tick on the track, and the chapter under the pointer
    // (or under a drag) is named above it, after the time.
    property var chapters: []
    // The A-B loop (seconds, -1 unset): a band over the track between them,
    // or a single mark at A while only A is set. Both ends of a band can be
    // dragged; the owner hears about it when the drag ends.
    property real loopStart: -1
    property real loopEnd: -1
    readonly property string loopDescription: loopStart < 0 ? "" : "Loop start " + formatLoopTime(loopStart)
        + (loopEnd >= 0 ? ", end " + formatLoopTime(loopEnd) : "") + "."
    readonly property LoopHandle activeLoopHandle: loopStartHandle.active ? loopStartHandle
        : loopEndHandle.active ? loopEndHandle : null
    readonly property bool loopBusy: loopMenu.visible || loopStartHandle.dragging || loopEndHandle.dragging
    readonly property real hoverSeconds: scrubbing ? previewPosition : valueForPointer(scrubArea.mouseX)
    // hoverSeconds as the owner writes times; empty when there is nothing to
    // seek in, which hides the label.
    property string hoverTimeText: ""
    readonly property string currentChapterTitle: chapterTitleAt(displayPosition)
    readonly property string hoverChapterTitle: chapterTitleAt(hoverSeconds)
    readonly property real previewCadenceSeconds: 0.016
    readonly property bool scrubbing: scrubArea.pressed
    readonly property real displayPosition: phase === "idle"
        ? boundedValue(mediaPosition)
        : boundedValue(previewPosition)
    signal previewSeekRequested(real seconds)
    signal seekRequested(real seconds)
    // The right-click menu: one end at the time clicked, or no loop.
    signal loopPointRequested(bool end, real seconds)
    signal loopClearRequested
    // An end was dragged or stepped.
    signal loopRequested(real start, real end)

    from: 0
    to: 1
    value: displayPosition
    // Match WAM's global/VLC-style transport shortcuts even while the
    // timeline owns keyboard focus. A duration-relative step would make the
    // same Right Arrow key seek by a different amount after clicking the
    // scrubber.
    stepSize: 5
    hoverEnabled: true
    focusPolicy: Qt.StrongFocus
    live: true

    Accessible.role: Accessible.Slider
    Accessible.name: accessibleName
    Accessible.description: "Left and Right Arrow seek; Home and End jump to the start and end."
        + (currentChapterTitle ? " Chapter: " + currentChapterTitle + "." : "")
        + (loopDescription ? " " + loopDescription : "")
    Accessible.onIncreaseAction: adjustBy(stepSize)
    Accessible.onDecreaseAction: adjustBy(-stepSize)

    function boundedValue(candidate) {
        if (!isFinite(candidate))
            return from;
        return Math.max(from, Math.min(to, candidate));
    }

    function valueForPointer(pointerX) {
        if (availableWidth <= 0)
            return from;
        let normalized = Math.max(0, Math.min(1, (pointerX - leftPadding) / availableWidth));
        if (mirrored)
            normalized = 1 - normalized;
        // Interpolate directly instead of through Slider.valueAt(): valueAt()
        // rounds its result through stepSize, and stepSize is the five-second
        // keyboard step; routing pointer motion through it would quantize every
        // drag onto five-second stops and the handle would never sit where the
        // pointer is. Keyboard stepping uses stepSize; only pointer scrubbing
        // is continuous.
        return from + (to - from) * normalized;
    }

    // "1:02.5", "1:00:02.5": a loop end is set to the tenth.
    function formatLoopTime(seconds) {
        const tenths = Math.round(seconds * 10);
        const total = Math.floor(tenths / 10);
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        return (hours > 0 ? hours + ":" + String(minutes).padStart(2, "0") : minutes)
            + ":" + String(total % 60).padStart(2, "0") + "." + tenths % 10;
    }

    function xForValue(seconds) {
        return leftPadding + (boundedValue(seconds) - from) / Math.max(1e-9, to - from) * availableWidth;
    }

    // The title of the chapter containing `seconds` ("Chapter N" when the
    // file names none), or "" before the first chapter or with none.
    function chapterTitleAt(seconds) {
        let index = -1;
        // The controller's 0.05 s tolerance (media::chapters::kStartToleranceSeconds).
        for (let i = 0; i < chapters.length && chapters[i].start <= seconds + 0.05; ++i)
            index = i;
        if (index < 0)
            return "";
        return chapters[index].title.length > 0 ? chapters[index].title : "Chapter " + (index + 1);
    }

    function samePreviewTarget(left, right) {
        return left >= 0 && right >= 0 && left === right;
    }

    function setPhase(next) {
        phase = next;
        if (next === "settling")
            seekSettleTimer.restart();
        else
            seekSettleTimer.stop();
    }

    function beginPreviewPacing() {
        pendingSeek = -1;
        lastPreviewSeek = -1;
        previewCadenceElapsed = 0;
        setPhase("scrubbing");
    }

    function queuePreviewSeek(seconds) {
        if (samePreviewTarget(seconds, pendingSeek))
            return;
        if (samePreviewTarget(seconds, lastPreviewSeek)) {
            // Returning to the last submitted point cancels a newer queued
            // approximation instead of emitting the same target twice.
            pendingSeek = -1;
            return;
        }
        pendingSeek = seconds;
        if (lastPreviewSeek < 0)
            dispatchPendingSeek();
    }

    function dispatchPendingSeek() {
        if (pendingSeek < 0)
            return;
        const seconds = pendingSeek;
        pendingSeek = -1;
        if (samePreviewTarget(seconds, lastPreviewSeek))
            return;
        lastPreviewSeek = seconds;
        previewSeekRequested(seconds);
    }

    function advancePreviewPacer(frameSeconds) {
        if (phase !== "scrubbing" || !isFinite(frameSeconds) || frameSeconds <= 0)
            return;
        const elapsed = previewCadenceElapsed + frameSeconds;
        if (pendingSeek >= 0 && elapsed >= previewCadenceSeconds) {
            // Preserve the fractional frame remainder. This alternates two
            // and three display frames on 144 Hz panels instead of falling
            // permanently to 48 Hz, while still emitting at most once per
            // rendered frame.
            previewCadenceElapsed = Math.min(
                previewCadenceSeconds,
                Math.max(0, elapsed - previewCadenceSeconds));
            dispatchPendingSeek();
            return;
        }
        // Once a full cadence is available, keep that budget so the next
        // distinct pointer target is sampled on the very next rendered frame.
        previewCadenceElapsed = Math.min(previewCadenceSeconds, elapsed);
    }

    function previewAt(pointerX) {
        previewPosition = boundedValue(valueForPointer(pointerX));
        // Send the first preview immediately. Later pointer updates only
        // replace one pending target while the visual handle remains live.
        queuePreviewSeek(previewPosition);
    }

    function finishScrub(pointerX, updateFromPointer) {
        if (updateFromPointer)
            previewPosition = boundedValue(valueForPointer(pointerX));
        previewCadenceElapsed = 0;
        pendingSeek = -1;
        lastPreviewSeek = -1;
        setPhase("settling");

        // Always commit the release position. A coalesced update may otherwise
        // leave playback one pointer event behind the handle.
        seekRequested(previewPosition);
    }

    // A keyboard or accessibility seek. During a drag the drag keeps the
    // handle; its release commits and settles.
    function commitSeek(target) {
        previewPosition = boundedValue(target);
        if (phase !== "scrubbing")
            setPhase("settling");
        seekRequested(previewPosition);
    }

    function adjustBy(delta) {
        commitSeek(displayPosition + delta);
    }

    onMediaPositionChanged: {
        if (phase !== "settling")
            return;
        const tolerance = Math.max(0.08, Math.min(0.75, stepSize / 2));
        if (Math.abs(boundedValue(mediaPosition) - previewPosition) <= tolerance)
            setPhase("idle");
    }

    onSourceChanged: {
        if (phase === "settling")
            setPhase("idle");
    }

    Keys.priority: Keys.BeforeItem
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Left || event.key === Qt.Key_Down) {
            adjustBy(-stepSize);
            event.accepted = true;
        } else if (event.key === Qt.Key_Right || event.key === Qt.Key_Up) {
            adjustBy(stepSize);
            event.accepted = true;
        } else if (event.key === Qt.Key_Home) {
            commitSeek(from);
            event.accepted = true;
        } else if (event.key === Qt.Key_End) {
            commitSeek(to);
            event.accepted = true;
        } else if (event.key === Qt.Key_PageDown) {
            adjustBy(-Math.max(stepSize * 10, (to - from) / 10));
            event.accepted = true;
        } else if (event.key === Qt.Key_PageUp) {
            adjustBy(Math.max(stepSize * 10, (to - from) / 10));
            event.accepted = true;
        }
    }

    FrameAnimation {
        id: previewFramePacer
        running: control.phase === "scrubbing"
        onTriggered: control.advancePreviewPacer(frameTime)
    }

    Timer {
        id: seekSettleTimer
        interval: 1500
        repeat: false
        onTriggered: control.setPhase("idle")
    }

    background: Item {
        x: control.leftPadding
        y: control.topPadding + control.availableHeight / 2 - 1
        width: control.availableWidth
        height: 2

        Rectangle {
            anchors.fill: parent
            radius: height / 2
            color: "#70ffffff"
        }

        Rectangle {
            width: control.visualPosition * parent.width
            height: parent.height
            radius: height / 2
            color: control.accentColor
        }

        Rectangle {
            objectName: "abLoopBand"
            readonly property real span: Math.max(1e-9, control.to - control.from)
            readonly property real start: control.boundedValue(control.loopEnd >= 0 ? loopStartHandle.value : control.loopStart)
            readonly property real end: control.boundedValue(loopEndHandle.value)
            visible: control.loopStart >= 0
            x: Math.round((start - control.from) / span * parent.width) - (control.loopEnd >= 0 ? 0 : 1)
            width: control.loopEnd >= 0 ? Math.max(2, Math.round((end - start) / span * parent.width)) : 2
            y: -2
            height: 6
            radius: 2
            color: appHost.increaseContrast ? "#ffffff" : "#d9f5b942"
            border.width: appHost.increaseContrast ? 1 : 0
            border.color: "#17181b"
        }

        // Chapter ticks: taller than the track, so they read over both its
        // played and unplayed parts.
        Repeater {
            model: control.chapters
            delegate: Rectangle {
                required property var modelData
                readonly property real fraction: (modelData.start - control.from) / Math.max(1e-9, control.to - control.from)
                visible: fraction > 0 && fraction < 1
                x: Math.round(fraction * parent.width) - 1
                y: -4
                width: 2
                height: 10
                radius: 1
                color: "#ffffff"
            }
        }
    }

    // The time under the pointer, and its chapter's name, above the pointer;
    // or the loop end being dragged, stepped or pointed at, above that end.
    Rectangle {
        objectName: "chapterHoverLabel"
        visible: control.hoverTimeText.length > 0
            && (scrubArea.containsMouse || control.scrubbing || control.activeLoopHandle !== null)
        readonly property real anchorX: control.xForValue(control.activeLoopHandle ? control.activeLoopHandle.value : control.hoverSeconds)
        x: Math.max(0, Math.min(control.width - width, anchorX - width / 2))
        y: -height - 2
        width: Math.min(hoverText.implicitWidth + 12, Math.max(60, control.width))
        height: hoverText.implicitHeight + 6
        radius: 5
        color: appHost.reduceTransparency ? "#1b1c20" : "#e01b1c20"
        border.width: 0.5
        border.color: "#40ffffff"
        Accessible.ignored: true

        AppText {
            id: hoverText
            anchors.centerIn: parent
            width: parent.width - 12
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            text: control.activeLoopHandle
                ? control.activeLoopHandle.Accessible.name + " " + control.activeLoopHandle.accessibleValueText
                : control.hoverTimeText + (control.hoverChapterTitle.length > 0 ? " · " + control.hoverChapterTitle : "")
            color: "#ffffff"
            font.pixelSize: 11
            font.weight: Font.Medium
        }
    }

    handle: Rectangle {
        x: control.leftPadding + control.visualPosition * (control.availableWidth - width)
        y: control.topPadding + control.availableHeight / 2 - height / 2
        implicitWidth: 9
        implicitHeight: 9
        radius: width / 2
        color: "#ffffff"
        opacity: scrubArea.containsMouse || control.scrubbing || control.activeFocus ? 1 : 0
        scale: control.scrubbing && !appHost.reduceMotion ? 1.15 : 1

        Behavior on opacity {
            NumberAnimation {
                duration: 120
            }
        }
        Behavior on scale {
            NumberAnimation {
                duration: 100
            }
        }

        Rectangle {
            anchors.fill: parent
            anchors.margins: -3
            radius: width / 2
            color: "transparent"
            border.width: control.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
            border.color: "#ffffff"
        }
    }

    // A full-width hit target makes the complete timeline directly draggable;
    // users do not have to acquire the tiny visual handle first.
    MouseArea {
        id: scrubArea
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton
        hoverEnabled: true
        preventStealing: true
        cursorShape: Qt.PointingHandCursor
        Accessible.ignored: true

        onPressed: mouse => {
            control.forceActiveFocus(Qt.MouseFocusReason);
            control.previewPosition = control.displayPosition;
            // `pressed` changes before this handler runs, so the parent's
            // scrubbingChanged handler establishes backend gesture ownership
            // before the first immediate preview is emitted below.
            control.beginPreviewPacing();
            control.previewAt(mouse.x);
        }
        onPositionChanged: mouse => {
            if (pressed)
                control.previewAt(mouse.x);
        }
        onReleased: mouse => control.finishScrub(mouse.x, true)
        // Cancellation commits the last frame the user could see, matching a
        // release that occurs after pointer capture is lost.
        onCanceled: control.finishScrub(0, false)
    }

    // Right-click, or Control-click, anywhere on the timeline.
    MouseArea {
        id: loopMenuArea
        anchors.fill: parent
        acceptedButtons: Qt.RightButton
        Accessible.ignored: true
        onPressed: mouse => {
            loopMenu.seconds = control.valueForPointer(mouse.x);
            loopMenu.popup(loopMenuArea, mouse.x, mouse.y);
        }
    }

    component LoopMenuItem: MenuItem {
        height: 30
        leftPadding: 12
        opacity: enabled ? 1 : 0.45
    }

    // On the transport's dark material, as the time label is.
    Menu {
        id: loopMenu
        objectName: "loopMenu"
        title: "Loop"
        popupType: Popup.Item
        property real seconds: 0
        padding: 5
        palette.windowText: "#ffffff"
        palette.light: "#30ffffff"
        palette.midlight: "#48ffffff"
        background: Rectangle {
            implicitWidth: 160
            radius: 8
            color: "#1b1c20"
            border.width: appHost.increaseContrast ? 1 : 0.5
            border.color: appHost.increaseContrast ? "#ffffff" : "#40ffffff"
        }
        LoopMenuItem {
            text: "Loop From Here"
            onTriggered: control.loopPointRequested(false, loopMenu.seconds)
        }
        LoopMenuItem {
            text: "Loop To Here"
            onTriggered: control.loopPointRequested(true, loopMenu.seconds)
        }
        LoopMenuItem {
            text: "Clear Loop"
            enabled: control.loopStart >= 0
            onTriggered: control.loopClearRequested()
        }
    }

    // One end of the band. The grip and nearly all of its hit area lie outside
    // the loop, so the ends never cover each other however short the loop is,
    // and a press inside the band, or anywhere else, still scrubs.
    component LoopHandle: Item {
        id: handle

        required property bool end
        property bool dragging: false
        property real dragValue: 0
        readonly property real loopValue: end ? control.loopEnd : control.loopStart
        // The transport's minimum (transport::kMinimumLoopSeconds).
        readonly property real from: end ? control.loopStart + 0.1 : control.from
        readonly property real to: end ? control.to : control.loopEnd - 0.1
        readonly property real value: dragging ? dragValue : loopValue
        readonly property string accessibleValueText: control.formatLoopTime(value)
        // Its time shows. Focus alone gives way to the pointer on the track.
        readonly property bool active: visible && (dragging || grip.containsMouse
            || activeFocus && !scrubArea.containsMouse && !control.scrubbing)

        function bounded(seconds) {
            return Math.max(from, Math.min(to, seconds));
        }
        function commit(seconds) {
            if (seconds !== loopValue)
                control.loopRequested(end ? control.loopStart : seconds, end ? seconds : control.loopEnd);
        }

        readonly property bool exists: control.loopEnd >= 0
        // The loop went while the keyboard was on its end: the timeline takes
        // over, next to it in the Tab order and with the arrows that skip. As
        // if clicked, so that the focus does not hold the controls up.
        onExistsChanged: {
            if (!exists && activeFocus)
                control.forceActiveFocus(Qt.MouseFocusReason);
        }

        visible: exists
        width: 12
        height: control.height
        x: Math.round(control.xForValue(value)) - (end ? 1 : width - 1)
        activeFocusOnTab: true
        Accessible.role: Accessible.Slider
        Accessible.name: end ? "Loop end" : "Loop start"
        Accessible.description: "Left and Right Arrow move it by a tenth of a second, with Shift by a second."
        Accessible.focusable: true
        Accessible.onIncreaseAction: commit(bounded(value + 0.1))
        Accessible.onDecreaseAction: commit(bounded(value - 0.1))

        // The window's skip shortcuts would take the arrows first.
        Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Left || event.key === Qt.Key_Right
        Keys.onPressed: event => {
            if (event.key !== Qt.Key_Left && event.key !== Qt.Key_Right)
                return;
            const step = event.modifiers & Qt.ShiftModifier ? 1 : 0.1;
            commit(bounded(value + (event.key === Qt.Key_Right ? step : -step)));
            event.accepted = true;
        }

        Rectangle {
            x: handle.end ? 0 : handle.width - width
            anchors.verticalCenter: parent.verticalCenter
            width: 3
            height: handle.active ? 16 : 12
            radius: 1.5
            color: handle.active || appHost.increaseContrast ? "#ffffff" : "#f5b942"

            Rectangle {
                anchors.fill: parent
                anchors.margins: -3
                radius: 4
                color: "transparent"
                border.width: handle.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                border.color: "#ffffff"
            }
        }

        MouseArea {
            id: grip
            anchors.fill: parent
            hoverEnabled: true
            preventStealing: true
            cursorShape: Qt.SizeHorCursor
            Accessible.ignored: true
            // The end moves as far as the pointer does, so it does not jump
            // to wherever on the grip it was taken.
            property real pressX: 0
            // Until the pointer has moved a little it is a click, which seeks
            // as anywhere else on the timeline.
            property bool moved: false

            onPressed: mouse => {
                pressX = handle.x + mouse.x;
                moved = false;
                handle.dragValue = handle.value;
                handle.dragging = true;
            }
            onPositionChanged: mouse => {
                const travel = handle.x + mouse.x - pressX;
                moved = moved || Math.abs(travel) > 2;
                if (handle.dragging && moved)
                    handle.dragValue = handle.bounded(handle.loopValue
                        + travel / Math.max(1, control.availableWidth) * (control.to - control.from));
            }
            onReleased: mouse => {
                if (moved) {
                    handle.commit(handle.dragValue);
                } else {
                    control.forceActiveFocus(Qt.MouseFocusReason);
                    control.commitSeek(control.valueForPointer(handle.x + mouse.x));
                }
                handle.dragging = false;
            }
            onCanceled: handle.dragging = false
        }
    }

    LoopHandle {
        id: loopStartHandle
        objectName: "loopStartHandle"
        end: false
    }

    LoopHandle {
        id: loopEndHandle
        objectName: "loopEndHandle"
        end: true
    }
}
