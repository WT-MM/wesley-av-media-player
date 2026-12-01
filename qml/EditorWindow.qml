pragma ComponentBehavior: Bound

import QtCore
import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Window

// The timeline editor's window: a dense, panel-based workspace in the
// non-linear-editor genre. Media bin, program monitor and inspector across
// the top, the timeline across the bottom (~45%), separated by draggable
// splitters whose sizes are remembered. `editor` (src/qt/editor_controller)
// is the model; every command is in EditorActions.qml.
//
// The window is transparent where the program monitor's picture is: on the
// native layer route the video is composited beneath the window, so every
// other pixel is painted here as bands around that hole (HoleFill).
Window {
    id: root

    // The context property, under a name children cannot shadow.
    readonly property var model: editor
    readonly property EditorTheme theme: EditorTheme {
        dark: appSettings.editorAppearance === EditorTheme.System ? appHost.systemDarkAppearance
                                                                 : appSettings.editorAppearance === EditorTheme.Dark
        reduceMotion: appHost.reduceMotion
    }
    // Qt Quick Controls (including their popup items) inherit this window palette.
    palette.window: theme.raised
    palette.windowText: theme.text
    palette.base: theme.field
    palette.alternateBase: theme.sunken
    palette.text: theme.text
    palette.placeholderText: theme.text3
    palette.button: theme.raised
    palette.buttonText: theme.text
    palette.highlight: theme.accent
    palette.highlightedText: theme.accentText
    palette.accent: theme.accent
    palette.light: theme.raised
    palette.midlight: theme.hairline
    palette.mid: theme.hairlineStrong
    palette.dark: theme.sunken
    palette.shadow: theme.window
    palette.toolTipBase: theme.raised
    palette.toolTipText: theme.text
    palette.link: theme.accent
    palette.brightText: theme.text
    palette.disabled.text: theme.disabled
    palette.disabled.buttonText: theme.disabled
    palette.disabled.windowText: theme.disabled

    readonly property EditorActions actions: EditorActions {
        editor: root.model
        view: root
    }

    // Workspace state, remembered between launches.
    property string tool: "select"
    property bool snapping: true
    property bool safeMargins: false
    property string binMode: "list"
    property bool inspectorShown: true
    property bool terminalShown: false
    property int terminalHeight: 220
    readonly property bool terminalFocused: terminalShown && activeFocusItem !== null && activeFocusItem.objectName === "terminalSurface"
    property Item terminalOpener
    function toggleTerminal() {
        if (terminalShown) {
            terminalShown = false;
            (terminalOpener && terminalOpener.visible ? terminalOpener : timeline).forceActiveFocus();
        } else {
            terminalOpener = activeFocusItem;
            terminalShown = true;
            if (!terminalDock.active)
                terminalDock.active = true;
            if (terminalDock.item)
                terminalDock.item.focusShell();
        }
    }
    // The Getting started card: shown on an empty editor until dismissed.
    property bool welcomeDismissed: false
    // ` maximises the panel under the pointer (and again restores).
    property string maximized: ""
    property string hoveredPanel: "program"
    function toggleMaximized() {
        root.maximized = root.maximized !== "" ? "" : root.hoveredPanel;
    }
    function setTrackHeights(h) {
        timeline.setAllLaneHeights(h);
    }
    function showing(panel) {
        return root.maximized === "" || root.maximized === panel;
    }
    // Default side widths that leave the program monitor a 16:9 picture at
    // the default split (no pillarbox); the user's own sizes, once dragged,
    // are restored instead (Settings: topSplit, mainSplit).
    readonly property real fitSides: Math.max(430, width - 24 - (mainSplit.height * topShare - 92) * 16 / 9)
    readonly property real topShare: height < 1000 ? 0.5 : 0.55
    property bool welcomeAsked: false

    // The test seam's way in (src/qt/test_seams.cpp `editoraction`).
    function triggerAction(name) {
        const command = root.actions[name];
        return command !== undefined && command !== null && command.trigger !== undefined && command.trigger();
    }
    function zoomBy(factor) {
        timeline.zoomBy(factor);
    }
    function zoomToFit() {
        timeline.zoomToFit();
    }
    function showImportDialog() {
        importDialog.open();
    }
    function showOpenProjectDialog() {
        openProjectDialog.open();
    }
    function showSaveProjectDialog() {
        saveProjectDialog.open();
    }
    function showExportSheet() {
        exportSheet.open();
    }
    function showGettingStarted() {
        root.welcomeAsked = true;
        welcome.forceActiveFocus();
    }
    function showMarkerList() {
        markerList.open();
    }
    function showRelinkDialog() {
        relinkDialog.open();
    }
    function showInterchangeDialog(importing) {
        interchangeDialog.importing = importing;
        interchangeDialog.open();
    }
    function showArchiveDialog() {
        archiveDialog.open();
    }
    function showCollectDialog() {
        collectDialog.open();
    }

    title: (editor.dirty ? "• " : "") + editor.projectName + " — WAM Editor"
    width: 1440
    height: 900
    minimumWidth: 960
    minimumHeight: 600
    // The player's chrome (see EditorController::show): content runs under a
    // transparent titlebar, whose band this window paints and titles.
    flags: Qt.Window | Qt.WindowTitleHint | Qt.WindowSystemMenuHint | Qt.WindowMinMaxButtonsHint
        | Qt.WindowCloseButtonHint | Qt.ExpandedClientAreaHint | Qt.NoTitleBarBackgroundHint
    color: root.theme.clear
    readonly property real titlebarHeight: Math.max(28, SafeArea.margins.top)

    // Bare keys stand down while a text field (the bin's search) has focus.
    readonly property bool typing: root.activeFocusItem !== null && root.activeFocusItem instanceof TextInput
    Instantiator {
        model: root.actions.keyed
        delegate: Shortcut {
            required property var modelData
            readonly property bool bare: !/(Ctrl|Alt|Meta)\+/.test(modelData.key)
            sequences: [modelData.key].concat(modelData.alternateKeys)
            context: Qt.WindowShortcut
            autoRepeat: modelData.autoRepeat
            enabled: modelData.enabled && !(bare && root.typing) && !exportSheet.opened
                     && (!root.terminalFocused || modelData === root.actions.terminal)
            onActivated: modelData.trigger()
        }
    }

    Settings {
        id: remembered
        category: "editor"
        property var topSplit
        property var mainSplit
        property string laneHeights: "{}"
        property alias binMode: root.binMode
        property alias inspectorShown: root.inspectorShown
        property alias snapping: root.snapping
        property alias welcomeDismissed: root.welcomeDismissed
    }
    Component.onCompleted: {
        if (remembered.topSplit)
            topSplit.restoreState(remembered.topSplit);
        if (remembered.mainSplit)
            mainSplit.restoreState(remembered.mainSplit);
        try {
            timeline.laneHeights = JSON.parse(remembered.laneHeights);
        } catch (e) {
            timeline.laneHeights = {};
        }
    }
    Component.onDestruction: {
        remembered.topSplit = topSplit.saveState();
        remembered.mainSplit = mainSplit.saveState();
    }

    // ---- The hole --------------------------------------------------------------
    // The viewer's rectangle in window coordinates, re-read after every
    // animation tick (a compare when nothing moved): layouts and splitters
    // move it without moving any one item a binding could follow.
    property rect hole: Qt.rect(0, 0, 0, 0)
    function updateHole() {
        const v = monitor.viewer;
        const r = v.mapToItem(null, 0, 0, v.width, v.height);
        if (r.x !== hole.x || r.y !== hole.y || r.width !== hole.width || r.height !== hole.height)
            hole = Qt.rect(r.x, r.y, r.width, r.height);
        const o = monitorPanel.mapToItem(null, 0, 0);
        monitorPanel.originX = o.x;
        monitorPanel.originY = o.y;
    }
    onAfterAnimating: updateHole()

    // Paints `color` over this item except `hole` (in this item's
    // coordinates).
    component HoleFill: Item {
        id: fill
        property rect hole
        property color color
        readonly property color blended: color
        readonly property real holeTop: Math.max(0, Math.min(height, hole.y))
        readonly property real holeBottom: Math.max(holeTop, Math.min(height, hole.y + hole.height))
        readonly property real holeLeft: Math.max(0, Math.min(width, hole.x))
        readonly property real holeRight: Math.max(holeLeft, Math.min(width, hole.x + hole.width))
        Rectangle { width: fill.width; height: fill.holeTop; color: fill.blended }
        Rectangle { y: fill.holeBottom; width: fill.width; height: fill.height - fill.holeBottom; color: fill.blended }
        Rectangle { y: fill.holeTop; width: fill.holeLeft; height: fill.holeBottom - fill.holeTop; color: fill.blended }
        Rectangle { x: fill.holeRight; y: fill.holeTop; width: fill.width - fill.holeRight; height: fill.holeBottom - fill.holeTop; color: fill.blended }
    }
    HoleFill {
        anchors.fill: parent
        hole: root.hole
        color: root.theme.window
    }

    // ---- Title band ----------------------------------------------------------------
    Item {
        id: titleBand
        width: parent.width
        height: root.titlebarHeight + 6
        Text {
            anchors.centerIn: parent
            width: parent.width - 420
            horizontalAlignment: Text.AlignHCenter
            text: root.title
            color: root.theme.text2
            font.pixelSize: root.theme.body
            font.weight: Font.DemiBold
            elide: Text.ElideMiddle
            Accessible.ignored: true
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4
            EditorButton { theme: root.theme; command: root.actions.gettingStarted; label: "?" }
            EditorButton { theme: root.theme; command: root.actions.importMedia; glyph: "importMedia"; label: "Import" }
            EditorButton { theme: root.theme; command: root.actions.inspector; glyph: "inspector" }
            AbstractButton {
                id: exportButton
                objectName: "exportButton"
                text: root.model.exporting ? Math.round(root.model.exportProgress * 100) + "%" : "Export"
                enabled: root.actions.exportMovie.enabled || root.model.exporting
                implicitWidth: 78
                implicitHeight: 24
                focusPolicy: Qt.TabFocus
                // A focused button owns Space and Return (docs/ACCESSIBILITY.md).
                Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                hoverEnabled: true
                Accessible.role: Accessible.Button
                Accessible.name: root.model.exporting ? "Export in progress" : "Export the timeline"
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: "Export…   ⌘E"
                onClicked: exportSheet.open()
                background: Rectangle {
                    radius: 5
                    color: !exportButton.enabled ? root.theme.hover
                         : exportButton.down ? root.theme.accentPressed : root.theme.accent
                    border.width: exportButton.visualFocus ? 2 : 0
                    border.color: root.theme.accentText
                    Rectangle {
                        visible: root.model.exporting
                        width: parent.width * root.model.exportProgress
                        height: parent.height
                        radius: 5
                        color: root.theme.progressFill
                    }
                }
                contentItem: Row {
                    spacing: 5
                    leftPadding: 10
                    EditorIcon {
                        theme: root.theme
                        anchors.verticalCenter: parent.verticalCenter
                        name: "export"
                        size: 14
                        color: exportButton.enabled ? root.theme.accentText : root.theme.disabled
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: exportButton.text
                        color: exportButton.enabled ? root.theme.accentText : root.theme.disabled
                        font.pixelSize: root.theme.body
                        font.weight: Font.DemiBold
                    }
                }
            }
        }
    }

    // ---- Workspace -------------------------------------------------------------------
    component Splitter: Rectangle {
        property bool vertical: false
        implicitWidth: 5
        implicitHeight: 5
        color: root.theme.clear
        Rectangle {
            anchors.centerIn: parent
            width: parent.vertical ? parent.width : 1
            height: parent.vertical ? 1 : parent.height
            color: parent.SplitHandle.pressed || parent.SplitHandle.hovered ? root.theme.accent : root.theme.clear
        }
    }
    component Panel: Rectangle {
        color: root.theme.panel
        border.color: root.theme.hairline
        radius: 6
        clip: true
    }

    SplitView {
        id: mainSplit
        objectName: "mainSplit"
        orientation: Qt.Vertical
        anchors.fill: parent
        anchors.topMargin: titleBand.height
        anchors.leftMargin: 6
        anchors.rightMargin: 6
        anchors.bottomMargin: statusBar.height + terminalDock.height
        handle: Splitter {
            vertical: true
        }

        SplitView {
            id: topSplit
            objectName: "topSplit"
            orientation: Qt.Horizontal
            SplitView.preferredHeight: mainSplit.height * root.topShare
            SplitView.minimumHeight: 220
            visible: root.maximized !== "timeline"
            handle: Splitter {}

            Panel {
                visible: root.showing("bin")
                SplitView.preferredWidth: Math.min(420, Math.max(220, root.fitSides * 0.55))
                SplitView.minimumWidth: 200
                HoverHandler { onHoveredChanged: if (hovered) root.hoveredPanel = "bin" }
                MediaBin {
                    anchors.fill: parent
                    anchors.margins: 1
                    theme: root.theme
                    editor: root.model
                    actions: root.actions
                    mode: root.binMode
                    dragProxy: dragProxy
                }
            }
            Item {
                id: monitorPanel
                visible: root.showing("program")
                SplitView.fillWidth: true
                SplitView.minimumWidth: 360
                HoverHandler { onHoveredChanged: if (hovered) root.hoveredPanel = "program" }
                property real originX: 0
                property real originY: 0
                // The panel's surface, around the picture.
                HoleFill {
                    anchors.fill: parent
                    hole: Qt.rect(root.hole.x - monitorPanel.originX, root.hole.y - monitorPanel.originY, root.hole.width, root.hole.height)
                    color: root.theme.panel
                }
                Rectangle {
                    anchors.fill: parent
                    color: root.theme.clear
                    border.color: root.theme.hairline
                    radius: 6
                }
                ProgramMonitor {
                    id: monitor
                    anchors.fill: parent
                    anchors.margins: 1
                    theme: root.theme
                    editor: root.model
                    actions: root.actions
                    safeMargins: root.safeMargins
                    dragProxy: dragProxy
                }
            }
            Panel {
                visible: root.inspectorShown && root.showing("inspector")
                SplitView.preferredWidth: Math.min(380, Math.max(220, root.fitSides * 0.45))
                SplitView.minimumWidth: 200
                HoverHandler { onHoveredChanged: if (hovered) root.hoveredPanel = "inspector" }
                InspectorPanel {
                    anchors.fill: parent
                    anchors.margins: 1
                    theme: root.theme
                    editor: root.model
                }
            }
        }

        Panel {
            visible: root.showing("timeline")
            SplitView.fillHeight: true
            SplitView.minimumHeight: 180
            HoverHandler { onHoveredChanged: if (hovered) root.hoveredPanel = "timeline" }
            TimelinePanel {
                id: timeline
                anchors.fill: parent
                anchors.margins: 1
                theme: root.theme
                editor: root.model
                actions: root.actions
                tool: root.tool
                snapping: root.snapping
                focus: true
                onLaneHeightsEdited: heights => remembered.laneHeights = JSON.stringify(heights)
            }
        }
    }

    Loader {
        id: terminalDock
        objectName: "terminalLoader"
        active: false
        visible: root.terminalShown
        focus: root.terminalShown
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 6
        anchors.rightMargin: 6
        anchors.bottom: statusBar.top
        height: visible && !(item && item.floating) ? Math.max(100, Math.min(root.height - 450, root.terminalHeight)) : 0
        source: "EditorTerminalDock.qml"
        property var host: root
        onLoaded: item.focusShell()
    }

    // ---- Status bar --------------------------------------------------------------
    Item {
        id: statusBar
        anchors.bottom: parent.bottom
        width: parent.width
        height: 24
        Text {
            x: 12
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - formatLabel.width - 40
            text: root.model.pendingImports > 0 ? "Reading " + root.model.pendingImports + " file(s)…" : root.model.status
            color: root.theme.text2
            font.pixelSize: root.theme.small
            elide: Text.ElideRight
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        Text {
            id: formatLabel
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            text: root.model.formatText + "   " + root.model.clipCount + " clips"
            color: root.theme.text3
            font.pixelSize: root.theme.small
        }
    }

    // ---- Dragging from the bin ----------------------------------------------------
    // The bin's items move this proxy; the timeline lanes' DropAreas take it.
    Rectangle {
        id: dragProxy
        property int mediaId: 0
        // From the Source monitor: its marked range, not the whole item.
        property bool fromSource: false
        property string label: ""
        property real seconds: 0
        function carry(active) {
            if (active) {
                if (!Drag.active)
                    Drag.active = true;
            } else if (Drag.active) {
                Drag.drop();
                Drag.active = false;
            }
        }
        // Never invisible: MouseArea does not drag an invisible target.
        opacity: Drag.active ? 1 : 0
        z: 1000
        width: Math.min(220, proxyLabel.implicitWidth + 20)
        height: 26
        radius: 5
        color: root.theme.raised
        border.color: root.theme.accent
        Drag.keys: ["wam/media"]
        Drag.hotSpot: Qt.point(12, 12)
        Text {
            id: proxyLabel
            anchors.centerIn: parent
            width: parent.width - 16
            text: dragProxy.label
            color: root.theme.text
            font.pixelSize: root.theme.small
            elide: Text.ElideMiddle
        }
    }

    // ---- Getting started ------------------------------------------------------
    Rectangle {
        id: welcome
        objectName: "gettingStarted"
        readonly property bool wanted: root.welcomeAsked || (!root.welcomeDismissed && root.model.media.length === 0)
        visible: wanted
        z: 50
        anchors.centerIn: parent
        width: Math.min(440, root.width - 40)
        height: steps.implicitHeight + 36
        radius: 12
        color: root.theme.raised
        border.color: root.theme.hairlineStrong
        activeFocusOnTab: true
        Accessible.role: Accessible.Dialog
        Accessible.name: "Getting started"
        Keys.onEscapePressed: close()
        function close() {
            root.welcomeAsked = false;
            root.welcomeDismissed = true;
        }
        Column {
            id: steps
            x: 18
            y: 18
            width: parent.width - 36
            spacing: 8
            Text {
                text: "Getting started"
                color: root.theme.text
                font.pixelSize: 15
                font.weight: Font.DemiBold
            }
            Repeater {
                model: ["Import media: ⌘I, or drop files on the window (on a track to place them there).",
                        "Put clips on the timeline: drag from the bin, press Return on one, or double-click it, mark In and Out (I, O) and press , to insert.",
                        "Play with Space; cut with ⌘K or the Blade tool (B); trim by dragging a clip's edges.",
                        "Shape clips in the inspector: sound, speed, picture, colour, keyframes.",
                        "Export with ⌘E. Exports queue, so you can add more while one renders."]
                Row {
                    required property string modelData
                    required property int index
                    width: steps.width
                    spacing: 8
                    Rectangle {
                        width: 20
                        height: 20
                        radius: 10
                        color: root.theme.accentSoft
                        Text {
                            anchors.centerIn: parent
                            text: index + 1
                            color: root.theme.accent
                            font.pixelSize: root.theme.small
                            font.weight: Font.DemiBold
                        }
                    }
                    Text {
                        width: steps.width - 28
                        text: modelData
                        wrapMode: Text.WordWrap
                        color: root.theme.text2
                        font.pixelSize: root.theme.body
                    }
                }
            }
            Row {
                spacing: 6
                EditorButton {
                    theme: root.theme
                    label: "Import Media…"
                    tip: "Import media to start"
                    onClicked: {
                        welcome.close();
                        root.actions.importMedia.trigger();
                    }
                }
                EditorButton {
                    theme: root.theme
                    label: "Got It"
                    tip: "Close Getting Started"
                    onClicked: welcome.close()
                }
            }
        }
    }

    // Files dropped anywhere are imported.
    DropArea {
        anchors.fill: parent
        keys: ["text/uri-list"]
        onDropped: drop => {
            root.model.importMediaList(drop.urls);
            drop.accept();
        }
    }

    ExportSheet {
        id: exportSheet
        theme: root.theme
        editor: root.model
    }

    FileDialog {
        id: importDialog
        title: "Import Media"
        fileMode: FileDialog.OpenFiles
        nameFilters: [mediaFileNameFilter, "All files (*)"]
        onAccepted: root.model.importMediaList(selectedFiles)
    }
    FileDialog {
        id: openProjectDialog
        title: "Open Project"
        fileMode: FileDialog.OpenFile
        nameFilters: ["WAM projects (*.wamedit)", "All files (*)"]
        onAccepted: root.model.openProject(selectedFile)
    }
    // The marker list: every timeline and clip marker by time; pick one to go
    // there, rename a timeline marker, or delete it.
    Dialog {
        id: markerList
        // The editor's own surfaces, not the default style's.
        palette: root.palette
        background: Rectangle {
            radius: 10
            color: root.theme.raised
            border.color: root.theme.hairlineStrong
        }
        objectName: "markerList"
        title: "Markers"
        modal: true
        anchors.centerIn: parent
        width: Math.min(460, root.width - 40)
        height: Math.min(420, root.height - 80)
        standardButtons: Dialog.Close
        property Item opener: null
        onAboutToShow: opener = root.activeFocusItem
        onClosed: if (opener) opener.forceActiveFocus(Qt.TabFocusReason)
        contentItem: ListView {
            clip: true
            model: root.model.markers
            spacing: 2
            delegate: Item {
                id: row
                required property var modelData
                width: ListView.view.width
                height: 38
                Rectangle {
                    x: 0
                    anchors.verticalCenter: parent.verticalCenter
                    width: 10
                    height: 10
                    radius: 2
                    color: root.theme.markerColor(row.modelData.colour)
                }
                EditorButton {
                    id: when
                    x: 18
                    anchors.verticalCenter: parent.verticalCenter
                    theme: root.theme
                    label: root.theme.timecode(row.modelData.at, 1 / Math.max(1e-6, root.model.frameDuration))
                    tip: "Go to " + (row.modelData.name || "marker") + " at " + label
                    onClicked: root.model.setPlayhead(row.modelData.at)
                }
                TextField {
                    x: when.x + when.width + 8
                    width: parent.width - x - (remove.visible ? remove.width + 8 : 0)
                    anchors.verticalCenter: parent.verticalCenter
                    height: 30
                    text: row.modelData.name
                    readOnly: row.modelData.clip !== 0
                    font.pixelSize: root.theme.small
                    Accessible.name: "Marker name"
                    onEditingFinished: if (row.modelData.clip === 0 && text !== row.modelData.name)
                        root.model.setMarker(row.modelData.at, row.modelData.colour, text)
                    Keys.onShortcutOverride: event => event.accepted = true
                }
                EditorButton {
                    id: remove
                    visible: row.modelData.clip === 0
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    theme: root.theme
                    label: "Delete"
                    tip: "Delete marker at " + when.label
                    onClicked: root.model.removeMarker(row.modelData.at)
                }
            }
        }
    }

    // ---- Robustness -----------------------------------------------------------
    // Sources that are gone, each with a Locate… button; it opens by itself
    // when a project opens with missing files.
    Dialog {
        id: relinkDialog
        // The editor's own surfaces, not the default style's.
        palette: root.palette
        background: Rectangle {
            radius: 10
            color: root.theme.raised
            border.color: root.theme.hairlineStrong
        }
        objectName: "relinkDialog"
        title: "Relink Missing Media"
        modal: true
        anchors.centerIn: parent
        width: Math.min(520, root.width - 40)
        standardButtons: Dialog.Close
        property int locating: 0
        // Closing hands focus back to whatever opened it.
        property Item opener: null
        onAboutToShow: opener = root.activeFocusItem
        onClosed: if (opener) opener.forceActiveFocus(Qt.TabFocusReason)
        property bool shownFor: false
        readonly property var missing: root.model.media.filter(m => m.missing)
        onMissingChanged: if (missing.length === 0 && visible) close()
        contentItem: Column {
            spacing: 8
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: relinkDialog.missing.length + " source file(s) cannot be found. Locate each one; a file "
                      + "with the same kinds of stream that is long enough for its clips takes its place."
                color: root.theme.text
                font.pixelSize: root.theme.body
            }
            Repeater {
                model: relinkDialog.missing
                Item {
                    required property var modelData
                    width: parent.width
                    height: 30
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - locate.width - 8
                        text: parent.modelData.path
                        elide: Text.ElideMiddle
                        color: root.theme.text2
                        font.pixelSize: root.theme.small
                    }
                    EditorButton {
                        id: locate
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        theme: root.theme
                        label: "Locate…"
                        tip: "Locate " + parent.modelData.name
                        onClicked: {
                            relinkDialog.locating = parent.modelData.id;
                            locateDialog.open();
                        }
                    }
                }
            }
        }
    }
    FileDialog {
        id: locateDialog
        title: "Locate Media"
        fileMode: FileDialog.OpenFile
        onAccepted: root.model.relinkMedia(relinkDialog.locating, selectedFile)
    }
    FileDialog {
        id: interchangeDialog
        property bool importing: false
        title: importing ? "Import Edit List" : "Export Edit List"
        fileMode: importing ? FileDialog.OpenFile : FileDialog.SaveFile
        nameFilters: ["Final Cut Pro XML (*.fcpxml)", "CMX3600 EDL (*.edl)"]
        defaultSuffix: "fcpxml"
        onAccepted: importing ? root.model.importInterchange(selectedFile) : root.model.exportInterchange(selectedFile)
    }
    FolderDialog {
        id: archiveDialog
        title: "Archive Project Into"
        onAccepted: root.model.archiveProject(selectedFolder)
    }
    FolderDialog {
        id: collectDialog
        title: "Collect Files Into"
        onAccepted: root.model.collectFiles(selectedFolder)
    }
    // What an imported edit list could not carry (EditorController::
    // interchangeDropped): opens after any import that left something out.
    Dialog {
        id: droppedDialog
        // The editor's own surfaces, not the default style's.
        palette: root.palette
        background: Rectangle {
            radius: 10
            color: root.theme.raised
            border.color: root.theme.hairlineStrong
        }
        objectName: "interchangeDroppedDialog"
        title: "Not Carried by the Edit List"
        modal: true
        anchors.centerIn: parent
        width: Math.min(480, root.width - 40)
        standardButtons: Dialog.Ok
        // Closing hands focus back to whatever opened it.
        property Item opener: null
        onAboutToShow: opener = root.activeFocusItem
        onClosed: if (opener) opener.forceActiveFocus(Qt.TabFocusReason)
        contentItem: Column {
            spacing: 6
            Text {
                width: parent.width
                wrapMode: Text.WordWrap
                text: "The import kept everything else. These were left out or approximated:"
                color: root.theme.text
                font.pixelSize: root.theme.body
            }
            Repeater {
                model: root.model.interchangeDropped
                Text {
                    required property string modelData
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: "• " + modelData
                    color: root.theme.text2
                    font.pixelSize: root.theme.small
                }
            }
        }
    }
    Connections {
        target: root.model
        function onInterchangeDroppedChanged() {
            if (root.model.interchangeDropped.length > 0)
                droppedDialog.open();
        }
        function onProjectChanged() {
            if (root.model.missingMedia.length > 0 && !relinkDialog.visible && !relinkDialog.shownFor)
                relinkDialog.open();
            relinkDialog.shownFor = root.model.missingMedia.length > 0;
        }
    }
    // An autosave from a session that did not end cleanly.
    Dialog {
        id: recoveryDialog
        // The editor's own surfaces, not the default style's.
        palette: root.palette
        background: Rectangle {
            radius: 10
            color: root.theme.raised
            border.color: root.theme.hairlineStrong
        }
        objectName: "recoveryDialog"
        title: "Recover Unsaved Changes?"
        modal: true
        anchors.centerIn: parent
        width: Math.min(440, root.width - 40)
        visible: root.model.recoveryAvailable
        closePolicy: Popup.NoAutoClose
        contentItem: Text {
            wrapMode: Text.WordWrap
            text: "The editor did not close normally last time, and it kept a copy of your unsaved edits. "
                  + "Recover them, or discard them?"
            color: root.theme.text
            font.pixelSize: root.theme.body
        }
        footer: DialogButtonBox {
            Button { text: "Discard"; DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole }
            Button { text: "Recover"; DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole }
            onAccepted: root.model.recoverAutosave()
            onDiscarded: root.model.discardAutosave()
        }
    }

    FileDialog {
        id: saveProjectDialog
        title: "Save Project"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "wamedit"
        nameFilters: ["WAM projects (*.wamedit)"]
        onAccepted: root.model.saveProjectAs(selectedFile)
    }
}
