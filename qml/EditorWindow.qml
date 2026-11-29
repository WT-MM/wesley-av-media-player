pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Window

// The timeline editor: a media bin, the program transport and export, and
// the timeline. `editor` (src/qt/editor_controller.hpp) is the model; every
// command is in EditorActions.qml. The picture plays in the editor's viewer,
// a player window the editor drives (see EditorController).
Window {
    id: root

    // The context property, under a name the children's own `editor`
    // properties cannot shadow.
    readonly property var model: editor
    readonly property EditorActions actions: EditorActions {
        editor: root.model
        view: root
    }

    // The test seam's way in (src/qt/test_seams.cpp `editoraction`).
    function triggerAction(name) {
        const command = root.actions[name];
        return command !== undefined && command !== null && command.trigger !== undefined && command.trigger();
    }

    readonly property bool dark: appHost.darkAppearance
    // The same tokens as Preferences and Quick Edit.
    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: dark ? "#aeb0b7" : "#686a70"
    readonly property color separator: dark ? "#1effffff" : "#12000000"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"
    readonly property color pressedSurface: dark ? "#38ffffff" : "#18000000"
    readonly property color accentColor: dark ? "#f3f3f4" : "#232428"
    readonly property color accentForeground: dark ? "#17181b" : "#ffffff"
    readonly property color panelColor: dark ? "#232428" : "#ffffff"

    title: (editor.dirty ? "• " : "") + editor.projectName + " — WAM Editor"
    width: 1120
    height: 700
    minimumWidth: 860
    minimumHeight: 560
    color: dark ? "#1d1e22" : "#f5f5f3"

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
    function showExportDialog() {
        exportDialog.open();
    }

    Instantiator {
        model: root.actions.keyed
        delegate: Shortcut {
            required property var modelData
            sequences: [modelData.key].concat(modelData.alternateKeys)
            context: Qt.WindowShortcut
            autoRepeat: modelData.autoRepeat
            enabled: modelData.enabled
            onActivated: modelData.trigger()
        }
    }

    // Drop files anywhere to import them.
    DropArea {
        anchors.fill: parent
        keys: ["text/uri-list"]
        onDropped: drop => {
            editor.importMediaList(drop.urls);
            drop.accept();
        }
    }

    // A text button in the house style.
    component ToolButton: QuietButton {
        required property var command
        text: command.text
        accessibleName: command.text
        toolTip: command.keyName.length > 0 ? command.text + " (" + command.keyName + ")" : ""
        enabled: command.enabled
        compact: true
        foreground: root.foreground
        selectedForeground: root.foreground
        selectedColor: root.quietSurface
        hoverColor: root.quietSurface
        pressedColor: root.pressedSurface
        onClicked: command.trigger()
    }
    component SectionTitle: Text {
        color: root.secondary
        font.pixelSize: 11
        font.weight: Font.DemiBold
        font.letterSpacing: 0.8
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 14
        spacing: 12

        // ---- Toolbar ---------------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            spacing: 4

            Text {
                text: editor.projectName + (editor.dirty ? "  •" : "")
                color: root.foreground
                font.pixelSize: 16
                font.weight: Font.DemiBold
                Layout.rightMargin: 10
                Accessible.name: "Project " + editor.projectName + (editor.dirty ? ", unsaved changes" : "")
            }
            ToolButton { command: root.actions.newProject }
            ToolButton { command: root.actions.openProject }
            ToolButton { command: root.actions.saveProject; text: "Save" }
            ToolButton { command: root.actions.saveProjectAs; text: "Save As…" }
            Rectangle {
                width: 1
                height: 22
                color: root.separator
                Layout.leftMargin: 6
                Layout.rightMargin: 6
            }
            ToolButton { command: root.actions.undo }
            ToolButton { command: root.actions.redo }
            ToolButton { command: root.actions.split; text: "Split" }
            ToolButton { command: root.actions.rippleDelete }
            Item {
                Layout.fillWidth: true
            }
            Text {
                text: editor.pendingImports > 0 ? "Reading " + editor.pendingImports + " file(s)…" : editor.status
                color: root.secondary
                font.pixelSize: 12
                elide: Text.ElideLeft
                horizontalAlignment: Text.AlignRight
                Layout.fillWidth: true
                Layout.maximumWidth: 380
                Accessible.role: Accessible.StaticText
                Accessible.name: text
            }
        }

        // ---- Bin and program -------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 12

            Rectangle {
                id: bin
                Layout.preferredWidth: 300
                Layout.fillHeight: true
                radius: 10
                color: root.panelColor
                border.color: root.separator

                SectionTitle {
                    id: binTitle
                    x: 16
                    y: 14
                    text: "MEDIA"
                }
                QuietButton {
                    anchors.right: parent.right
                    anchors.rightMargin: 8
                    anchors.verticalCenter: binTitle.verticalCenter
                    text: "Import…"
                    accessibleName: "Import media files"
                    toolTip: "Import Media (⌘I)"
                    compact: true
                    foreground: root.foreground
                    hoverColor: root.quietSurface
                    pressedColor: root.pressedSurface
                    onClicked: root.actions.importMedia.trigger()
                }

                ListView {
                    id: binList
                    anchors.fill: parent
                    anchors.topMargin: 44
                    anchors.margins: 8
                    clip: true
                    spacing: 4
                    model: editor.media
                    activeFocusOnTab: true
                    keyNavigationEnabled: true
                    Accessible.role: Accessible.List
                    Accessible.name: "Media bin"
                    Keys.onReturnPressed: {
                        if (currentItem)
                            editor.appendToTimeline(currentItem.modelData.id);
                    }

                    delegate: Rectangle {
                        id: entry
                        required property var modelData
                        required property int index
                        width: ListView.view.width
                        height: 58
                        radius: 7
                        color: ListView.isCurrentItem && binList.activeFocus ? root.quietSurface : hover.hovered ? root.quietSurface : "transparent"
                        Accessible.role: Accessible.ListItem
                        Accessible.name: modelData.name + ", " + timeline.shortTime(modelData.duration)
                            + (modelData.hasVideo ? ", " + modelData.width + " by " + modelData.height : ", audio only")
                        HoverHandler {
                            id: hover
                        }
                        TapHandler {
                            onTapped: binList.currentIndex = entry.index
                            onDoubleTapped: editor.appendToTimeline(entry.modelData.id)
                        }
                        Rectangle {
                            id: badge
                            x: 8
                            anchors.verticalCenter: parent.verticalCenter
                            width: 30
                            height: 30
                            radius: 6
                            color: entry.modelData.hasVideo ? timeline.videoFill : timeline.audioFill
                            Text {
                                anchors.centerIn: parent
                                text: entry.modelData.hasVideo ? "V" : "A"
                                color: root.foreground
                                font.pixelSize: 12
                                font.weight: Font.DemiBold
                            }
                        }
                        Column {
                            anchors.left: badge.right
                            anchors.leftMargin: 10
                            anchors.right: actionsRow.left
                            anchors.rightMargin: 6
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 2
                            Text {
                                width: parent.width
                                text: entry.modelData.name
                                color: root.foreground
                                font.pixelSize: 13
                                elide: Text.ElideMiddle
                            }
                            Text {
                                width: parent.width
                                text: timeline.shortTime(entry.modelData.duration)
                                    + (entry.modelData.hasVideo ? "  ·  " + entry.modelData.width + "×" + entry.modelData.height : "")
                                    + (entry.modelData.hasAudio ? (entry.modelData.hasVideo ? "  ·  sound" : "  ·  audio") : "")
                                color: root.secondary
                                font.pixelSize: 11
                                elide: Text.ElideRight
                            }
                        }
                        Row {
                            id: actionsRow
                            anchors.right: parent.right
                            anchors.rightMargin: 4
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 0
                            QuietButton {
                                text: "Append"
                                accessibleName: "Append " + entry.modelData.name + " to the timeline"
                                compact: true
                                fontSize: 12
                                foreground: root.foreground
                                hoverColor: root.quietSurface
                                pressedColor: root.pressedSurface
                                onClicked: editor.appendToTimeline(entry.modelData.id)
                            }
                            QuietButton {
                                text: "Insert"
                                accessibleName: "Insert " + entry.modelData.name + " at the playhead"
                                toolTip: "Insert at the playhead"
                                compact: true
                                fontSize: 12
                                foreground: root.foreground
                                hoverColor: root.quietSurface
                                pressedColor: root.pressedSurface
                                onClicked: editor.insertAtPlayhead(entry.modelData.id)
                            }
                        }
                    }

                    Text {
                        anchors.fill: parent
                        anchors.margins: 10
                        visible: binList.count === 0
                        text: "No media yet. Import files (⌘I) or drop them onto this window."
                        color: root.secondary
                        font.pixelSize: 12
                        wrapMode: Text.WordWrap
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                radius: 10
                color: root.panelColor
                border.color: root.separator

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 16
                    spacing: 10

                    SectionTitle {
                        text: "PROGRAM"
                    }
                    Item {
                        Layout.fillHeight: true
                    }
                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        text: timeline.timecode(editor.playhead)
                        color: root.foreground
                        font.pixelSize: 34
                        font.weight: Font.Light
                        font.family: "Menlo"
                        Accessible.role: Accessible.StaticText
                        Accessible.name: "Playhead at " + text
                    }
                    Text {
                        Layout.alignment: Qt.AlignHCenter
                        text: "of " + timeline.timecode(editor.duration)
                        color: root.secondary
                        font.pixelSize: 12
                        font.family: "Menlo"
                    }
                    RowLayout {
                        Layout.alignment: Qt.AlignHCenter
                        spacing: 4
                        ToolButton { command: root.actions.goToStart; text: "Start" }
                        ToolButton { command: root.actions.previousFrame; text: "−1 frame" }
                        QuietButton {
                            text: root.actions.playPause.text
                            accessibleName: text
                            toolTip: text + " (Space)"
                            enabled: root.actions.playPause.enabled
                            foreground: root.accentForeground
                            selectedForeground: root.accentForeground
                            selectedColor: root.accentColor
                            hoverColor: root.accentColor
                            selected: true
                            Layout.preferredWidth: 96
                            onClicked: root.actions.playPause.trigger()
                        }
                        ToolButton { command: root.actions.nextFrame; text: "+1 frame" }
                        ToolButton { command: root.actions.goToEnd; text: "End" }
                    }
                    Text {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        text: "The picture plays in the Viewer window. ← → step frames, ↑ ↓ jump between edits."
                        color: root.secondary
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
                    }
                    Item {
                        Layout.fillHeight: true
                    }
                    Rectangle {
                        Layout.fillWidth: true
                        height: 1
                        color: root.separator
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 3
                        SectionTitle {
                            text: "EXPORT"
                            Layout.rightMargin: 8
                        }
                        Repeater {
                            model: [
                                { label: "MP4 · H.264", value: 0 },
                                { label: "MP4 · HEVC", value: 1 },
                                { label: "WebM · VP9", value: 2 },
                                { label: "MKV · Copy", value: 3 }
                            ]
                            QuietButton {
                                required property var modelData
                                text: modelData.label
                                accessibleName: "Export as " + modelData.label
                                compact: true
                                fontSize: 12
                                foreground: root.foreground
                                selectedForeground: root.foreground
                                selectedColor: root.quietSurface
                                hoverColor: root.quietSurface
                                pressedColor: root.pressedSurface
                                selected: editor.exportFormat === modelData.value
                                enabled: !editor.exporting
                                onClicked: editor.exportFormat = modelData.value
                            }
                        }
                        Item {
                            Layout.fillWidth: true
                        }
                        QuietButton {
                            text: root.actions.exportMovie.text
                            accessibleName: editor.exporting ? "Cancel the export" : "Export the timeline"
                            toolTip: "⌘E"
                            enabled: root.actions.exportMovie.enabled
                            foreground: root.accentForeground
                            selectedForeground: root.accentForeground
                            selectedColor: root.accentColor
                            hoverColor: root.accentColor
                            selected: true
                            onClicked: root.actions.exportMovie.trigger()
                        }
                    }
                    Text {
                        Layout.fillWidth: true
                        text: editor.exportFormat === 3
                            ? "Copied without re-encoding when every cut is on a keyframe of matching sources; otherwise re-encoded to H.264."
                            : "Re-encoded at " + Math.round(1 / editor.frameDuration) + " fps, gaps as black and silence, audio tracks mixed in."
                        color: root.secondary
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
                    }
                }
            }
        }

        // ---- Timeline ----------------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            spacing: 4
            SectionTitle {
                text: "TIMELINE"
                Layout.rightMargin: 8
            }
            ToolButton { command: root.actions.zoomOut; text: "−"; toolTip: "Zoom Out (-)" }
            ToolButton { command: root.actions.zoomIn; text: "+"; toolTip: "Zoom In (=)" }
            ToolButton { command: root.actions.zoomToFit; text: "Fit"; toolTip: "Zoom to Fit (⇧Z)" }
            Item {
                Layout.fillWidth: true
            }
            Text {
                text: "Drag clips to move, edges to trim. ⌘K split · ⌫ ripple delete · ⌥← ⌥→ reorder"
                color: root.secondary
                font.pixelSize: 11
            }
        }

        TimelineView {
            id: timeline
            Layout.fillWidth: true
            Layout.preferredHeight: 26 + 66 + 46 + 24
            editor: root.model
            dark: root.dark
            foreground: root.foreground
            secondary: root.secondary
            separator: root.separator
            quietSurface: root.quietSurface
            accentColor: root.accentColor
            focus: true
        }
    }

    FileDialog {
        id: importDialog
        title: "Import Media"
        fileMode: FileDialog.OpenFiles
        nameFilters: [mediaFileNameFilter, "All files (*)"]
        onAccepted: editor.importMediaList(selectedFiles)
    }
    FileDialog {
        id: openProjectDialog
        title: "Open Project"
        fileMode: FileDialog.OpenFile
        nameFilters: ["WAM projects (*.wamedit)", "All files (*)"]
        onAccepted: editor.openProject(selectedFile)
    }
    FileDialog {
        id: saveProjectDialog
        title: "Save Project"
        fileMode: FileDialog.SaveFile
        defaultSuffix: "wamedit"
        nameFilters: ["WAM projects (*.wamedit)"]
        onAccepted: editor.saveProjectAs(selectedFile)
    }
    FileDialog {
        id: exportDialog
        title: "Export Timeline"
        fileMode: FileDialog.SaveFile
        defaultSuffix: editor.exportSuffix().substring(1)
        onAccepted: editor.exportTo(selectedFile)
    }
}
