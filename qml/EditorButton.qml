import QtQuick
import QtQuick.Controls

// A dense icon (or short text) button for the editor's toolbars. Bound to a
// registry command (EditorActions.qml / PlayerActions.Command) when one is
// given: label, tooltip-with-shortcut, enabled and checked all come from it.
AbstractButton {
    id: control

    required property var theme
    property var command: null
    property string glyph: ""
    property string label: ""
    property string tip: command ? command.text : label
    property string shortcutName: command && command.keyName ? command.keyName : ""
    property bool active: command ? command.checked : checked

    text: label.length > 0 ? label : (command ? command.text : "")
    enabled: command ? command.enabled : true
    checkable: false
    focusPolicy: Qt.TabFocus
    hoverEnabled: true
    implicitHeight: 26
    // glyph 7 + 16 + gap 5 on the left, 9 on the right; text alone 8 + 8.
    implicitWidth: label.length > 0 ? Math.max(26, labelText.implicitWidth + (glyph.length > 0 ? 37 : 16)) : 26

    Accessible.role: Accessible.Button
    Accessible.name: tip
    Accessible.description: shortcutName
    Accessible.checkable: command ? command.checkable : false
    Accessible.checked: active
    Accessible.onPressAction: clicked()

    onClicked: {
        if (command)
            command.trigger();
    }
    // A focused button owns Space and Return, so a window shortcut (Space is
    // Play) cannot take them from it.
    Keys.onShortcutOverride: event => {
        if (activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter))
            event.accepted = true;
    }
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()

    ToolTip.visible: hovered && tip.length > 0
    ToolTip.delay: 600
    ToolTip.text: shortcutName.length > 0 ? tip + "   " + shortcutName : tip

    background: Rectangle {
        radius: 5
        color: control.down ? control.theme.pressed
             : control.active ? control.theme.accentSoft
             : control.hovered ? control.theme.hover : control.theme.clear
        Rectangle {
            anchors.fill: parent
            anchors.margins: -2
            radius: 7
            color: control.theme.clear
            border.width: control.visualFocus ? 2 : 0
            border.color: control.theme.focusRing
        }
    }

    contentItem: Item {
        EditorIcon {
            id: glyphItem
            theme: control.theme
            visible: control.glyph.length > 0
            name: control.glyph
            size: 16
            x: control.label.length > 0 ? 7 : (parent.width - width) / 2
            anchors.verticalCenter: parent.verticalCenter
            color: !control.enabled ? control.theme.disabled
                 : control.active ? control.theme.accent : control.theme.text
        }
        Text {
            id: labelText
            visible: control.label.length > 0
            text: control.label
            x: control.glyph.length > 0 ? glyphItem.x + glyphItem.width + 5 : (parent.width - width) / 2
            anchors.verticalCenter: parent.verticalCenter
            color: !control.enabled ? control.theme.disabled
                 : control.active ? control.theme.accent : control.theme.text
            font.pixelSize: control.theme.body
            font.weight: Font.Medium
        }
    }
}
