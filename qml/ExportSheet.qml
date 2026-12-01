pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs

// Export: a preset, the range, then a file. Exports run one at a time in a
// render queue, listed here with their progress (FFmpeg's own -progress
// report); each can be cancelled, and more can be added while one runs.
Popup {
    id: sheet

    required property var theme
    required property var editor
    property bool range: false
    readonly property bool hasRange: editor.markIn >= 0 && editor.markOut > editor.markIn
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)

    modal: true
    focus: true
    anchors.centerIn: Overlay.overlay
    width: 460
    padding: 18
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    readonly property real length: range && hasRange ? editor.markOut - editor.markIn : editor.duration
    // Escape (or any close) hands focus back to the control that opened it.
    property Item opener: null
    onAboutToShow: opener = parent.Window.window ? parent.Window.window.activeFocusItem : null
    onClosed: if (opener) opener.forceActiveFocus(Qt.TabFocusReason)

    background: Rectangle {
        radius: 10
        color: sheet.theme.raised
        border.color: sheet.theme.hairlineStrong
    }
    Overlay.modal: Rectangle {
        color: sheet.theme.modalScrim
    }

    readonly property var presets: [
        { value: 0, title: "MP4 · H.264", note: "Hardware-encoded; plays everywhere." },
        { value: 1, title: "MP4 · HEVC", note: "About half the size." },
        { value: 2, title: "WebM · VP9", note: "Open, web-native; slower." },
        { value: 3, title: "MKV · Copy", note: "No re-encode where cuts allow." },
        { value: 4, title: "YouTube 1080p", note: "H.264 1920×1080, 12 Mbps." },
        { value: 5, title: "YouTube 4K", note: "H.264 3840×2160, 45 Mbps." },
        { value: 6, title: "ProRes 422 HQ", note: "10-bit, for finishing; large." },
        { value: 7, title: "Audio · AAC", note: "Sound only, .m4a." },
        { value: 8, title: "Audio · WAV", note: "Sound only, 16-bit PCM." },
        { value: 9, title: "GIF", note: "15 fps, 640 wide; 30 s at most." }
    ]

    contentItem: Column {
        spacing: 12
        Text {
            text: sheet.editor.exporting ? "Exporting…" : "Export"
            color: sheet.theme.text
            font.pixelSize: 15
            font.weight: Font.DemiBold
        }

        // ---- Choosing -----------------------------------------------------
        Column {
            width: parent.width
            spacing: 6
            Flow {
                width: parent.width
                spacing: 6
            Repeater {
                model: sheet.presets
                AbstractButton {
                    id: preset
                    required property var modelData
                    readonly property bool chosen: sheet.editor.exportFormat === modelData.value
                    width: (parent.width - 6) / 2
                    height: 44
                    hoverEnabled: true
                    focusPolicy: Qt.TabFocus
                    // A focused button owns Space and Return (docs/ACCESSIBILITY.md).
                    Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                    Keys.onReturnPressed: clicked()
                    Keys.onEnterPressed: clicked()
                    enabled: modelData.value !== 9 || sheet.length <= 30
                    // A radio: bound, and the binding put back after a click.
                    checkable: true
                    checked: chosen
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: modelData.title + ". " + modelData.note
                    Accessible.onPressAction: clicked()
                    onClicked: {
                        sheet.editor.exportFormat = modelData.value;
                        checked = Qt.binding(() => preset.chosen);
                    }
                    background: Rectangle {
                        radius: 7
                        color: preset.chosen ? sheet.theme.accentSoft : preset.hovered ? sheet.theme.hover : sheet.theme.clear
                        border.width: preset.visualFocus ? 2 : 1
                        border.color: preset.visualFocus ? sheet.theme.focusRing : preset.chosen ? sheet.theme.accent : sheet.theme.hairline
                    }
                    contentItem: Column {
                        leftPadding: 12
                        topPadding: 5
                        Text {
                            text: preset.modelData.title
                            color: sheet.theme.text
                            font.pixelSize: sheet.theme.body
                            font.weight: Font.DemiBold
                        }
                        Text {
                            width: preset.width - 24
                            text: preset.enabled ? preset.modelData.note : "Mark a range of 30 s or less."
                            color: sheet.theme.text2
                            font.pixelSize: sheet.theme.small
                            elide: Text.ElideRight
                        }
                    }
                }
            }
            }
            Row {
                spacing: 6
                topPadding: 4
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: "Range"
                    color: sheet.theme.text2
                    font.pixelSize: sheet.theme.body
                    width: 56
                }
                EditorButton {
                    theme: sheet.theme
                    label: "Entire Timeline"
                    active: !sheet.range
                    onClicked: sheet.range = false
                }
                EditorButton {
                    theme: sheet.theme
                    label: "In to Out"
                    active: sheet.range
                    enabled: sheet.hasRange
                    tip: sheet.hasRange ? "Only the part between the In and Out marks" : "Set In (I) and Out (O) marks first"
                    onClicked: sheet.range = true
                }
            }
            Text {
                text: "Length " + sheet.theme.timecode(sheet.range && sheet.hasRange ? sheet.editor.markOut - sheet.editor.markIn : sheet.editor.duration, sheet.fps)
                    + "  ·  " + sheet.editor.formatText
                color: sheet.theme.text3
                font.pixelSize: sheet.theme.small
                font.family: sheet.theme.mono
            }
        }

        // ---- The render queue ---------------------------------------------
        Column {
            visible: sheet.editor.exportQueue.length > 0
            width: parent.width
            spacing: 4
            Row {
                width: parent.width
                Text {
                    width: parent.width - clearDone.width
                    anchors.verticalCenter: parent.verticalCenter
                    text: "RENDER QUEUE"
                    color: sheet.theme.text3
                    font.pixelSize: 10
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.6
                }
                EditorButton {
                    id: clearDone
                    theme: sheet.theme
                    label: "Clear Finished"
                    enabled: !sheet.editor.exporting && sheet.editor.exportQueue.some(j => j.state !== "waiting")
                    onClicked: sheet.editor.clearFinishedExports()
                }
            }
            Repeater {
                model: sheet.editor.exportQueue
                Item {
                    id: job
                    required property var modelData
                    required property int index
                    width: parent.width
                    height: 38
                    Text {
                        id: jobName
                        width: parent.width - cancelJob.width - 8
                        text: job.modelData.name + "  ·  " + job.modelData.preset
                        color: sheet.theme.text
                        font.pixelSize: sheet.theme.small
                        elide: Text.ElideMiddle
                    }
                    ProgressBar {
                        id: bar
                        y: 17
                        width: jobName.width
                        value: job.modelData.progress
                        Accessible.name: job.modelData.name + " progress"
                        background: Rectangle {
                            implicitHeight: 5
                            radius: 2.5
                            color: sheet.theme.sunken
                        }
                        contentItem: Item {
                            Rectangle {
                                width: bar.visualPosition * parent.width
                                height: parent.height
                                radius: 2.5
                                color: job.modelData.state === "failed" ? sheet.theme.errorText : sheet.theme.accent
                            }
                        }
                    }
                    Text {
                        y: 25
                        width: jobName.width
                        text: job.modelData.state === "running" ? Math.round(job.modelData.progress * 100) + "%"
                            : job.modelData.state === "waiting" ? "Waiting" : job.modelData.message
                        color: sheet.theme.text2
                        font.pixelSize: 10
                        elide: Text.ElideRight
                    }
                    EditorButton {
                        id: cancelJob
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        theme: sheet.theme
                        label: "Cancel"
                        tip: "Cancel " + job.modelData.name
                        visible: job.modelData.state === "running" || job.modelData.state === "waiting"
                        onClicked: sheet.editor.cancelQueued(job.index)
                    }
                }
            }
        }

        Row {
            anchors.right: parent.right
            spacing: 6
            EditorButton {
                theme: sheet.theme
                label: "Close"
                tip: sheet.editor.exporting ? "Close; the queue keeps rendering" : "Close"
                onClicked: sheet.close()
            }
            AbstractButton {
                id: go
                text: sheet.editor.exporting ? "Add to Queue…" : "Export…"
                enabled: sheet.editor.exportFormat !== 9 || sheet.length <= 30
                implicitWidth: sheet.editor.exporting ? 118 : 88
                implicitHeight: 26
                focusPolicy: Qt.TabFocus
                // A focused button owns Space and Return (docs/ACCESSIBILITY.md).
                Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
                Accessible.role: Accessible.Button
                Accessible.name: "Choose a file and export"
                onClicked: saveDialog.open()
                background: Rectangle {
                    radius: 5
                    color: go.down ? sheet.theme.accentPressed : sheet.theme.accent
                    border.width: go.visualFocus ? 2 : 0
                    border.color: sheet.theme.accentText
                }
                contentItem: Text {
                    text: go.text
                    color: sheet.theme.accentText
                    font.pixelSize: sheet.theme.body
                    font.weight: Font.DemiBold
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
    }

    // Closes itself when an export it started ends.
    Connections {
        target: sheet.editor
        function onExportFinished(ok, message) {
            // The last one done and nothing else listed: the sheet's job is over.
            if (ok && sheet.editor.exportQueue.length <= 1)
                sheet.close();
        }
    }

    FileDialog {
        id: saveDialog
        title: "Export Timeline"
        fileMode: FileDialog.SaveFile
        defaultSuffix: sheet.editor.exportSuffix().substring(1)
        onAccepted: sheet.editor.exportTo(selectedFile, sheet.range && sheet.hasRange)
    }
}
