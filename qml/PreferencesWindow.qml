pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

// A small, QuickTime-Preferences-style panel. One column of sections, each a
// header, its controls and a plain-language description, so another
// preference is an append rather than a restructure.
ApplicationWindow {
    id: prefs

    // For the checkboxes and number fields: Qt's controls inherit a font from
    // an ApplicationWindow only.
    font: controlText.font
    AppText {
        id: controlText
        visible: false
        shown: true
    }

    // Every setting here is app-level: `appSettings` holds the one value and
    // every open window follows it live.
    readonly property bool dark: appHost.darkAppearance

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: appHost.increaseContrast ? foreground : dark ? "#aeb0b7" : "#686a70"
    readonly property color quietSurface: dark ? "#20ffffff" : "#0c000000"
    readonly property color accentColor: dark ? "#f3f3f4" : "#232428"
    readonly property var stepPresets: [5, 10, 15, 30]
    // The maximum-volume choices, in percent. 100 is "no amplification at
    // all"; 400 is the native gain stage's own ceiling (kMaximumGain, +12 dB,
    // src/platform/macos/native_audio_render_core.hpp) and nothing above it
    // can be offered. The default is 200.
    readonly property var maxVolumePresets: [100, 125, 150, 200, 300, 400]

    title: "Preferences"
    width: 360
    // Sized to its content: the column is a fixed list of sections with no
    // wrapping surprises, so the window is exactly as tall as they are rather
    // than a number that has to be re-guessed every time a section is
    // appended (which is the whole point of the one-column shape) -- up to
    // the screen's own height, past which the sections scroll rather than
    // run off the bottom of the display. The Math.max floor covers the one
    // frame before the column's children have been laid out.
    // One derived value feeds height, minimum and maximum alike: binding the
    // limits to `height` itself was a binding loop.
    readonly property int panelHeight: Math.min(Math.max(480, Math.round(settingsColumn.implicitHeight + 48)),
                                                Math.max(480, Screen.desktopAvailableHeight - 60))
    height: panelHeight
    minimumWidth: width
    minimumHeight: panelHeight
    maximumWidth: width
    maximumHeight: panelHeight
    color: dark ? "#1d1e22" : "#f5f5f3"
    // A utility panel, not a resizable document window -- matches QuickTime
    // Player's own Preferences window chrome (title bar, close button, no
    // zoom/minimize).
    flags: Qt.Dialog

    Shortcut {
        sequence: "Escape"
        onActivated: prefs.close()
    }
    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: prefs.close()
    }

    Flickable {
        id: prefsScroller
        objectName: "settingsScroll"
        anchors.fill: parent
        contentWidth: width
        contentHeight: settingsColumn.implicitHeight + 48
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        // Sections scrolled out of view stay in the accessibility tree
        // (window_manager.cpp, keepScrolledChildren), and keyboard focus
        // scrolls itself into view.
        readonly property bool accessibleKeepsChildren: true
        Component.onCompleted: Qt.callLater(() => appHost.keepInAccessibilityTree(prefsScroller))
        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
            Accessible.name: "Preferences"
        }
        readonly property Item focusedItem: prefs.activeFocusItem
        onFocusedItemChanged: {
            if (!focusedItem || contentHeight <= height)
                return;
            const top = focusedItem.mapToItem(settingsColumn, 0, 0).y + settingsColumn.y;
            const bottom = top + focusedItem.height;
            if (top < contentY)
                contentY = Math.max(0, top - 12);
            else if (bottom > contentY + height)
                contentY = Math.min(contentHeight - height, bottom - height + 12);
        }

        Column {
            id: settingsColumn
            // Positioned, not anchored to fill: the window's height follows this
            // column's implicit height, so the column must not follow the
            // window's (a binding loop on minimumHeight that froze the window at
            // its 480pt floor and cut the lower sections off).
            x: 24
            y: 24
            width: prefsScroller.width - 48
            // The one gap between sections; within one, 10: the header, its
            // controls, then what they do.
            spacing: 30

            // One group per section, named for VoiceOver's rotor and its
            // group navigation; the header is a heading.
            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Appearance"

                AppText {
                    text: "APPEARANCE"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                RowLayout {
                    width: parent.width
                    spacing: 6

                    Repeater {
                        // In the setting's own order: 0, 1, 2.
                        model: ["Light", "Dark", "System"]

                        QuietButton {
                            required property int index
                            required property string modelData
                            Layout.fillWidth: true
                            text: modelData
                            accessibleName: "Use " + modelData.toLowerCase() + " appearance"
                            exclusive: true
                            foreground: prefs.foreground
                            selectedForeground: prefs.dark ? "#17181b" : "#ffffff"
                            selectedColor: prefs.accentColor
                            hoverColor: prefs.quietSurface
                            pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                            selected: appSettings.appearance === index
                            onClicked: appSettings.appearance = index
                        }
                    }
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "When a video ends"

                AppText {
                    text: "WHEN A VIDEO ENDS"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                RowLayout {
                    width: parent.width
                    spacing: 6

                    Repeater {
                        // In the setting's own order: 0, 1, 2 (wam::AtEnd).
                        model: [["Stop", "Stop on the last frame"],
                                ["Play next", "Play the next video in the folder"],
                                ["Loop", "Loop the video"]]

                        QuietButton {
                            required property int index
                            required property var modelData
                            objectName: "atEnd" + index
                            Layout.fillWidth: true
                            text: modelData[0]
                            accessibleName: modelData[1]
                            exclusive: true
                            foreground: prefs.foreground
                            selectedForeground: prefs.dark ? "#17181b" : "#ffffff"
                            selectedColor: prefs.accentColor
                            hoverColor: prefs.quietSurface
                            pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                            selected: appSettings.atEnd === index
                            onClicked: appSettings.atEnd = index
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "Stop leaves the last frame on screen. Play next follows the folder in name order. A queue you build yourself always plays through. Loop This Video and Repeat All in the Playback menu change one window only."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Seek step"

                AppText {
                    text: "SEEK STEP"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                RowLayout {
                    width: parent.width
                    spacing: 6

                    Repeater {
                        model: prefs.stepPresets

                        QuietButton {
                            required property int modelData
                            Layout.fillWidth: true
                            text: modelData + "s"
                            accessibleName: "Set seek step to " + modelData + " seconds"
                            exclusive: true
                            foreground: prefs.foreground
                            selectedForeground: prefs.dark ? "#17181b" : "#ffffff"
                            selectedColor: prefs.accentColor
                            hoverColor: prefs.quietSurface
                            pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                            selected: appSettings.seekStepSeconds === modelData
                            onClicked: appSettings.seekStepSeconds = modelData
                        }
                    }
                }

                RowLayout {
                    width: parent.width
                    spacing: 10

                    AppText {
                        text: "Custom"
                        color: prefs.foreground
                        font.pixelSize: 13
                        Layout.fillWidth: true
                    }

                    SpinBox {
                        id: customSpin
                        from: appSettings.minimumSeekStepSeconds
                        to: appSettings.maximumSeekStepSeconds
                        stepSize: 1
                        editable: true
                        focusPolicy: Qt.StrongFocus
                        Accessible.name: "Custom seek step in seconds"
                // The editable field inside is what takes keyboard focus; it
                // carries the same name rather than reading as a blank field.
                Component.onCompleted: contentItem.Accessible.name = "Custom seek step in seconds"

                        textFromValue: (value, locale) => value + "s"
                        valueFromText: (text, locale) => {
                            const parsed = parseInt(text, 10);
                            return isNaN(parsed) ? customSpin.value : Math.max(customSpin.from, Math.min(customSpin.to, parsed));
                        }
                        onValueModified: appSettings.seekStepSeconds = value

                        palette.text: prefs.foreground
                        palette.windowText: prefs.foreground
                        palette.buttonText: prefs.foreground
                        palette.base: prefs.quietSurface
                        palette.window: prefs.quietSurface

                        Binding {
                            target: customSpin
                            property: "value"
                            value: appSettings.seekStepSeconds
                            when: !customSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "How far the Left/Right arrow keys and the transport's skip buttons move."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Window"

                AppText {
                    text: "WINDOW"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: hugsVideoCheck
                    text: "Window hugs the video"
                    Accessible.name: "Window hugs the video"
                    // Initial declarative binding for the value at creation time.
                    // AbstractButton's own click handling does a direct imperative
                    // write to `checked` on every toggle, which -- per ordinary QML
                    // property semantics -- detaches this binding the first time the
                    // box is clicked (the same hazard the seek-step SpinBox above
                    // guards against for its own `value` via a `when` clause). A
                    // plain Binding element would stay
                    // detached forever after that first click. The Connections below
                    // is what keeps this box honest afterward: it does not depend on
                    // any binding surviving, it just re-writes `checked` imperatively
                    // every time the setting's real value changes, including
                    // changes made from the View menu while this window is open.
                    checked: appSettings.windowHugsVideo
                    // onCheckedChanged, not onToggled: VoiceOver flips the box through
                    // AbstractButton directly, which emits no toggled().
                    onCheckedChanged: appSettings.windowHugsVideo = checked
                    // AppKit\'s AXPress reaches Qt as a bare press signal that a
                    // CheckBox ignores; VoiceOver\'s VO-Space would do nothing.
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onWindowHugsVideoChanged() {
                            hugsVideoCheck.checked = appSettings.windowHugsVideo;
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "Keep the window hugging the video with no letterbox bars, the way QuickTime Player does. Off allows free-form resizing that can show bars."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Playback speed"

                AppText {
                    text: "PLAYBACK SPEED"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: preservePitchCheck
                    text: "Preserve pitch at other speeds"
                    Accessible.name: "Preserve pitch at other speeds"
                    // Same binding hazard, same guard as the box above: the first
                    // click detaches the declarative binding, so the Connections
                    // below re-writes `checked` from the setting's real value
                    // whenever it changes for any other reason.
                    checked: appSettings.preservePitch
                    // onCheckedChanged, not onToggled: VoiceOver flips the box through
                    // AbstractButton directly, which emits no toggled().
                    onCheckedChanged: appSettings.preservePitch = checked
                    // AppKit\'s AXPress reaches Qt as a bare press signal that a
                    // CheckBox ignores; VoiceOver\'s VO-Space would do nothing.
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onPreservePitchChanged() {
                            preservePitchCheck.checked = appSettings.preservePitch;
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "Keep voices and music at their natural pitch when you play faster or slower. Off sounds like classic varispeed, where the pitch rises and falls with the speed. Applies while you watch; exporting has its own setting."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Maximum volume"

                AppText {
                    text: "MAXIMUM VOLUME"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                // Two rows of three rather than one row of six: at this panel's fixed
                // 360pt width, six pill buttons wide enough for "125%" do not fit on
                // one line and the labels elide. Three per row leaves every one of
                // them comfortably wider than its text.
                GridLayout {
                    width: parent.width
                    columns: 3
                    rowSpacing: 6
                    columnSpacing: 6

                    Repeater {
                        model: prefs.maxVolumePresets

                        QuietButton {
                            required property int modelData
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            text: modelData + "%"
                            accessibleName: "Set maximum volume to " + modelData + " percent"
                            exclusive: true
                            foreground: prefs.foreground
                            selectedForeground: prefs.dark ? "#17181b" : "#ffffff"
                            selectedColor: prefs.accentColor
                            hoverColor: prefs.quietSurface
                            pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                            // The setting is a normalized multiplier (1.0 = 100%);
                            // these buttons speak percent.
                            selected: Math.round(appSettings.maximumVolume * 100) === modelData
                            onClicked: appSettings.maximumVolume = modelData / 100
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "How far above 100% any window's volume can be pushed. Above 100% this is amplification and loud material can distort. The volume sliders re-scale to match, so the track always spans the whole range with 100% marked on it."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Scrolling"

                AppText {
                    text: "SCROLLING"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: scrollGesturesCheck
                    text: "Scroll over video adjusts volume and seeks"
                    Accessible.name: "Scroll over video adjusts volume and seeks"
                    // Same binding hazard, same guard as the boxes above.
                    checked: appSettings.scrollGesturesEnabled
                    // onCheckedChanged, not onToggled: VoiceOver flips the box through
                    // AbstractButton directly, which emits no toggled().
                    onCheckedChanged: appSettings.scrollGesturesEnabled = checked
                    // AppKit\'s AXPress reaches Qt as a bare press signal that a
                    // CheckBox ignores; VoiceOver\'s VO-Space would do nothing.
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onScrollGesturesEnabledChanged() {
                            scrollGesturesCheck.checked = appSettings.scrollGesturesEnabled;
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "Over the picture:\nScroll up or down: volume\nScroll sideways: move through the timeline\nPinch out: full screen\nPinch in: leave full screen, or actual size\nOff turns the pinches off too."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Accessibility"

                AppText {
                    text: "ACCESSIBILITY"
                    color: prefs.secondary
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: speakSubtitlesCheck
                    text: "Speak subtitles with VoiceOver"
                    // Same binding hazard, same guard as the boxes above.
                    checked: appSettings.speakSubtitles
                    // onCheckedChanged, not onToggled: VoiceOver flips the box through
                    // AbstractButton directly, which emits no toggled().
                    onCheckedChanged: appSettings.speakSubtitles = checked
                    // AppKit\'s AXPress reaches Qt as a bare press signal that a
                    // CheckBox ignores; VoiceOver\'s VO-Space would do nothing.
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onSpeakSubtitlesChanged() {
                            speakSubtitlesCheck.checked = appSettings.speakSubtitles;
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "While VoiceOver or another assistive app is running, speak each new subtitle line as it appears. Lines skipped by a seek are not read out."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Queue"

                AppText {
                    text: "QUEUE"
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    color: prefs.secondary
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: rememberQueueCheck
                    objectName: "rememberQueueCheck"
                    text: "Remember the queue between launches"
                    Accessible.name: "Remember the queue between launches"
                    checked: appSettings.rememberQueue
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()
                    onCheckedChanged: appSettings.rememberQueue = checked

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onRememberQueueChanged() {
                            rememberQueueCheck.checked = appSettings.rememberQueue;
                        }
                    }
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Subtitles"

                AppText {
                    text: "SUBTITLES"
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    color: prefs.secondary
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                component AppearanceSpin: SpinBox {
                    editable: true
                    Component.onCompleted: contentItem.Accessible.name = Accessible.name
                    focusPolicy: Qt.StrongFocus
                    textFromValue: (value, locale) => value + "%"
                    valueFromText: (text, locale) => parseInt(text, 10)
                    validator: IntValidator { bottom: 0; top: 999 }
                }

                RowLayout {
                    width: parent.width
                    spacing: 10
                    AppText {
                        text: "Size"
                        color: prefs.foreground
                        font.pixelSize: 13
                        Layout.fillWidth: true
                    }
                    AppearanceSpin {
                        id: subtitleScaleSpin
                        objectName: "subtitleScaleSpin"
                        from: appSettings.minimumSubtitleScale
                        to: appSettings.maximumSubtitleScale
                        stepSize: appSettings.subtitleScaleStep
                        value: appSettings.subtitleScale
                        Accessible.name: "Subtitle size in percent"
                        onValueModified: appSettings.subtitleScale = value
                    }
                }

                RowLayout {
                    width: parent.width
                    spacing: 10
                    AppText {
                        text: "Raise above the bottom"
                        color: prefs.foreground
                        font.pixelSize: 13
                        Layout.fillWidth: true
                    }
                    AppearanceSpin {
                        id: subtitleRaiseSpin
                        objectName: "subtitleRaiseSpin"
                        from: 0
                        to: appSettings.maximumSubtitleRaise
                        stepSize: appSettings.subtitleRaiseStep
                        value: appSettings.subtitleRaise
                        Accessible.name: "Subtitle raise in percent of the window height"
                        onValueModified: appSettings.subtitleRaise = value
                    }
                }
                // A user edit breaks the value bindings; the menu and keys change the
                // settings too, so re-sync from them.
                Connections {
                    target: appSettings
                    function onSubtitleAppearanceChanged() {
                        subtitleScaleSpin.value = appSettings.subtitleScale;
                        subtitleRaiseSpin.value = appSettings.subtitleRaise;
                    }
                }

                AppText {
                    width: parent.width
                    text: "Size and height of text subtitles, on top of the system caption style. Picture subtitles (PGS, VobSub) keep the size and place the file gives them."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Captions"

                AppText {
                    text: "CAPTIONS"
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    color: prefs.secondary
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CaptionModelPanel {
                    width: parent.width
                    foreground: prefs.foreground
                    secondary: prefs.secondary
                    surface: prefs.quietSurface
                    pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                    canDelete: true
                }
            }

            Column {
                width: parent.width
                spacing: 10
                Accessible.role: Accessible.Grouping
                Accessible.name: "Per-file memory"

                AppText {
                    text: "PER-FILE MEMORY"
                    Accessible.role: Accessible.Heading
                    Accessible.name: text
                    color: prefs.secondary
                    font.pixelSize: 11
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.8
                }

                CheckBox {
                    id: rememberVolumeCheck
                    objectName: "rememberVolumeCheck"
                    text: "Remember each file's volume"
                    Accessible.name: "Remember each file's volume"
                    // Same binding hazard, same guard as the boxes above.
                    checked: appSettings.rememberVolume
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()
                    onCheckedChanged: appSettings.rememberVolume = checked

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onRememberVolumeChanged() {
                            rememberVolumeCheck.checked = appSettings.rememberVolume;
                        }
                    }
                }

                CheckBox {
                    id: rememberSpeedCheck
                    objectName: "rememberSpeedCheck"
                    text: "Remember each file's speed"
                    Accessible.name: "Remember each file's speed"
                    checked: appSettings.rememberSpeed
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()
                    onCheckedChanged: appSettings.rememberSpeed = checked

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onRememberSpeedChanged() {
                            rememberSpeedCheck.checked = appSettings.rememberSpeed;
                        }
                    }
                }

                CheckBox {
                    id: rememberRotationCheck
                    objectName: "rememberRotationCheck"
                    text: "Remember each file's rotation"
                    Accessible.name: "Remember each file's rotation"
                    checked: appSettings.rememberRotation
                    Accessible.onPressAction: toggle()
                    Accessible.onToggleAction: toggle()
                    onCheckedChanged: appSettings.rememberRotation = checked

                    palette.text: prefs.foreground
                    palette.windowText: prefs.foreground

                    Connections {
                        target: appSettings
                        function onRememberRotationChanged() {
                            rememberRotationCheck.checked = appSettings.rememberRotation;
                        }
                    }
                }

                AppText {
                    width: parent.width
                    text: "Each file remembers its audio track, its subtitle choice, its subtitle delay and its loop, and gets them back when you open it again. It can remember its volume, its speed and how you rotated or flipped it too."
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                }
            }
        }
    }
}
