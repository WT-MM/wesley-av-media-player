import QtQuick
import QtQuick.Window
import Wam 1.0

Item {
    id: dock
    readonly property var host: parent.host
    readonly property var theme: host.theme
    property var environment: host.model.terminalEnvironment()
    property Window floatingWindow: null
    readonly property bool floating: floatingWindow !== null

    function focusShell() { surface.forceActiveFocus(Qt.ShortcutFocusReason); }
    function toggleFloating() {
        if (floatingWindow) {
            const oldWindow = floatingWindow;
            floatingWindow = null;
            oldWindow.hide();
            oldWindow.destroy();
        } else {
            floatingWindow = frame.createObject(dock);
        }
        focusShell();
    }
    Component {
        id: frame
        Window {
            objectName: "editorTerminalWindow"
            title: qsTr("Terminal — ") + dock.host.model.projectName
            transientParent: dock.host
            width: Math.min(900, dock.host.width)
            height: 320
            minimumWidth: 360
            minimumHeight: 120
            color: dock.theme.field
            visible: dock.floating && dock.host.terminalShown && dock.host.visible
            onClosing: event => { event.accepted = false; dock.toggleFloating() }
            Shortcut {
                sequence: dock.host.actions.terminal.key
                context: Qt.WindowShortcut
                onActivated: dock.host.toggleTerminal()
            }
        }
    }
    Rectangle {
        parent: dock.floatingWindow ? dock.floatingWindow.contentItem : dock
        anchors.fill: parent
        color: dock.theme.field
        border.color: dock.theme.hairline
        radius: 6
        Item {
            id: header
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 1 }
            height: 34
            Rectangle { anchors.fill: parent; color: dock.theme.panel }
            Rectangle {
                anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                height: 1; color: dock.theme.hairline
            }
            Row {
                anchors { left: parent.left; leftMargin: 12; verticalCenter: parent.verticalCenter }
                spacing: 12
                Text { text: qsTr("Terminal"); font.pixelSize: dock.theme.title; font.weight: Font.DemiBold; color: dock.theme.text }
                Text {
                    text: surface.status || (dock.environment.cwd || "").split("/").pop()
                    font.pixelSize: dock.theme.small; color: dock.theme.text3
                    anchors.baseline: parent.children[0].baseline
                }
            }
            EditorButton {
                visible: surface.stopped && surface.status.length > 0
                theme: dock.theme; label: qsTr("Restart")
                anchors { right: dockButton.left; rightMargin: 5; verticalCenter: parent.verticalCenter }
                onClicked: {
                    dock.environment = dock.host.model.terminalEnvironment()
                    surface.start(dock.environment)
                    dock.focusShell()
                }
            }
            EditorButton {
                id: dockButton
                theme: dock.theme; label: dock.floating ? qsTr("Dock") : qsTr("Float")
                tip: dock.floating ? qsTr("Dock below the timeline") : qsTr("Float terminal in a separate window")
                anchors { right: hide.left; rightMargin: 5; verticalCenter: parent.verticalCenter }
                onClicked: dock.toggleFloating()
            }
            EditorButton {
                id: hide
                theme: dock.theme; label: qsTr("Hide"); tip: qsTr("Hide terminal (Ctrl+`)")
                anchors { right: parent.right; rightMargin: 5; verticalCenter: parent.verticalCenter }
                onClicked: dock.host.toggleTerminal()
            }
        }
        MouseArea {
            visible: !dock.floating
            anchors { top: parent.top; left: parent.left; right: parent.right }
            height: 5; cursorShape: Qt.SplitVCursor
            property real pressY
            property real initialHeight
            onPressed: mouse => { pressY = mapToGlobal(mouse.x, mouse.y).y; initialHeight = dock.height }
            onPositionChanged: mouse => {
                if (pressed) dock.host.terminalHeight = initialHeight + pressY - mapToGlobal(mouse.x, mouse.y).y
            }
        }
        TerminalSurface {
            id: surface
            objectName: "terminalSurface"
            anchors { top: header.bottom; left: parent.left; right: parent.right; bottom: parent.bottom; margins: 7; leftMargin: 12 }
            colors: ({base: dock.theme.field, text: dock.theme.text,
                      highlight: dock.theme.accent, highlightedText: dock.theme.accentText})
            Accessible.role: Accessible.Terminal
            Accessible.name: qsTr("Project terminal")
            Component.onCompleted: start(dock.environment)
        }
    }
}
