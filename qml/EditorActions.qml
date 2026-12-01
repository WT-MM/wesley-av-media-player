import QtQuick

// Every command the timeline editor offers, defined once in the player's
// Command shape (PlayerActions.qml): toolbar buttons, context menus, the
// window's key bindings (EditorWindow.qml), the menu bar's editor menus
// (AppMenuBar.qml) and the test seam's `editoraction` verb all trigger()
// these. Keys follow the conventions editors already know.
//
// Bare keys (V, B, I, O, J/K/L, Space...) stand down while a text field has
// focus -- EditorWindow.qml gates them -- so typing in the bin's search box
// never cuts a clip. Cmd-modified keys are window shortcuts, not menu key
// equivalents, so they cannot collide with the menu bar's.
QtObject {
    id: actions

    required property var editor
    // EditorWindow.qml's root: tools, dialogs, zoom, panels.
    required property var view

    readonly property bool hasClips: editor.duration > 0
    readonly property bool hasSelection: editor.selection.length > 0
    readonly property bool idle: !editor.exporting
    readonly property int fps: Math.max(1, Math.round(1 / editor.frameDuration))
    // The Source tab is showing a source: transport and marks drive it.
    readonly property bool onSource: editor.sourceActive && editor.sourceMedia > 0
    readonly property bool canMove: onSource || hasClips

    // ---- Transport -------------------------------------------------------
    readonly property PlayerActions.Command playPause: PlayerActions.Command {
        text: (actions.onSource ? actions.editor.sourcePlaying : actions.editor.playing) ? "Pause" : "Play"
        key: "Space"
        autoRepeat: false
        enabled: actions.canMove && actions.idle
        onActivated: actions.onSource ? actions.editor.sourceTogglePlay() : actions.editor.togglePlay()
    }
    readonly property PlayerActions.Command shuttleBack: PlayerActions.Command {
        text: "Shuttle Back (steps one second; reverse play is not supported)"
        key: "J"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceShuttle(-1) : actions.editor.shuttle(-1)
    }
    readonly property PlayerActions.Command shuttleStop: PlayerActions.Command {
        text: "Stop"
        key: "K"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceShuttle(0) : actions.editor.shuttle(0)
    }
    readonly property PlayerActions.Command shuttleForward: PlayerActions.Command {
        text: "Shuttle Forward (again: faster)"
        key: "L"
        enabled: actions.canMove && actions.idle
        onActivated: actions.onSource ? actions.editor.sourceShuttle(1) : actions.editor.shuttle(1)
    }
    readonly property PlayerActions.Command previousFrame: PlayerActions.Command {
        text: "Step Back One Frame"
        key: "Left"
        keyName: "←"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceStep(-1) : actions.editor.stepFrames(-1)
    }
    readonly property PlayerActions.Command nextFrame: PlayerActions.Command {
        text: "Step Forward One Frame"
        key: "Right"
        keyName: "→"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceStep(1) : actions.editor.stepFrames(1)
    }
    readonly property PlayerActions.Command backSecond: PlayerActions.Command {
        text: "Back One Second"
        key: "Shift+Left"
        keyName: "⇧←"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceStep(-actions.fps) : actions.editor.stepFrames(-actions.fps)
    }
    readonly property PlayerActions.Command forwardSecond: PlayerActions.Command {
        text: "Forward One Second"
        key: "Shift+Right"
        keyName: "⇧→"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceStep(actions.fps) : actions.editor.stepFrames(actions.fps)
    }
    readonly property PlayerActions.Command previousEdit: PlayerActions.Command {
        text: "Go to Previous Edit"
        key: "Up"
        keyName: "↑"
        enabled: actions.hasClips
        onActivated: actions.editor.jumpToEdit(-1)
    }
    readonly property PlayerActions.Command nextEdit: PlayerActions.Command {
        text: "Go to Next Edit"
        key: "Down"
        keyName: "↓"
        enabled: actions.hasClips
        onActivated: actions.editor.jumpToEdit(1)
    }
    readonly property PlayerActions.Command goToStart: PlayerActions.Command {
        text: "Go to Start"
        key: "Home"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceSeek(0) : actions.editor.setPlayhead(0)
    }
    readonly property PlayerActions.Command goToEnd: PlayerActions.Command {
        text: "Go to End"
        key: "End"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceSeek(actions.editor.sourceDuration) : actions.editor.setPlayhead(actions.editor.duration)
    }
    readonly property PlayerActions.Command loop: PlayerActions.Command {
        text: "Loop Playback"
        key: "Ctrl+L"
        keyName: "⌘L"
        checkable: true
        checked: actions.editor.loop
        onActivated: actions.editor.loop = !actions.editor.loop
    }

    // ---- Marks -------------------------------------------------------------
    readonly property PlayerActions.Command markIn: PlayerActions.Command {
        text: "Mark In"
        key: "I"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceMarkIn() : actions.editor.setMarkIn()
    }
    readonly property PlayerActions.Command markOut: PlayerActions.Command {
        text: "Mark Out"
        key: "O"
        enabled: actions.canMove
        onActivated: actions.onSource ? actions.editor.sourceMarkOut() : actions.editor.setMarkOut()
    }
    readonly property PlayerActions.Command goToIn: PlayerActions.Command {
        text: "Go to In"
        key: "Shift+I"
        keyName: "⇧I"
        enabled: actions.onSource ? actions.editor.sourceIn >= 0 : actions.editor.markIn >= 0
        onActivated: actions.onSource ? actions.editor.sourceGoToMark(0) : actions.editor.goToMark(0)
    }
    readonly property PlayerActions.Command goToOut: PlayerActions.Command {
        text: "Go to Out"
        key: "Shift+O"
        keyName: "⇧O"
        enabled: actions.onSource ? actions.editor.sourceOut >= 0 : actions.editor.markOut >= 0
        onActivated: actions.onSource ? actions.editor.sourceGoToMark(1) : actions.editor.goToMark(1)
    }
    readonly property PlayerActions.Command clearMarks: PlayerActions.Command {
        text: "Clear In and Out"
        key: "Alt+X"
        keyName: "⌥X"
        enabled: actions.onSource ? actions.editor.sourceIn >= 0 || actions.editor.sourceOut >= 0
                                  : actions.editor.markIn >= 0 || actions.editor.markOut >= 0
        onActivated: actions.onSource ? actions.editor.sourceClearMarks() : actions.editor.clearMarks()
    }

    // ---- Source monitor and three-point editing ------------------------------
    readonly property PlayerActions.Command showSource: PlayerActions.Command {
        text: "Source Monitor"
        key: "Ctrl+1"
        keyName: "⌘1"
        checkable: true
        checked: actions.onSource
        enabled: actions.editor.sourceMedia > 0
        onActivated: actions.editor.sourceActive = true
    }
    readonly property PlayerActions.Command showProgram: PlayerActions.Command {
        text: "Program Monitor"
        key: "Ctrl+2"
        keyName: "⌘2"
        checkable: true
        checked: !actions.onSource
        onActivated: actions.editor.sourceActive = false
    }
    readonly property PlayerActions.Command insertEdit: PlayerActions.Command {
        text: "Insert (source In–Out at the timeline In or playhead)"
        key: ","
        enabled: actions.editor.sourceMedia > 0 && actions.idle
        onActivated: actions.editor.sourceEdit(false, false)
    }
    readonly property PlayerActions.Command overwriteEdit: PlayerActions.Command {
        text: "Overwrite"
        key: "."
        enabled: actions.editor.sourceMedia > 0 && actions.idle
        onActivated: actions.editor.sourceEdit(true, false)
    }
    readonly property PlayerActions.Command fitToFill: PlayerActions.Command {
        text: "Fit to Fill (retime the source In–Out onto the timeline In–Out)"
        key: "Shift+F"
        keyName: "⇧F"
        enabled: actions.editor.sourceMedia > 0 && actions.editor.markIn >= 0 && actions.editor.markOut >= 0 && actions.idle
        onActivated: actions.editor.sourceEdit(true, true)
    }
    readonly property PlayerActions.Command sourceVideo: PlayerActions.Command {
        text: "Take the Source's Picture"
        checkable: true
        checked: actions.editor.sourceTakesVideo
        enabled: actions.editor.sourceHasVideo
        onActivated: actions.editor.sourceTakesVideo = !actions.editor.sourceTakesVideo
    }
    readonly property PlayerActions.Command sourceAudio: PlayerActions.Command {
        text: "Take the Source's Sound"
        checkable: true
        checked: actions.editor.sourceTakesAudio
        enabled: actions.editor.sourceHasAudio
        onActivated: actions.editor.sourceTakesAudio = !actions.editor.sourceTakesAudio
    }

    // ---- Tools and modes ------------------------------------------------------
    readonly property PlayerActions.Command selectTool: PlayerActions.Command {
        text: "Selection Tool"
        key: "V"
        checkable: true
        checked: actions.view.tool === "select"
        onActivated: actions.view.tool = "select"
    }
    readonly property PlayerActions.Command bladeTool: PlayerActions.Command {
        text: "Blade Tool"
        key: "B"
        keyName: "B or C"
        alternateKeys: ["C"]
        checkable: true
        checked: actions.view.tool === "blade"
        onActivated: actions.view.tool = "blade"
    }
    readonly property PlayerActions.Command slipTool: PlayerActions.Command {
        text: "Slip Tool (drag a clip to change its content, not its place)"
        key: "Y"
        checkable: true
        checked: actions.view.tool === "slip"
        onActivated: actions.view.tool = "slip"
    }
    readonly property PlayerActions.Command slideTool: PlayerActions.Command {
        text: "Slide Tool (drag a clip between its neighbours)"
        key: "U"
        checkable: true
        checked: actions.view.tool === "slide"
        onActivated: actions.view.tool = "slide"
    }
    readonly property PlayerActions.Command rollTool: PlayerActions.Command {
        text: "Rolling Edit Tool (drag a cut)"
        key: "N"
        checkable: true
        checked: actions.view.tool === "roll"
        onActivated: actions.view.tool = "roll"
    }
    readonly property PlayerActions.Command addMarker: PlayerActions.Command {
        text: "Add Marker"
        key: "M"
        enabled: actions.hasClips
        onActivated: actions.editor.toggleMarker(false)
    }
    readonly property PlayerActions.Command addClipMarker: PlayerActions.Command {
        text: "Add Clip Marker"
        key: "Shift+M"
        keyName: "⇧M"
        enabled: actions.editor.selectedClip > 0
        onActivated: actions.editor.toggleMarker(true)
    }
    readonly property PlayerActions.Command nextMarker: PlayerActions.Command {
        text: "Go to Next Marker"
        key: "Ctrl+Shift+Right"
        keyName: "⇧⌘→"
        onActivated: actions.editor.goToMarker(1)
    }
    readonly property PlayerActions.Command previousMarker: PlayerActions.Command {
        text: "Go to Previous Marker"
        key: "Ctrl+Shift+Left"
        keyName: "⇧⌘←"
        onActivated: actions.editor.goToMarker(-1)
    }
    readonly property PlayerActions.Command markerList: PlayerActions.Command {
        text: "Markers…"
        enabled: actions.editor.markers.length > 0
        onActivated: actions.view.showMarkerList()
    }
    readonly property PlayerActions.Command snapping: PlayerActions.Command {
        text: "Snapping"
        key: "S"
        checkable: true
        checked: actions.view.snapping
        onActivated: actions.view.snapping = !actions.view.snapping
    }
    readonly property PlayerActions.Command rippleMode: PlayerActions.Command {
        text: "Ripple Edits (drops push clips later)"
        checkable: true
        checked: !actions.editor.overwriteMode
        onActivated: actions.editor.overwriteMode = false
    }
    readonly property PlayerActions.Command overwriteMode: PlayerActions.Command {
        text: "Overwrite Edits (drops replace what is there)"
        checkable: true
        checked: actions.editor.overwriteMode
        onActivated: actions.editor.overwriteMode = true
    }

    // ---- Editing ---------------------------------------------------------------
    readonly property PlayerActions.Command split: PlayerActions.Command {
        text: "Split at Playhead"
        key: "Ctrl+K"
        keyName: "⌘K"
        enabled: actions.hasClips && actions.idle
        onActivated: actions.editor.splitAtPlayhead()
    }
    readonly property PlayerActions.Command rippleDelete: PlayerActions.Command {
        text: "Ripple Delete"
        key: "Backspace"
        keyName: "⌫"
        alternateKeys: ["Delete"]
        enabled: actions.hasSelection && actions.idle
        onActivated: actions.editor.removeSelection(true)
    }
    readonly property PlayerActions.Command lift: PlayerActions.Command {
        text: "Delete, Leaving a Gap"
        key: "Shift+Backspace"
        keyName: "⇧⌫"
        enabled: actions.hasSelection && actions.idle
        onActivated: actions.editor.removeSelection(false)
    }
    readonly property PlayerActions.Command selectAll: PlayerActions.Command {
        text: "Select All"
        key: "Ctrl+A"
        keyName: "⌘A"
        enabled: actions.hasClips
        onActivated: actions.editor.selectAll()
    }
    readonly property PlayerActions.Command deselect: PlayerActions.Command {
        text: "Deselect All"
        key: "Ctrl+Shift+A"
        keyName: "⇧⌘A"
        enabled: actions.hasSelection
        onActivated: actions.editor.clearSelection()
    }
    readonly property PlayerActions.Command moveEarlier: PlayerActions.Command {
        text: "Move Clip Earlier"
        key: "Alt+Left"
        keyName: "⌥←"
        enabled: actions.editor.selectedClip > 0 && actions.idle
        onActivated: actions.editor.nudgeSelected(-1)
    }
    readonly property PlayerActions.Command moveLater: PlayerActions.Command {
        text: "Move Clip Later"
        key: "Alt+Right"
        keyName: "⌥→"
        enabled: actions.editor.selectedClip > 0 && actions.idle
        onActivated: actions.editor.nudgeSelected(1)
    }
    // The selected clip's cut to the next one on its track.
    readonly property bool selectedHasDissolve: actions.editor.selectedHasDissolve
    readonly property PlayerActions.Command addDissolve: PlayerActions.Command {
        text: "Add Cross-Dissolve"
        key: "Ctrl+D"
        keyName: "⌘D"
        enabled: actions.editor.selectedClip > 0 && actions.idle
        onActivated: actions.editor.addDissolve(actions.editor.selectedClip, 1.0)
    }
    readonly property PlayerActions.Command removeDissolve: PlayerActions.Command {
        text: "Remove Cross-Dissolve"
        enabled: actions.selectedHasDissolve && actions.idle
        onActivated: actions.editor.removeDissolve(actions.editor.selectedClip)
    }
    readonly property bool selectedLinked: actions.editor.selectionLinked
    readonly property PlayerActions.Command linkClips: PlayerActions.Command {
        text: "Link Picture and Sound"
        enabled: actions.editor.selection.length === 2 && !actions.selectedLinked && actions.idle
        onActivated: actions.editor.linkSelection()
    }
    readonly property PlayerActions.Command unlinkClips: PlayerActions.Command {
        text: "Unlink Picture and Sound"
        enabled: actions.selectedLinked && actions.idle
        onActivated: actions.editor.unlinkSelection()
    }
    readonly property PlayerActions.Command addTitle: PlayerActions.Command {
        text: "Add Title"
        key: "Ctrl+T"
        keyName: "⌘T"
        enabled: actions.idle
        onActivated: actions.editor.addTitle()
    }
    readonly property PlayerActions.Command addVideoTrack: PlayerActions.Command {
        text: "Add Video Track"
        enabled: actions.editor.trackCount < 16 && actions.idle
        onActivated: actions.editor.addTrack(true)
    }
    readonly property PlayerActions.Command addAudioTrack: PlayerActions.Command {
        text: "Add Audio Track"
        enabled: actions.editor.trackCount < 16 && actions.idle
        onActivated: actions.editor.addTrack(false)
    }
    readonly property PlayerActions.Command undo: PlayerActions.Command {
        text: "Undo"
        key: "Ctrl+Z"
        keyName: "⌘Z"
        enabled: actions.editor.canUndo && actions.idle
        onActivated: actions.editor.undo()
    }
    readonly property PlayerActions.Command redo: PlayerActions.Command {
        text: "Redo"
        key: "Ctrl+Shift+Z"
        keyName: "⇧⌘Z"
        enabled: actions.editor.canRedo && actions.idle
        onActivated: actions.editor.redo()
    }

    // ---- Project ---------------------------------------------------------------
    readonly property PlayerActions.Command importMedia: PlayerActions.Command {
        text: "Import Media…"
        key: "Ctrl+I"
        keyName: "⌘I"
        onActivated: actions.view.showImportDialog()
    }
    readonly property PlayerActions.Command newProject: PlayerActions.Command {
        text: "New Project"
        enabled: actions.idle
        onActivated: actions.editor.newProject()
    }
    readonly property PlayerActions.Command openProject: PlayerActions.Command {
        text: "Open Project…"
        enabled: actions.idle
        onActivated: actions.view.showOpenProjectDialog()
    }
    readonly property PlayerActions.Command saveProject: PlayerActions.Command {
        text: "Save Project"
        key: "Ctrl+S"
        keyName: "⌘S"
        onActivated: {
            if (!actions.editor.saveProject())
                actions.view.showSaveProjectDialog();
        }
    }
    readonly property PlayerActions.Command saveProjectAs: PlayerActions.Command {
        text: "Save Project As…"
        key: "Ctrl+Shift+S"
        keyName: "⇧⌘S"
        onActivated: actions.view.showSaveProjectDialog()
    }
    readonly property PlayerActions.Command relinkMedia: PlayerActions.Command {
        text: "Relink Missing Media…"
        enabled: actions.editor.missingMedia.length > 0 && actions.idle
        onActivated: actions.view.showRelinkDialog()
    }
    readonly property PlayerActions.Command collectFiles: PlayerActions.Command {
        text: "Collect Files…"
        enabled: actions.editor.media.length > 0 && actions.idle
        onActivated: actions.view.showCollectDialog()
    }
    readonly property PlayerActions.Command exportEdl: PlayerActions.Command {
        text: "Export Edit List…"
        enabled: actions.hasClips
        onActivated: actions.view.showInterchangeDialog(false)
    }
    readonly property PlayerActions.Command importEdl: PlayerActions.Command {
        text: "Import Edit List…"
        enabled: actions.idle
        onActivated: actions.view.showInterchangeDialog(true)
    }
    readonly property PlayerActions.Command archiveProject: PlayerActions.Command {
        text: "Archive Project…"
        enabled: actions.editor.media.length > 0 && actions.idle
        onActivated: actions.view.showArchiveDialog()
    }
    readonly property PlayerActions.Command exportMovie: PlayerActions.Command {
        text: "Export…"
        key: "Ctrl+E"
        keyName: "⌘E"
        enabled: actions.hasClips
        onActivated: actions.view.showExportSheet()
    }

    // ---- View --------------------------------------------------------------------
    readonly property PlayerActions.Command zoomIn: PlayerActions.Command {
        text: "Zoom In"
        key: "="
        keyName: "+"
        alternateKeys: ["+"]
        onActivated: actions.view.zoomBy(1.5)
    }
    readonly property PlayerActions.Command zoomOut: PlayerActions.Command {
        text: "Zoom Out"
        key: "-"
        onActivated: actions.view.zoomBy(1 / 1.5)
    }
    readonly property PlayerActions.Command zoomToFit: PlayerActions.Command {
        text: "Zoom to Fit"
        key: "\\"
        enabled: actions.hasClips
        onActivated: actions.view.zoomToFit()
    }
    component AppearanceCommand: PlayerActions.Command {
        required property int mode
        checkable: true
        checked: appSettings.editorAppearance === mode
        onActivated: appSettings.editorAppearance = mode
    }
    readonly property AppearanceCommand themeDark: AppearanceCommand { text: "Dark"; mode: EditorTheme.Dark }
    readonly property AppearanceCommand themeLight: AppearanceCommand { text: "Light"; mode: EditorTheme.Light }
    readonly property AppearanceCommand themeSystem: AppearanceCommand { text: "Follow system"; mode: EditorTheme.System }

    readonly property PlayerActions.Command safeMargins: PlayerActions.Command {
        text: "Safe Margins"
        checkable: true
        checked: actions.view.safeMargins
        onActivated: actions.view.safeMargins = !actions.view.safeMargins
    }
    readonly property PlayerActions.Command binList: PlayerActions.Command {
        text: "Media as List"
        checkable: true
        checked: actions.view.binMode === "list"
        onActivated: actions.view.binMode = "list"
    }
    readonly property PlayerActions.Command binGrid: PlayerActions.Command {
        text: "Media as Thumbnails"
        checkable: true
        checked: actions.view.binMode === "grid"
        onActivated: actions.view.binMode = "grid"
    }
    readonly property PlayerActions.Command inspector: PlayerActions.Command {
        text: "Inspector"
        checkable: true
        checked: actions.view.inspectorShown
        onActivated: actions.view.inspectorShown = !actions.view.inspectorShown
    }
    // Cmd-W reaches this through the menu bar's Close item (AppMenuBar.qml),
    // which follows the editor while it has focus.
    readonly property PlayerActions.Command maximizePanel: PlayerActions.Command {
        text: "Maximise Panel Under Pointer"
        key: "`"
        checkable: true
        checked: actions.view.maximized !== ""
        onActivated: actions.view.toggleMaximized()
    }
    readonly property PlayerActions.Command terminal: PlayerActions.Command {
        text: "Terminal"
        key: Qt.platform.os === "osx" ? "Meta+`" : "Ctrl+`"
        keyName: "Ctrl+`"
        enabled: Qt.platform.os !== "windows"
        checkable: true
        checked: actions.view.terminalShown
        onActivated: actions.view.toggleTerminal()
    }
    readonly property PlayerActions.Command tracksSmall: PlayerActions.Command {
        text: "Small Tracks"
        onActivated: actions.view.setTrackHeights(40)
    }
    readonly property PlayerActions.Command tracksMedium: PlayerActions.Command {
        text: "Medium Tracks"
        onActivated: actions.view.setTrackHeights(64)
    }
    readonly property PlayerActions.Command tracksLarge: PlayerActions.Command {
        text: "Large Tracks"
        onActivated: actions.view.setTrackHeights(110)
    }
    readonly property PlayerActions.Command gettingStarted: PlayerActions.Command {
        text: "Getting Started"
        onActivated: actions.view.showGettingStarted()
    }
    readonly property PlayerActions.Command closeEditor: PlayerActions.Command {
        text: "Close Editor"
        onActivated: actions.view.close()
    }

    // Every command, in declaration order: the window's key bindings, the
    // test seam and docs/EDITOR.md's shortcut table (generated from this,
    // checked by ui_editordocs) all come from it.
    readonly property var all: [
        playPause, shuttleBack, shuttleStop, shuttleForward, previousFrame, nextFrame, backSecond,
        forwardSecond, previousEdit, nextEdit, goToStart, goToEnd, loop, markIn, markOut, goToIn, goToOut,
        clearMarks, showSource, showProgram, insertEdit, overwriteEdit, fitToFill, sourceVideo, sourceAudio, selectTool, bladeTool, slipTool, slideTool, rollTool, addMarker, addClipMarker, nextMarker,
        previousMarker, markerList, snapping, rippleMode, overwriteMode, split, rippleDelete, lift, selectAll,
        deselect, moveEarlier, moveLater, addDissolve, removeDissolve, linkClips, unlinkClips, addTitle,
        addVideoTrack, addAudioTrack, undo, redo, importMedia, newProject, openProject, saveProject,
        saveProjectAs, relinkMedia, collectFiles, exportMovie, zoomIn, zoomOut, zoomToFit, themeDark, themeLight, themeSystem, safeMargins,
        binList, binGrid, inspector, closeEditor, gettingStarted, maximizePanel, terminal, tracksSmall, tracksMedium, tracksLarge, exportEdl, importEdl, archiveProject
    ]
    readonly property var keyed: all.filter(command => command.key.length > 0)
}
