import QtQuick

// Every command the timeline editor offers, defined once in the same
// Command shape as the player's (PlayerActions.qml): the toolbar buttons,
// the window's key bindings (EditorWindow.qml) and the test seam's
// `editoraction` verb (src/qt/test_seams.cpp) all call trigger().
//
// The editor has no text fields, so its bare keys are safe as window
// shortcuts; Cmd-modified ones are not menu items, so they cannot collide
// with the menu bar's key equivalents.
QtObject {
    id: actions

    required property var editor
    // EditorWindow.qml's root, for dialogs and zoom.
    required property var view

    readonly property bool hasClips: editor.duration > 0
    readonly property bool hasSelection: editor.selectedClip > 0

    readonly property PlayerActions.Command playPause: PlayerActions.Command {
        text: actions.editor.playing ? "Pause" : "Play"
        key: "Space"
        autoRepeat: false
        enabled: actions.hasClips && !actions.editor.exporting
        onActivated: actions.editor.togglePlay()
    }
    readonly property PlayerActions.Command previousFrame: PlayerActions.Command {
        text: "Previous Frame"
        key: "Left"
        keyName: "Left Arrow"
        enabled: actions.hasClips
        onActivated: actions.editor.stepFrames(-1)
    }
    readonly property PlayerActions.Command nextFrame: PlayerActions.Command {
        text: "Next Frame"
        key: "Right"
        keyName: "Right Arrow"
        enabled: actions.hasClips
        onActivated: actions.editor.stepFrames(1)
    }
    readonly property PlayerActions.Command backSecond: PlayerActions.Command {
        text: "Back One Second"
        key: "Shift+Left"
        enabled: actions.hasClips
        onActivated: actions.editor.stepFrames(-Math.round(1 / actions.editor.frameDuration))
    }
    readonly property PlayerActions.Command forwardSecond: PlayerActions.Command {
        text: "Forward One Second"
        key: "Shift+Right"
        enabled: actions.hasClips
        onActivated: actions.editor.stepFrames(Math.round(1 / actions.editor.frameDuration))
    }
    readonly property PlayerActions.Command previousEdit: PlayerActions.Command {
        text: "Previous Edit"
        key: "Up"
        keyName: "Up Arrow"
        enabled: actions.hasClips
        onActivated: actions.editor.jumpToEdit(-1)
    }
    readonly property PlayerActions.Command nextEdit: PlayerActions.Command {
        text: "Next Edit"
        key: "Down"
        keyName: "Down Arrow"
        enabled: actions.hasClips
        onActivated: actions.editor.jumpToEdit(1)
    }
    readonly property PlayerActions.Command goToStart: PlayerActions.Command {
        text: "Go to Start"
        key: "Home"
        enabled: actions.hasClips
        onActivated: actions.editor.setPlayhead(0)
    }
    readonly property PlayerActions.Command goToEnd: PlayerActions.Command {
        text: "Go to End"
        key: "End"
        enabled: actions.hasClips
        onActivated: actions.editor.setPlayhead(actions.editor.duration)
    }
    // Cmd-K, as in Premiere; with a clip selected under the playhead only
    // that clip is cut, otherwise every clip under it.
    readonly property PlayerActions.Command split: PlayerActions.Command {
        text: "Split at Playhead"
        key: "Ctrl+K"
        keyName: "⌘K"
        enabled: actions.hasClips && !actions.editor.exporting
        onActivated: actions.editor.splitAtPlayhead()
    }
    readonly property PlayerActions.Command rippleDelete: PlayerActions.Command {
        text: "Ripple Delete"
        key: "Backspace"
        keyName: "Delete"
        alternateKeys: ["Delete"]
        enabled: actions.hasSelection && !actions.editor.exporting
        onActivated: actions.editor.rippleDeleteSelected()
    }
    readonly property PlayerActions.Command moveEarlier: PlayerActions.Command {
        text: "Move Clip Earlier"
        key: "Alt+Left"
        keyName: "⌥←"
        enabled: actions.hasSelection && !actions.editor.exporting
        onActivated: actions.editor.nudgeSelected(-1)
    }
    readonly property PlayerActions.Command moveLater: PlayerActions.Command {
        text: "Move Clip Later"
        key: "Alt+Right"
        keyName: "⌥→"
        enabled: actions.hasSelection && !actions.editor.exporting
        onActivated: actions.editor.nudgeSelected(1)
    }
    readonly property PlayerActions.Command undo: PlayerActions.Command {
        text: "Undo"
        key: "Ctrl+Z"
        keyName: "⌘Z"
        enabled: actions.editor.canUndo && !actions.editor.exporting
        onActivated: actions.editor.undo()
    }
    readonly property PlayerActions.Command redo: PlayerActions.Command {
        text: "Redo"
        key: "Ctrl+Shift+Z"
        keyName: "⇧⌘Z"
        enabled: actions.editor.canRedo && !actions.editor.exporting
        onActivated: actions.editor.redo()
    }
    readonly property PlayerActions.Command importMedia: PlayerActions.Command {
        text: "Import Media…"
        key: "Ctrl+I"
        keyName: "⌘I"
        onActivated: actions.view.showImportDialog()
    }
    readonly property PlayerActions.Command newProject: PlayerActions.Command {
        text: "New Project"
        enabled: !actions.editor.exporting
        onActivated: actions.editor.newProject()
    }
    readonly property PlayerActions.Command openProject: PlayerActions.Command {
        text: "Open Project…"
        enabled: !actions.editor.exporting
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
    readonly property PlayerActions.Command exportMovie: PlayerActions.Command {
        text: actions.editor.exporting ? "Cancel Export" : "Export…"
        key: "Ctrl+E"
        keyName: "⌘E"
        enabled: actions.editor.exporting || actions.hasClips
        onActivated: {
            if (actions.editor.exporting)
                actions.editor.cancelExport();
            else
                actions.view.showExportDialog();
        }
    }
    readonly property PlayerActions.Command zoomIn: PlayerActions.Command {
        text: "Zoom In"
        key: "="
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
        key: "Shift+Z"
        onActivated: actions.view.zoomToFit()
    }
    // Cmd-W reaches this through the menu bar's Close item (AppMenuBar.qml),
    // which follows the editor while it has focus.
    readonly property PlayerActions.Command closeEditor: PlayerActions.Command {
        text: "Close Editor"
        onActivated: actions.view.close()
    }

    readonly property var all: [
        playPause, previousFrame, nextFrame, backSecond, forwardSecond, previousEdit, nextEdit,
        goToStart, goToEnd, split, rippleDelete, moveEarlier, moveLater, undo, redo, importMedia,
        newProject, openProject, saveProject, saveProjectAs, exportMovie, zoomIn, zoomOut, zoomToFit,
        closeEditor
    ]
    readonly property var keyed: all.filter(command => command.key.length > 0)
}
