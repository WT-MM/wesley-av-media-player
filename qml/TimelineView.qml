pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

// The editor's timeline: a ruler, one lane per track, clips as blocks and a
// playhead. Drag a clip's body to move it, its edges to trim it; click or
// drag the ruler to move the playhead. Every gesture previews locally and
// commits ONE edit through `editor` on release, which snaps it to the frame
// grid (and to nearby clip edges and the playhead) and may refuse it -- a
// refused edit springs back because the model re-emits unchanged.
FocusScope {
    id: view

    required property var editor
    required property bool dark
    required property color foreground
    required property color secondary
    required property color separator
    required property color quietSurface
    required property color accentColor

    property real pixelsPerSecond: 60
    readonly property real minimumPixelsPerSecond: 2
    readonly property real maximumPixelsPerSecond: 1200
    readonly property real headerWidth: 52
    readonly property real rulerHeight: 26
    readonly property real videoLaneHeight: 66
    readonly property real audioLaneHeight: 46
    // Drop room past the last clip, and never narrower than the view.
    readonly property real contentSeconds: Math.max(editor.duration + 8, (flick.width - 1) / pixelsPerSecond)
    // Edges and the playhead pull a dragged edge within this many pixels.
    readonly property real snapPixels: 8
    // A clip keeps keyboard focus across the model rebuild an edit causes.
    property bool clipFocusWanted: false

    readonly property color videoFill: dark ? "#34445e" : "#d3def1"
    readonly property color audioFill: dark ? "#2f4d40" : "#d2e9dc"
    readonly property color clipEdge: dark ? "#5a6b86" : "#9fb2d1"
    readonly property color audioEdge: dark ? "#4f7764" : "#93c1a7"
    readonly property color laneColor: dark ? "#14ffffff" : "#08000000"
    readonly property color playheadColor: dark ? "#ff6b5e" : "#d93a2b"

    function zoomBy(factor) {
        const anchorSeconds = editor.playhead;
        const before = anchorSeconds * pixelsPerSecond - flick.contentX;
        pixelsPerSecond = Math.max(minimumPixelsPerSecond, Math.min(maximumPixelsPerSecond, pixelsPerSecond * factor));
        flick.contentX = Math.max(0, Math.min(flick.contentWidth - flick.width, anchorSeconds * pixelsPerSecond - before));
    }
    function zoomToFit() {
        pixelsPerSecond = Math.max(minimumPixelsPerSecond, Math.min(maximumPixelsPerSecond, (flick.width - 24) / Math.max(1, editor.duration)));
        flick.contentX = 0;
    }

    // hh:mm:ss:ff at the project's frame rate.
    function timecode(seconds) {
        const fps = Math.max(1, Math.round(1 / editor.frameDuration));
        let frames = Math.round(Math.max(0, seconds) * fps);
        const ff = frames % fps;
        frames = Math.floor(frames / fps);
        const pad = n => String(n).padStart(2, "0");
        return pad(Math.floor(frames / 3600)) + ":" + pad(Math.floor(frames / 60) % 60) + ":" + pad(frames % 60) + ":" + pad(ff);
    }
    function shortTime(seconds) {
        const whole = Math.floor(seconds);
        const m = Math.floor(whole / 60);
        const s = whole % 60;
        const tenths = Math.round((seconds - whole) * 10);
        return m + ":" + String(s).padStart(2, "0") + (tenths > 0 && tenths < 10 ? "." + tenths : "");
    }

    // Keep the playhead on screen while it moves under playback.
    Connections {
        target: view.editor
        function onPlayheadChanged() {
            const x = view.editor.playhead * view.pixelsPerSecond;
            if (x < flick.contentX || x > flick.contentX + flick.width - 20)
                flick.contentX = Math.max(0, Math.min(flick.contentWidth - flick.width, x - flick.width * 0.2));
        }
    }

    Rectangle {
        anchors.fill: parent
        color: view.dark ? "#18191c" : "#fbfbfa"
        radius: 10
        border.color: view.separator
    }

    // Track names, fixed while the lanes scroll.
    Column {
        id: headers
        x: 0
        y: view.rulerHeight
        width: view.headerWidth
        Repeater {
            model: view.editor.tracks
            Item {
                required property var modelData
                width: view.headerWidth
                height: modelData.kind === "video" ? view.videoLaneHeight : view.audioLaneHeight
                Text {
                    anchors.centerIn: parent
                    text: parent.modelData.name
                    color: view.secondary
                    font.pixelSize: 12
                    font.weight: Font.DemiBold
                    Accessible.ignored: true
                }
            }
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
        anchors.leftMargin: view.headerWidth
        anchors.rightMargin: 6
        anchors.bottomMargin: 4
        clip: true
        contentWidth: view.contentSeconds * view.pixelsPerSecond
        contentHeight: height
        flickableDirection: Flickable.HorizontalFlick
        boundsBehavior: Flickable.StopAtBounds
        interactive: false // wheel and scrollbar scroll; drags belong to clips
        ScrollBar.horizontal: ScrollBar {
            policy: ScrollBar.AsNeeded
        }

        // Ctrl/Cmd + wheel (or a pinch) zooms around the playhead; a plain
        // wheel scrolls in time.
        WheelHandler {
            acceptedModifiers: Qt.ControlModifier | Qt.MetaModifier
            onWheel: event => view.zoomBy(event.angleDelta.y > 0 ? 1.25 : 0.8)
        }
        WheelHandler {
            acceptedModifiers: Qt.NoModifier
            onWheel: event => {
                const delta = event.pixelDelta.x !== 0 || event.pixelDelta.y !== 0
                    ? (Math.abs(event.pixelDelta.x) > Math.abs(event.pixelDelta.y) ? event.pixelDelta.x : event.pixelDelta.y)
                    : (event.angleDelta.x !== 0 ? event.angleDelta.x : event.angleDelta.y) / 2;
                flick.contentX = Math.max(0, Math.min(flick.contentWidth - flick.width, flick.contentX - delta));
            }
        }
        PinchHandler {
            target: null
            onScaleChanged: delta => view.zoomBy(delta)
        }

        // ---- Ruler -------------------------------------------------------
        Item {
            id: ruler
            width: flick.contentWidth
            height: view.rulerHeight
            Accessible.role: Accessible.Slider
            Accessible.name: "Playhead " + view.timecode(view.editor.playhead)

            // A labelled tick at least 70 px apart.
            readonly property real step: {
                const steps = [0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 1800, 3600];
                for (const s of steps)
                    if (s * view.pixelsPerSecond >= 70)
                        return s;
                return 3600;
            }
            Repeater {
                // KNOWN CEILING: one item per visible-or-not tick; a very long
                // timeline at high zoom would want a windowed range instead.
                model: Math.min(4000, Math.ceil(view.contentSeconds / ruler.step) + 1)
                Item {
                    required property int index
                    x: index * ruler.step * view.pixelsPerSecond
                    height: ruler.height
                    Rectangle {
                        width: 1
                        height: 7
                        anchors.bottom: parent.bottom
                        color: view.secondary
                        opacity: 0.6
                    }
                    Text {
                        x: 4
                        y: 3
                        text: view.shortTime(parent.index * ruler.step)
                        color: view.secondary
                        font.pixelSize: 10
                    }
                }
            }
            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: view.separator
            }
            MouseArea {
                anchors.fill: parent
                preventStealing: true
                onPressed: mouse => {
                    view.clipFocusWanted = false;
                    view.forceActiveFocus();
                    view.editor.setPlayhead(mouse.x / view.pixelsPerSecond);
                }
                onPositionChanged: mouse => view.editor.setPlayhead(Math.max(0, mouse.x) / view.pixelsPerSecond)
            }
        }

        // ---- Lanes ---------------------------------------------------------
        Column {
            y: view.rulerHeight
            width: flick.contentWidth
            Repeater {
                model: view.editor.tracks
                Item {
                    id: lane
                    required property var modelData
                    readonly property int trackIndex: modelData.index
                    readonly property bool video: modelData.kind === "video"
                    width: flick.contentWidth
                    height: video ? view.videoLaneHeight : view.audioLaneHeight

                    Rectangle {
                        anchors.fill: parent
                        anchors.topMargin: 2
                        anchors.bottomMargin: 2
                        color: view.laneColor
                    }
                    // A click on empty lane space clears the selection and
                    // moves the playhead there.
                    MouseArea {
                        anchors.fill: parent
                        onClicked: mouse => {
                            view.clipFocusWanted = false;
                            view.forceActiveFocus();
                            view.editor.select(0);
                            view.editor.setPlayhead(mouse.x / view.pixelsPerSecond);
                        }
                    }
                    Repeater {
                        model: lane.modelData.clips
                        delegate: clipComponent
                    }

                    Component {
                        id: clipComponent
                        Rectangle {
                            id: clip
                            required property var modelData
                            readonly property bool selected: view.editor.selectedClip === modelData.id
                            // Local preview of a gesture in progress, in seconds.
                            property real moveBy: 0
                            property real trimStartBy: 0
                            property real trimEndBy: 0
                            readonly property real start: modelData.start + moveBy + trimStartBy
                            readonly property real length: modelData.duration - trimStartBy + trimEndBy

                            x: start * view.pixelsPerSecond
                            y: 4
                            width: Math.max(3, length * view.pixelsPerSecond)
                            height: lane.height - 8
                            radius: 5
                            color: lane.video ? view.videoFill : view.audioFill
                            border.width: selected ? 2 : 1
                            border.color: selected ? view.accentColor : (lane.video ? view.clipEdge : view.audioEdge)
                            z: moveBy !== 0 ? 2 : 1
                            opacity: moveBy !== 0 ? 0.85 : 1
                            activeFocusOnTab: true
                            Accessible.role: Accessible.Button
                            Accessible.name: lane.modelData.name + " clip " + modelData.name + ", at " + view.timecode(modelData.start)
                                + ", " + modelData.duration.toFixed(2) + " seconds" + (selected ? ", selected" : "")
                            Accessible.onPressAction: view.editor.select(modelData.id)

                            onActiveFocusChanged: {
                                if (activeFocus) {
                                    view.clipFocusWanted = true;
                                    view.editor.select(modelData.id);
                                }
                            }
                            Component.onCompleted: {
                                if (selected && view.clipFocusWanted)
                                    forceActiveFocus();
                            }

                            Rectangle {
                                anchors.fill: parent
                                anchors.margins: -3
                                radius: 7
                                color: "transparent"
                                border.width: clip.activeFocus ? 2 : 0
                                border.color: "#8b8c91"
                            }

                            Column {
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.margins: 7
                                spacing: 2
                                visible: clip.width > 24
                                Text {
                                    width: parent.width
                                    text: clip.modelData.name
                                    color: view.foreground
                                    font.pixelSize: 12
                                    font.weight: Font.Medium
                                    elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: view.shortTime(clip.length) + "  ·  in " + view.shortTime(clip.modelData.inPoint + clip.trimStartBy)
                                    color: view.secondary
                                    font.pixelSize: 10
                                    elide: Text.ElideRight
                                    visible: lane.video
                                }
                            }

                            // Body: select on click, move on drag.
                            MouseArea {
                                anchors.fill: parent
                                anchors.leftMargin: 6
                                anchors.rightMargin: 6
                                preventStealing: true
                                cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                                property real pressX: 0
                                property bool dragged: false
                                onPressed: mouse => {
                                    pressX = mapToItem(lane, mouse.x, 0).x;
                                    dragged = false;
                                    clip.forceActiveFocus();
                                }
                                onPositionChanged: mouse => {
                                    const dx = mapToItem(lane, mouse.x, 0).x - pressX;
                                    if (!dragged && Math.abs(dx) < 3)
                                        return;
                                    dragged = true;
                                    // Snap whichever edge lands closer to something.
                                    const tolerance = view.snapPixels / view.pixelsPerSecond;
                                    const raw = Math.max(0, clip.modelData.start + dx / view.pixelsPerSecond);
                                    const byStart = view.editor.snapTime(raw, tolerance, clip.modelData.id);
                                    const byEnd = view.editor.snapTime(raw + clip.modelData.duration, tolerance, clip.modelData.id) - clip.modelData.duration;
                                    const snapped = Math.abs(byEnd - raw) < Math.abs(byStart - raw) ? byEnd : byStart;
                                    clip.moveBy = Math.max(0, snapped) - clip.modelData.start;
                                }
                                onReleased: {
                                    if (dragged)
                                        view.editor.moveClip(clip.modelData.id, lane.trackIndex, clip.modelData.start + clip.moveBy);
                                    clip.moveBy = 0;
                                }
                                onCanceled: clip.moveBy = 0
                            }

                            // Edges: trim. The source bounds and the
                            // neighbours are the model's to enforce.
                            Repeater {
                                model: ["start", "end"]
                                MouseArea {
                                    required property string modelData
                                    readonly property bool leading: modelData === "start"
                                    width: 7
                                    height: clip.height
                                    x: leading ? 0 : clip.width - width
                                    cursorShape: Qt.SizeHorCursor
                                    preventStealing: true
                                    property real pressX: 0
                                    onPressed: mouse => {
                                        pressX = mapToItem(lane, mouse.x, 0).x;
                                        clip.forceActiveFocus();
                                    }
                                    onPositionChanged: mouse => {
                                        const dx = (mapToItem(lane, mouse.x, 0).x - pressX) / view.pixelsPerSecond;
                                        const tolerance = view.snapPixels / view.pixelsPerSecond;
                                        const m = clip.modelData;
                                        if (leading) {
                                            const edge = Math.max(m.start - m.inPoint, Math.min(m.start + m.duration - view.editor.frameDuration, m.start + dx));
                                            clip.trimStartBy = view.editor.snapTime(edge, tolerance, m.id) - m.start;
                                        } else {
                                            const end = m.start + m.duration;
                                            const edge = Math.max(m.start + view.editor.frameDuration, Math.min(end + (m.sourceDuration - m.outPoint), end + dx));
                                            clip.trimEndBy = view.editor.snapTime(edge, tolerance, m.id) - end;
                                        }
                                    }
                                    onReleased: {
                                        const m = clip.modelData;
                                        if (leading && clip.trimStartBy !== 0)
                                            view.editor.trimClipStart(m.id, m.start + clip.trimStartBy);
                                        else if (!leading && clip.trimEndBy !== 0)
                                            view.editor.trimClipEnd(m.id, m.start + m.duration + clip.trimEndBy);
                                        clip.trimStartBy = 0;
                                        clip.trimEndBy = 0;
                                    }
                                    Rectangle {
                                        anchors.verticalCenter: parent.verticalCenter
                                        x: parent.leading ? 2 : parent.width - 4
                                        width: 2
                                        height: Math.min(18, parent.height - 10)
                                        radius: 1
                                        color: view.secondary
                                        opacity: parent.containsMouse || parent.pressed || clip.selected ? 0.9 : 0
                                    }
                                    hoverEnabled: true
                                }
                            }
                        }
                    }
                }
            }
        }

    }

    // ---- Playhead ------------------------------------------------------
    // Over the lanes rather than inside the scrolled content, so it always
    // draws above the clips.
    Item {
        anchors.fill: flick
        clip: true
        z: 10
        Item {
            x: view.editor.playhead * view.pixelsPerSecond - flick.contentX
            width: 1
            height: parent.height
            // Antialiased, which puts it in the scene graph's blended pass:
            // WAM's surface has no depth buffer, so an OPAQUE rectangle is
            // drawn first and then painted over by the panel behind it.
            Rectangle {
                x: -1
                width: 2
                height: parent.height
                color: view.playheadColor
                antialiasing: true
            }
            // A notch on the ruler, so the playhead is findable at a glance.
            Canvas {
                x: -6
                y: 0
                width: 12
                height: 9
                onPaint: {
                    const ctx = getContext("2d");
                    ctx.reset();
                    ctx.fillStyle = view.playheadColor;
                    ctx.beginPath();
                    ctx.moveTo(0, 0);
                    ctx.lineTo(12, 0);
                    ctx.lineTo(6, 9);
                    ctx.closePath();
                    ctx.fill();
                }
            }
        }
    }

    // An empty project says what to do instead of showing bare lanes.
    Text {
        anchors.centerIn: parent
        anchors.horizontalCenterOffset: view.headerWidth / 2
        visible: view.editor.duration <= 0
        text: "Import media and add it here — or drop files onto this window."
        color: view.secondary
        font.pixelSize: 13
    }
}
