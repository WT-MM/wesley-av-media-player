pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Shapes

// The timeline: a tool strip, track headers, a ruler, lanes of clips and a
// playhead. Every gesture previews locally and commits ONE edit through
// `editor` on release, which snaps it to frames and may refuse it (a refused
// edit springs back: the model re-emits unchanged).
//
// Cheap to draw at any size: the ruler is one Canvas that paints only the
// visible ticks, and a clip's filmstrip or waveform is loaded only while
// the clip is on screen.
Item {
    id: view
    objectName: "timeline"

    required property var theme
    required property var editor
    required property var actions
    required property string tool        // "select" | "blade" | "slip" | "slide" | "roll"
    required property bool snapping
    // Per-track lane heights by track index; the window persists them.
    property var laneHeights: ({})
    signal laneHeightsEdited(var heights)

    property real pixelsPerSecond: 40
    readonly property real minimumPixelsPerSecond: 0.5
    readonly property real maximumPixelsPerSecond: 1600
    readonly property real headerWidth: 128
    readonly property real rulerHeight: 26
    readonly property real stripHeight: 34
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)
    readonly property real contentSeconds: Math.max(editor.duration * 1.15 + 5, (lanes.width - 1) / pixelsPerSecond)
    readonly property real snapPixels: 8
    // The span delegates load pictures for: the view plus half a view either
    // side, moved in half-view steps. Quantized so scrolling changes it (and
    // re-evaluates the hundreds of bindings that read it) only every few
    // hundred pixels, not on every frame.
    readonly property real loadStep: Math.max(1, lanes.width / 2)
    readonly property real visibleStart: Math.floor(lanes.contentX / loadStep - 1) * loadStep / pixelsPerSecond
    readonly property real visibleEnd: (Math.ceil((lanes.contentX + lanes.width) / loadStep) + 1) * loadStep / pixelsPerSecond
    property bool clipFocusWanted: false
    // A multi-selection drag in progress: its offset in seconds.
    property real groupDrag: 0
    // Shown while a gesture snaps: the time it snapped to, or -1.
    property real snapTime: -1
    // The live gesture readout: text and where.
    property string gestureText: ""
    property point gesturePoint: Qt.point(0, 0)

    // Display order, the genre's: video tracks with the topmost (the last)
    // first, then audio tracks in order.
    readonly property var displayTracks: {
        const video = editor.trackSummaries.filter(t => t.kind === "video").reverse();
        const audio = editor.trackSummaries.filter(t => t.kind === "audio");
        return video.concat(audio);
    }
    function laneHeight(track) {
        const h = laneHeights[String(track.index)];
        return h !== undefined ? h : (track.kind === "video" ? 92 : 64);
    }
    // Use logical offsets during construction too. Column lays out its
    // children on polish, when every newly created lane would still be at y=0.
    readonly property var trackOffsets: {
        let y = 0;
        const offsets = [];
        for (const t of displayTracks) {
            offsets.push(y);
            y += laneHeight(t);
        }
        return offsets;
    }
    function trackInView(index, height) {
        const top = trackOffsets[index];
        return top < lanes.contentY + lanes.height && top + height > lanes.contentY;
    }
    // Every track at one height (the Small / Medium / Large presets).
    function setAllLaneHeights(h) {
        const next = {};
        for (const t of displayTracks)
            next[String(t.index)] = Math.max(30, Math.min(160, h));
        laneHeights = next;
        laneHeightsEdited(next);
    }
    function setLaneHeight(index, h) {
        const next = Object.assign({}, laneHeights);
        next[String(index)] = Math.max(30, Math.min(160, h));
        laneHeights = next;
        laneHeightsEdited(next);
    }
    function clampZoom(pps) {
        return Math.max(minimumPixelsPerSecond, Math.min(maximumPixelsPerSecond, pps));
    }
    // Zooms keeping the time under `anchorX` (lane coordinates, -1: the
    // playhead) where it is.
    function zoomAt(factor, anchorX) {
        const x = anchorX >= 0 ? anchorX : editor.playhead * pixelsPerSecond - lanes.contentX;
        const t = (lanes.contentX + x) / pixelsPerSecond;
        pixelsPerSecond = clampZoom(pixelsPerSecond * factor);
        lanes.contentX = Math.max(0, Math.min(Math.max(0, lanes.contentWidth - lanes.width), t * pixelsPerSecond - x));
    }
    function zoomBy(factor) {
        zoomAt(factor, -1);
    }
    // Zooms so [from, to] fills the view (a tenth of margin each side).
    function zoomToSpan(from, to) {
        const span = Math.max(editor.frameDuration, to - from);
        pixelsPerSecond = clampZoom(lanes.width / (span * 1.2));
        lanes.contentX = Math.max(0, Math.min(Math.max(0, lanes.contentWidth - lanes.width), (from - span * 0.1) * pixelsPerSecond));
    }
    function zoomToFit() {
        pixelsPerSecond = clampZoom((lanes.width - 24) / Math.max(1, editor.duration));
        lanes.contentX = 0;
    }
    function snapped(seconds, exclude) {
        return snapping ? editor.snapTime(seconds, snapPixels / pixelsPerSecond, exclude) : editor.snapTime(seconds, 0, exclude);
    }
    // Snaps and records whether an edge (not just the frame grid) caught it.
    function snapEdge(seconds, exclude) {
        const grid = editor.snapTime(seconds, 0, exclude);
        const s = snapped(seconds, exclude);
        snapTime = Math.abs(s - grid) > 1e-9 || (snapping && isEdge(s, exclude)) ? s : -1;
        return s;
    }
    function isEdge(seconds, exclude) {
        return editor.isEdge(seconds, exclude);
    }
    function signedTimecode(seconds) {
        return (seconds < 0 ? "−" : "+") + theme.timecode(Math.abs(seconds), fps);
    }
    function showGesture(text, item, x, y) {
        gestureText = text;
        gesturePoint = item.mapToItem(view, x, y);
    }
    function endGesture() {
        gestureText = "";
        snapTime = -1;
    }
    // The model indices of the tracks a band from y0 to y1 covers.
    function tracksBetween(y0, y1) {
        const result = [];
        let top = 0;
        for (const t of displayTracks) {
            const h = laneHeight(t);
            if (top + h > Math.min(y0, y1) && top < Math.max(y0, y1))
                result.push(t.index);
            top += h;
        }
        return result;
    }

    // The first clips on an empty timeline are shown whole.
    property bool fitted: false
    Connections {
        target: view.editor
        function onTimelineChanged() {
            if (view.editor.duration <= 0)
                view.fitted = false;
            else if (!view.fitted) {
                view.fitted = true;
                Qt.callLater(view.zoomToFit);
            }
        }
    }
    // Playback keeps the playhead in view, a page at a time.
    Connections {
        target: view.editor
        function onPlayheadChanged() {
            const x = view.editor.playhead * view.pixelsPerSecond;
            if (x < lanes.contentX || x > lanes.contentX + lanes.width - 16)
                lanes.contentX = Math.max(0, Math.min(Math.max(0, lanes.contentWidth - lanes.width), x - lanes.width * 0.1));
        }
    }

    Rectangle {
        anchors.fill: parent
        color: view.theme.panel
    }

    // ---- Tool strip -------------------------------------------------------
    Item {
        id: strip
        width: parent.width
        height: view.stripHeight
        Row {
            x: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            EditorButton { theme: view.theme; command: view.actions.selectTool; glyph: "select" }
            EditorButton { theme: view.theme; command: view.actions.bladeTool; glyph: "blade" }
            EditorButton { theme: view.theme; command: view.actions.slipTool; label: "Slip" }
            EditorButton { theme: view.theme; command: view.actions.slideTool; label: "Slide" }
            EditorButton { theme: view.theme; command: view.actions.rollTool; label: "Roll" }
            Sep {}
            EditorButton { theme: view.theme; command: view.actions.snapping; glyph: "snap" }
            // Ripple / Overwrite: what a drop from the bin does.
            Rectangle {
                width: modeRow.width + 4
                height: 24
                radius: 6
                color: view.theme.sunken
                anchors.verticalCenter: parent.verticalCenter
                Row {
                    id: modeRow
                    x: 2
                    anchors.verticalCenter: parent.verticalCenter
                    EditorButton { theme: view.theme; command: view.actions.rippleMode; label: "Ripple"; implicitHeight: 20 }
                    EditorButton { theme: view.theme; command: view.actions.overwriteMode; label: "Overwrite"; implicitHeight: 20 }
                }
            }
            Sep {}
            EditorButton { theme: view.theme; command: view.actions.split; glyph: "blade"; label: "Split" }
            EditorButton { theme: view.theme; command: view.actions.rippleDelete; glyph: "trash" }
            Sep {}
            EditorButton { theme: view.theme; command: view.actions.undo; glyph: "undo" }
            EditorButton { theme: view.theme; command: view.actions.redo; glyph: "redo" }
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: view.theme.timecode(view.editor.playhead, view.fps)
                color: view.theme.accent
                font.pixelSize: 13
                font.family: view.theme.mono
                rightPadding: 12
            }
            EditorButton { theme: view.theme; command: view.actions.zoomOut; glyph: "zoomOut" }
            Slider {
                id: zoomSlider
                objectName: "zoomSlider"
                width: 110
                height: 24
                anchors.verticalCenter: parent.verticalCenter
                from: Math.log(view.minimumPixelsPerSecond)
                to: Math.log(view.maximumPixelsPerSecond)
                value: Math.log(view.pixelsPerSecond)
                onMoved: view.zoomAt(Math.exp(value) / view.pixelsPerSecond, -1)
                Accessible.name: "Timeline zoom"
                readonly property string accessibleValueText: Math.round(view.pixelsPerSecond) + " pixels per second"
                background: Rectangle {
                    x: zoomSlider.leftPadding
                    y: zoomSlider.topPadding + zoomSlider.availableHeight / 2 - 1.5
                    width: zoomSlider.availableWidth
                    height: 3
                    radius: 1.5
                    color: view.theme.hairlineStrong
                }
                handle: Rectangle {
                    x: zoomSlider.leftPadding + zoomSlider.visualPosition * (zoomSlider.availableWidth - width)
                    y: zoomSlider.topPadding + zoomSlider.availableHeight / 2 - height / 2
                    width: 11
                    height: 11
                    radius: 5.5
                    color: view.theme.raised
                    border.color: zoomSlider.activeFocus ? view.theme.focusRing : view.theme.hairlineStrong
                }
            }
            EditorButton { theme: view.theme; command: view.actions.zoomIn; glyph: "zoomIn" }
            EditorButton { theme: view.theme; command: view.actions.zoomToFit; glyph: "fit" }
        }
        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: view.theme.hairline
        }
    }
    component Sep: Rectangle {
        width: 9
        height: 18
        color: "transparent"
        anchors.verticalCenter: parent ? parent.verticalCenter : undefined
        Rectangle {
            anchors.centerIn: parent
            width: 1
            height: 16
            color: view.theme.hairline
        }
    }

    // ---- Track headers ------------------------------------------------------
    Item {
        id: headerColumn
        y: strip.height + view.rulerHeight
        width: view.headerWidth
        height: parent.height - y
        clip: true
        Column {
            y: -lanes.contentY
            width: parent.width
            Repeater {
                model: view.displayTracks.length
                Loader {
                    id: headerSlot
                    required property int index
                    readonly property var summary: view.displayTracks[index]
                    width: view.headerWidth
                    height: summary ? view.laneHeight(summary) : 0
                    active: !!summary && view.trackInView(index, height)
                    sourceComponent: Rectangle {
                        id: header
                        readonly property var modelData: headerSlot.summary
                        readonly property bool video: modelData.kind === "video"
                        color: view.theme.raised
                        Accessible.role: Accessible.Grouping
                        Accessible.name: "Track " + modelData.name
                        Rectangle {
                            width: 3
                            height: parent.height - 2
                            color: header.video ? view.theme.videoEdge : view.theme.audioEdge
                        }
                        Text {
                            x: 12
                            y: 7
                            text: header.modelData.name
                            color: view.theme.text
                            font.pixelSize: view.theme.body
                            font.weight: Font.DemiBold
                        }
                        Row {
                            x: 8
                            anchors.bottom: parent.bottom
                            anchors.bottomMargin: Math.max(3, (parent.height - 24) / 2 - 10)
                            spacing: 1
                            visible: header.height >= 40
                            // Target: where Insert, Append and a picture's sound go
                            // (one per kind; none chosen = the first track).
                            TrackToggle {
                                readonly property int target: header.video ? view.editor.targetVideo : view.editor.targetAudio
                                letter: "T"
                                on: target === header.modelData.index
                                tip: "Target " + header.modelData.name
                                onFlipped: view.editor.setTarget(header.modelData.index)
                            }
                            TrackToggle {
                                glyph: header.modelData.locked ? "lock" : "unlock"
                                on: header.modelData.locked
                                tip: "Lock " + header.modelData.name
                                onFlipped: view.editor.setTrackFlag(header.modelData.index, "locked", !header.modelData.locked)
                            }
                            // Sync lock: ripple edits elsewhere move this track too.
                            TrackToggle {
                                glyph: "sync"
                                on: header.modelData.syncLocked === true
                                tip: "Sync-lock " + header.modelData.name
                                onFlipped: view.editor.setTrackFlag(header.modelData.index, "synclock", !header.modelData.syncLocked)
                            }
                            TrackToggle {
                                visible: header.video
                                glyph: header.modelData.hidden ? "eyeOff" : "eye"
                                on: header.modelData.hidden
                                tip: "Hide " + header.modelData.name
                                onFlipped: view.editor.setTrackFlag(header.modelData.index, "hidden", !header.modelData.hidden)
                            }
                            TrackToggle {
                                visible: !header.video
                                letter: "M"
                                on: header.modelData.muted
                                tip: "Mute " + header.modelData.name
                                onFlipped: view.editor.setTrackFlag(header.modelData.index, "muted", !header.modelData.muted)
                            }
                            TrackToggle {
                                visible: !header.video
                                letter: "S"
                                on: header.modelData.solo
                                tip: "Solo " + header.modelData.name
                                onFlipped: view.editor.setTrackFlag(header.modelData.index, "solo", !header.modelData.solo)
                            }
                        }
                        Rectangle {
                            anchors.bottom: parent.bottom
                            width: parent.width
                            height: 1
                            color: view.theme.hairline
                        }
                        Rectangle {
                            anchors.right: parent.right
                            width: 1
                            height: parent.height
                            color: view.theme.hairline
                        }
                        TapHandler {
                            acceptedButtons: Qt.RightButton
                            onTapped: {
                                trackMenu.track = header.modelData.index;
                                trackMenu.video = header.modelData.kind === "video";
                                trackMenu.popup();
                            }
                        }
                        // Drag the bottom edge to resize the track.
                        MouseArea {
                            anchors.bottom: parent.bottom
                            width: parent.width
                            height: 5
                            cursorShape: Qt.SizeVerCursor
                            preventStealing: true
                            property real pressY: 0
                            property real startHeight: 0
                            onPressed: mouse => {
                                pressY = mapToItem(view, 0, mouse.y).y;
                                startHeight = header.height;
                            }
                            onPositionChanged: mouse => view.setLaneHeight(header.modelData.index, startHeight + mapToItem(view, 0, mouse.y).y - pressY)
                        }
                    }
                }
            }
        }
    }
    Menu {
        id: trackMenu
        property int track: -1
        property bool video: true
        MenuItem { text: view.actions.addVideoTrack.text; enabled: view.actions.addVideoTrack.enabled; onTriggered: view.actions.addVideoTrack.trigger() }
        MenuItem { text: view.actions.addAudioTrack.text; enabled: view.actions.addAudioTrack.enabled; onTriggered: view.actions.addAudioTrack.trigger() }
        MenuSeparator {}
        // Up and down as drawn: video tracks stack upwards (V2 over V1),
        // audio tracks downwards.
        MenuItem { text: "Move Track Up"; enabled: trackMenu.track >= 0; onTriggered: view.editor.moveTrack(trackMenu.track, trackMenu.track + (trackMenu.video ? 1 : -1)) }
        MenuItem { text: "Move Track Down"; enabled: trackMenu.track >= 0; onTriggered: view.editor.moveTrack(trackMenu.track, trackMenu.track + (trackMenu.video ? -1 : 1)) }
        MenuItem { text: "Delete Track"; enabled: trackMenu.track >= 0; onTriggered: view.editor.removeTrack(trackMenu.track) }
    }
    // One context menu for every clip (built once, not per delegate).
    Menu {
        id: clipMenu
        property Item block: null
        MenuItem { text: "Split at Playhead"; enabled: view.actions.split.enabled; onTriggered: view.actions.split.trigger() }
        MenuItem { text: "Add Cross-Dissolve to Next Clip"; enabled: view.actions.addDissolve.enabled; onTriggered: view.actions.addDissolve.trigger() }
        MenuItem { text: "Remove Cross-Dissolve"; enabled: view.actions.removeDissolve.enabled; onTriggered: view.actions.removeDissolve.trigger() }
        MenuItem { text: "Ripple Delete"; enabled: view.actions.rippleDelete.enabled; onTriggered: view.actions.rippleDelete.trigger() }
        MenuItem { text: "Delete, Leaving a Gap"; enabled: view.actions.lift.enabled; onTriggered: view.actions.lift.trigger() }
        MenuSeparator {}
        MenuItem { text: view.actions.linkClips.text; enabled: view.actions.linkClips.enabled; onTriggered: view.actions.linkClips.trigger() }
        MenuItem { text: view.actions.unlinkClips.text; enabled: view.actions.unlinkClips.enabled; onTriggered: view.actions.unlinkClips.trigger() }
        MenuSeparator {}
        MenuItem { text: "Move Earlier"; enabled: view.actions.moveEarlier.enabled; onTriggered: view.actions.moveEarlier.trigger() }
        MenuItem { text: "Move Later"; enabled: view.actions.moveLater.enabled; onTriggered: view.actions.moveLater.trigger() }
        MenuSeparator {}
        Menu {
            id: labelMenu
            title: "Label"
            Instantiator {
                model: ["None", "Red", "Orange", "Yellow", "Green", "Blue", "Violet", "Pink"]
                delegate: MenuItem {
                    required property string modelData
                    required property int index
                    text: modelData
                    checkable: true
                    checked: clipMenu.block !== null && clipMenu.block.modelData.label === index
                    onTriggered: view.editor.setClipLabel(clipMenu.block.modelData.id, index)
                }
                onObjectAdded: (index, object) => labelMenu.insertItem(index, object)
                onObjectRemoved: (index, object) => labelMenu.removeItem(object)
            }
        }
        MenuItem { text: view.actions.addClipMarker.text; enabled: view.actions.addClipMarker.enabled; onTriggered: view.actions.addClipMarker.trigger() }
        MenuSeparator {}
        MenuItem { text: "Select All"; onTriggered: view.actions.selectAll.trigger() }
    }
    function openClipMenu(block) {
        clipMenu.block = block;
        clipMenu.popup();
    }
    component TrackToggle: AbstractButton {
        id: toggle
        property string glyph: ""
        property string letter: ""
        property bool on: false
        property string tip: ""
        signal flipped
        width: 22
        height: 20
        hoverEnabled: true
        focusPolicy: Qt.TabFocus
        // A focused button owns Space and Return (docs/ACCESSIBILITY.md).
        Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
        Keys.onReturnPressed: { toggle(); toggled(); }
        Keys.onEnterPressed: { toggle(); toggled(); }
        Accessible.role: Accessible.CheckBox
        Accessible.name: tip
        // Bound, and the binding put back after a click toggles it, so
        // AppKit reads an on/off value (docs/ACCESSIBILITY.md).
        checkable: true
        checked: on
        onToggled: {
            flipped();
            checked = Qt.binding(() => toggle.on);
        }
        Accessible.onPressAction: toggle()
        ToolTip.visible: hovered
        ToolTip.delay: 600
        ToolTip.text: tip
        background: Rectangle {
            radius: 4
            color: toggle.on && toggle.letter.length > 0 ? (toggle.letter === "S" ? view.theme.snapLine : view.theme.accent)
                 : toggle.down ? view.theme.pressed : toggle.hovered ? view.theme.hover : "transparent"
            border.width: toggle.visualFocus ? 1.5 : 0
            border.color: view.theme.focusRing
        }
        contentItem: Item {
            EditorIcon {
                anchors.centerIn: parent
                visible: toggle.glyph.length > 0
                name: toggle.glyph
                size: 14
                color: toggle.on ? view.theme.accent : view.theme.text2
                opacity: toggle.on || toggle.hovered ? 1 : 0.75
            }
            Text {
                anchors.centerIn: parent
                visible: toggle.letter.length > 0
                text: toggle.letter
                color: toggle.on ? "#ffffff" : view.theme.text2
                font.pixelSize: 11
                font.weight: Font.Bold
            }
        }
    }

    // ---- Ruler ----------------------------------------------------------------
    Item {
        id: ruler
        x: view.headerWidth
        y: strip.height
        width: lanes.width
        height: view.rulerHeight
        clip: true
        // Read-only to assistive clients: the playhead moves by the arrow keys
        // and the transport commands, which VoiceOver users drive directly.
        Accessible.role: Accessible.StaticText
        Accessible.name: "Timeline ruler, playhead at " + view.theme.timecode(view.editor.playhead, view.fps)

        Rectangle {
            anchors.fill: parent
            color: view.theme.raised
        }
        // Timeline markers: a coloured flag each; click to go to it.
        Repeater {
            model: view.editor.markers.filter(m => m.clip === 0)
            Item {
                required property var modelData
                readonly property var colours: ["#f5a524", "#e5484d", "#f5a524", "#ffd60a", "#30a46c", "#0a84ff", "#8e4ec6", "#e93d82"]
                x: modelData.at * view.pixelsPerSecond - lanes.contentX - 5
                y: ruler.height - 12
                width: 10
                height: 12
                z: 2
                Canvas {
                    anchors.fill: parent
                    onPaint: {
                        const g = getContext("2d");
                        g.reset();
                        g.fillStyle = parent.colours[parent.modelData.colour] || "#f5a524";
                        g.beginPath();
                        g.moveTo(0, 0); g.lineTo(10, 0); g.lineTo(10, 7); g.lineTo(5, 12); g.lineTo(0, 7);
                        g.closePath();
                        g.fill();
                    }
                }
                TapHandler { onTapped: view.editor.setPlayhead(parent.modelData.at) }
                HoverHandler { id: markerHover }
                ToolTip.visible: markerHover.hovered
                ToolTip.text: modelData.name + "  " + view.theme.timecode(modelData.at, view.fps)
            }
        }
        // The In/Out range.
        Rectangle {
            visible: view.editor.markIn >= 0 || view.editor.markOut >= 0
            readonly property real a: view.editor.markIn >= 0 ? view.editor.markIn : 0
            readonly property real b: view.editor.markOut >= 0 ? view.editor.markOut : view.editor.duration
            x: a * view.pixelsPerSecond - lanes.contentX
            width: Math.max(1, (b - a) * view.pixelsPerSecond)
            height: parent.height
            color: view.theme.markRange
            Rectangle { width: 2; height: parent.height; color: view.theme.accent; visible: view.editor.markIn >= 0 }
            Rectangle { x: parent.width - 2; width: 2; height: parent.height; color: view.theme.accent; visible: view.editor.markOut >= 0 }
        }
        // Major ticks labelled at least ~90 px apart; minor ticks between
        // when they are 6 px or more apart. Only the visible span is drawn.
        Canvas {
            id: ticks
            anchors.fill: parent
            readonly property real offset: lanes.contentX
            readonly property real pps: view.pixelsPerSecond
            readonly property color ink: view.theme.text3
            readonly property color label: view.theme.text2
            onOffsetChanged: requestPaint()
            onPpsChanged: requestPaint()
            onWidthChanged: requestPaint()
            onInkChanged: requestPaint()
            onPaint: {
                const ctx = getContext("2d");
                ctx.reset();
                const frame = 1 / view.fps;
                const steps = [frame, 2 * frame, 5 * frame, 10 * frame, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600];
                let major = 3600;
                for (const s of steps)
                    if (s * pps >= 90) {
                        major = s;
                        break;
                    }
                const minorCount = major * pps >= 300 ? 10 : 5;
                const minor = major / minorCount;
                const first = Math.floor(offset / pps / minor);
                const last = Math.ceil((offset + width) / pps / minor);
                ctx.lineWidth = 1;
                ctx.font = "10px sans-serif";
                for (let i = first; i <= last; ++i) {
                    const t = i * minor;
                    const x = Math.round(t * pps - offset) + 0.5;
                    const isMajor = i % minorCount === 0;
                    if (!isMajor && minor * pps < 6)
                        continue;
                    ctx.strokeStyle = ink;
                    ctx.globalAlpha = isMajor ? 0.9 : 0.5;
                    ctx.beginPath();
                    ctx.moveTo(x, height);
                    ctx.lineTo(x, height - (isMajor ? 9 : 4));
                    ctx.stroke();
                    if (isMajor) {
                        ctx.globalAlpha = 1;
                        ctx.fillStyle = label;
                        ctx.fillText(major < 1 ? view.theme.timecode(t, view.fps) : view.theme.timecode(t, view.fps).substring(0, 8), x + 4, 11);
                    }
                }
            }
        }
        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: view.theme.hairline
        }
        // Press or drag anywhere on the ruler to scrub the playhead.
        MouseArea {
            anchors.fill: parent
            preventStealing: true
            cursorShape: Qt.PointingHandCursor
            onPressed: mouse => {
                view.clipFocusWanted = false;
                view.forceActiveFocus();
                view.editor.setPlayhead((mouse.x + lanes.contentX) / view.pixelsPerSecond);
            }
            onPositionChanged: mouse => view.editor.setPlayhead(Math.max(0, mouse.x + lanes.contentX) / view.pixelsPerSecond)
        }
    }

    // ---- Lanes --------------------------------------------------------------------
    Flickable {
        id: lanes
        objectName: "timelineLanes"
        x: view.headerWidth
        y: strip.height + view.rulerHeight
        width: parent.width - view.headerWidth
        height: parent.height - y
        clip: true
        contentWidth: view.contentSeconds * view.pixelsPerSecond
        contentHeight: Math.max(height, laneColumn.height + 24)
        boundsBehavior: Flickable.StopAtBounds
        interactive: false // the wheel and the scroll bars scroll; drags edit
        ScrollBar.horizontal: ScrollBar {
            policy: ScrollBar.AsNeeded
            Accessible.name: "Timeline horizontal scroll bar"
        }
        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
            Accessible.name: "Timeline vertical scroll bar"
        }

        // Cmd/Ctrl + wheel and pinch zoom at the cursor; a wheel scrolls.
        WheelHandler {
            acceptedModifiers: Qt.ControlModifier | Qt.MetaModifier
            onWheel: event => view.zoomAt(event.angleDelta.y > 0 ? 1.2 : 1 / 1.2, event.x - lanes.contentX)
        }
        WheelHandler {
            acceptedModifiers: Qt.NoModifier | Qt.ShiftModifier
            onWheel: event => {
                const px = event.pixelDelta;
                const dx = px.x !== 0 || px.y !== 0 ? px.x : event.angleDelta.x / 2;
                const dy = px.x !== 0 || px.y !== 0 ? px.y : event.angleDelta.y / 2;
                const horizontal = (event.modifiers & Qt.ShiftModifier) ? dy : dx;
                const vertical = (event.modifiers & Qt.ShiftModifier) ? 0 : dy;
                lanes.contentX = Math.max(0, Math.min(Math.max(0, lanes.contentWidth - lanes.width), lanes.contentX - (horizontal !== 0 ? horizontal : (Math.abs(vertical) > 0 && lanes.contentHeight <= lanes.height ? vertical : 0))));
                if (lanes.contentHeight > lanes.height)
                    lanes.contentY = Math.max(0, Math.min(lanes.contentHeight - lanes.height, lanes.contentY - vertical));
            }
        }
        PinchHandler {
            target: null
            onScaleChanged: delta => view.zoomAt(delta, centroid.position.x - lanes.contentX)
        }

        // Empty space: click to place the playhead and clear the selection;
        // drag to rubber-band select (shift adds).
        MouseArea {
            id: background
            width: lanes.contentWidth
            height: lanes.contentHeight
            acceptedButtons: Qt.LeftButton
            preventStealing: true
            property point origin
            property bool banding: false
            onPressed: mouse => {
                origin = Qt.point(mouse.x, mouse.y);
                banding = false;
                view.clipFocusWanted = false;
                view.forceActiveFocus();
            }
            onPositionChanged: mouse => {
                if (!banding && Math.abs(mouse.x - origin.x) + Math.abs(mouse.y - origin.y) > 4)
                    banding = true;
                if (banding) {
                    band.x = Math.min(origin.x, mouse.x);
                    band.y = Math.min(origin.y, mouse.y);
                    band.width = Math.abs(mouse.x - origin.x);
                    band.height = Math.abs(mouse.y - origin.y);
                }
            }
            onReleased: mouse => {
                if (banding) {
                    view.editor.selectRange(view.tracksBetween(band.y, band.y + band.height),
                                            band.x / view.pixelsPerSecond, (band.x + band.width) / view.pixelsPerSecond,
                                            (mouse.modifiers & Qt.ShiftModifier) !== 0);
                } else {
                    view.editor.clearSelection();
                    view.editor.setPlayhead(mouse.x / view.pixelsPerSecond);
                }
                banding = false;
            }
        }

        // Files dragged from Finder land where they are dropped (the
        // window's own drop area only imports them to the bin).
        DropArea {
            x: 0
            y: 0
            width: laneColumn.width
            height: laneColumn.height
            keys: ["text/uri-list"]
            onDropped: drop => {
                const lane = laneColumn.childAt(10, drop.y);
                if (lane === null || lane.trackIndex === undefined)
                    return;
                view.editor.importAndPlace(drop.urls, lane.trackIndex, view.snapped(drop.x / view.pixelsPerSecond, -1));
                drop.accept();
            }
        }
        Column {
            id: laneColumn
            width: lanes.contentWidth

            Repeater {
                model: view.displayTracks.length
                Item {
                    id: lane
                    readonly property var modelData: view.displayTracks[index]
                    required property int index
                    objectName: "lane" + modelData.index
                    readonly property int trackIndex: modelData.index
                    readonly property bool video: modelData.kind === "video"
                    width: lanes.contentWidth
                    height: view.laneHeight(modelData)

                    Rectangle {
                        anchors.fill: parent
                        color: lane.index % 2 === 0 ? view.theme.sunken : view.theme.laneAlt
                        opacity: lane.modelData.locked ? 0.6 : 1
                    }
                    Rectangle {
                        anchors.bottom: parent.bottom
                        width: parent.width
                        height: 1
                        color: view.theme.hairline
                    }

                    // A bin item carried over this lane: where it would land.
                    DropArea {
                        id: drop
                        anchors.fill: parent
                        keys: ["wam/media"]
                        property real at: -1
                        onPositionChanged: d => at = view.snapEdge(Math.max(0, d.x / view.pixelsPerSecond), -1)
                        onEntered: d => at = view.snapEdge(Math.max(0, d.x / view.pixelsPerSecond), -1)
                        onExited: {
                            at = -1;
                            view.endGesture();
                        }
                        onDropped: d => {
                            if (d.source.fromSource)
                                view.editor.dropSource(lane.trackIndex, at);
                            else
                                view.editor.dropMedia(d.source.mediaId, lane.trackIndex, at);
                            at = -1;
                            view.endGesture();
                        }
                        Rectangle {
                            visible: drop.containsDrag && drop.at >= 0
                            x: drop.at * view.pixelsPerSecond
                            y: 3
                            width: Math.max(4, drop.drag.source ? drop.drag.source.seconds * view.pixelsPerSecond : 40)
                            height: lane.height - 6
                            radius: 4
                            color: view.theme.accentSoft
                            border.color: view.theme.accent
                            border.width: 1.5
                            Text {
                                x: 6
                                y: 4
                                text: (view.editor.overwriteMode ? "Overwrite " : "Insert ") + view.theme.timecode(drop.at, view.fps)
                                color: view.theme.accent
                                font.pixelSize: view.theme.small
                                font.weight: Font.DemiBold
                            }
                        }
                    }

                    readonly property var clipModel: view.editor.clipModel(lane.modelData.index)
                    readonly property bool overview: clipModel !== null && clipModel.overview
                    readonly property bool inView: view.trackInView(index, height)
                    function pushSpan() {
                        if (clipModel)
                            clipModel.setSpan(inView ? view.visibleStart : 1, inView ? view.visibleEnd : 0);
                    }
                    Component.onCompleted: pushSpan()
                    onClipModelChanged: pushSpan()
                    onInViewChanged: pushSpan()
                    Connections {
                        target: view
                        enabled: lane.inView
                        function onVisibleStartChanged() { lane.pushSpan(); }
                        function onVisibleEndChanged() { lane.pushSpan(); }
                    }
                    Canvas {
                        id: overviewCanvas
                        visible: lane.overview
                        x: view.visibleStart * view.pixelsPerSecond
                        width: visible ? Math.max(1, (view.visibleEnd - view.visibleStart) * view.pixelsPerSecond) : 0
                        height: visible ? lane.height : 0
                        onVisibleChanged: requestPaint()
                        onWidthChanged: requestPaint()
                        Connections {
                            target: lane.clipModel
                            function onOverviewChanged() { if (lane.overview) overviewCanvas.requestPaint(); }
                        }
                        Connections {
                            target: view.theme
                            function onDarkChanged() { if (lane.overview) overviewCanvas.requestPaint(); }
                        }
                        Connections {
                            target: view.editor
                            function onSelectionChanged() { if (lane.overview) overviewCanvas.requestPaint(); }
                        }
                        // How many of this lane's clips are selected (for the
                        // badge and assistive tech alike).
                        property int selectedCount: 0
                        onPaint: {
                            const g = getContext("2d");
                            g.reset();
                            const b = lane.clipModel ? lane.clipModel.blocks : [];
                            const chosen = {};
                            for (const id of view.editor.selection)
                                chosen[id] = true;
                            let count = 0;
                            const selected = [];
                            g.fillStyle = lane.video ? view.theme.videoFill : view.theme.audioFill;
                            for (let i = 0; i + 2 < b.length; i += 3) {
                                const x0 = (b[i] - view.visibleStart) * view.pixelsPerSecond;
                                const w = Math.max(1, b[i + 1] * view.pixelsPerSecond - 1);
                                if (chosen[b[i + 2]]) {
                                    selected.push(x0, w);
                                    ++count;
                                } else {
                                    g.fillRect(x0, 3, w, height - 6);
                                }
                            }
                            // Selected blocks on top, in the accent, at least
                            // 3 px wide with a tick above, so one picked out of
                            // hundreds is seen.
                            g.fillStyle = view.theme.accent;
                            for (let k = 0; k < selected.length; k += 2) {
                                const w = Math.max(3, selected[k + 1]);
                                const x0 = selected[k] - (w - selected[k + 1]) / 2;
                                g.fillRect(x0, 3, w, height - 6);
                                g.fillRect(x0 - 2, 0, w + 4, 3);
                            }
                            selectedCount = count;
                        }
                        Accessible.role: Accessible.StaticText
                        Accessible.name: lane.modelData.name + " overview, " + (lane.clipModel ? lane.clipModel.spanCount : 0)
                            + " clips, " + selectedCount + " selected; click a block to select it, double-click to zoom to it"
                        // Hit-tested against the model, not delegates: the
                        // block under the pointer (or within 2 px).
                        MouseArea {
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            function hit(mouse) {
                                const seconds = view.visibleStart + mouse.x / view.pixelsPerSecond;
                                return view.editor.clipAt(lane.modelData.index, seconds, 2 / view.pixelsPerSecond);
                            }
                            onPressed: mouse => {
                                const id = hit(mouse);
                                if (id <= 0) {
                                    mouse.accepted = false;  // empty space: the rubber band
                                    return;
                                }
                                view.clipFocusWanted = false;
                                view.forceActiveFocus();
                                const cmd = (mouse.modifiers & Qt.ControlModifier) !== 0 || (mouse.modifiers & Qt.MetaModifier) !== 0;
                                view.editor.selectClip(id, cmd ? 1 : (mouse.modifiers & Qt.ShiftModifier) !== 0 ? 2 : 0);
                            }
                            onDoubleClicked: mouse => {
                                const span = view.editor.clipSpan(hit(mouse));
                                if (span.length === 2)
                                    view.zoomToSpan(span[0], span[1]);
                            }
                        }
                    }
                    // The overview's state, for sighted users too: a badge
                    // at the lane's visible left edge.
                    Rectangle {
                        visible: lane.overview
                        x: lanes.contentX + 6
                        y: 5
                        z: 5
                        width: badge.implicitWidth + 12
                        height: badge.implicitHeight + 4
                        radius: 4
                        color: view.theme.raised
                        border.color: view.theme.hairlineStrong
                        Accessible.ignored: true
                        Text {
                            id: badge
                            anchors.centerIn: parent
                            text: "Overview · " + (lane.clipModel ? lane.clipModel.spanCount : 0) + " clips"
                                + (overviewCanvas.selectedCount > 0 ? " · " + overviewCanvas.selectedCount + " selected" : "")
                                + " — double-click to zoom in"
                            color: view.theme.text2
                            font.pixelSize: view.theme.small
                        }
                    }
                    Repeater {
                        model: lane.clipModel
                        delegate: TimelineClip {
                            timeline: view
                            lane: lane
                        }
                    }
                    // Cross-dissolves, centred on their cuts.
                    Repeater {
                        model: lane.modelData.dissolves
                        Rectangle {
                            id: dissolve
                            required property var modelData
                            readonly property real cut: modelData.cut
                            x: (cut - modelData.duration / 2) * view.pixelsPerSecond
                            y: lane.height - height - 5
                            z: 4
                            width: Math.max(10, modelData.duration * view.pixelsPerSecond)
                            height: 14
                            radius: 3
                            color: view.theme.raised
                            border.color: view.theme.accent
                            Accessible.role: Accessible.Button
                            Accessible.name: "Cross-dissolve, " + modelData.duration.toFixed(2) + " seconds"
                            Shape {
                                anchors.fill: parent
                                anchors.margins: 3
                                preferredRendererType: Shape.CurveRenderer
                                ShapePath {
                                    strokeColor: "transparent"
                                    fillColor: view.theme.accentSoft
                                    PathSvg {
                                        path: "M 0 0 L " + (dissolve.width - 6) + " " + (dissolve.height - 6) + " L 0 " + (dissolve.height - 6) + " Z"
                                    }
                                }
                                ShapePath {
                                    strokeColor: view.theme.accent
                                    strokeWidth: 1
                                    fillColor: "transparent"
                                    PathSvg {
                                        path: "M 0 0 L " + (dissolve.width - 6) + " " + (dissolve.height - 6) + " M 0 " + (dissolve.height - 6) + " L " + (dissolve.width - 6) + " 0"
                                    }
                                }
                            }
                            HoverHandler {
                                id: dissolveHover
                            }
                            ToolTip.visible: dissolveHover.hovered
                            ToolTip.text: "Cross-dissolve  " + view.theme.timecode(modelData.duration, view.fps)
                            TapHandler {
                                acceptedButtons: Qt.LeftButton | Qt.RightButton
                                onTapped: (point, button) => {
                                    view.editor.selectClip(dissolve.modelData.after, 0);
                                    if (button === Qt.RightButton)
                                        dissolveMenu.popup();
                                }
                            }
                            Menu {
                                id: dissolveMenu
                                MenuItem { text: "Remove Cross-Dissolve"; onTriggered: view.editor.removeDissolve(dissolve.modelData.after) }
                            }
                        }
                    }
                }
            }
        }

        Rectangle {
            id: band
            visible: background.banding
            color: view.theme.accentSoft
            border.color: view.theme.accent
            border.width: 1
            antialiasing: true
        }
    }

    // ---- Overlays: mark range, snap line, playhead ------------------------
    Item {
        x: view.headerWidth
        y: strip.height
        width: lanes.width
        height: parent.height - strip.height
        clip: true
        z: 10

        Rectangle {
            visible: view.editor.markIn >= 0 && view.editor.markOut >= 0
            x: view.editor.markIn * view.pixelsPerSecond - lanes.contentX
            y: view.rulerHeight
            width: Math.max(0, (view.editor.markOut - view.editor.markIn) * view.pixelsPerSecond)
            height: parent.height - view.rulerHeight
            color: view.theme.markRange
        }
        Rectangle {
            visible: view.snapTime >= 0
            x: view.snapTime * view.pixelsPerSecond - lanes.contentX - 0.5
            width: 1
            height: parent.height
            color: view.theme.snapLine
            antialiasing: true
        }
        // The playhead: a full-height line (blended, see EditorWindow) and a
        // head in the ruler that can be grabbed and dragged.
        Item {
            id: playhead
            x: view.editor.playhead * view.pixelsPerSecond - lanes.contentX
            height: parent.height
            Rectangle {
                x: -0.75
                width: 1.5
                height: parent.height
                color: view.theme.accent
                antialiasing: true
            }
            Shape {
                x: -7
                y: 2
                width: 14
                height: 18
                preferredRendererType: Shape.CurveRenderer
                ShapePath {
                    fillColor: view.theme.accent
                    strokeColor: "transparent"
                    PathSvg {
                        path: "M1 1 H13 V11 L7 17 L1 11 Z"
                    }
                }
            }
            MouseArea {
                x: -9
                width: 18
                height: view.rulerHeight
                cursorShape: Qt.SizeHorCursor
                preventStealing: true
                onPositionChanged: mouse => {
                    const p = mapToItem(lanes, mouse.x, 0);
                    view.editor.setPlayhead(Math.max(0, p.x + lanes.contentX) / view.pixelsPerSecond);
                }
            }
        }
    }

    // The live readout of a drag or trim.
    Rectangle {
        visible: view.gestureText.length > 0
        x: Math.min(view.width - width - 4, Math.max(4, view.gesturePoint.x - width / 2))
        y: Math.max(strip.height + 2, view.gesturePoint.y - height - 10)
        z: 20
        width: gestureLabel.implicitWidth + 14
        height: 22
        radius: 5
        color: view.theme.text
        Text {
            id: gestureLabel
            anchors.centerIn: parent
            text: view.gestureText
            color: view.theme.raised
            font.pixelSize: view.theme.small
            font.family: view.theme.mono
        }
    }

    Column {
        anchors.centerIn: lanes
        visible: view.editor.duration <= 0
        spacing: 4
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "Drag clips here from the media bin"
            color: view.theme.text2
            font.pixelSize: view.theme.title
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "or press Return on a bin item to append it."
            color: view.theme.text3
            font.pixelSize: view.theme.small
        }
    }
}
