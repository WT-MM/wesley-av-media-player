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
        width: parent.width - 16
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
        // Two sessions (EditorController: previewA/previewB), each with its own
        // video item for good; the one not playing is collapsed to an empty
        // rectangle, which hides its layer, and waits on the next cut.
        Repeater {
            model: 2
            MpvVideo {
                required property int index
                objectName: "programVideo" + index
                x: 0
                y: 0
                width: monitor.editor.activePreview === index ? viewer.width : 0
                height: monitor.editor.activePreview === index ? viewer.height : 0
                controller: index === 0 ? monitor.editor.previewA : monitor.editor.previewB
                followsItemRect: true
                Accessible.ignored: true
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

    // The A1 preview's player has no picture, but the native engine starts a
    // session only for a controller with a video item: a 1x1 one, confined
    // (followsItemRect), so its layer covers one point under the transport.
    MpvVideo {
        objectName: "audioVideo"
        x: 1
        y: parent.height - 2
        width: 1
        height: 1
        controller: monitor.editor.audioPlayer
        followsItemRect: true
        Accessible.ignored: true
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
