import QtQuick
import QtQuick.Controls

// "Go to Time…" (Cmd-J): a small in-window card with one field. Enter goes,
// Escape cancels; a time the parser refuses keeps the card up and says why.
// The window returns focus to the video stage when it closes (`closed`).
FocusScope {
    id: sheet

    required property var player
    property bool dark: false
    property bool shown: false
    property Item returnItem: null
    property string message: ""
    signal closed

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: appHost.increaseContrast ? foreground : dark ? "#aeb0b7" : "#686a70"
    readonly property color fieldSurface: dark ? "#2a2b30" : "#ffffff"
    readonly property color fieldBorder: dark ? "#40ffffff" : "#26000000"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"
    readonly property color errorText: dark ? "#ff8a80" : "#b3261e"

    function formatTime(seconds) {
        if (!isFinite(seconds) || seconds < 0)
            seconds = 0;
        const total = Math.floor(seconds);
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const secs = total % 60;
        return hours > 0 ? hours + ":" + String(minutes).padStart(2, "0") + ":" + String(secs).padStart(2, "0")
                         : minutes + ":" + String(secs).padStart(2, "0");
    }

    // Opens with the current position selected, so typing replaces it.
    function open() {
        field.text = sheet.formatTime(sheet.player.position);
        sheet.message = "";
        if (!sheet.shown)
            sheet.returnItem = sheet.Window.window.activeFocusItem;
        sheet.shown = true;
        field.forceActiveFocus();
        field.selectAll();
    }

    function close() {
        if (!sheet.shown)
            return;
        sheet.shown = false;
        sheet.closed();
        sheet.returnItem = null;
    }

    // True when it went; false keeps the card open with the reason.
    function accept() {
        if (sheet.player.goToTime(field.text)) {
            sheet.close();
            return true;
        }
        sheet.message = "Not a time. Try 1:02:03, 2:03 or 93.";
        // VoiceOver hears the reason without leaving the field.
        field.Accessible.announce(sheet.message);
        field.forceActiveFocus();
        field.selectAll();
        return false;
    }

    // The test seam's way in: type `text` and press Enter.
    function submit(text) {
        if (!sheet.shown)
            sheet.open();
        field.text = text;
        return sheet.accept();
    }

    width: 280
    height: column.implicitHeight + 28
    visible: shown
    enabled: shown
    Accessible.role: Accessible.Dialog
    Accessible.name: "Go to Time"

    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
    Keys.onEscapePressed: sheet.close()

    Rectangle {
        anchors.fill: parent
        radius: 12
        color: sheet.dark ? "#1d1e22" : "#fbfbfa"
        border.width: 0.5
        border.color: appHost.increaseContrast ? sheet.foreground : sheet.dark ? "#30ffffff" : "#22000000"
    }

    // An opaque card: clicks and wheels on it never reach the video.
    MouseArea {
        anchors.fill: parent
        onWheel: wheel => wheel.accepted = true
    }

    Column {
        id: column
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 14
        spacing: 8

        AppText {
            text: "Go to Time"
            color: sheet.foreground
            font.pixelSize: 13
            font.weight: Font.DemiBold
            Accessible.ignored: true
        }

        AppText {
            id: fieldText
            visible: false
            shown: sheet.shown
            font.pixelSize: 14
        }

        TextField {
            id: field
            objectName: "goToTimeField"
            width: parent.width
            placeholderText: "h:mm:ss"
            color: sheet.foreground
            placeholderTextColor: sheet.secondary
            selectionColor: sheet.dark ? "#4d7dd3" : "#9ec0f5"
            selectedTextColor: sheet.foreground
            font: fieldText.font
            inputMethodHints: Qt.ImhPreferNumbers
            Accessible.name: "Time to go to"
            Accessible.description: "Hours, minutes and seconds, for example 1:02:03, 2:03 or 93. Enter goes, Escape cancels."
            background: Rectangle {
                radius: 6
                color: sheet.fieldSurface
                border.width: field.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 1
                border.color: appHost.increaseContrast ? sheet.foreground : field.activeFocus ? (sheet.dark ? "#8fb4ff" : "#2a64d8") : sheet.fieldBorder
            }
            KeyNavigation.tab: cancelButton
            KeyNavigation.backtab: goButton
            onAccepted: sheet.accept()
            onTextEdited: sheet.message = ""
            Keys.onEscapePressed: sheet.close()
        }

        AppText {
            objectName: "goToTimeMessage"
            width: parent.width
            visible: sheet.message.length > 0
            text: sheet.message
            color: sheet.errorText
            font.pixelSize: 11
            wrapMode: Text.Wrap
            Accessible.role: Accessible.AlertMessage
            Accessible.name: sheet.message
        }

        Row {
            anchors.right: parent.right
            spacing: 8

            QuietButton {
                id: cancelButton
                KeyNavigation.tab: goButton
                text: "Cancel"
                compact: true
                foreground: sheet.foreground
                hoverColor: sheet.quietSurface
                pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                onClicked: sheet.close()
            }
            QuietButton {
                id: goButton
                KeyNavigation.tab: field
                text: "Go"
                accessibleName: "Go to this time"
                compact: true
                selected: true
                foreground: sheet.foreground
                selectedColor: sheet.dark ? "#30ffffff" : "#16000000"
                hoverColor: sheet.quietSurface
                pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                onClicked: sheet.accept()
            }
        }
    }
}
