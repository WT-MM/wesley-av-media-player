import QtQuick

// A transient, non-modal notice for informational playback events (native
// playback degrading to compatibility playback, a seek that could not be
// served natively). Deliberately never a dialog: playback is continuing, so
// there is nothing to acknowledge and nothing worth interrupting the user
// for. The owner (Main.qml) drives `shown`/`text` and times the hold; this
// component only knows how to fade in, sit still, and fade out.
Item {
    id: root

    property string text: ""
    property bool shown: false
    // One thing to do about it ("Start Over"); empty for a plain notice.
    property string actionText: ""
    property real availableWidth: Infinity
    readonly property bool actionFocused: action.activeFocus
    // The pointer or the keyboard is on the action: not the moment to fade.
    readonly property bool held: action.hovered || action.activeFocus

    signal dismissed
    signal actionTriggered

    Accessible.role: Accessible.Grouping
    Accessible.name: "Notice"

    width: card.width
    height: card.height
    opacity: root.shown && root.text.length > 0 ? 1 : 0
    visible: opacity > 0
    // Never a click target for anything under it beyond its own card -- see
    // the MouseArea below, scoped to `card` alone.
    enabled: visible

    Behavior on opacity {
        NumberAnimation {
            duration: root.shown ? 135 : 220
            easing.type: Easing.OutCubic
        }
    }

    Rectangle {
        id: card
        // Same glass treatment as the titlebar band and FloatingControls, so
        // the toast reads as part of the same chrome rather than a foreign
        // alert.
        radius: 12
        color: appHost.reduceTransparency ? "#1b1b1e" : "#d51b1b1e"
        border.width: appHost.increaseContrast ? 1 : 0
        border.color: "#a0ffffff"
        // The text as wrapped, not the width it was given to wrap in.
        readonly property real extraWidth: 32 + (action.visible ? action.width : 0)
        width: Math.ceil(label.contentWidth) + extraWidth
        height: label.height + 20

        AppText {
            id: label
            x: 16 - (width - Math.ceil(contentWidth)) / 2
            y: 10
            width: Math.min(360, implicitWidth, root.availableWidth - card.extraWidth)
            text: root.text
            color: "#ffffff"
            font.pixelSize: 12
            font.weight: Font.Medium
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
            Accessible.role: Accessible.StaticText
            Accessible.name: root.text
        }

        MouseArea {
            anchors.fill: parent
            // Dismiss-on-click: a click acknowledges the toast early instead
            // of waiting out the hold. It never captures focus and never
            // blocks anything -- it is only reachable while already visible.
            onClicked: root.dismissed()
        }

        QuietButton {
            id: action
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            visible: root.actionText.length > 0
            compact: true
            implicitHeight: 28
            fontSize: 12
            // The quiet pill at rest, so it reads as a button beside the text.
            selected: true
            text: root.actionText
            onClicked: root.actionTriggered()
            Keys.onEscapePressed: root.dismissed()
        }
    }
}
