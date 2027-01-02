import QtQuick
import QtQuick.Controls

AbstractButton {
    id: control

    property string accessibleName: text
    property string toolTip: ""
    property color foreground: "#f7f7f8"
    property color selectedForeground: foreground
    property color selectedColor: "#22ffffff"
    property color hoverColor: "#22ffffff"
    property color pressedColor: "#38ffffff"
    property bool selected: false
    property bool compact: false
    // One choice of a set (a speed preset, an export format): assistive
    // clients get a radio button that is checked while `selected`.
    property bool exclusive: false
    property int fontSize: compact ? 13 : 14
    // The panel the tooltip has to stay clear of -- see ChromeToolTip.qml.
    property Item toolTipClearItem: null

    implicitWidth: Math.max(implicitContentWidth + (compact ? 18 : 26), compact ? 42 : 56)
    implicitHeight: compact ? 34 : 40
    hoverEnabled: true
    focusPolicy: Qt.TabFocus

    // AppKit reports a value only for a checkable control, and
    // AbstractButton copies its own checkable/checked into the accessible
    // state -- so they live here, with the binding put straight back after
    // a click's own toggle (see IconButton).
    checkable: exclusive
    checked: exclusive && selected
    onToggled: checked = Qt.binding(() => control.exclusive && control.selected)
    Accessible.role: exclusive ? Accessible.RadioButton : Accessible.Button
    Accessible.name: accessibleName
    Accessible.description: toolTip
    Accessible.onPressAction: control.clicked()
    // Toggle would flip `checked` behind the binding; it is a press here.
    Accessible.onToggleAction: control.clicked()

    // See IconButton: the focused button owns Space and Return.
    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Space
        || event.key === Qt.Key_Return || event.key === Qt.Key_Enter
    Keys.onReturnPressed: control.clicked()
    Keys.onEnterPressed: control.clicked()

    readonly property color textColor: selected ? selectedForeground : foreground

    ChromeToolTip {
        text: control.toolTip
        clearItem: control.toolTipClearItem
        visible: control.toolTip.length > 0 && (control.hovered || control.activeFocus)
    }

    background: Rectangle {
        radius: height / 2
        color: control.down ? control.pressedColor : control.selected ? control.selectedColor : (control.hovered || control.activeFocus) ? control.hoverColor : "transparent"
        scale: control.down && !appHost.reduceMotion ? 0.97 : 1

        Behavior on color {
            ColorAnimation {
                duration: 100
            }
        }
        Behavior on scale {
            NumberAnimation {
                duration: 90
            }
        }

        Rectangle {
            anchors.fill: parent
            anchors.margins: 2
            radius: height / 2
            color: "transparent"
            // Focus ring in the label's colour (its contrast is the text's).
            // A selected chip whose fill is only a faint tint also gets a
            // hairline when the system asks not to rely on colour or for
            // more contrast, so "which one is on" never hangs on a tint.
            border.width: control.activeFocus ? (appHost.increaseContrast ? 3 : 2)
                : control.selected && (appHost.differentiateWithoutColor || appHost.increaseContrast) ? 1 : 0
            border.color: control.textColor
        }
    }

    contentItem: AppText {
        text: control.text
        color: control.textColor
        font.pixelSize: control.fontSize
        font.weight: control.selected ? Font.DemiBold : Font.Medium
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }
}
