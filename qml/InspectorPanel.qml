pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

// The inspector: what the model knows about the selected clip. Speed,
// volume, position and scale are shown but disabled, with a tooltip saying
// why -- the project model has no per-clip effects yet (docs/EDITOR.md).
Item {
    id: panel

    required property var theme
    required property var editor
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)

    readonly property var clip: {
        const id = editor.selectedClip;
        for (const track of editor.tracks)
            for (const c of track.clips)
                if (c.id === id)
                    return Object.assign({ track: track.name }, c);
        return null;
    }
    readonly property var source: {
        if (clip === null)
            return null;
        for (const m of editor.media)
            if (m.id === clip.mediaId)
                return m;
        return null;
    }
    readonly property real selectedSeconds: {
        let total = 0;
        const ids = editor.selection;
        for (const track of editor.tracks)
            for (const c of track.clips)
                if (ids.indexOf(c.id) >= 0)
                    total += c.duration;
        return total;
    }

    Rectangle {
        anchors.fill: parent
        color: panel.theme.panel
    }

    Text {
        x: 10
        y: 7
        text: "Inspector"
        color: panel.theme.text
        font.pixelSize: panel.theme.title
        font.weight: Font.DemiBold
    }

    Flickable {
        id: scroller
        x: 10
        y: 36
        width: parent.width - 20
        height: parent.height - y - 4
        contentHeight: details.implicitHeight + 8
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        visible: panel.clip !== null
        ScrollBar.vertical: ScrollBar {}
    Column {
        id: details
        width: scroller.width - 8
        spacing: 3

        Text {
            width: parent.width
            text: panel.clip ? panel.clip.name : ""
            color: panel.theme.text
            font.pixelSize: panel.theme.title
            font.weight: Font.Medium
            elide: Text.ElideMiddle
        }
        Text {
            width: parent.width
            text: panel.source ? panel.source.path : ""
            color: panel.theme.text3
            font.pixelSize: panel.theme.small
            elide: Text.ElideMiddle
            ToolTip.visible: pathHover.hovered
            ToolTip.text: text
            HoverHandler {
                id: pathHover
            }
        }
        Text {
            visible: panel.editor.selection.length > 1
            text: panel.editor.selection.length + " clips selected · " + panel.theme.timecode(panel.selectedSeconds, panel.fps)
            color: panel.theme.accent
            font.pixelSize: panel.theme.small
        }
        Item { width: 1; height: 8 }

        Section { label: "TIMING" }
        Field { label: "Track"; value: panel.clip ? panel.clip.track : "" }
        Field { label: "Start"; value: panel.clip ? panel.theme.timecode(panel.clip.start, panel.fps) : ""; mono: true }
        Field { label: "End"; value: panel.clip ? panel.theme.timecode(panel.clip.start + panel.clip.duration, panel.fps) : ""; mono: true }
        Field { label: "Duration"; value: panel.clip ? panel.theme.timecode(panel.clip.duration, panel.fps) : ""; mono: true }
        Field { label: "Source In"; value: panel.clip ? panel.theme.timecode(panel.clip.inPoint, panel.fps) : ""; mono: true }
        Field { label: "Source Out"; value: panel.clip ? panel.theme.timecode(panel.clip.outPoint, panel.fps) : ""; mono: true }
        Item { width: 1; height: 8 }

        Section { label: "SOURCE" }
        Field { label: "Format"; value: panel.source ? (panel.source.hasVideo ? panel.source.width + "×" + panel.source.height : "Audio only") : "" }
        Field { label: "Codec"; value: panel.source ? panel.source.codec : "" }
        Field { label: "Sound"; value: panel.source ? (panel.source.hasAudio ? "Yes" : "None") : "" }
        Item { width: 1; height: 8 }

        Section { label: "EFFECTS" }
        Placeholder { label: "Speed"; value: "100%" }
        Placeholder { label: "Volume"; value: "0.0 dB" }
        Placeholder { label: "Position"; value: "0, 0" }
        Placeholder { label: "Scale"; value: "100%" }
    }
    }

    Text {
        anchors.centerIn: parent
        visible: panel.clip === null
        width: parent.width - 32
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        text: "Select a clip to see its timing and source."
        color: panel.theme.text3
        font.pixelSize: panel.theme.small
    }

    component Section: Text {
        property string label
        text: label
        color: panel.theme.text3
        font.pixelSize: 10
        font.weight: Font.DemiBold
        font.letterSpacing: 0.6
    }
    component Field: Item {
        property string label
        property string value
        property bool mono: false
        width: parent ? parent.width : 0
        height: 20
        Accessible.role: Accessible.StaticText
        Accessible.name: label + " " + value
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: parent.label
            color: panel.theme.text2
            font.pixelSize: panel.theme.small
        }
        Text {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - 80
            horizontalAlignment: Text.AlignRight
            text: parent.value
            color: panel.theme.text
            font.pixelSize: panel.theme.small
            font.family: parent.mono ? panel.theme.mono : ""
            elide: Text.ElideLeft
        }
    }
    component Placeholder: Item {
        id: placeholder
        property string label
        property string value
        width: parent ? parent.width : 0
        height: 22
        Accessible.role: Accessible.StaticText
        Accessible.name: label + ", not available yet"
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: placeholder.label
            color: panel.theme.disabled
            font.pixelSize: panel.theme.small
        }
        Rectangle {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            width: 78
            height: 18
            radius: 4
            color: "transparent"
            border.color: panel.theme.hairline
            Text {
                anchors.centerIn: parent
                text: placeholder.value
                color: panel.theme.disabled
                font.pixelSize: panel.theme.small
                font.family: panel.theme.mono
            }
        }
        HoverHandler {
            id: placeholderHover
        }
        ToolTip.visible: placeholderHover.hovered
        ToolTip.delay: 300
        ToolTip.text: "Not available yet: clips have no per-clip " + label.toLowerCase() + " in this version."
    }
}
