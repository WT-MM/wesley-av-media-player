pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

// Media Info (View > Media Info, Cmd+I): what the file is and how it is
// playing, from PlayerController.mediaInfo(). An in-window card over the
// video; the text is one read-only TextEdit, so any part of it can be selected
// and copied, and Copy takes the whole report as plain text. Escape or the
// close button dismisses it.
FocusScope {
    id: panel

    required property var player
    property bool shown: false
    property bool dark: false
    signal closeRequested

    // Rows of {section, label, value}, re-read when the panel opens and when
    // the file or its route changes underneath it.
    property var rows: []
    function refresh() {
        panel.rows = panel.shown && panel.player ? panel.player.mediaInfo() : [];
    }
    onShownChanged: {
        refresh();
        if (shown) {
            scroller.contentY = 0;
            report.cursorPosition = 0;
            report.forceActiveFocus(Qt.PopupFocusReason);
        }
    }

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: appHost.increaseContrast ? foreground : dark ? "#aeb0b7" : "#5f6166"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"

    function escapeHtml(text) {
        return String(text).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
    }
    function richText() {
        // AppText's rule, as near as HTML comes: a font with axes of its own would
        // take the headings' weight with it.
        const light = Qt.platform.os === "osx" ? "; font-weight:300; letter-spacing:0.1px" : "";
        let html = "<table cellspacing='0' cellpadding='2'>";
        let section = "";
        for (const row of panel.rows) {
            if (row.section !== section) {
                section = row.section;
                html += "<tr><td colspan='2' style='padding-top:8px'><b><span style='color:" + panel.secondary
                    + "; font-size:11px'>" + escapeHtml(section.toUpperCase()) + "</span></b></td></tr>";
            }
            html += "<tr><td style='color:" + panel.secondary + "; padding-right:14px" + light + "'>"
                + escapeHtml(row.label) + "</td><td style='" + light + "'>" + escapeHtml(row.value) + "</td></tr>";
        }
        return html + "</table>";
    }
    function plainText() {
        let text = "";
        let section = "";
        for (const row of panel.rows) {
            if (row.section !== section) {
                section = row.section;
                text += (text.length > 0 ? "\n" : "") + section + "\n";
            }
            text += "  " + row.label + ": " + row.value + "\n";
        }
        return text;
    }
    function copyAll() {
        clipboardText.text = panel.plainText();
        clipboardText.selectAll();
        clipboardText.copy();
        clipboardText.text = "";
    }

    width: Math.min(420, parent ? parent.width - 24 : 420)
    // The height the whole report needs; the host caps it to the window and
    // the report scrolls inside.
    readonly property real fitHeight: 18 + title.height + 8 + report.implicitHeight + 18
    opacity: shown ? 1 : 0
    enabled: shown
    visible: shown || opacity > 0
    Accessible.role: Accessible.Dialog
    Accessible.name: "Media Info"
    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
    Keys.onEscapePressed: panel.closeRequested()

    Behavior on opacity {
        NumberAnimation {
            duration: 150
        }
    }

    Connections {
        target: panel.player
        function onSourceChanged() {
            panel.refresh();
        }
        function onVideoDisplaySizeChanged() {
            panel.refresh();
        }
        function onDurationChanged() {
            panel.refresh();
        }
        function onSubtitleTracksChanged() {
            panel.refresh();
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: 15
        color: panel.dark ? (appHost.reduceTransparency ? "#1d1e22" : "#f21d1e22") : "#fbfbfa"
        border.width: 1
        border.color: appHost.increaseContrast ? panel.foreground : panel.dark ? "#1effffff" : "#14000000"
    }

    // Keep the wheel and clicks on the card from reaching the video below.
    MouseArea {
        anchors.fill: parent
        onWheel: wheel => wheel.accepted = true
    }

    AppText {
        id: title
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.topMargin: 18
        anchors.leftMargin: 20
        text: "Media Info"
        color: panel.foreground
        font.pixelSize: 17
        font.weight: Font.DemiBold
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    QuietButton {
        id: copyButton
        KeyNavigation.tab: closeButton
        objectName: "mediaInfoCopy"
        anchors.right: closeButton.left
        anchors.rightMargin: 4
        anchors.verticalCenter: closeButton.verticalCenter
        compact: true
        text: "Copy"
        accessibleName: "Copy media info"
        toolTip: "Copy all of it as text"
        foreground: panel.foreground
        hoverColor: panel.quietSurface
        pressedColor: panel.dark ? "#38ffffff" : "#18000000"
        onClicked: panel.copyAll()
    }

    IconButton {
        id: closeButton
        KeyNavigation.tab: report
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: 12
        anchors.topMargin: 11
        iconName: "close"
        iconColor: panel.foreground
        hoverColor: panel.dark ? "#22ffffff" : "#10000000"
        pressedColor: panel.dark ? "#38ffffff" : "#1c000000"
        accessibleName: "Close Media Info"
        toolTip: "Close (Escape)"
        onClicked: panel.closeRequested()
    }

    Flickable {
        id: scroller
        anchors.top: title.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.topMargin: 8
        anchors.leftMargin: 20
        anchors.rightMargin: 14
        anchors.bottomMargin: 14
        contentWidth: width
        contentHeight: report.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
            Accessible.name: "Scroll media details"
        }

        TextEdit {
            id: report
            KeyNavigation.tab: copyButton
            objectName: "mediaInfoText"
            x: 4
            width: scroller.width - 20 // Clear of the scroll bar.
            readOnly: true
            selectByMouse: true
            selectByKeyboard: true
            persistentSelection: true
            wrapMode: TextEdit.Wrap
            textFormat: TextEdit.RichText
            text: panel.rows.length > 0 ? panel.richText() : "Nothing is playing."
            color: panel.foreground
            selectionColor: panel.dark ? "#4d7fd8" : "#b5d2ff"
            selectedTextColor: panel.foreground
            font.pixelSize: 13
            activeFocusOnTab: true
            Accessible.role: Accessible.EditableText
            Accessible.name: "Media details"
            Accessible.readOnly: true
            onCursorRectangleChanged: {
                if (!activeFocus)
                    return;
                const top = cursorRectangle.y;
                const bottom = top + cursorRectangle.height;
                if (top < scroller.contentY)
                    scroller.contentY = Math.max(0, top);
                else if (bottom > scroller.contentY + scroller.height)
                    scroller.contentY = Math.max(0, bottom - scroller.height);
            }
            Keys.onEscapePressed: panel.closeRequested()
        }
    }

    Rectangle {
        anchors.fill: scroller
        color: "transparent"
        border.width: report.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
        border.color: panel.foreground
        radius: 3
    }

    // The Copy button's way to the pasteboard (QML has no clipboard API of
    // its own); never shown.
    TextEdit {
        id: clipboardText
        visible: false
        textFormat: TextEdit.PlainText
    }
}
