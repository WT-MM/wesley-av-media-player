pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs

// Export: a preset, the range, then a file. While exporting, the sheet
// shows progress (FFmpeg's own -progress report) and can cancel.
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
    closePolicy: editor.exporting ? Popup.NoAutoClose : Popup.CloseOnEscape | Popup.CloseOnPressOutside

    background: Rectangle {
        radius: 10
        color: sheet.theme.raised
        border.color: sheet.theme.hairlineStrong
    }
    Overlay.modal: Rectangle {
        color: sheet.theme.dark ? "#66000000" : "#33000000"
    }

    readonly property var presets: [
        { value: 0, title: "MP4 · H.264", note: "Hardware-encoded; plays everywhere." },
        { value: 1, title: "MP4 · HEVC", note: "About half the size; Apple devices and current browsers." },
        { value: 2, title: "WebM · VP9", note: "Open and web-native; software encode, slower." },
        { value: 3, title: "MKV · Copy", note: "No re-encode when every cut is on a keyframe of matching sources; otherwise H.264." }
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
            visible: !sheet.editor.exporting
            width: parent.width
            spacing: 6
            Repeater {
                model: sheet.presets
                AbstractButton {
                    id: preset
                    required property var modelData
                    readonly property bool chosen: sheet.editor.exportFormat === modelData.value
                    width: parent.width
                    height: 44
                    hoverEnabled: true
                    focusPolicy: Qt.TabFocus
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: modelData.title + ". " + modelData.note
                    Accessible.checked: chosen
                    onClicked: sheet.editor.exportFormat = modelData.value
                    background: Rectangle {
                        radius: 7
                        color: preset.chosen ? sheet.theme.accentSoft : preset.hovered ? sheet.theme.hover : "transparent"
                        border.color: preset.chosen ? sheet.theme.accent : preset.visualFocus ? sheet.theme.focusRing : sheet.theme.hairline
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
                            text: preset.modelData.note
                            color: sheet.theme.text2
                            font.pixelSize: sheet.theme.small
                            elide: Text.ElideRight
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

        // ---- Exporting ------------------------------------------------------
        Column {
            visible: sheet.editor.exporting
            width: parent.width
            spacing: 6
            ProgressBar {
                id: bar
                width: parent.width
                value: sheet.editor.exportProgress
                Accessible.name: "Export progress"
                background: Rectangle {
                    implicitHeight: 6
                    radius: 3
                    color: sheet.theme.sunken
                }
                contentItem: Item {
                    Rectangle {
                        width: bar.visualPosition * parent.width
                        height: parent.height
                        radius: 3
                        color: sheet.theme.accent
                    }
                }
            }
            Text {
                width: parent.width
                text: Math.round(sheet.editor.exportProgress * 100) + "%  ·  " + sheet.editor.status
                color: sheet.theme.text2
                font.pixelSize: sheet.theme.small
                elide: Text.ElideRight
            }
        }

        Row {
            anchors.right: parent.right
            spacing: 6
            EditorButton {
                theme: sheet.theme
                label: sheet.editor.exporting ? "Cancel Export" : "Cancel"
                onClicked: {
                    if (sheet.editor.exporting)
                        sheet.editor.cancelExport();
                    else
                        sheet.close();
                }
            }
            AbstractButton {
                id: go
                visible: !sheet.editor.exporting
                text: "Export…"
                implicitWidth: 88
                implicitHeight: 26
                focusPolicy: Qt.TabFocus
                Accessible.role: Accessible.Button
                Accessible.name: "Choose a file and export"
                onClicked: saveDialog.open()
                background: Rectangle {
                    radius: 5
                    color: go.down ? Qt.darker(sheet.theme.accent, 1.15) : sheet.theme.accent
                    border.width: go.visualFocus ? 2 : 0
                    border.color: sheet.theme.focusRing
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
            if (ok)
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
