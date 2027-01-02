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

    // No textRole: with one, ComboBox searches for typed letters itself, also
    // while it is closed, and passes them on to the window's commands as well.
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

    // Moves the highlight to the next name that starts with `text`.
    function search(text) {
        for (let step = 1; step <= count; ++step) {
            const index = (highlightedIndex + step) % count;
            if (!model[index].name.toLowerCase().startsWith(text.toLowerCase()))
                continue;
            while (highlightedIndex < index)
                incrementCurrentIndex();
            while (highlightedIndex > index)
                decrementCurrentIndex();
            return;
        }
    }

    // Closed and focused it owns the keys that open it and step through it. Open
    // it owns all but Tab and the chords of the menus: a letter is a command to
    // the window (H hides it). ComboBox itself answers only to these.
    readonly property var listKeys: [Qt.Key_Space, Qt.Key_Up, Qt.Key_Down, Qt.Key_Home, Qt.Key_End,
        Qt.Key_Return, Qt.Key_Enter, Qt.Key_Escape]
    property bool opening: false
    function isReturn(event) {
        return event.key === Qt.Key_Return || event.key === Qt.Key_Enter;
    }
    function ownsKey(event) {
        return popup.visible && event.key !== Qt.Key_Tab && event.key !== Qt.Key_Backtab
            && !(event.modifiers & (Qt.ControlModifier | Qt.MetaModifier | Qt.AltModifier));
    }
    Keys.onShortcutOverride: event => event.accepted = ownsKey(event) || event.key === Qt.Key_Space
        || event.key === Qt.Key_Up || event.key === Qt.Key_Down || isReturn(event)
    Keys.onPressed: event => {
        // ComboBox closes an open list when Return is let go, so that opens it.
        opening = isReturn(event) && !popup.visible;
        event.accepted = opening || (ownsKey(event) && !listKeys.includes(event.key));
        if (event.accepted && !opening && event.text.trim() !== "")
            search(event.text);
    }
    Keys.onReleased: event => {
        event.accepted = opening && isReturn(event) && !event.isAutoRepeat;
        if (!event.accepted)
            return;
        opening = false;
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
            border.width: control.activeFocus && !list.borrowed ? (appHost.increaseContrast ? 3 : 2) : appHost.increaseContrast ? 1 : 0
            border.color: control.foreground
        }
    }

    contentItem: AppText {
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

    indicator: AppText {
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
            // The tint is faint; under the pointer that is enough.
            border.width: !row.highlighted ? 0 : appHost.increaseContrast ? 3 : row.hovered ? 0 : 2
            border.color: control.foreground
        }
        contentItem: AppText {
            text: row.modelData.name
            color: control.foreground
            font.pixelSize: 13
            font.weight: row.index === control.currentIndex ? Font.DemiBold : Font.Normal
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
    }

    popup: Popup {
        id: list

        // Opened with the pointer, the list borrows the keys from who has them.
        property bool borrowed: false
        property Item lender: null
        onAboutToShow: {
            borrowed = !control.activeFocus;
            lender = borrowed ? control.Window.activeFocusItem : null;
            control.forceActiveFocus(Qt.PopupFocusReason);
        }
        onClosed: {
            if (borrowed && control.activeFocus) {
                // Or a lender that is a focus scope gives them straight back.
                control.focus = false;
                if (lender)
                    lender.forceActiveFocus(Qt.PopupFocusReason);
            }
            borrowed = false;
            lender = null;
        }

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
