pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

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
    readonly property alias viewer: viewer
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)

    Rectangle {
        anchors.fill: parent
        color: "transparent"
    }

    Item {
        id: header
        width: parent.width
        height: 28
        Text {
            x: 10
            anchors.verticalCenter: parent.verticalCenter
            text: "Program"
            color: monitor.theme.text
            font.pixelSize: monitor.theme.title
            font.weight: Font.DemiBold
        }
        Text {
            x: 74
            anchors.verticalCenter: parent.verticalCenter
            text: monitor.editor.projectName + "  ·  " + monitor.editor.formatText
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
        height: parent.height - header.height - transport.height - 4
        Accessible.role: Accessible.Graphic
        Accessible.name: "Program monitor"
        readonly property var player: monitor.editor.previewPlayer
        readonly property bool showing: player !== null && player.hasMedia
        Rectangle {
            anchors.fill: parent
            color: viewer.showing && layerPresentation ? "transparent" : "#000000"
            antialiasing: true
        }
        // A placed clip leaves the rest of the frame black: four bands around
        // it (an opaque fill over it would hide the layer beneath the window).
        Repeater {
            model: monitor.editor.previewPlacement.placed && !monitor.editor.composite.active && viewer.showing && layerPresentation ? 4 : 0
            Rectangle {
                required property int index
                readonly property var p: monitor.editor.previewPlacement
                readonly property real x0: picture.x + p.x * picture.width
                readonly property real y0: picture.y + p.y * picture.height
                readonly property real x1: x0 + p.w * picture.width
                readonly property real y1: y0 + p.h * picture.height
                color: "#000000"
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
                readonly property var comp: monitor.editor.composite
                readonly property bool upper: comp.active && comp.top === index && !active
                readonly property var place: upper ? comp : active ? monitor.editor.previewPlacement : null
                readonly property bool placed: place !== null && place.placed
                x: placed ? picture.x + place.x * picture.width : 0
                y: placed ? picture.y + place.y * picture.height : 0
                width: place === null ? 0 : placed ? place.w * picture.width : viewer.width
                height: place === null ? 0 : placed ? place.h * picture.height : viewer.height
                z: upper ? 1 : 0
                layerOnTop: upper
                layerOpacity: upper ? comp.opacity : 1
                controller: index === 0 ? monitor.editor.previewA : monitor.editor.previewB
                followsItemRect: true
                Accessible.ignored: true
            }
        }
        // Title cards: the export's own PNGs (EditorController::titleImage)
        // over the frame, at the export's fade opacity.
        Item {
            id: picture
            readonly property real aspect: frame.aspect
            width: Math.min(parent.width, parent.height * aspect)
            height: width / aspect
            anchors.centerIn: parent
            Repeater {
                model: monitor.editor.titleOverlays
                Image {
                    required property var modelData
                    objectName: "titleOverlay"
                    anchors.fill: parent
                    source: modelData.source
                    opacity: modelData.opacity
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
            Repeater {
                model: [0.9, 0.8]
                Rectangle {
                    required property real modelData
                    anchors.centerIn: parent
                    width: frame.width * modelData
                    height: frame.height * modelData
                    color: "transparent"
                    border.color: "#99ffffff"
                    border.width: 1
                    antialiasing: true
                }
            }
        }
        Text {
            anchors.centerIn: parent
            visible: !viewer.showing
            text: monitor.editor.duration > 0 ? "Move the playhead over a clip" : "The program plays here"
            color: "#8a909b"
            font.pixelSize: monitor.theme.body
        }
    }

    // Effects the preview does not show: said, not faked.
    Rectangle {
        objectName: "effectsBadge"
        visible: monitor.editor.effectsUnpreviewed && viewer.showing
        x: viewer.x + 8
        y: viewer.y + 8
        width: badgeText.implicitWidth + 16
        height: 22
        radius: 11
        color: "#cc1d2026"
        Accessible.role: Accessible.StaticText
        Accessible.name: badgeText.text
        Text {
            id: badgeText
            anchors.centerIn: parent
            text: "Effects preview unavailable · shown in export"
            color: "#ffffff"
            font.pixelSize: monitor.theme.small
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
                GradientStop { position: 0.0; color: "#e5484d" }
                GradientStop { position: 0.05; color: "#e5484d" }
                GradientStop { position: 0.06; color: "#f5a524" }
                GradientStop { position: 0.2; color: "#f5a524" }
                GradientStop { position: 0.21; color: "#30a46c" }
                GradientStop { position: 1.0; color: "#30a46c" }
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

    // ---- Transport ------------------------------------------------------------
    Item {
        id: transport
        anchors.bottom: parent.bottom
        width: parent.width
        height: 40

        Column {
            x: 10
            anchors.verticalCenter: parent.verticalCenter
            Text {
                objectName: "monitorTimecode"
                text: monitor.theme.timecode(monitor.editor.playhead, monitor.fps)
                color: monitor.theme.accent
                font.pixelSize: 15
                font.family: monitor.theme.mono
                Accessible.role: Accessible.StaticText
                Accessible.name: "Playhead " + text
            }
        }

        Row {
            anchors.centerIn: parent
            spacing: 2
            EditorButton { theme: monitor.theme; command: monitor.actions.markIn; glyph: "markIn" }
            EditorButton { theme: monitor.theme; command: monitor.actions.markOut; glyph: "markOut" }
            Item { width: 8; height: 1 }
            EditorButton { theme: monitor.theme; command: monitor.actions.goToStart; glyph: "toStart" }
            EditorButton { theme: monitor.theme; command: monitor.actions.previousFrame; glyph: "stepBack" }
            EditorButton {
                theme: monitor.theme
                command: monitor.actions.playPause
                glyph: monitor.editor.playing ? "pause" : "play"
                implicitWidth: 34
            }
            EditorButton { theme: monitor.theme; command: monitor.actions.nextFrame; glyph: "stepForward" }
            EditorButton { theme: monitor.theme; command: monitor.actions.goToEnd; glyph: "toEnd" }
            Item { width: 8; height: 1 }
            EditorButton { theme: monitor.theme; command: monitor.actions.loop; glyph: "loop" }
        }

        Column {
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            Text {
                anchors.right: parent.right
                text: monitor.theme.timecode(monitor.editor.duration, monitor.fps)
                color: monitor.theme.text2
                font.pixelSize: 12
                font.family: monitor.theme.mono
                Accessible.name: "Duration " + text
            }
            Text {
                anchors.right: parent.right
                visible: monitor.editor.markIn >= 0 || monitor.editor.markOut >= 0
                text: "In " + (monitor.editor.markIn >= 0 ? monitor.theme.timecode(monitor.editor.markIn, monitor.fps) : "--")
                    + "  Out " + (monitor.editor.markOut >= 0 ? monitor.theme.timecode(monitor.editor.markOut, monitor.fps) : "--")
                color: monitor.theme.text3
                font.pixelSize: 10
                font.family: monitor.theme.mono
            }
        }
    }
}
