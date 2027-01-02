pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

FocusScope {
    id: sheet

    required property var player
    required property var actions
    // The window is too narrow for the transport beside this sheet, so the
    // trim section carries a timeline and Play/Pause of its own.
    property bool carriesTransport: false
    property bool shown: false
    property bool cropMode: false
    property real cropAspect: 0
    signal cropModeRequested(bool enabled)
    signal cropAspectRequested(real aspect)
    property bool dark: false
    property color accentColor: dark ? "#f3f3f4" : "#232428"
    signal closeRequested

    // Export retiming uses the transport's rate window and slider
    // (RateSlider.qml), narrower than the 0.0625x-16x the export command
    // accepts on purpose: the extremes are a debugging capability, not an
    // editorial one, and a slider that reaches them makes every useful value
    // hard to hit.
    // "2×" for the whole speeds, "1.36×" for a grid step in between -- the same
    // rule the transport's rate labels use.
    function formatSpeed(speed) {
        return Number(speed).toFixed(speed % 1 === 0 ? 0 : 2) + "×";
    }

    // Restated from src/jobs.hpp (kGifMaximumOutputSeconds, kGifFramesPerSecond,
    // kGifMaximumWidth) so the sheet names the caps the encoder will actually
    // apply. If those constants move, these move with them.
    readonly property int gifSecondsCap: 15
    readonly property int gifFpsCap: 15
    readonly property int gifWidthCap: 640

    // One live sentence about the selected preset. The MKV case is the reason
    // this is a function and not a string in the model: whether that preset is
    // a copy or a re-encode depends on the retime and the crop, and saying
    // "near-instant, loses nothing" while silently re-encoding would be the
    // one genuinely misleading thing this section could do.
    function formatNote() {
        if (sheet.player.exportObstacle)
            return sheet.player.exportObstacle;
        // What a re-encode does with the source's other tracks.
        const leavesOut = " Uses the audio track that is playing; other audio tracks" + (sheet.player.exportSpeed === 1 ? " and subtitles" : ", subtitles and chapters") + " are left out.";
        switch (sheet.player.exportFormat) {
        case 1:
            return "About half the size of H.264 at the same quality. Plays on Apple devices and current browsers." + leavesOut;
        case 2:
            return "Open and web-native. VP9 has no hardware encoder here, so expect this to take several times longer than the MP4 presets." + leavesOut;
        case 3:
            if (sheet.player.exportStreamCopies)
                return "Copied, not re-encoded: near-instant and lossless, with every audio and subtitle track. The trim start snaps back to the nearest keyframe before your In point; the Out point is exact." + (sheet.player.trimIn > 0 ? " Chapters are kept only when In is at the start." : "");
            return "A copy is not possible with a retime, a crop, or a rotated or flipped picture, because none can be done without new pixels — this will re-encode to H.264 in an MKV. Set speed to 1×, clear the crop and undo View > Rotate or Flip for the instant lossless copy." + leavesOut;
        case 4:
            return "Palette-optimised for far better colour than a default GIF. Capped at " + sheet.gifSecondsCap + " s, " + sheet.gifFpsCap + " fps and " + sheet.gifWidthCap + " px wide, and silent — GIF carries no audio or subtitles.";
        default:
            return "The safe default: hardware-encoded H.264 that plays essentially everywhere." + leavesOut;
        }
    }

    function formatTime(seconds) {
        if (!isFinite(seconds) || seconds < 0)
            seconds = 0;
        const total = Math.floor(seconds);
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const secs = total % 60;
        return hours > 0 ? hours + ":" + String(minutes).padStart(2, "0") + ":" + String(secs).padStart(2, "0") : minutes + ":" + String(secs).padStart(2, "0");
    }

    // A label and the LanguagePicker it names.
    component LanguageRow: RowLayout {
        property string label
        property alias languages: picker.model
        property alias code: picker.code
        property alias shownText: picker.displayText
        signal chosen(string code)
        function nameOf(code) {
            return picker.nameOf(code);
        }

        width: parent.width
        spacing: 10

        AppText {
            text: parent.label
            color: sheet.foreground
            font.pixelSize: 15
            Layout.fillWidth: true
        }

        LanguagePicker {
            id: picker
            Accessible.name: parent.label
            dark: sheet.dark
            foreground: sheet.foreground
            surface: sheet.quietSurface
            enabled: !sheet.player.captioning
            opacity: enabled || !sheet.shown ? 1 : 0.4
            Layout.preferredWidth: 168
            onChosen: code => parent.chosen(code)
        }
    }

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: dark ? "#aeb0b7" : "#686a70"
    readonly property color separator: dark ? "#1effffff" : "#12000000"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"

    width: Math.min(340, parent ? parent.width - 24 : 340)
    opacity: shown ? 1 : 0
    enabled: shown
    visible: opacity > 0
    activeFocusOnTab: shown
    Accessible.role: Accessible.Grouping
    Accessible.name: "Quick Edit"

    // Reduce Motion: the sheet dissolves in place instead of sliding.
    transform: Translate {
        x: sheet.shown || appHost.reduceMotion ? 0 : sheet.width + 28
        Behavior on x {
            NumberAnimation {
                duration: 220
                easing.type: Easing.OutCubic
            }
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
        color: sheet.dark ? (appHost.reduceTransparency ? "#1d1e22" : "#f21d1e22") : "#fbfbfa"
        border.width: appHost.increaseContrast ? 1 : 0
        border.color: sheet.secondary
    }

    // The panel is an opaque surface over the video, so a wheel on it must
    // not reach the window's scroll-gesture handler underneath. The Flickable
    // below already consumes the wheel over its own content, but only while
    // it can actually scroll -- when the content fits, and over the header
    // strip, the event would otherwise fall straight through to the picture.
    // The sheet is `enabled: shown`, so this is inert whenever it is closed
    // and video gestures work normally everywhere outside it.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.NoButton
        onWheel: wheel => wheel.accepted = true
    }

    AppText {
        id: title
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.topMargin: 20
        anchors.leftMargin: 22
        text: "Quick Edit"
        color: sheet.foreground
        font.pixelSize: 18
        font.weight: Font.DemiBold
    }

    IconButton {
        id: closeButton
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: 14
        anchors.topMargin: 13
        iconName: "close"
        iconColor: sheet.foreground
        hoverColor: sheet.dark ? "#22ffffff" : "#10000000"
        pressedColor: sheet.dark ? "#38ffffff" : "#1c000000"
        accessibleName: "Close Quick Edit"
        toolTip: "Close (Escape)"
        onClicked: sheet.closeRequested()
    }

    Flickable {
        objectName: "quickEditScroll"
        id: scroller
        anchors.top: title.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.topMargin: 17
        anchors.leftMargin: 22
        // The scroll bar has the sheet's margin to itself.
        anchors.rightMargin: 6
        anchors.bottomMargin: 17
        contentWidth: width
        contentHeight: editColumn.implicitHeight
        clip: true
        // Below-the-fold sections stay in the accessibility tree
        // (window_manager.cpp, keepScrolledChildren).
        readonly property bool accessibleKeepsChildren: true
        Component.onCompleted: Qt.callLater(() => appHost.keepInAccessibilityTree(scroller))
        boundsBehavior: Flickable.StopAtBounds

        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
            // The sheet's lower sections can sit below the window's edge,
            // where AppKit's tree leaves them out; this is the control a
            // VoiceOver user scrolls them in with (Increase/Decrease).
            Accessible.name: "Quick Edit options"
        }

        // Keyboard focus scrolls itself into view, so Tab can reach the
        // sections below the fold and the focus ring is never off the glass.
        readonly property Item focusedItem: sheet.Window.activeFocusItem
        onFocusedItemChanged: {
            let item = focusedItem;
            while (item && item.parent !== editColumn)
                item = item.parent;
            if (!item)
                return;
            const top = focusedItem.mapToItem(editColumn, 0, 0).y;
            const bottom = top + focusedItem.height;
            if (top < contentY)
                contentY = Math.max(0, top - 12);
            else if (bottom > contentY + height)
                contentY = Math.min(contentHeight - height, bottom - height + 12);
        }

        Column {
            id: editColumn
            width: scroller.width - 16
            spacing: 0

            AppText {
                text: "TRIM & EXPORT"
                Accessible.role: Accessible.Heading
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Item {
                width: 1
                height: 13
            }

            // The transport's own dark material, in both appearances: its
            // glyphs and timeline are drawn for it.
            Rectangle {
                visible: sheet.carriesTransport
                width: parent.width
                height: 44
                radius: 12
                color: "#1b1b1e"

                IconButton {
                    id: sheetPlayButton
                    anchors.left: parent.left
                    anchors.leftMargin: 6
                    anchors.verticalCenter: parent.verticalCenter
                    compact: true
                    iconName: sheet.player.playing ? "pause" : "play"
                    accessibleName: sheet.actions.playPause.text
                    toolTip: accessibleName + " (" + sheet.actions.playPause.keyName + ")"
                    onClicked: sheet.actions.playPause.trigger()
                }

                Scrubber {
                    id: sheetTimeline
                    objectName: "sheetTimeline"
                    anchors.left: sheetPlayButton.right
                    anchors.right: sheetElapsed.left
                    anchors.leftMargin: 4
                    anchors.rightMargin: 4
                    anchors.verticalCenter: parent.verticalCenter
                    height: 24
                    to: Math.max(1, sheet.player.duration)
                    stepSize: appSettings.seekStepSeconds
                    // Not visible, not following: as the transport's.
                    mediaPosition: visible ? sheet.player.position : 0
                    accessibleValueText: sheetElapsed.text + " of " + sheet.formatTime(sheet.player.duration)
                    source: sheet.player.source
                    hoverTimeText: sheet.player.duration > 0 ? sheet.formatTime(hoverSeconds) : ""
                    chapters: sheet.player.chapters
                    loopStart: sheet.player.loopStart
                    loopEnd: sheet.player.loopEnd
                    onLoopPointRequested: (end, seconds) => sheet.actions.setLoopEnd(end, seconds)
                    onLoopRequested: (start, end) => sheet.player.setLoop(start, end)
                    onLoopClearRequested: sheet.actions.clearLoop.trigger()
                    onPreviewSeekRequested: seconds => sheet.player.previewSeekTo(seconds)
                    onSeekRequested: seconds => sheet.player.endScrub(seconds)
                    onScrubbingChanged: {
                        if (scrubbing)
                            sheet.player.beginScrub();
                    }
                }

                AppText {
                    id: sheetElapsed
                    anchors.right: parent.right
                    anchors.rightMargin: 14
                    anchors.verticalCenter: parent.verticalCenter
                    text: sheet.formatTime(sheetTimeline.displayPosition)
                    color: "#ffffff"
                    font.pixelSize: 11
                    font.weight: Font.Medium
                    Accessible.ignored: true
                }
            }

            Item {
                visible: sheet.carriesTransport
                width: 1
                height: 10
            }

            RowLayout {
                width: parent.width
                spacing: 8

                QuietButton {
                    text: "Set In  " + sheet.formatTime(sheet.player.trimIn)
                    accessibleName: "Set trim start to current position"
                    foreground: sheet.foreground
                    selectedColor: sheet.quietSurface
                    hoverColor: sheet.quietSurface
                    pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                    Layout.fillWidth: true
                    onClicked: sheet.player.setTrimIn(sheet.player.position)
                }

                QuietButton {
                    // No Out and no known length: the export runs to the end.
                    text: "Set Out  " + (sheet.player.trimOut > 0 || sheet.player.duration > 0 ? sheet.formatTime(sheet.player.trimOut) : "End")
                    accessibleName: "Set trim end to current position"
                    foreground: sheet.foreground
                    selectedColor: sheet.quietSurface
                    hoverColor: sheet.quietSurface
                    pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                    Layout.fillWidth: true
                    onClicked: sheet.player.setTrimOut(sheet.player.position)
                }
            }

            Item {
                width: 1
                height: 14
            }

            RowLayout {
                width: parent.width
                spacing: 10

                AppText {
                    text: "Export speed"
                    color: sheet.foreground
                    font.pixelSize: 15
                    Layout.fillWidth: true
                }

                AppText {
                    text: sheet.formatSpeed(sheet.player.exportSpeed)
                    color: sheet.foreground
                    font.pixelSize: 14
                    font.weight: Font.DemiBold
                }
            }

            RateSlider {
                id: exportSpeedSlider
                width: parent.width
                height: 32
                live: true
                Accessible.name: "Export speed"
                rate: sheet.player.exportSpeed
                trackColor: sheet.quietSurface
                fillColor: sheet.accentColor
                onRateMoved: speed => sheet.player.setExportSpeed(speed)

                handle: Rectangle {
                    x: exportSpeedSlider.leftPadding + exportSpeedSlider.visualPosition * (exportSpeedSlider.availableWidth - width)
                    y: exportSpeedSlider.topPadding + exportSpeedSlider.availableHeight / 2 - height / 2
                    implicitWidth: 10
                    implicitHeight: 10
                    radius: 5
                    color: sheet.dark ? "white" : "#26282d"
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: -3
                        radius: width / 2
                        color: "transparent"
                        border.width: exportSpeedSlider.activeFocus ? 2 : 0
                        border.color: "#8b8c91"
                    }
                }
            }

            Item {
                width: 1
                height: 4
            }

            // Unlike the transport popup's centred mini-chips: inside this
            // sheet a row of choices is a full-width band of equal segments.
            RowLayout {
                width: parent.width
                spacing: 3

                Repeater {
                    model: [0.5, 1, 1.5, 2, 4]

                    QuietButton {
                        required property real modelData

                        Layout.fillWidth: true
                        text: Number(modelData).toString()
                        accessibleName: "Export at " + sheet.formatSpeed(modelData)
                        exclusive: true
                        compact: true
                        foreground: sheet.foreground
                        selectedForeground: sheet.foreground
                        selectedColor: sheet.quietSurface
                        hoverColor: sheet.quietSurface
                        pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                        selected: Math.abs(sheet.player.exportSpeed - modelData) < 1e-9
                        onClicked: sheet.player.setExportSpeed(modelData)
                    }
                }
            }

            Item {
                width: 1
                height: 6
            }

            RowLayout {
                width: parent.width
                height: 44

                Column {
                    Layout.fillWidth: true
                    spacing: 2
                    AppText {
                        text: "Preserve pitch"
                        color: sheet.foreground
                        font.pixelSize: 15
                    }
                    AppText {
                        text: "Keeps voices natural in the exported file"
                        color: sheet.secondary
                        font.pixelSize: 12
                    }
                }

                Switch {
                    id: pitchSwitch
                    text: ""
                    // A Switch normally learns its width from its contentItem,
                    // which the default style pads by the indicator's width.
                    // This one has an empty contentItem, so without an explicit
                    // size the control collapses to its padding and the
                    // indicator is drawn outside the only area that accepts
                    // clicks -- the switch looks right and does nothing. State
                    // the indicator's size here so the two coincide.
                    padding: 0
                    implicitWidth: 42
                    implicitHeight: 24
                    focusPolicy: Qt.TabFocus
                    // Before the window's Space (play and pause) takes it.
                    Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Space
                    Accessible.name: "Preserve audio pitch in the export"
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()
                    // Not onToggled: VoiceOver's press emits no toggled().
                    onCheckedChanged: {
                        if (checked !== sheet.player.exportPreservePitch)
                            sheet.player.setExportPreservePitch(checked);
                    }

                    Binding {
                        target: pitchSwitch
                        property: "checked"
                        value: sheet.player.exportPreservePitch
                        when: !pitchSwitch.down
                        restoreMode: Binding.RestoreNone
                    }

                    indicator: Rectangle {
                        implicitWidth: 42
                        implicitHeight: 24
                        x: pitchSwitch.width - width
                        y: (pitchSwitch.height - height) / 2
                        radius: height / 2
                        color: pitchSwitch.checked ? sheet.accentColor : sheet.quietSurface

                        Rectangle {
                            width: 18
                            height: 18
                            y: 3
                            x: pitchSwitch.checked ? parent.width - width - 3 : 3
                            radius: 9
                            color: !pitchSwitch.checked ? sheet.secondary : sheet.dark ? "#17181b" : "#ffffff"
                            Behavior on x {
                                NumberAnimation {
                                    duration: 130
                                    easing.type: Easing.OutCubic
                                }
                            }
                        }
                    }

                    contentItem: Item {}
                }
            }

            Item {
                width: 1
                height: 12
            }

            // Format presets. Deliberately five named destinations, not a
            // codec picker: the choice a user is actually making here is
            // "where is this file going" -- a phone, a web page, an archive,
            // a chat window -- and each row already implies its own codec
            // pair. Two columns of wide chips rather than the five-across
            // band the speed row uses, because these labels are words.
            AppText {
                text: "Format"
                color: sheet.foreground
                font.pixelSize: 15
            }

            Item {
                width: 1
                height: 8
            }

            Grid {
                width: parent.width
                columns: 2
                spacing: 3

                Repeater {
                    // Labels and values only; every note is produced live by
                    // formatNote() below, because the MKV one has to change
                    // as soon as a retime or a crop makes a copy illegal.
                    model: [
                        {
                            label: "MP4 · H.264",
                            value: 0
                        },
                        {
                            label: "MP4 · HEVC",
                            value: 1
                        },
                        {
                            label: "WebM · VP9",
                            value: 2
                        },
                        {
                            label: "MKV · Copy",
                            value: 3
                        },
                        {
                            label: "GIF",
                            value: 4
                        }
                    ]

                    QuietButton {
                        required property var modelData

                        width: (parent.width - 3) / 2
                        text: modelData.label
                        accessibleName: "Export as " + modelData.label
                        exclusive: true
                        compact: true
                        foreground: sheet.foreground
                        selectedForeground: sheet.foreground
                        selectedColor: sheet.quietSurface
                        hoverColor: sheet.quietSurface
                        pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                        selected: sheet.player.exportFormat === modelData.value
                        onClicked: sheet.player.setExportFormat(modelData.value)
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            // For an HDR source that is encoded again. Only HEVC can stay HDR,
            // so only there is it a choice.
            RowLayout {
                objectName: "exportHdrChoice"
                width: parent.width
                height: visible ? implicitHeight + 8 : 0
                spacing: 3
                visible: sheet.player.videoHdr && sheet.player.exportFormat === 1

                Repeater {
                    model: [
                        {
                            label: "Keep HDR",
                            value: true
                        },
                        {
                            label: "Convert to SDR",
                            value: false
                        }
                    ]

                    QuietButton {
                        required property var modelData

                        Layout.fillWidth: true
                        Layout.preferredWidth: 1
                        Layout.alignment: Qt.AlignTop
                        text: modelData.label
                        accessibleName: modelData.value ? "Keep HDR in the exported file" : "Convert the exported file to SDR"
                        exclusive: true
                        compact: true
                        foreground: sheet.foreground
                        selectedForeground: sheet.foreground
                        selectedColor: sheet.quietSurface
                        hoverColor: sheet.quietSurface
                        pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                        selected: sheet.player.exportKeepHdr === modelData.value
                        onClicked: sheet.player.setExportKeepHdr(modelData.value)
                    }
                }
            }

            AppText {
                objectName: "exportSdrNote"
                width: parent.width
                height: visible ? implicitHeight + 8 : 0
                visible: sheet.player.videoHdr && !sheet.player.exportStreamCopies && sheet.player.exportFormat !== 1
                text: "Converted to SDR, so it looks right everywhere."
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                color: sheet.foreground
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            // The note for the SELECTED preset only. Showing five notes at
            // once would turn the section into a manual; showing the one that
            // applies turns it into an answer.
            AppText {
                width: parent.width
                text: sheet.formatNote()
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 9
            }

            QuietButton {
                width: parent.width
                // Name the retiming on the button itself: the speed control is
                // a few rows up and scrolls out of sight, so this is the last
                // place the consequence can still be seen before it happens.
                text: sheet.player.exporting ? "Cancel Export" : (sheet.player.exportSpeed === 1 ? "Export Selection" : "Export Selection at " + sheet.formatSpeed(sheet.player.exportSpeed))
                accessibleName: sheet.player.exporting ? "Cancel video export" : text
                foreground: sheet.dark ? "#17181b" : "#ffffff"
                selectedForeground: foreground
                selectedColor: sheet.accentColor
                hoverColor: sheet.accentColor
                selected: true
                enabled: sheet.player.exporting || (sheet.player.hasMedia && !sheet.player.captioning && !sheet.player.exportObstacle)
                opacity: enabled || !sheet.shown ? 1 : 0.4
                onClicked: {
                    if (sheet.player.exporting)
                        sheet.player.cancelExport();
                    else
                        sheet.player.exportSelection();
                }
            }

            Item {
                width: 1
                height: exportFeedback.visible ? 8 : 0
            }

            AppText {
                id: exportFeedback
                width: parent.width
                text: sheet.player.exportStatus
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                visible: text.length > 0
                height: visible ? implicitHeight : 0
                color: sheet.secondary
                font.pixelSize: 13
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 22
            }
            Rectangle {
                width: parent.width
                height: 1
                color: sheet.separator
            }
            Item {
                width: 1
                height: 22
            }

            AppText {
                text: "CROP"
                Accessible.role: Accessible.Heading
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Item {
                width: 1
                height: 13
            }

            RowLayout {
                width: parent.width
                spacing: 8

                QuietButton {
                    text: sheet.cropMode ? "Done" : "Adjust Crop"
                    accessibleName: sheet.cropMode ? "Finish adjusting the crop rectangle" : "Draw a crop rectangle over the video"
                    foreground: sheet.cropMode ? (sheet.dark ? "#17181b" : "#ffffff") : sheet.foreground
                    selectedForeground: foreground
                    selectedColor: sheet.cropMode ? sheet.accentColor : sheet.quietSurface
                    hoverColor: sheet.cropMode ? sheet.accentColor : sheet.quietSurface
                    pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                    selected: sheet.cropMode
                    Layout.fillWidth: true
                    enabled: sheet.player.hasMedia
                    onClicked: sheet.cropModeRequested(!sheet.cropMode)
                }

                QuietButton {
                    text: "Reset"
                    accessibleName: "Reset the crop to the whole frame"
                    foreground: sheet.foreground
                    selectedColor: sheet.quietSurface
                    hoverColor: sheet.quietSurface
                    pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                    Layout.fillWidth: true
                    enabled: sheet.player.cropActive
                    onClicked: {
                        sheet.cropAspectRequested(0);
                        sheet.player.resetCrop();
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            // Aspect presets constrain the rectangle as the viewer SEES it,
            // which is why they are ratios of displayed pixels rather than of
            // coded ones -- on an anamorphic source those differ, and the one
            // the user means is the one on screen.
            RowLayout {
                width: parent.width
                spacing: 3

                Repeater {
                    model: [
                        {
                            label: "Free",
                            value: 0
                        },
                        {
                            label: "16:9",
                            value: 16 / 9
                        },
                        {
                            label: "1:1",
                            value: 1
                        },
                        {
                            label: "9:16",
                            value: 9 / 16
                        }
                    ]

                    QuietButton {
                        required property var modelData

                        Layout.fillWidth: true
                        text: modelData.label
                        accessibleName: modelData.value === 0 ? "Crop freely" : "Constrain the crop to " + modelData.label
                        exclusive: true
                        compact: true
                        foreground: sheet.foreground
                        selectedForeground: sheet.foreground
                        selectedColor: sheet.quietSurface
                        hoverColor: sheet.quietSurface
                        pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                        selected: Math.abs(sheet.cropAspect - modelData.value) < 1e-6
                        onClicked: sheet.cropAspectRequested(modelData.value)
                    }
                }
            }

            Item {
                width: 1
                height: 10
            }

            AppText {
                width: parent.width
                // States the one thing about this feature a user could
                // otherwise get wrong: the picture keeps playing uncropped,
                // and the rectangle is what the exported file will contain.
                text: sheet.player.cropActive ? "The bright region is what the export will contain. Playback stays uncropped — the rectangle is the preview." : "Crop the exported file without re-framing playback. Drag the edges or corners of the rectangle over the video."
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 22
            }
            Rectangle {
                width: parent.width
                height: 1
                color: sheet.separator
            }
            Item {
                width: 1
                height: 22
            }

            AppText {
                text: "CAPTIONS"
                Accessible.role: Accessible.Heading
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Item {
                width: 1
                height: 13
            }

            AppText {
                width: parent.width
                text: sheet.player.captionStatus.length > 0 ? sheet.player.captionStatus : "Create private, on-device subtitles."
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                color: sheet.secondary
                font.pixelSize: 13
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 12
            }

            LanguageRow {
                label: "Spoken language"
                languages: sheet.player.captionLanguages
                code: sheet.player.captionLanguage
                // What listening found, until another language is chosen.
                shownText: code === "" && sheet.player.detectedCaptionLanguage !== ""
                    ? nameOf(sheet.player.detectedCaptionLanguage) + " (detected)" : nameOf(code)
                onChosen: code => sheet.player.captionLanguage = code
            }

            Item {
                width: 1
                height: 6
            }

            LanguageRow {
                label: "Translate to"
                languages: sheet.player.captionTranslations
                code: sheet.player.captionTranslation
                onChosen: code => appSettings.captionTranslation = code
            }

            AppText {
                width: parent.width
                text: sheet.player.captionTranslationNote
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                visible: text.length > 0
                topPadding: 6
                color: sheet.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 10
            }

            QuietButton {
                width: parent.width
                text: sheet.player.captioning ? "Cancel" : "Generate Captions"
                accessibleName: text
                foreground: sheet.foreground
                selectedColor: sheet.quietSurface
                hoverColor: sheet.quietSurface
                pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
                enabled: sheet.player.captioning || (sheet.player.hasMedia && !sheet.player.exporting)
                opacity: enabled || !sheet.shown ? 1 : 0.4
                onClicked: {
                    if (sheet.player.captioning)
                        sheet.player.cancelCaptioning();
                    else
                        sheet.player.generateCaptions();
                }
            }

            Item {
                width: 1
                height: 12
            }

            CaptionModelPanel {
                width: parent.width
                foreground: sheet.foreground
                secondary: sheet.secondary
                surface: sheet.quietSurface
                pressedColor: sheet.dark ? "#38ffffff" : "#18000000"
            }

            Item {
                width: 1
                height: 8
            }
        }
    }
}
