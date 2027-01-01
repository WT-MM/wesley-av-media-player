import QtQuick
import QtQuick.Controls

// One language from a long list of {code, name}, drawn like QuietButton. With
// the list open a typed letter goes to the next name that starts with it.
ComboBox {
    id: control

    required property bool dark
    required property color foreground
    required property color surface
    property string code
    signal chosen(string code)

    function nameOf(code) {
        const entry = model.find(each => each.code === code);
        return entry ? entry.name : code;
    }

    // Spoken as the control's value.
    readonly property string accessibleValueText: displayText
    readonly property int codeIndex: model.findIndex(each => each.code === code)

    textRole: "name"
    currentIndex: codeIndex
    displayText: nameOf(code)
    implicitHeight: 34
    hoverEnabled: true
    focusPolicy: Qt.TabFocus
    // A choice replaces the binding; the owner's answer is what shows.
    onActivated: index => {
        control.chosen(model[index].code);
        currentIndex = Qt.binding(() => control.codeIndex);
    }

    // While focused it owns the keys that open it and move in it; while open,
    // the letters that search it too.
    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Space
        || event.key === Qt.Key_Up || event.key === Qt.Key_Down
        || (popup.visible && event.modifiers === Qt.NoModifier)
    Keys.onReturnPressed: event => {
        event.accepted = !popup.visible;
        if (event.accepted)
            popup.open();
    }

    background: Rectangle {
        radius: height / 2
        color: control.surface
        Rectangle {
            anchors.fill: parent
            anchors.margins: 2
            radius: height / 2
            color: "transparent"
            border.width: control.activeFocus ? (appHost.increaseContrast ? 3 : 2) : appHost.increaseContrast ? 1 : 0
            border.color: control.foreground
        }
    }

    contentItem: Text {
        leftPadding: 14
        rightPadding: 24
        text: control.displayText
        color: control.foreground
        font.pixelSize: 13
        font.weight: Font.Medium
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
        Accessible.ignored: true
    }

    indicator: Text {
        x: control.width - width - 12
        anchors.verticalCenter: parent.verticalCenter
        text: "\u25be"
        color: control.foreground
        font.pixelSize: 15
        Accessible.ignored: true
    }

    delegate: ItemDelegate {
        id: row
        required property var modelData
        required property int index
        // Clear of the scroll bar, when there is one.
        width: ListView.view.width - (ListView.view.contentHeight > ListView.view.height ? 12 : 0)
        height: 30
        highlighted: control.highlightedIndex === index
        Accessible.name: modelData.name
        background: Rectangle {
            radius: 6
            color: row.highlighted ? control.surface : "transparent"
        }
        contentItem: Text {
            text: row.modelData.name
            color: control.foreground
            font.pixelSize: 13
            font.weight: row.index === control.currentIndex ? Font.DemiBold : Font.Normal
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    popup: Popup {
        y: control.height + 4
        width: Math.max(control.width, 200)
        x: control.width - width
        height: Math.min(contentItem.implicitHeight + 10, 260)
        padding: 5
        margins: 8

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: control.delegateModel
            currentIndex: control.highlightedIndex
            highlightMoveDuration: 0
            ScrollBar.vertical: ScrollBar {}
        }
        background: Rectangle {
            radius: 10
            color: control.dark ? "#2a2b30" : "#ffffff"
            border.width: 1
            border.color: control.dark ? "#33ffffff" : "#1f000000"
        }
    }
}
