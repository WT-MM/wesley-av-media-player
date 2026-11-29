import QtQuick
import QtQuick.Controls

// File > Open URL… (Cmd-U). A QML Dialog for the same reason as Main.qml's
// error dialog: a native modal session would veto an orderly quit. The text
// goes back through appHost.openUrlText(), so the URL lands wherever every
// other open lands (an empty window if there is one, else a new window), and a
// YouTube link is resolved exactly as if it had been dropped.
Dialog {
    id: sheet

    signal submitted(string text)

    // Pre-filled with a URL already on the clipboard, selected, so the common
    // "copy link, Cmd-U, Return" needs no typing and anything typed replaces it.
    function present() {
        field.text = youtube.clipboardUrl();
        open();
        field.selectAll();
        field.forceActiveFocus();
    }

    title: "Open URL"
    modal: true
    focus: true
    anchors.centerIn: Overlay.overlay
    closePolicy: Popup.CloseOnEscape
    // Fixed, for the same binding-loop reason as the error dialog's width.
    implicitWidth: 420
    standardButtons: Dialog.Open | Dialog.Cancel

    contentItem: TextField {
        id: field
        placeholderText: "https://www.youtube.com/watch?v=…"
        selectByMouse: true
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoAutoUppercase
        Accessible.name: "Media URL"
        color: sheet.palette.text
        onAccepted: sheet.accept()
    }

    onAccepted: {
        if (field.text.trim().length > 0)
            sheet.submitted(field.text);
    }
}
