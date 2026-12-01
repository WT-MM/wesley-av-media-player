pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl as ControlsImpl

// The program monitor: the timeline's picture, embedded (MpvVideo with
// followsItemRect -- on the native layer route the video is composited
// beneath the window and shows through EditorWindow's hole at `viewer`),
// with the transport and readouts underneath.
Item {
    id: monitor

    required property var theme
    required property var editor
    required property var actions
    required property bool safeMargins
    // EditorWindow's drag proxy: the Source monitor's picture drags its
    // marked range onto the timeline as the bin does an item.
    required property Item dragProxy
    readonly property alias viewer: viewer
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)

    Rectangle {
        anchors.fill: parent
        color: monitor.theme.clear
    }

    // Source | Program: one monitor, two tabs (a second monitor would leave
    // neither a usable picture at 1440x900). The Source tab shows the bin
    // item double-clicked in the bin; Program the timeline.
    readonly property bool source: editor.sourceActive
    // A roll or ripple trim being dragged: two-up, outgoing | incoming.
    readonly property var trim: editor.trimView
    readonly property bool twoUp: trim.active === true && !source
    Item {
        id: header
        width: parent.width
        height: 28
        Row {
            id: tabs
            x: 4
            height: parent.height
            spacing: 2
            Repeater {
                model: [{ name: "Source", src: true }, { name: "Program", src: false }]
                AbstractButton {
                    id: tab
                    required property var modelData
                    readonly property bool current: monitor.source === modelData.src
                    objectName: modelData.src ? "sourceTab" : "programTab"
                    enabled: !modelData.src || monitor.editor.sourceMedia > 0
                    height: parent.height
                    implicitWidth: tabText.implicitWidth + 14
                    focusPolicy: Qt.TabFocus
                    hoverEnabled: true
                    Accessible.role: Accessible.PageTab
                    Accessible.name: modelData.name + " tab"
                    Accessible.checkable: true
                    Accessible.checked: current
                    Accessible.onPressAction: clicked()
                    Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                    Keys.onReturnPressed: clicked()
                    Keys.onSpacePressed: clicked()
                    ToolTip.visible: hovered && !enabled
                    ToolTip.delay: 600
                    ToolTip.text: "Double-click an item in the bin to open it here"
                    onClicked: monitor.editor.sourceActive = modelData.src
                    background: Item {
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: 3
                            radius: 4
                            color: tab.hovered && !tab.current ? monitor.theme.hover : monitor.theme.clear
                            border.width: tab.visualFocus ? 2 : 0
                            border.color: monitor.theme.focusRing
                        }
                        Rectangle {
                            visible: tab.current
                            anchors.bottom: parent.bottom
                            x: 7
                            width: parent.width - 14
                            height: 2
                            radius: 1
                            color: monitor.theme.accent
                        }
                    }
                    contentItem: Text {
                        id: tabText
                        text: tab.modelData.name
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        color: !tab.enabled ? monitor.theme.disabled : tab.current ? monitor.theme.text : monitor.theme.text3
                        font.pixelSize: monitor.theme.title
                        font.weight: tab.current ? Font.DemiBold : Font.Normal
                    }
                }
            }
        }
        Text {
            x: tabs.x + tabs.width + 8
            width: parent.width - x - 40
            anchors.verticalCenter: parent.verticalCenter
            elide: Text.ElideMiddle
            text: monitor.source
                ? monitor.editor.sourceName + "  ·  " + monitor.theme.timecode(monitor.editor.sourceDuration, monitor.fps)
                : monitor.editor.projectName + "  ·  " + monitor.editor.formatText
            color: monitor.theme.text3
            font.pixelSize: monitor.theme.small
        }
        EditorButton {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            theme: monitor.theme
            command: monitor.actions.safeMargins
            glyph: "safe"
        }
    }

    // The picture. Black letterbox; the hole in the window is exactly here.
    Item {
        id: viewer
        objectName: "programViewer"
        x: 8
        y: header.height
        width: parent.width - 16 - meter.width - 6
        height: parent.height - header.height - transport.height - (monitor.source ? sourceBar.height : 0) - 4
        Accessible.role: Accessible.Graphic
        Accessible.name: monitor.source ? "Source monitor" : "Program monitor"
        readonly property var player: monitor.source ? monitor.editor.sourcePlayer : monitor.editor.previewPlayer
        // An audio-only source has no layer: the panel stays black there
        // (the window is transparent wherever a picture would show).
        readonly property bool showing: player !== null && player.hasMedia && (!monitor.source || monitor.editor.sourceHasVideo)
        Rectangle {
            anchors.fill: parent
            color: viewer.showing && layerPresentation ? monitor.theme.clear : monitor.theme.monitorBlack
            antialiasing: true
        }
        // A placed clip leaves the rest of the frame black: four bands around
        // it (an opaque fill over it would hide the layer beneath the window).
        Repeater {
            model: !monitor.source && !monitor.twoUp && viewer.showing && layerPresentation ? 4 : 0
            Rectangle {
                required property int index
                readonly property rect p: monitor.editor.previewRect
                readonly property bool placed: p.width > 0 && monitor.editor.compositeTop < 0
                readonly property real x0: picture.x + (placed ? p.x * picture.width : 0)
                readonly property real y0: picture.y + (placed ? p.y * picture.height : 0)
                readonly property real x1: x0 + (placed ? p.width : 1) * picture.width
                readonly property real y1: y0 + (placed ? p.height : 1) * picture.height
                color: monitor.theme.monitorBlack
                x: index === 1 ? Math.max(0, x1) : 0
                y: index === 0 ? 0 : index === 3 ? Math.max(0, y1) : Math.max(0, y0)
                width: index === 0 || index === 3 ? viewer.width : index === 2 ? Math.max(0, Math.min(viewer.width, x0)) : Math.max(0, viewer.width - x1)
                height: index === 0 ? Math.max(0, Math.min(viewer.height, y0)) : index === 3 ? Math.max(0, viewer.height - y1)
                      : Math.max(0, Math.min(viewer.height, y1) - Math.max(0, y0))
            }
        }
        // Two sessions (EditorController: previewA/previewB), each with its own
        // video item for good; the one not playing is collapsed to an empty
        // rectangle, which hides its layer, and waits on the next cut.
        Repeater {
            model: 2
            MpvVideo {
                required property int index
                objectName: "programVideo" + index
                // The program session fills the frame (or, a placed clip with
                // nothing beneath, its place on black). In a composite the
                // other session is the upper layer: raised over it, at its
                // place and opacity (docs/EDITOR.md, "Compositing"). The
                // session in neither role is collapsed, which hides it.
                readonly property bool active: monitor.editor.activePreview === index
                readonly property bool upper: monitor.editor.compositeTop === index && !active
                readonly property bool showing: !monitor.source && !monitor.twoUp && (upper || active)
                readonly property rect place: upper ? monitor.editor.compositeRect : monitor.editor.previewRect
                readonly property bool placed: showing && place.width > 0
                // Two-up: the program session holds the outgoing frame
                // (left half), the other the incoming one (right half).
                readonly property bool half: monitor.twoUp && (active ? monitor.trim.left : monitor.trim.right)
                x: half ? (active ? 0 : viewer.width / 2 + 1) : picture.x + (placed ? place.x * picture.width : 0)
                y: half ? 0 : picture.y + (placed ? place.y * picture.height : 0)
                width: half ? viewer.width / 2 - 1 : !showing ? 0 : picture.width * (placed ? place.width : 1)
                height: half ? viewer.height : !showing ? 0 : picture.height * (placed ? place.height : 1)
                z: upper ? 1 : 0
                layerOnTop: upper && !monitor.twoUp
                // The clip's effects, live (the export's LUT and transform).
                // (Not in the two-up view, which shows the frames as cut.)
                effects: !showing ? ({}) : (monitor.editor.layerEffects[index] || ({}))
                layerOpacity: upper && !monitor.twoUp ? monitor.editor.compositeOpacity : 1
                controller: index === 0 ? monitor.editor.previewA : monitor.editor.previewB
                followsItemRect: true
                Accessible.ignored: true
            }
        }
        // The Source monitor's player: the whole frame while its tab shows,
        // collapsed (which hides its layer) otherwise.
        Loader {
            active: monitor.editor.sourcePlayer !== null
            sourceComponent: MpvVideo {
                objectName: "sourceVideo"
                width: monitor.source ? viewer.width : 0
                height: monitor.source ? viewer.height : 0
                controller: monitor.editor.sourcePlayer
                followsItemRect: true
                Accessible.ignored: true
            }
        }
        // Two-up readouts: which clip and frame each side shows, and the cut
        // between them.
        Repeater {
            model: monitor.twoUp ? 2 : 0
            Rectangle {
                required property int index
                readonly property bool outgoing: index === 0
                readonly property bool has: outgoing ? monitor.trim.left : monitor.trim.right
                x: outgoing ? 6 : viewer.width / 2 + 7
                y: viewer.height - height - 6
                width: Math.min(viewer.width / 2 - 12, label.implicitWidth + 12)
                height: label.implicitHeight + 6
                radius: 4
                color: monitor.theme.captionScrim
                Text {
                    id: label
                    anchors.centerIn: parent
                    width: Math.min(implicitWidth, viewer.width / 2 - 24)
                    elide: Text.ElideMiddle
                    text: !parent.has ? (parent.outgoing ? "Gap before the cut" : "Gap after the cut")
                        : (parent.outgoing ? "Out  " : "In  ") + (parent.outgoing ? monitor.trim.leftName : monitor.trim.rightName)
                          + "  " + monitor.theme.timecode(parent.outgoing ? monitor.trim.leftAt : monitor.trim.rightAt, monitor.fps)
                    color: monitor.theme.overlayText
                    font.pixelSize: monitor.theme.small
                    font.family: monitor.theme.mono
                }
            }
        }
        Rectangle {
            visible: monitor.twoUp
            x: viewer.width / 2 - 1
            width: 2
            height: viewer.height
            color: monitor.theme.accent
        }
        // An audio-only source: its waveform on the black.
        ControlsImpl.ColorImage {
            color: monitor.theme.monitorWaveInk
            visible: monitor.source && !monitor.editor.sourceHasVideo && source.toString().length > 0
            readonly property var art: monitor.editor.art[String(monitor.editor.sourceMedia)]
            anchors.centerIn: parent
            width: parent.width - 40
            height: Math.min(parent.height * 0.5, 160)
            cache: false
            source: monitor.source && art !== undefined && art.waveform !== undefined ? art.waveform : ""
            fillMode: Image.Stretch
            Accessible.ignored: true
        }
        // Dragging the source picture carries its marked range to a track.
        MouseArea {
            id: sourceDrag
            anchors.fill: parent
            enabled: monitor.source
            preventStealing: true
            property point pressPoint
            onPressed: mouse => {
                pressPoint = Qt.point(mouse.x, mouse.y);
                const d = monitor.dragProxy;
                const i = Math.max(0, monitor.editor.sourceIn);
                const o = monitor.editor.sourceOut >= 0 ? monitor.editor.sourceOut : monitor.editor.sourceDuration;
                d.mediaId = monitor.editor.sourceMedia;
                d.fromSource = true;
                d.label = monitor.editor.sourceName + "  " + monitor.theme.timecode(o - i, monitor.fps);
                d.seconds = Math.max(0, o - i);
            }
            onPositionChanged: mouse => {
                const d = monitor.dragProxy;
                if (!d.Drag.active && Math.abs(mouse.x - pressPoint.x) + Math.abs(mouse.y - pressPoint.y) < Application.styleHints.startDragDistance)
                    return;
                const p = sourceDrag.mapToItem(d.parent, mouse.x, mouse.y);
                d.x = p.x - d.Drag.hotSpot.x;
                d.y = p.y - d.Drag.hotSpot.y;
                d.carry(true);
            }
            onReleased: monitor.dragProxy.carry(false)
            onCanceled: monitor.dragProxy.carry(false)
        }
        // Title cards: the export's own PNGs (EditorController::titleImage)
        // over the frame, at the export's fade opacity.
        Item {
            id: picture
            readonly property real aspect: frame.aspect
            width: Math.min(parent.width, parent.height * aspect)
            height: width / aspect
            anchors.centerIn: parent
            anchors.alignWhenCentered: false
            Repeater {
                model: monitor.source || monitor.twoUp ? [] : monitor.editor.titleOverlays
                Image {
                    required property var modelData
                    objectName: "titleOverlay"
                    anchors.fill: parent
                    source: modelData.source
                    opacity: monitor.editor.titleOpacity(modelData.id, monitor.editor.playhead)
                    fillMode: Image.Stretch
                    smooth: true
                    asynchronous: false
                    Accessible.ignored: true
                }
            }
        }
        // Action- and title-safe guides (90% and 80% of the frame's
        // letterboxed rectangle).
        Item {
            id: frame
            visible: monitor.safeMargins
            readonly property real aspect: {
                const m = monitor.editor.formatText.match(/(\d+)×(\d+)/);
                return m ? Number(m[1]) / Number(m[2]) : 16 / 9;
            }
            width: Math.min(parent.width, parent.height * aspect)
            height: width / aspect
            anchors.centerIn: parent
            anchors.alignWhenCentered: false
            Repeater {
                model: [0.9, 0.8]
                Rectangle {
                    required property real modelData
                    anchors.centerIn: parent
                    width: frame.width * modelData
                    height: frame.height * modelData
                    color: monitor.theme.clear
                    border.color: monitor.theme.safeGuide
                    border.width: 1
                    antialiasing: true
                }
            }
        }
        Text {
            anchors.centerIn: parent
            visible: !viewer.showing && !monitor.twoUp && !(monitor.source && !monitor.editor.sourceHasVideo)
            text: monitor.source ? "Opening " + monitor.editor.sourceName + "…"
                : monitor.editor.duration > 0 ? "Move the playhead over a clip" : "The program plays here"
            color: monitor.theme.monitorMuted
            font.pixelSize: monitor.theme.body
        }
    }

    // The program level, from EditorController::meterDb: -60..0 dBFS, green
    // to -12, amber to -3, red above; a hairline marks 0 dB.
    Item {
        id: meter
        objectName: "programMeter"
        anchors.right: parent.right
        anchors.rightMargin: 8
        y: viewer.y
        width: 8
        height: viewer.height
        readonly property real level: Math.max(0, Math.min(1, (monitor.editor.meterDb + 60) / 60))
        Accessible.role: Accessible.ProgressBar
        Accessible.name: "Program level"
        Accessible.description: monitor.editor.meterDb <= -89 ? "Silent" : Math.round(monitor.editor.meterDb) + " dB"
        Rectangle {
            anchors.fill: parent
            radius: 2
            color: monitor.theme.sunken
            border.color: monitor.theme.hairline
        }
        Rectangle {
            anchors.bottom: parent.bottom
            anchors.horizontalCenter: parent.horizontalCenter
            width: parent.width - 2
            height: (parent.height - 2) * meter.level
            radius: 1
            gradient: Gradient {
                GradientStop { position: 0.0; color: monitor.theme.meterPeak }
                GradientStop { position: 0.05; color: monitor.theme.meterPeak }
                GradientStop { position: 0.06; color: monitor.theme.meterWarning }
                GradientStop { position: 0.2; color: monitor.theme.meterWarning }
                GradientStop { position: 0.21; color: monitor.theme.meterSignal }
                GradientStop { position: 1.0; color: monitor.theme.meterSignal }
            }
        }
    }

    // The audio preview players have no picture, but the native engine
    // starts a session only for a controller with a video item: a 1x1 one
    // each, confined (followsItemRect), covering one point under the
    // transport.
    Repeater {
        model: monitor.editor.audioPlayers
        MpvVideo {
            required property var modelData
            required property int index
            objectName: index === 0 ? "audioVideo" : "audioVideo" + index
            x: 1 + index * 2
            y: monitor.height - 2
            width: 1
            height: 1
            controller: modelData
            followsItemRect: true
            Accessible.ignored: true
        }
    }

    // ---- The source's scrub bar ------------------------------------------------
    // The whole source, its In-Out range shaded, the position as a line;
    // press or drag to scrub.
    Item {
        id: sourceBar
        objectName: "sourceBar"
        visible: monitor.source
        x: viewer.x
        y: viewer.y + viewer.height + 3
        width: viewer.width
        height: monitor.source ? 20 : 0
        readonly property real span: Math.max(1e-6, monitor.editor.sourceDuration)
        function xOf(seconds) {
            return Math.max(0, Math.min(width, seconds / span * width));
        }
        Accessible.role: Accessible.Slider
        Accessible.name: "Source position"
        Accessible.description: monitor.theme.timecode(monitor.editor.sourcePosition, monitor.fps)
        Rectangle {
            anchors.fill: parent
            anchors.topMargin: 4
            anchors.bottomMargin: 4
            radius: 3
            color: monitor.theme.sunken
            border.color: monitor.theme.hairline
        }
        ControlsImpl.ColorImage {
            color: monitor.theme.waveInk
            readonly property var art: monitor.editor.art[String(monitor.editor.sourceMedia)]
            visible: art !== undefined && art.waveform !== undefined
            x: 1
            y: 5
            width: parent.width - 2
            height: parent.height - 10
            cache: false
            source: visible ? art.waveform : ""
            fillMode: Image.Stretch
        }
        Rectangle {
            readonly property real a: sourceBar.xOf(Math.max(0, monitor.editor.sourceIn))
            readonly property real b: sourceBar.xOf(monitor.editor.sourceOut >= 0 ? monitor.editor.sourceOut : monitor.editor.sourceDuration)
            visible: monitor.editor.sourceIn >= 0 || monitor.editor.sourceOut >= 0
            x: a
            width: Math.max(2, b - a)
            y: 3
            height: parent.height - 6
            radius: 2
            color: monitor.theme.accentSoft
            border.color: monitor.theme.accent
            border.width: 1
        }
        Rectangle {
            x: sourceBar.xOf(monitor.editor.sourcePosition) - 1
            width: 2
            height: parent.height
            radius: 1
            color: monitor.theme.accent
        }
        MouseArea {
            anchors.fill: parent
            preventStealing: true
            onPressed: mouse => monitor.editor.sourceSeek(mouse.x / width * sourceBar.span)
            onPositionChanged: mouse => {
                if (pressed)
                    monitor.editor.sourceSeek(Math.max(0, Math.min(width, mouse.x)) / width * sourceBar.span);
            }
        }
    }

    // ---- Transport ------------------------------------------------------------
    Item {
        id: transport
        anchors.bottom: parent.bottom
        width: parent.width
        height: 40

        Column {
            id: clock
            x: 10
            anchors.verticalCenter: parent.verticalCenter
            Text {
                objectName: "monitorTimecode"
                text: monitor.theme.timecode(monitor.source ? monitor.editor.sourcePosition : monitor.editor.playhead, monitor.fps)
                color: monitor.theme.accent
                font.pixelSize: 15
                font.family: monitor.theme.mono
                Accessible.role: Accessible.StaticText
                Accessible.name: (monitor.source ? "Source position " : "Playhead ") + text
            }
        }

        // Centred in the panel, or in the room between the readouts when
        // that is tighter (the Source row is wider).
        Row {
            id: buttons
            readonly property real room0: clock.x + clock.width + 8
            readonly property real room1: readout.x - 8
            x: Math.max(room0, Math.min((parent.width - width) / 2, room1 - width))
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            EditorButton { theme: monitor.theme; command: monitor.actions.markIn; glyph: "markIn" }
            EditorButton { theme: monitor.theme; command: monitor.actions.markOut; glyph: "markOut" }
            Item { width: 8; height: 1 }
            EditorButton { theme: monitor.theme; command: monitor.actions.goToStart; glyph: "toStart"; visible: !monitor.source || monitor.width > 720 }
            EditorButton { theme: monitor.theme; command: monitor.actions.previousFrame; glyph: "stepBack" }
            EditorButton {
                theme: monitor.theme
                command: monitor.actions.playPause
                glyph: (monitor.source ? monitor.editor.sourcePlaying : monitor.editor.playing) ? "pause" : "play"
                implicitWidth: 34
            }
            EditorButton { theme: monitor.theme; command: monitor.actions.nextFrame; glyph: "stepForward" }
            EditorButton { theme: monitor.theme; command: monitor.actions.goToEnd; glyph: "toEnd"; visible: !monitor.source || monitor.width > 720 }
            Item { width: 8; height: 1 }
            EditorButton { theme: monitor.theme; command: monitor.actions.loop; glyph: "loop"; visible: !monitor.source }
            // Source: what an edit takes, and the edits themselves.
            EditorButton {
                visible: monitor.source
                theme: monitor.theme
                command: monitor.actions.sourceVideo
                label: "V"
                tip: "Take the source's picture"
            }
            EditorButton {
                visible: monitor.source
                theme: monitor.theme
                command: monitor.actions.sourceAudio
                label: "A"
                tip: "Take the source's sound"
            }
            Item { width: 6; height: 1; visible: monitor.source }
            EditorButton { visible: monitor.source; theme: monitor.theme; command: monitor.actions.insertEdit; glyph: "insertEdit"; tip: "Insert" }
            EditorButton { visible: monitor.source; theme: monitor.theme; command: monitor.actions.overwriteEdit; glyph: "overwriteEdit" }
            EditorButton { visible: monitor.source; theme: monitor.theme; command: monitor.actions.fitToFill; glyph: "fitFill"; tip: "Fit to Fill" }
        }

        Column {
            id: readout
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            readonly property real markIn: monitor.source ? monitor.editor.sourceIn : monitor.editor.markIn
            readonly property real markOut: monitor.source ? monitor.editor.sourceOut : monitor.editor.markOut
            Text {
                anchors.right: parent.right
                readonly property real length: monitor.source
                    ? (parent.markOut >= 0 ? parent.markOut : monitor.editor.sourceDuration) - Math.max(0, parent.markIn)
                    : monitor.editor.duration
                text: monitor.theme.timecode(length, monitor.fps)
                color: monitor.theme.text2
                font.pixelSize: 12
                font.family: monitor.theme.mono
                Accessible.name: (monitor.source ? "Marked length " : "Duration ") + text
            }
            Text {
                anchors.right: parent.right
                // The Source row is wide: there its marks show on the scrub
                // bar unless the panel has room for the numbers too.
                visible: (parent.markIn >= 0 || parent.markOut >= 0) && (!monitor.source || monitor.width > 720)
                text: "In " + (parent.markIn >= 0 ? monitor.theme.timecode(parent.markIn, monitor.fps) : "--")
                    + "  Out " + (parent.markOut >= 0 ? monitor.theme.timecode(parent.markOut, monitor.fps) : "--")
                color: monitor.theme.text3
                font.pixelSize: 10
                font.family: monitor.theme.mono
            }
        }
    }
}
