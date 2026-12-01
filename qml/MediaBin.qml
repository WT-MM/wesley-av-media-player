pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

// The media bin: every imported source, as a list with Name / Duration /
// Resolution / Codec columns or as a grid of first-frame thumbnails, with a
// search filter. Drag an item onto a timeline track to place it (insert or
// overwrite, per the edit mode); double-click or Return appends it.
Item {
    id: bin

    required property var theme
    required property var editor
    required property var actions
    required property string mode          // "list" | "grid"
    // The window's drag proxy (EditorWindow.qml): carried over the timeline.
    required property Item dragProxy
    signal modeRequested(string mode)

    property string query: ""
    property var items: []
    property bool holdingItem: false
    Binding on items {
        // A completed import replaces the list and destroys its delegates.
        // Keep the pressed row (or tile) and its pointer grab until release.
        when: !bin.holdingItem
        restoreMode: Binding.RestoreNone
        value: {
            const q = bin.query.trim().toLowerCase();
            return bin.editor.media.filter(m => q.length === 0 || m.name.toLowerCase().indexOf(q) >= 0);
        }
    }

    function shortTime(seconds) {
        const whole = Math.floor(seconds);
        const h = Math.floor(whole / 3600);
        const m = Math.floor(whole / 60) % 60;
        const s = String(whole % 60).padStart(2, "0");
        return h > 0 ? h + ":" + String(m).padStart(2, "0") + ":" + s : m + ":" + s;
    }
    function art(id) {
        bin.editor.requestMediaArt(id);
        const entry = bin.editor.art[String(id)];
        return entry === undefined ? null : entry;
    }

    // Arms a drag of a bin item at a press; follow() carries it once the
    // pointer has moved past the platform's drag distance, with the proxy's
    // hot spot exactly under the pointer. The timeline's lanes accept it.
    property point pressPoint
    function beginDrag(area, item, x, y) {
        bin.holdingItem = true;
        bin.dragProxy.mediaId = item.id;
        bin.dragProxy.fromSource = false;
        bin.dragProxy.label = item.name;
        bin.dragProxy.seconds = item.title ? 3 : item.duration;
        pressPoint = Qt.point(x, y);
    }
    function finishDrag() {
        bin.dragProxy.carry(false);
        bin.holdingItem = false;
    }
    function follow(area, x, y) {
        if (!(area.pressedButtons & Qt.LeftButton))
            return;
        if (!bin.dragProxy.Drag.active && Math.abs(x - pressPoint.x) + Math.abs(y - pressPoint.y) < Application.styleHints.startDragDistance)
            return;
        const p = area.mapToItem(bin.dragProxy.parent, x, y);
        bin.dragProxy.x = p.x - bin.dragProxy.Drag.hotSpot.x;
        bin.dragProxy.y = p.y - bin.dragProxy.Drag.hotSpot.y;
        bin.dragProxy.carry(true);
    }

    Rectangle {
        anchors.fill: parent
        color: bin.theme.panel
    }

    // ---- Header: title, count, mode, import ---------------------------------
    Item {
        id: header
        width: parent.width
        height: 32
        Text {
            x: 10
            anchors.verticalCenter: parent.verticalCenter
            text: "Media"
            color: bin.theme.text
            font.pixelSize: bin.theme.title
            font.weight: Font.DemiBold
        }
        Text {
            x: 58
            anchors.verticalCenter: parent.verticalCenter
            text: bin.editor.media.length > 0 ? String(bin.editor.media.length) : ""
            color: bin.theme.text3
            font.pixelSize: bin.theme.small
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: 6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            EditorButton { theme: bin.theme; command: bin.actions.binList; glyph: "list" }
            EditorButton { theme: bin.theme; command: bin.actions.binGrid; glyph: "grid" }
        }
    }

    // ---- Search ----------------------------------------------------------------
    TextField {
        id: search
        objectName: "binSearch"
        x: 8
        y: header.height
        width: parent.width - 16
        height: 24
        leftPadding: 24
        placeholderText: "Search media"
        placeholderTextColor: bin.theme.text3
        color: bin.theme.text
        font.pixelSize: bin.theme.body
        selectByMouse: true
        onTextChanged: bin.query = text
        Keys.onEscapePressed: {
            text = "";
            bin.forceActiveFocus();
        }
        Accessible.name: "Search media"
        background: Rectangle {
            radius: 5
            color: bin.theme.field
            border.color: search.activeFocus ? bin.theme.focusRing : bin.theme.hairline
            border.width: search.activeFocus ? 1.5 : 1
        }
        EditorIcon {
            theme: bin.theme
            x: 6
            anchors.verticalCenter: parent.verticalCenter
            name: "search"
            size: 13
            color: bin.theme.text3
        }
    }

    // ---- Column header (list mode) ---------------------------------------------
    Item {
        id: columns
        visible: bin.mode === "list" && bin.editor.media.length > 0
        y: search.y + search.height + 6
        width: parent.width
        height: visible ? 20 : 0
        readonly property real nameWidth: Math.max(80, width - durationWidth - resolutionWidth - codecWidth - 12)
        readonly property real durationWidth: 54
        readonly property real resolutionWidth: width > 250 ? 72 : 0
        readonly property real codecWidth: width > 320 ? 48 : 0
        Row {
            x: 10
            anchors.verticalCenter: parent.verticalCenter
            Repeater {
                model: [
                    { label: "Name", w: columns.nameWidth },
                    { label: "Duration", w: columns.durationWidth },
                    { label: "Resolution", w: columns.resolutionWidth },
                    { label: "Codec", w: columns.codecWidth }
                ]
                Text {
                    required property var modelData
                    width: modelData.w
                    visible: width > 0
                    text: modelData.label
                    color: bin.theme.text3
                    font.pixelSize: bin.theme.small
                    elide: Text.ElideRight
                }
            }
        }
        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: bin.theme.hairline
        }
    }

    // ---- Items -------------------------------------------------------------------
    // A list and a grid over the same filtered model; only one is visible.
    ListView {
        id: list
        objectName: "binList"
        visible: bin.mode === "list"
        anchors.fill: parent
        anchors.topMargin: columns.y + columns.height + 2
        clip: true
        model: bin.items
        activeFocusOnTab: visible
        keyNavigationEnabled: true
        // Dragging an item drags it out to the timeline, never the list: the
        // wheel and the scroll bar scroll it.
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        Accessible.role: Accessible.List
        Accessible.name: "Media bin"
        Keys.onReturnPressed: {
            if (currentItem)
                bin.editor.appendToTimeline(currentItem.modelData.id);
        }
        ScrollBar.vertical: ScrollBar { Accessible.name: "Media list scroll bar" }

        delegate: Rectangle {
            id: row
            required property var modelData
            required property int index
            readonly property var art: bin.art(modelData.id)
            width: ListView.view.width
            height: 34
            border.width: ListView.isCurrentItem && list.activeFocus ? 2 : 0
            border.color: bin.theme.focusRing
            color: ListView.isCurrentItem ? (list.activeFocus ? bin.theme.accentSoft : bin.theme.hover)
                 : rowArea.containsMouse ? bin.theme.hover : bin.theme.clear
            Accessible.role: Accessible.ListItem
            Accessible.name: modelData.name + (modelData.title ? ", title" : ", " + bin.shortTime(modelData.duration))
                + (modelData.hasVideo ? ", " + modelData.width + " by " + modelData.height : ", audio only")

            Thumb {
                id: thumb
                x: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 40
                height: 24
                item: row.modelData
                art: row.art
            }
            Row {
                anchors.left: thumb.right
                anchors.leftMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    id: rowName
                    width: columns.nameWidth - 50
                    text: row.modelData.name
                    color: bin.theme.text
                    font.pixelSize: bin.theme.body
                    elide: Text.ElideMiddle
                    // The whole name when the middle is elided.
                    HoverHandler { id: nameHover }
                    ToolTip.visible: nameHover.hovered && rowName.truncated
                    ToolTip.delay: 500
                    ToolTip.text: row.modelData.name
                }
                Text {
                    width: columns.durationWidth
                    text: row.modelData.title ? "—" : bin.shortTime(row.modelData.duration)
                    color: bin.theme.text2
                    font.pixelSize: bin.theme.small
                    font.family: bin.theme.mono
                }
                Text {
                    width: columns.resolutionWidth
                    visible: width > 0
                    text: row.modelData.title ? "Title" : row.modelData.hasVideo ? row.modelData.width + "×" + row.modelData.height : "Audio"
                    color: bin.theme.text2
                    font.pixelSize: bin.theme.small
                }
                Text {
                    width: columns.codecWidth
                    visible: width > 0
                    text: row.modelData.codec
                    color: bin.theme.text2
                    font.pixelSize: bin.theme.small
                    elide: Text.ElideRight
                }
            }
            MouseArea {
                id: rowArea
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                preventStealing: true
                onPressed: mouse => {
                    list.currentIndex = row.index;
                    list.forceActiveFocus();
                    bin.beginDrag(rowArea, row.modelData, mouse.x, mouse.y);
                    if (mouse.button === Qt.RightButton)
                        itemMenu.popupFor(row.modelData);
                }
                onDoubleClicked: row.modelData.title ? bin.editor.appendToTimeline(row.modelData.id) : bin.editor.loadSource(row.modelData.id)
                onPositionChanged: mouse => bin.follow(rowArea, mouse.x, mouse.y)
                onReleased: bin.finishDrag()
                onCanceled: bin.finishDrag()
            }
        }
    }

    GridView {
        id: grid
        objectName: "binGrid"
        visible: bin.mode === "grid"
        anchors.fill: parent
        anchors.topMargin: search.y + search.height + 8
        anchors.leftMargin: 6
        clip: true
        model: bin.items
        cellWidth: Math.max(110, Math.floor((width - 2) / Math.max(1, Math.floor((width - 2) / 132))))
        cellHeight: cellWidth * 9 / 16 + 34
        activeFocusOnTab: visible
        keyNavigationEnabled: true
        boundsBehavior: Flickable.StopAtBounds
        Accessible.role: Accessible.List
        Accessible.name: "Media bin"
        Keys.onReturnPressed: {
            if (currentItem)
                bin.editor.appendToTimeline(currentItem.modelData.id);
        }
        ScrollBar.vertical: ScrollBar { Accessible.name: "Media grid scroll bar" }

        delegate: Item {
            id: tile
            required property var modelData
            required property int index
            width: GridView.view.cellWidth
            height: GridView.view.cellHeight
            Accessible.role: Accessible.ListItem
            Accessible.name: modelData.name + (modelData.title ? ", title" : ", " + bin.shortTime(modelData.duration))
            Rectangle {
                anchors.fill: parent
                anchors.margins: 3
                radius: 6
                border.width: tile.GridView.isCurrentItem && grid.activeFocus ? 2 : 0
                border.color: bin.theme.focusRing
                color: tile.GridView.isCurrentItem ? bin.theme.accentSoft : tileArea.containsMouse ? bin.theme.hover : bin.theme.clear
            }
            Thumb {
                id: tileThumb
                x: 8
                y: 8
                width: parent.width - 16
                height: width * 9 / 16
                item: tile.modelData
                art: bin.art(tile.modelData.id)
                Rectangle {
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.margins: 4
                    width: durationLabel.implicitWidth + 8
                    height: 15
                    radius: 3
                    color: bin.theme.captionScrim
                    Text {
                        id: durationLabel
                        anchors.centerIn: parent
                        text: bin.shortTime(tile.modelData.duration)
                        color: bin.theme.overlayText
                        font.pixelSize: 10
                        font.family: bin.theme.mono
                    }
                }
            }
            Text {
                x: 8
                anchors.top: tileThumb.bottom
                anchors.topMargin: 4
                width: parent.width - 16
                text: tile.modelData.name
                color: bin.theme.text
                font.pixelSize: bin.theme.small
                elide: Text.ElideMiddle
            }
            MouseArea {
                id: tileArea
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                preventStealing: true
                onPressed: mouse => {
                    grid.currentIndex = tile.index;
                    grid.forceActiveFocus();
                    bin.beginDrag(tileArea, tile.modelData, mouse.x, mouse.y);
                    if (mouse.button === Qt.RightButton)
                        itemMenu.popupFor(tile.modelData);
                }
                onDoubleClicked: tile.modelData.title ? bin.editor.appendToTimeline(tile.modelData.id) : bin.editor.loadSource(tile.modelData.id)
                onPositionChanged: mouse => bin.follow(tileArea, mouse.x, mouse.y)
                onReleased: bin.finishDrag()
                onCanceled: bin.finishDrag()
            }
        }
    }

    // A source's first frame (from its filmstrip), or a kind glyph.
    component Thumb: Rectangle {
        id: thumbRoot
        property var item
        property var art
        radius: 3
        color: item && item.hasVideo ? bin.theme.monitorBlack : bin.theme.audioFill
        clip: true
        Image {
            anchors.fill: parent
            visible: thumbRoot.art !== null && thumbRoot.art.filmstrip !== undefined
            source: visible ? thumbRoot.art.filmstrip + "/0/" + thumbRoot.art.tileWidth : ""
            cache: false
            fillMode: Image.PreserveAspectCrop
            asynchronous: true
            smooth: true
        }
        EditorIcon {
            theme: bin.theme
            anchors.centerIn: parent
            visible: !(thumbRoot.art !== null && thumbRoot.art.filmstrip !== undefined)
            name: thumbRoot.item && thumbRoot.item.hasVideo ? "film" : "wave"
            size: Math.min(18, parent.height - 6)
            color: thumbRoot.item && thumbRoot.item.hasVideo ? bin.theme.monitorMuted : bin.theme.audioText
        }
    }

    Menu {
        id: itemMenu
        property var target: null
        function popupFor(item) {
            target = item;
            popup();
        }
        MenuItem {
            text: "Open in Source Monitor"
            enabled: itemMenu.target !== null && !itemMenu.target.title
            onTriggered: bin.editor.loadSource(itemMenu.target.id)
        }
        MenuItem {
            text: "Append to Timeline"
            onTriggered: bin.editor.appendToTimeline(itemMenu.target.id)
        }
        MenuItem {
            text: "Insert at Playhead"
            onTriggered: bin.editor.insertAtPlayhead(itemMenu.target.id)
        }
        MenuSeparator {}
        MenuItem {
            text: bin.actions.importMedia.text
            onTriggered: bin.actions.importMedia.trigger()
        }
    }

    // ---- Empty state ----------------------------------------------------------
    Column {
        anchors.centerIn: parent
        anchors.verticalCenterOffset: 24
        visible: bin.editor.media.length === 0
        spacing: 8
        width: Math.min(parent.width - 32, 220)
        EditorIcon {
            theme: bin.theme
            anchors.horizontalCenter: parent.horizontalCenter
            name: "importMedia"
            size: 26
            color: bin.theme.text3
        }
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: "Drop media here"
            color: bin.theme.text2
            font.pixelSize: bin.theme.title
            font.weight: Font.Medium
        }
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: "or import with ⌘I, then drag clips to the timeline."
            color: bin.theme.text3
            font.pixelSize: bin.theme.small
            wrapMode: Text.WordWrap
        }
    }
    Text {
        anchors.centerIn: parent
        visible: bin.editor.media.length > 0 && bin.items.length === 0
        text: "No media matches “" + bin.query + "”"
        color: bin.theme.text3
        font.pixelSize: bin.theme.small
    }
}
