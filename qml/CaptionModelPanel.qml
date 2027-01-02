import QtQuick

// The optional better caption model: what it is and costs before anything is
// fetched, then its download. Preferences can also delete it.
Column {
    id: panel

    required property color foreground
    required property color secondary
    required property color surface
    property color pressedColor
    property bool canDelete: false

    readonly property string percent: Math.floor(captionModel.progress * 100) + "%"

    spacing: 8

    AppText {
        width: parent.width
        text: captionModel.verifying ? "Checking the download…"
            : captionModel.downloading ? "Downloading: " + panel.percent + " of " + captionModel.size
            : captionModel.installed ? "Captions use the better model (" + captionModel.size + ")."
            : "A larger model makes better captions in every language. It is a " + captionModel.size + " download from "
              + captionModel.source + " and runs on this "
              // Whisper has the GPU on a Mac only.
              + (Qt.platform.os === "osx" ? "Mac." : "computer, where captions can take longer than the video.")
              + (captionModel.progress > 0 ? " " + panel.percent + " is already here." : "")
        Accessible.role: Accessible.StaticText
        Accessible.name: text
        color: panel.secondary
        font.pixelSize: 12
        wrapMode: Text.WordWrap
    }

    AppText {
        width: parent.width
        visible: text.length > 0
        text: captionModel.error
        Accessible.role: Accessible.StaticText
        Accessible.name: text
        color: panel.foreground
        font.pixelSize: 12
        wrapMode: Text.WordWrap
    }

    Rectangle {
        width: parent.width
        height: 3
        radius: 1.5
        visible: captionModel.downloading
        color: panel.surface
        Rectangle {
            width: parent.width * captionModel.progress
            height: parent.height
            radius: parent.radius
            color: panel.foreground
        }
    }

    component PanelButton: QuietButton {
        accessibleName: text
        foreground: panel.foreground
        selectedColor: panel.surface
        hoverColor: panel.surface
        pressedColor: panel.pressedColor
        compact: true
        width: parent.width
    }

    PanelButton {
        visible: !captionModel.installed
        text: captionModel.downloading ? "Cancel Download"
            : captionModel.progress > 0 ? "Resume Download" : "Download Better Model"
        onClicked: captionModel.downloading ? captionModel.cancel() : captionModel.download()
    }

    PanelButton {
        visible: panel.canDelete && !captionModel.downloading && captionModel.progress > 0
        text: captionModel.installed ? "Delete Better Model" : "Delete Partial Download"
        onClicked: captionModel.remove()
    }
}
