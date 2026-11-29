pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

// One clip on the timeline: a rounded block with its name and length over a
// filmstrip (video) or waveform (sound). Drag the body to move it (with
// every selected clip), its edges to trim; with the blade tool, click to cut
// it there. Shift-click adds to the selection, Cmd-click toggles.
Rectangle {
    id: block

    required property var modelData
    required property var timeline
    required property Item lane

    readonly property var theme: timeline.theme
    readonly property var editor: timeline.editor
    readonly property bool video: lane.video
    readonly property bool title: modelData.title
    // Source seconds per timeline second (the clip's speed).
    readonly property real rate: modelData.speed / 100
    readonly property bool selected: editor.selection.indexOf(modelData.id) >= 0
    readonly property var art: editor.art[String(modelData.mediaId)] !== undefined ? editor.art[String(modelData.mediaId)] : null
    // Local preview of a gesture in progress, in seconds.
    property real moveBy: 0
    property real trimStartBy: 0
    property real trimEndBy: 0
    // Every selected clip follows the one being dragged.
    readonly property real groupMove: selected && timeline.groupDrag !== 0 ? timeline.groupDrag : 0
    readonly property real start: modelData.start + moveBy + trimStartBy + (moveBy === 0 ? groupMove : 0)
    readonly property real length: modelData.duration - trimStartBy + trimEndBy
    readonly property bool onScreen: start + length >= timeline.visibleStart && start <= timeline.visibleEnd
    property real bladeAt: -1

    x: start * timeline.pixelsPerSecond
    y: 3
    width: Math.max(2, length * timeline.pixelsPerSecond)
    height: lane.height - 6
    radius: 4
    clip: true
    color: title ? theme.titleFill : video ? theme.videoFill : theme.audioFill
    border.width: selected ? 2 : 1
    border.color: selected ? theme.accent : hover.hovered ? theme.hairlineStrong
                : (title ? theme.titleEdge : video ? theme.videoEdge : theme.audioEdge)
    z: moveBy !== 0 || groupMove !== 0 ? 3 : selected ? 2 : 1
    opacity: moveBy !== 0 || groupMove !== 0 ? 0.88 : 1
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: lane.modelData.name + " clip " + modelData.name + ", at " + theme.timecode(modelData.start, timeline.fps)
        + ", " + theme.timecode(modelData.duration, timeline.fps) + " long"
        + (modelData.speed !== 100 ? ", speed " + Math.round(modelData.speed) + " percent" : "")
        + (modelData.link ? ", linked" : "") + (modelData.effects ? ", with effects" : "") + (selected ? ", selected" : "")
    Accessible.onPressAction: editor.selectClip(modelData.id, 0)

    // Keyboard focus selects; a press selects by its own rules (modifiers).
    property bool pointerFocus: false
    onActiveFocusChanged: {
        if (activeFocus) {
            timeline.clipFocusWanted = true;
            if (!selected && !pointerFocus)
                editor.selectClip(modelData.id, 0);
        }
        pointerFocus = false;
    }
    function focusByPointer() {
        pointerFocus = true;
        forceActiveFocus();
        pointerFocus = false;
    }
    Component.onCompleted: {
        if (selected && timeline.clipFocusWanted && editor.selectedClip === modelData.id)
            forceActiveFocus();
    }
    Keys.onMenuPressed: menu.popup()

    HoverHandler {
        id: hover
        cursorShape: timeline.tool === "blade" ? Qt.CrossCursor : Qt.ArrowCursor
        onPointChanged: block.bladeAt = timeline.tool === "blade" && hovered
            ? timeline.snapped(block.modelData.start + point.position.x / timeline.pixelsPerSecond, -1) : -1
        onHoveredChanged: {
            if (!hovered)
                block.bladeAt = -1;
        }
    }

    readonly property real bandHeight: 16
    // ---- Pictures / sound, only while on screen -------------------------------
    Loader {
        y: block.video ? block.bandHeight : 0
        x: 1
        width: parent.width - 2
        height: parent.height - y - 1
        active: block.onScreen && !block.title && block.art !== null && (block.video ? block.art.filmstrip !== undefined : block.art.waveLight !== undefined)
        sourceComponent: block.video ? filmstrip : waveform
    }
    Component {
        id: filmstrip
        Item {
            clip: true
            readonly property real tileWidth: height * block.art.tileWidth / Math.max(1, block.art.tileHeight)
            readonly property real secondsPerTile: tileWidth / block.timeline.pixelsPerSecond
            // Only the tiles inside the loaded span (TimelinePanel.visibleStart
            // and visibleEnd, already quantized), in chunks of 16, so the
            // Repeater is rebuilt rarely.
            readonly property int firstTile: Math.max(0, Math.floor((block.timeline.visibleStart - block.start) / Math.max(1e-6, secondsPerTile) / 16) * 16)
            readonly property int lastTile: Math.min(Math.ceil(width / Math.max(1, tileWidth)),
                                                     Math.ceil((block.timeline.visibleEnd - block.start) / Math.max(1e-6, secondsPerTile) / 16) * 16)
            Repeater {
                model: Math.max(0, Math.min(128, parent.lastTile - parent.firstTile + 1))
                Image {
                    required property int index
                    readonly property int tile: index + parent.firstTile
                    readonly property real sourceTime: block.modelData.inPoint + (block.trimStartBy + (tile + 0.5) * parent.secondsPerTile) * block.rate
                    readonly property int frame: Math.max(0, Math.min(block.art.frames - 1,
                        Math.floor(sourceTime / Math.max(1e-6, block.modelData.sourceDuration) * block.art.frames)))
                    x: tile * parent.tileWidth
                    width: parent.tileWidth
                    height: parent.height
                    source: block.art.filmstrip
                    sourceClipRect: Qt.rect(frame * block.art.tileWidth, 0, block.art.tileWidth, block.art.tileHeight)
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    smooth: true
                    cache: true
                }
            }
        }
    }
    Component {
        id: waveform
        Image {
            readonly property real fraction: block.modelData.sourceDuration > 0 ? 1 / block.modelData.sourceDuration : 0
            source: block.theme.dark ? block.art.waveDark : block.art.waveLight
            sourceClipRect: Qt.rect((block.modelData.inPoint + block.trimStartBy * block.rate) * fraction * block.art.waveWidth, 0,
                                    Math.max(1, block.length * block.rate * fraction * block.art.waveWidth), block.art.waveHeight)
            fillMode: Image.Stretch
            asynchronous: true
            smooth: true
            opacity: 0.95
        }
    }

    // ---- Name band ----------------------------------------------------------------
    Rectangle {
        width: parent.width
        height: block.bandHeight
        color: block.title ? block.theme.titleFill : block.video ? block.theme.videoFill : "transparent"
        visible: block.width > 18
        Text {
            x: 6
            width: Math.max(0, parent.width - 10 - lengthLabel.width)
            anchors.verticalCenter: parent.verticalCenter
            // A link and a speed show as small marks before the name.
            text: (block.modelData.link ? "∞ " : "") + (block.modelData.effects ? "fx · " : "")
                  + (block.modelData.speed !== 100 ? Math.round(block.modelData.speed) + "% · " : "")
                  + block.modelData.name
            color: block.title ? block.theme.titleText : block.video ? block.theme.videoText : block.theme.audioText
            font.pixelSize: block.theme.small
            font.weight: Font.Medium
            elide: Text.ElideRight
        }
        Text {
            id: lengthLabel
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            visible: block.width > 120
            text: block.theme.timecode(block.length, block.timeline.fps)
            color: block.title ? block.theme.titleText : block.video ? block.theme.videoText : block.theme.audioText
            opacity: 0.7
            font.pixelSize: 10
            font.family: block.theme.mono
        }
    }

    // Focus ring (keyboard).
    Rectangle {
        anchors.fill: parent
        radius: 4
        color: "transparent"
        border.width: block.activeFocus ? 2 : 0
        border.color: block.theme.focusRing
        opacity: 0.6
    }

    // Blade preview.
    Rectangle {
        visible: block.bladeAt > block.modelData.start && block.bladeAt < block.modelData.start + block.modelData.duration
        x: (block.bladeAt - block.modelData.start) * block.timeline.pixelsPerSecond - 0.5
        width: 1
        height: parent.height
        color: block.theme.text
        antialiasing: true
    }

    // ---- Body: select, move, blade ---------------------------------------------------
    MouseArea {
        id: body
        anchors.fill: parent
        anchors.leftMargin: 7
        anchors.rightMargin: 7
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        preventStealing: true
        cursorShape: block.timeline.tool === "blade" ? Qt.CrossCursor : pressed && dragged ? Qt.ClosedHandCursor : Qt.ArrowCursor
        property real pressX: 0
        property bool dragged: false
        onPressed: mouse => {
            block.focusByPointer();
            if (mouse.button === Qt.RightButton) {
                if (!block.selected)
                    block.editor.selectClip(block.modelData.id, 0);
                menu.popup();
                return;
            }
            if (block.timeline.tool === "blade") {
                block.editor.splitClipAt(block.modelData.id, block.modelData.start + (mouse.x + anchors.leftMargin) / block.timeline.pixelsPerSecond);
                return;
            }
            const mode = (mouse.modifiers & Qt.MetaModifier) || (mouse.modifiers & Qt.ControlModifier) ? 1
                       : (mouse.modifiers & Qt.ShiftModifier) ? 2 : 0;
            block.editor.selectClip(block.modelData.id, mode);
            pressX = mapToItem(block.lane, mouse.x, 0).x;
            dragged = false;
        }
        property real toolBy: 0  // slip/slide drag, seconds
        onPositionChanged: mouse => {
            const tool = block.timeline.tool;
            if ((tool === "slip" || tool === "slide") && (pressedButtons & Qt.LeftButton)) {
                const frame = block.editor.frameDuration;
                const dx = (mapToItem(block.lane, mouse.x, 0).x - pressX) / block.timeline.pixelsPerSecond;
                toolBy = Math.round(dx / frame) * frame;
                dragged = Math.abs(dx * block.timeline.pixelsPerSecond) > 2;
                if (tool === "slide")
                    block.moveBy = toolBy;
                block.timeline.showGesture((tool === "slip" ? "Slip " : "Slide ") + block.timeline.signedTimecode(toolBy)
                                           + (tool === "slip" ? "  ·  in " + block.theme.timecode(block.modelData.inPoint - toolBy * block.rate, block.timeline.fps) : ""),
                                           block, mouse.x, 0);
                return;
            }
            if (block.timeline.tool !== "select" || !(pressedButtons & Qt.LeftButton) || !block.selected)
                return;
            const dx = mapToItem(block.lane, mouse.x, 0).x - pressX;
            if (!dragged && Math.abs(dx) < 3)
                return;
            dragged = true;
            const m = block.modelData;
            const raw = Math.max(0, m.start + dx / block.timeline.pixelsPerSecond);
            // Whichever edge lands nearer something snaps.
            const byStart = block.timeline.snapped(raw, m.id);
            const byEnd = block.timeline.snapped(raw + m.duration, m.id) - m.duration;
            const start = Math.max(0, Math.abs(byEnd - raw) < Math.abs(byStart - raw) ? byEnd : byStart);
            block.timeline.snapTime = Math.abs(start - raw) > 1e-9 ? (start === byEnd ? start + m.duration : start) : -1;
            if (block.editor.selection.length > 1) {
                block.timeline.groupDrag = start - m.start;
                block.moveBy = 0;
            } else {
                block.moveBy = start - m.start;
            }
            const delta = start - m.start;
            block.timeline.showGesture(block.theme.timecode(start, block.timeline.fps) + "  (" + block.timeline.signedTimecode(delta) + ")",
                                      block, mouse.x, 0);
        }
        onReleased: {
            const tool = block.timeline.tool;
            if ((tool === "slip" || tool === "slide") && dragged && toolBy !== 0) {
                // Slip: dragging right shows earlier source (the content moves with the pointer).
                if (tool === "slip")
                    block.editor.slipClip(block.modelData.id, -toolBy * block.rate);
                else
                    block.editor.slideClip(block.modelData.id, toolBy);
                toolBy = 0;
                block.moveBy = 0;
                block.timeline.endGesture();
                dragged = false;
                return;
            }
            toolBy = 0;
            if (dragged) {
                const delta = block.editor.selection.length > 1 ? block.timeline.groupDrag : block.moveBy;
                if (block.editor.selection.length > 1)
                    block.editor.moveSelection(delta);
                else
                    block.editor.moveClip(block.modelData.id, block.lane.trackIndex, block.modelData.start + delta);
            }
            block.moveBy = 0;
            block.timeline.groupDrag = 0;
            block.timeline.endGesture();
            dragged = false;
        }
        onCanceled: {
            block.moveBy = 0;
            block.timeline.groupDrag = 0;
            block.timeline.endGesture();
        }
    }

    // ---- Trim handles ---------------------------------------------------------------
    Repeater {
        model: ["start", "end"]
        MouseArea {
            id: handle
            required property string modelData
            readonly property bool leading: modelData === "start"
            visible: block.timeline.tool === "select" || block.timeline.tool === "roll"
            width: 8
            height: block.height
            x: leading ? 0 : block.width - width
            hoverEnabled: true
            cursorShape: leading ? Qt.SplitHCursor : Qt.SplitHCursor
            preventStealing: true
            property real pressX: 0
            onPressed: mouse => {
                pressX = mapToItem(block.lane, mouse.x, 0).x;
                ripple = (mouse.modifiers & Qt.ControlModifier) !== 0 || (mouse.modifiers & Qt.MetaModifier) !== 0;
                block.focusByPointer();
                block.editor.selectClip(block.modelData.id, 0);
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return;
                const dx = (mapToItem(block.lane, mouse.x, 0).x - pressX) / block.timeline.pixelsPerSecond;
                const m = block.modelData;
                const frame = block.editor.frameDuration;
                if (leading) {
                    const edge = Math.max(m.start - m.inPoint / block.rate, Math.min(m.start + m.duration - frame, m.start + dx));
                    block.trimStartBy = block.timeline.snapEdge(edge, m.id) - m.start;
                    block.timeline.showGesture(block.timeline.signedTimecode(block.trimStartBy) + "  →  " + block.theme.timecode(block.length, block.timeline.fps),
                                              handle, mouse.x, 0);
                } else {
                    const end = m.start + m.duration;
                    const edge = Math.max(m.start + frame, Math.min(end + (m.sourceDuration - m.outPoint) / block.rate, end + dx));
                    block.trimEndBy = block.timeline.snapEdge(edge, m.id) - end;
                    block.timeline.showGesture(block.timeline.signedTimecode(block.trimEndBy) + "  →  " + block.theme.timecode(block.length, block.timeline.fps),
                                              handle, mouse.x, 0);
                }
            }
            property bool ripple: false
            onReleased: {
                const m = block.modelData;
                if (block.timeline.tool === "roll") {
                    // The cut at this edge moves: this clip and its neighbour.
                    const by = leading ? block.trimStartBy : block.trimEndBy;
                    if (by !== 0) {
                        if (!leading)
                            block.editor.rollEdit(m.id, by);
                        else {
                            const before = block.lane.modelData.clips.find(c => Math.abs(c.start + c.duration - m.start) < 1e-6);
                            if (before)
                                block.editor.rollEdit(before.id, by);
                        }
                    }
                } else if (ripple) {
                    // ⌘-drag: a ripple trim -- what follows moves with the edge.
                    if (leading && block.trimStartBy !== 0)
                        block.editor.rippleTrim(m.id, true, block.trimStartBy);
                    else if (!leading && block.trimEndBy !== 0)
                        block.editor.rippleTrim(m.id, false, block.trimEndBy);
                } else if (leading && block.trimStartBy !== 0)
                    block.editor.trimClipStart(m.id, m.start + block.trimStartBy);
                else if (!leading && block.trimEndBy !== 0)
                    block.editor.trimClipEnd(m.id, m.start + m.duration + block.trimEndBy);
                block.trimStartBy = 0;
                block.trimEndBy = 0;
                block.timeline.endGesture();
            }
            // Lights up on hover: the trim affordance.
            Rectangle {
                x: handle.leading ? 1 : handle.width - 4
                y: 1
                width: 3
                height: parent.height - 2
                radius: 1.5
                color: block.theme.accent
                opacity: handle.containsMouse || handle.pressed ? 1 : 0
                Behavior on opacity {
                    NumberAnimation {
                        duration: block.theme.quick
                    }
                }
            }
        }
    }

    // ---- Colour label and clip markers -----------------------------------------
    readonly property var labelColours: ["transparent", "#e5484d", "#f5a524", "#ffd60a", "#30a46c", "#0a84ff", "#8e4ec6", "#e93d82"]
    Rectangle {
        visible: block.modelData.label > 0
        x: 0
        y: 0
        width: parent.width
        height: 3
        color: block.labelColours[block.modelData.label] || "transparent"
    }
    Repeater {
        model: block.modelData.markers
        Rectangle {
            required property var modelData
            x: modelData.at * block.timeline.pixelsPerSecond - 1
            y: 2
            width: 2
            height: block.bandHeight - 2
            color: block.labelColours[Math.max(1, modelData.colour)] || "#f5a524"
            Accessible.ignored: true
        }
    }

    // ---- Fades: a shaded ramp at each end and a handle to drag its length ----
    // On clips with sound (and titles, whose picture fades), as in Premiere.
    readonly property bool fades: title || !video || (modelData.link === 0 && editor.media.some(m => m.id === modelData.mediaId && m.hasAudio))
    property real fadeInBy: 0
    property real fadeOutBy: 0
    readonly property real fadeIn: Math.max(0, Math.min(length, modelData.fadeIn + fadeInBy))
    readonly property real fadeOut: Math.max(0, Math.min(length - fadeIn, modelData.fadeOut + fadeOutBy))
    Repeater {
        model: block.fades && block.width > 30 ? ["in", "out"] : []
        Item {
            id: fade
            required property string modelData
            readonly property bool leading: modelData === "in"
            readonly property real span: (leading ? block.fadeIn : block.fadeOut) * block.timeline.pixelsPerSecond
            anchors.fill: parent
            // The ramp: a triangle shaded above the gain line.
            Canvas {
                id: ramp
                visible: fade.span > 0.5
                x: fade.leading ? 0 : block.width - width
                y: block.bandHeight
                width: Math.max(1, fade.span)
                height: block.height - block.bandHeight
                onWidthChanged: requestPaint()
                onHeightChanged: requestPaint()
                onPaint: {
                    const g = getContext("2d");
                    g.reset();
                    g.fillStyle = block.theme.fadeShade;
                    g.beginPath();
                    if (fade.leading) {
                        g.moveTo(0, 0); g.lineTo(width, 0); g.lineTo(0, height);
                    } else {
                        g.moveTo(0, 0); g.lineTo(width, 0); g.lineTo(width, height);
                    }
                    g.closePath();
                    g.fill();
                    g.strokeStyle = block.theme.text2;
                    g.lineWidth = 1;
                    g.beginPath();
                    if (fade.leading) { g.moveTo(0, height); g.lineTo(width, 0); }
                    else { g.moveTo(0, 0); g.lineTo(width, height); }
                    g.stroke();
                }
                Connections {
                    target: block.theme
                    function onDarkChanged() { ramp.requestPaint(); }
                }
            }
            // The handle: a small square on the top edge at the fade's end.
            MouseArea {
                id: fadeHandle
                objectName: "fadeHandle_" + fade.modelData
                visible: block.timeline.tool === "select" && (block.selected || hover.hovered || fade.span > 0.5)
                width: 10
                height: 10
                x: (fade.leading ? fade.span : block.width - fade.span) - width / 2
                   + (fade.leading ? (fade.span < 9 ? 9 : 0) : (fade.span < 9 ? -9 : 0))
                y: block.bandHeight - 5
                hoverEnabled: true
                preventStealing: true
                cursorShape: Qt.SizeHorCursor
                property real pressX: 0
                onPressed: mouse => {
                    pressX = mapToItem(block.lane, mouse.x, 0).x;
                    block.focusByPointer();
                }
                onPositionChanged: mouse => {
                    if (!pressed)
                        return;
                    const dx = (mapToItem(block.lane, mouse.x, 0).x - pressX) / block.timeline.pixelsPerSecond;
                    const frame = block.editor.frameDuration;
                    const snap = v => Math.round(v / frame) * frame;
                    if (fade.leading)
                        block.fadeInBy = snap(Math.max(0, block.modelData.fadeIn + dx)) - block.modelData.fadeIn;
                    else
                        block.fadeOutBy = snap(Math.max(0, block.modelData.fadeOut - dx)) - block.modelData.fadeOut;
                    block.timeline.showGesture("Fade " + (fade.leading ? "in " : "out ")
                                               + block.theme.timecode(fade.leading ? block.fadeIn : block.fadeOut, block.timeline.fps),
                                               fadeHandle, mouse.x, 0);
                }
                onReleased: {
                    if (block.fadeInBy !== 0 || block.fadeOutBy !== 0)
                        block.editor.setClipSound(block.modelData.id, block.modelData.gainDb, block.fadeIn, block.fadeOut);
                    block.fadeInBy = 0;
                    block.fadeOutBy = 0;
                    block.timeline.endGesture();
                }
                Rectangle {
                    anchors.centerIn: parent
                    width: 8
                    height: 8
                    radius: 1.5
                    color: fadeHandle.containsMouse || fadeHandle.pressed ? block.theme.accent : block.theme.raised
                    border.color: block.theme.text2
                    border.width: 1
                }
            }
        }
    }

    // ---- Keyframes: a diamond per key along the clip's bottom edge ------------
    // Drag one to move it in time (snapped to frames); click to put the
    // playhead on it. Each property has its own shade.
    readonly property var keyList: {
        const out = [];
        const names = { opacity: "Opacity", x: "Position X", y: "Position Y", scale: "Scale", gain: "Gain" };
        for (const param in modelData.keys)
            for (const k of modelData.keys[param])
                out.push({ param: param, label: names[param], at: k.at, ease: k.ease });
        return out;
    }
    Repeater {
        model: block.width > 20 ? block.keyList : []
        MouseArea {
            id: keyHandle
            required property var modelData
            property real dragBy: 0
            readonly property real at: Math.max(0, Math.min(block.length, modelData.at + dragBy))
            objectName: "keyframe_" + modelData.param
            width: 12
            height: 12
            x: at * block.timeline.pixelsPerSecond - width / 2
            y: block.height - height - 2
            z: 4
            hoverEnabled: true
            preventStealing: true
            cursorShape: Qt.SizeHorCursor
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: modelData.label + " keyframe at " + block.theme.timecode(block.modelData.start + modelData.at, block.timeline.fps)
                             + (modelData.ease ? ", eased" : "")
            Accessible.onPressAction: block.editor.setPlayhead(block.modelData.start + modelData.at)
            Keys.onSpacePressed: block.editor.setPlayhead(block.modelData.start + modelData.at)
            property real pressX: 0
            property bool moved: false
            onPressed: mouse => {
                pressX = mapToItem(block.lane, mouse.x, 0).x;
                moved = false;
            }
            onPositionChanged: mouse => {
                if (!pressed)
                    return;
                const frame = block.editor.frameDuration;
                const dx = (mapToItem(block.lane, mouse.x, 0).x - pressX) / block.timeline.pixelsPerSecond;
                moved = moved || Math.abs(dx * block.timeline.pixelsPerSecond) > 2;
                dragBy = Math.round(dx / frame) * frame;
                block.timeline.showGesture(modelData.label + " key  " + block.theme.timecode(block.modelData.start + at, block.timeline.fps),
                                           keyHandle, mouse.x, 0);
            }
            onReleased: {
                if (moved && dragBy !== 0)
                    block.editor.moveKeyframe(block.modelData.id, modelData.param, modelData.at, at);
                else
                    block.editor.setPlayhead(block.modelData.start + modelData.at);
                dragBy = 0;
                block.timeline.endGesture();
            }
            Rectangle {
                anchors.centerIn: parent
                width: 8
                height: 8
                rotation: 45
                antialiasing: true
                color: ({ opacity: "#f5a524", x: "#5c8ff2", y: "#5c8ff2", scale: "#30a46c", gain: "#e5484d" })[keyHandle.modelData.param]
                border.color: keyHandle.containsMouse || keyHandle.pressed || keyHandle.activeFocus ? block.theme.text : "#80000000"
                border.width: keyHandle.activeFocus ? 2 : 1
            }
        }
    }

    Menu {
        id: menu
        MenuItem { text: "Split at Playhead"; enabled: block.timeline.actions.split.enabled; onTriggered: block.timeline.actions.split.trigger() }
        MenuItem { text: "Add Cross-Dissolve to Next Clip"; enabled: block.timeline.actions.addDissolve.enabled; onTriggered: block.timeline.actions.addDissolve.trigger() }
        MenuItem { text: "Remove Cross-Dissolve"; enabled: block.timeline.actions.removeDissolve.enabled; onTriggered: block.timeline.actions.removeDissolve.trigger() }
        MenuItem { text: "Ripple Delete"; enabled: block.timeline.actions.rippleDelete.enabled; onTriggered: block.timeline.actions.rippleDelete.trigger() }
        MenuItem { text: "Delete, Leaving a Gap"; enabled: block.timeline.actions.lift.enabled; onTriggered: block.timeline.actions.lift.trigger() }
        MenuSeparator {}
        MenuItem { text: block.timeline.actions.linkClips.text; enabled: block.timeline.actions.linkClips.enabled; onTriggered: block.timeline.actions.linkClips.trigger() }
        MenuItem { text: block.timeline.actions.unlinkClips.text; enabled: block.timeline.actions.unlinkClips.enabled; onTriggered: block.timeline.actions.unlinkClips.trigger() }
        MenuSeparator {}
        MenuItem { text: "Move Earlier"; enabled: block.timeline.actions.moveEarlier.enabled; onTriggered: block.timeline.actions.moveEarlier.trigger() }
        MenuItem { text: "Move Later"; enabled: block.timeline.actions.moveLater.enabled; onTriggered: block.timeline.actions.moveLater.trigger() }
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
                    checked: block.modelData.label === index
                    onTriggered: block.editor.setClipLabel(block.modelData.id, index)
                }
                onObjectAdded: (index, object) => labelMenu.insertItem(index, object)
                onObjectRemoved: (index, object) => labelMenu.removeItem(object)
            }
        }
        MenuItem { text: block.timeline.actions.addClipMarker.text; enabled: block.timeline.actions.addClipMarker.enabled; onTriggered: block.timeline.actions.addClipMarker.trigger() }
        MenuSeparator {}
        MenuItem { text: "Select All"; onTriggered: block.timeline.actions.selectAll.trigger() }
    }
}
