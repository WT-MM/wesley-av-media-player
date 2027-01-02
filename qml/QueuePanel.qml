pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs

// The queue panel (View > Queue, Q): the window's play queue as a list. The
// loaded entry is marked playing or paused; a restored queue has nothing
// loaded, so no row is marked. Rows drag to reorder; a row's remove button or
// Delete takes it out; Shuffle keeps the playing entry and shuffles the rest;
// Clear keeps only the playing entry; Add Files… / Add Folder… append.
//
// Keyboard: Up/Down move the selection, Return plays it, Cmd- or
// Option-Up/Down move the selected entry, Delete removes it, Escape closes.
// The window's arrow-key shortcuts (volume, skip) stand down while the list
// has focus (Keys.onShortcutOverride below).
//
// Everything goes through PlayQueueController (src/qt/play_queue_controller.hpp),
// which drives the player only through open, so it is the same on both routes.
FocusScope {
    id: panel

    required property var queue
    required property var player
    property bool shown: false
    property bool dark: false
    signal closeRequested

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: appHost.increaseContrast ? foreground : dark ? "#aeb0b7" : "#5f6166"
    readonly property color accent: dark ? "#7fb0ff" : "#1f5fd1"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"
    readonly property color selectedSurface: dark ? "#33ffffff" : "#16000000"
    readonly property int rowHeight: 56

    // The seam's way to the list (src/qt/test_seams.cpp `queueop`).
    readonly property alias list: listView
    // Rows whose thumbnail has arrived (the seam's `queuepanel` record).
    function readyThumbnails() {
        let ready = 0;
        for (const child of listView.contentItem.children)
            if (child.thumbnailReady === true)
                ++ready;
        return ready;
    }

    function playSelected() {
        if (listView.currentIndex >= 0)
            panel.queue.jumpTo(listView.currentIndex);
    }
    function removeAt(index) {
        if (panel.queue.remove(index))
            listView.currentIndex = Math.min(index, panel.queue.count - 1);
    }
    function moveSelected(delta) {
        const from = listView.currentIndex;
        const to = from + delta;
        if (from < 0 || to < 0 || to >= panel.queue.count)
            return;
        if (panel.queue.move(from, to))
            listView.currentIndex = to;
    }

    opacity: shown ? 1 : 0
    enabled: shown
    visible: shown || opacity > 0
    Accessible.role: Accessible.Grouping
    Accessible.name: "Queue"

    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
    Keys.onEscapePressed: panel.closeRequested()

    onShownChanged: {
        if (shown) {
            listView.currentIndex = Math.max(0, panel.queue.currentIndex);
            listView.positionViewAtIndex(listView.currentIndex, ListView.Contain);
            listView.forceActiveFocus();
        }
    }

    Behavior on opacity {
        NumberAnimation {
            duration: 150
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
        anchors.right: closeButton.left
        anchors.topMargin: 16
        anchors.leftMargin: 18
        text: panel.queue.count === 1 ? "Queue · 1 file" : "Queue · " + panel.queue.count + " files"
        color: panel.foreground
        font.pixelSize: 16
        font.weight: Font.DemiBold
        elide: Text.ElideRight
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    IconButton {
        id: closeButton
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: 10
        anchors.topMargin: 9
        compact: true
        iconName: "close"
        iconColor: panel.foreground
        hoverColor: panel.dark ? "#22ffffff" : "#10000000"
        pressedColor: panel.dark ? "#38ffffff" : "#1c000000"
        accessibleName: "Close Queue"
        toolTip: "Close (Escape)"
        onClicked: panel.closeRequested()
    }

    component PanelButton: QuietButton {
        compact: true
        implicitHeight: 28
        fontSize: 12
        foreground: panel.foreground
        hoverColor: panel.quietSurface
        pressedColor: panel.dark ? "#38ffffff" : "#18000000"
    }

    Flow {
        id: buttons
        anchors.top: title.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 8
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        spacing: 2

        PanelButton {
            objectName: "queueShuffle"
            text: "Shuffle"
            accessibleName: "Shuffle the queue"
            toolTip: "Keep the playing file, shuffle the rest"
            enabled: panel.queue.count > 1
            onClicked: panel.queue.shuffle(Math.floor(Math.random() * 4294967295))
        }
        PanelButton {
            objectName: "queueClear"
            text: "Clear"
            accessibleName: "Clear the queue"
            toolTip: "Remove everything but the playing file"
            enabled: panel.queue.count > 1
            onClicked: panel.queue.clear()
        }
        // One button and a two-row menu, so the toolbar stays one row at
        // the narrowest panel.
        PanelButton {
            id: addButton
            objectName: "queueAdd"
            text: "Add…"
            accessibleName: "Add to the queue"
            toolTip: "Add files or a folder"
            onClicked: addMenu.popup(addButton, 0, addButton.height)
        }
    }

    Menu {
        id: addMenu
        title: "Add to the queue"
        popupType: Popup.Item
        MenuItem {
            text: "Add Files…"
            Accessible.name: "Add files to the queue"
            onTriggered: filesDialogLoader.active = true
        }
        MenuItem {
            text: "Add Folder…"
            Accessible.name: "Add a folder to the queue"
            onTriggered: folderDialogLoader.active = true
        }
    }

    ListView {
        id: listView
        objectName: "queueList"
        anchors.top: buttons.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.topMargin: 8
        anchors.leftMargin: 8
        anchors.rightMargin: 8
        anchors.bottomMargin: 10
        clip: true
        model: panel.queue.count
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        keyNavigationEnabled: false
        activeFocusOnTab: true
        Accessible.role: Accessible.List
        Accessible.name: "Queue entries"
        Accessible.description: "Up and Down select a file. Return plays it, Delete removes it. Option-Up and Option-Down move it."
        Accessible.onScrollDownAction: listView.currentIndex = Math.min(count - 1, currentIndex + 1)
        Accessible.onScrollUpAction: listView.currentIndex = Math.max(0, currentIndex - 1)
        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
            Accessible.name: "Scroll queue entries"
        }

        // Where a dragged row would land (-1: no drag).
        property int dropIndex: -1
        property int dragFrom: -1

        // The window's arrow, Return and Delete shortcuts would otherwise take
        // these keys first.
        Keys.onShortcutOverride: event => {
            switch (event.key) {
            case Qt.Key_Up:
            case Qt.Key_Down:
                // Shift-Up/Down raise and lower the subtitles.
                event.accepted = !(event.modifiers & Qt.ShiftModifier);
                break;
            case Qt.Key_Home:
            case Qt.Key_End:
            case Qt.Key_Return:
            case Qt.Key_Enter:
            case Qt.Key_Delete:
            case Qt.Key_Backspace:
            case Qt.Key_Escape:
                event.accepted = true;
                break;
            default:
                break;
            }
        }
        Keys.onPressed: event => {
            const moving = (event.modifiers & (Qt.ControlModifier | Qt.AltModifier)) !== 0;
            if ((event.key === Qt.Key_Up || event.key === Qt.Key_Down) && (event.modifiers & Qt.ShiftModifier))
                return;
            switch (event.key) {
            case Qt.Key_Up:
                if (moving)
                    panel.moveSelected(-1);
                else
                    listView.currentIndex = Math.max(0, listView.currentIndex - 1);
                break;
            case Qt.Key_Down:
                if (moving)
                    panel.moveSelected(1);
                else
                    listView.currentIndex = Math.min(panel.queue.count - 1, listView.currentIndex + 1);
                break;
            case Qt.Key_Home:
                listView.currentIndex = 0;
                break;
            case Qt.Key_End:
                listView.currentIndex = panel.queue.count - 1;
                break;
            case Qt.Key_Return:
            case Qt.Key_Enter:
                panel.playSelected();
                break;
            case Qt.Key_Delete:
            case Qt.Key_Backspace:
                panel.removeAt(listView.currentIndex);
                break;
            case Qt.Key_Escape:
                panel.closeRequested();
                break;
            default:
                return;
            }
            event.accepted = true;
        }

        delegate: Item {
            id: row
            required property int index
            // Re-read on every queue change, a reorder included.
            readonly property string name: panel.queue.revision >= 0 ? panel.queue.titleAt(index) : ""
            readonly property string path: panel.queue.revision >= 0 ? panel.queue.pathAt(index) : ""
            readonly property bool loaded: panel.player.hasMedia && panel.queue.currentIndex === index
            readonly property bool selected: ListView.isCurrentItem
            readonly property bool thumbnailReady: thumb.status === Image.Ready && thumb.implicitWidth > 0
            // Clear of the scroll bar, when there is one.
            width: ListView.view.width - (listView.contentHeight > listView.height ? 12 : 0)
            height: panel.rowHeight
            opacity: listView.dragFrom === index ? 0.45 : 1

            Accessible.role: Accessible.ListItem
            Accessible.name: (!row.loaded ? "" : panel.player.playing ? "Playing: " : "Paused: ") + row.name
            Accessible.selectable: true
            Accessible.description: "File " + (row.index + 1) + " of " + panel.queue.count
            Accessible.selected: row.selected
            Accessible.onPressAction: panel.queue.jumpTo(row.index)

            Rectangle {
                anchors.fill: parent
                radius: 9
                border.color: panel.foreground
                border.width: row.selected && listView.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                color: row.selected && listView.activeFocus ? panel.selectedSurface
                     : (rowHover.hovered || row.selected) ? panel.quietSurface : "transparent"
            }

            HoverHandler {
                id: rowHover
            }

            TapHandler {
                onTapped: listView.currentIndex = row.index
                onDoubleTapped: panel.queue.jumpTo(row.index)
            }

            DragHandler {
                id: rowDrag
                target: null
                xAxis.enabled: false
                onActiveChanged: {
                    if (active) {
                        listView.dragFrom = row.index;
                        listView.currentIndex = row.index;
                    } else {
                        const to = listView.dropIndex;
                        const from = listView.dragFrom;
                        listView.dragFrom = -1;
                        listView.dropIndex = -1;
                        if (from >= 0 && to >= 0 && panel.queue.move(from, to))
                            listView.currentIndex = to;
                    }
                }
                onCentroidChanged: {
                    if (!active)
                        return;
                    const y = row.mapToItem(listView.contentItem, 0, centroid.position.y).y;
                    listView.dropIndex = Math.max(0, Math.min(panel.queue.count - 1, Math.floor(y / panel.rowHeight)));
                }
            }

            Rectangle {
                id: thumbFrame
                anchors.left: parent.left
                anchors.leftMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 72
                height: 42
                radius: 5
                color: panel.dark ? "#2a2b30" : "#e6e6e3"
                clip: true

                // Placeholder: a film frame until (or unless) QuickLook
                // returns a picture.
                Rectangle {
                    id: filmFrame
                    anchors.centerIn: parent
                    visible: !row.thumbnailReady
                    width: 24
                    height: 17
                    radius: 2
                    color: "transparent"
                    border.width: 1
                    border.color: panel.secondary

                    Repeater {
                        model: [4, 19]
                        Rectangle {
                            required property int modelData
                            x: modelData
                            width: 1
                            height: filmFrame.height
                            color: panel.secondary
                        }
                    }
                }

                Image {
                    id: thumb
                    objectName: "queueThumb"
                    anchors.fill: parent
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    sourceSize: Qt.size(144, 84)
                    // Not while the panel is hidden: the rows exist from the first
                    // open, and QuickLook would picture each one for nobody.
                    source: panel.visible && row.path.length > 0 ? "image://queuethumb/" + encodeURIComponent(row.path) : ""
                    Accessible.ignored: true
                }

                // The loaded entry, and whether it is playing or paused.
                Rectangle {
                    anchors.left: parent.left
                    anchors.bottom: parent.bottom
                    anchors.margins: 3
                    visible: row.loaded
                    width: 18
                    height: 18
                    radius: 9
                    color: "#1b1b1e"

                    Canvas {
                        readonly property bool playing: panel.player.playing
                        anchors.fill: parent
                        onPlayingChanged: requestPaint()
                        onPaint: {
                            const ctx = getContext("2d");
                            ctx.clearRect(0, 0, width, height);
                            ctx.fillStyle = "#ffffff";
                            if (playing) {
                                ctx.beginPath();
                                ctx.moveTo(6.5, 5);
                                ctx.lineTo(13.5, 9);
                                ctx.lineTo(6.5, 13);
                                ctx.fill();
                            } else {
                                ctx.fillRect(5.5, 5, 2.5, 8);
                                ctx.fillRect(10, 5, 2.5, 8);
                            }
                        }
                    }
                }
            }

            AppText {
                anchors.left: thumbFrame.right
                anchors.leftMargin: 10
                anchors.right: removeButton.left
                anchors.rightMargin: 4
                anchors.verticalCenter: parent.verticalCenter
                text: row.name
                color: row.loaded && !appHost.increaseContrast ? panel.accent : panel.foreground
                font.pixelSize: 13
                font.weight: row.loaded ? Font.DemiBold : Font.Normal
                elide: Text.ElideMiddle
                maximumLineCount: 2
                wrapMode: Text.WrapAnywhere
                Accessible.ignored: true
            }

            IconButton {
                id: removeButton
                objectName: "queueRemove"
                anchors.right: parent.right
                anchors.rightMargin: 4
                anchors.verticalCenter: parent.verticalCenter
                compact: true
                iconName: "close"
                iconColor: panel.secondary
                hoverColor: panel.dark ? "#22ffffff" : "#10000000"
                pressedColor: panel.dark ? "#38ffffff" : "#1c000000"
                opacity: appHost.accessibilityActive || rowHover.hovered || row.selected || activeFocus ? 1 : 0
                enabled: panel.queue.count > 1
                accessibleName: "Remove " + row.name
                toolTip: "Remove from the queue (Delete)"
                onActiveFocusChanged: {
                    if (activeFocus)
                        listView.positionViewAtIndex(row.index, ListView.Contain);
                }
                onClicked: panel.removeAt(row.index)
            }
        }

        // The drop position while a row is dragged.
        Rectangle {
            visible: listView.dropIndex >= 0 && listView.dropIndex !== listView.dragFrom
            parent: listView.contentItem
            x: 6
            width: listView.width - 12
            height: 2
            radius: 1
            color: panel.accent
            y: (listView.dropIndex + (listView.dropIndex > listView.dragFrom ? 1 : 0)) * panel.rowHeight - 1
        }
    }

    // Add Files… / Add Folder…: native sheets, created on demand and released
    // when they close, like the window's other dialogs.
    Loader {
        id: filesDialogLoader
        active: false
        sourceComponent: FileDialog {
            title: "Add Files to the Queue"
            fileMode: FileDialog.OpenFiles
            nameFilters: [mediaFileNameFilter, "All files (*)"]
            onAccepted: {
                panel.queue.addUrls(selectedFiles);
                filesDialogLoader.active = false;
            }
            onRejected: filesDialogLoader.active = false
        }
        onLoaded: item.open()
    }
    Loader {
        id: folderDialogLoader
        active: false
        sourceComponent: FolderDialog {
            title: "Add a Folder to the Queue"
            onAccepted: {
                panel.queue.addFolder(selectedFolder);
                folderDialogLoader.active = false;
            }
            onRejected: folderDialogLoader.active = false
        }
        onLoaded: item.open()
    }
}
