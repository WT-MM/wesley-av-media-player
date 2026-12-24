pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

// A small, QuickTime-Preferences-style panel. One column of sections, each a
// header, a plain-language description and its controls, so another
// preference is an append rather than a restructure.
Window {
    id: prefs

    // Every setting here is app-level: `appSettings` holds the one value and
    // every open window follows it live.
    readonly property bool dark: appHost.darkAppearance

    readonly property color foreground: dark ? "#f4f4f5" : "#17181b"
    readonly property color secondary: dark ? "#aeb0b7" : "#686a70"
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
    // appended (which is the whole point of the one-column shape).
    // The Math.max floor covers the one frame before the column's children
    // have been laid out, where implicitHeight is still 0 and a zero-height
    // window would be shown. Taller than the screen, the window is capped to
    // it and the column scrolls; every size reads `fittedHeight`, never
    // `height`, which AppKit may clamp and so feed back into the binding.
    readonly property int contentHeight: Math.max(480, Math.round(settingsColumn.implicitHeight + 48))
    // Room on this screen below the menu bar and above the Dock, less the
    // titlebar and a margin; 0 before the window has a screen.
    readonly property int screenRoom: Math.min(Screen.height, Screen.desktopAvailableHeight) - 60
    readonly property int fittedHeight: screenRoom > 240 ? Math.min(contentHeight, screenRoom) : contentHeight
    height: fittedHeight
    minimumWidth: width
    minimumHeight: fittedHeight
    maximumWidth: width
    maximumHeight: fittedHeight
    color: dark ? "#1d1e22" : "#f5f5f3"
    // A utility panel, not a resizable document window -- matches QuickTime
    // Player's own Preferences window chrome (title bar, close button, no
    // zoom/minimize).
    flags: Qt.Dialog

    // Which yt-dlp is in use, and its version, is read when the panel opens.
    onVisibleChanged: if (visible) youtube.tools.refreshStatus()

    Shortcut {
        sequence: "Escape"
        onActivated: prefs.close()
    }
    Shortcut {
        // StandardKey.Close can name several key sequences.
        sequences: [StandardKey.Close]
        onActivated: prefs.close()
    }

    Flickable {
        id: settingsFlick
        objectName: "prefsFlick"
        anchors.fill: parent
        contentWidth: width
        contentHeight: prefs.contentHeight
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        ScrollBar.vertical: ScrollBar {}

        Column {
            id: settingsColumn
            x: 24
            y: 24
            width: settingsFlick.width - 48
            spacing: 14

            Text {
                text: "SEEK STEP"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "How far the Left/Right arrow keys and the transport's skip buttons move."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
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

                Text {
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

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "WINDOW"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "Keep the window hugging the video with no letterbox bars, the way QuickTime Player does. Off allows free-form resizing that can show bars."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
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
                onToggled: appSettings.windowHugsVideo = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onWindowHugsVideoChanged() {
                        hugsVideoCheck.checked = appSettings.windowHugsVideo;
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "PLAYBACK SPEED"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "Keep voices and music at their natural pitch when you play faster or slower. Off sounds like classic varispeed, where the pitch rises and falls with the speed. Applies while you watch; exporting has its own setting."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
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
                onToggled: appSettings.preservePitch = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onPreservePitchChanged() {
                        preservePitchCheck.checked = appSettings.preservePitch;
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "MAXIMUM VOLUME"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "How far above 100% any window's volume can be pushed. Above 100% this is amplification and loud material can distort. The volume sliders re-scale to match, so the track always spans the whole range with 100% marked on it."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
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

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "SCROLLING"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "Scroll up and down over the picture to change that window's volume, and sideways to sweep through the timeline. Each window keeps its own level. The controls on the transport bar work the same either way."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
            }

            CheckBox {
                id: scrollGesturesCheck
                text: "Scroll over video adjusts volume and seeks"
                Accessible.name: "Scroll over video adjusts volume and seeks"
                // Same binding hazard, same guard as the boxes above.
                checked: appSettings.scrollGesturesEnabled
                onToggled: appSettings.scrollGesturesEnabled = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onScrollGesturesEnabledChanged() {
                        scrollGesturesCheck.checked = appSettings.scrollGesturesEnabled;
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "NEXT FILE"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "When a file you opened on its own ends, play the next one in its folder, in name order (Episode 2 before Episode 10). Off stops at the end; Next File and Previous File still step through the folder."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
            }

            CheckBox {
                id: autoAdvanceCheck
                objectName: "autoAdvanceCheck"
                text: "Play next file in folder automatically"
                Accessible.name: "Play next file in folder automatically"
                // Same binding hazard, same guard as the boxes above.
                checked: appSettings.autoAdvance
                onToggled: appSettings.autoAdvance = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onAutoAdvanceChanged() {
                        autoAdvanceCheck.checked = appSettings.autoAdvance;
                    }
                }
            }

            CheckBox {
                id: rememberQueueCheck
                objectName: "rememberQueueCheck"
                text: "Remember the queue between launches"
                Accessible.name: "Remember the queue between launches"
                checked: appSettings.rememberQueue
                onToggled: appSettings.rememberQueue = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onRememberQueueChanged() {
                        rememberQueueCheck.checked = appSettings.rememberQueue;
                    }
                }
            }

            Text {
                text: "SUBTITLES"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "Size and height of text subtitles, on top of the system caption style. Picture subtitles (PGS, VobSub) keep the size and place the file gives them."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            component AppearanceSpin: SpinBox {
                editable: true
                focusPolicy: Qt.StrongFocus
                textFromValue: (value, locale) => value + "%"
                valueFromText: (text, locale) => parseInt(text, 10)
                validator: IntValidator { bottom: 0; top: 999 }
            }

            RowLayout {
                width: parent.width
                spacing: 10
                Text {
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
                Text {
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

            Item {
                width: 1
                height: 8
            }

            Text {
                text: "PER-FILE MEMORY"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "Each file remembers its audio track, its subtitle choice and its subtitle delay, and gets them back when you open it again. It can remember its volume and speed too."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            Item {
                width: 1
                height: 2
            }

            CheckBox {
                id: rememberVolumeCheck
                objectName: "rememberVolumeCheck"
                text: "Remember each file's volume"
                Accessible.name: "Remember each file's volume"
                // Same binding hazard, same guard as the boxes above.
                checked: appSettings.rememberVolume
                onToggled: appSettings.rememberVolume = checked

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
                onToggled: appSettings.rememberSpeed = checked

                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onRememberSpeedChanged() {
                        rememberSpeedCheck.checked = appSettings.rememberSpeed;
                    }
                }
            }

            Item {
                width: 1
                height: 8
            }

            // The cache usage and Clear Cache live on the `youtube` context
            // property (src/qt/youtube_service.hpp).
            Text {
                text: "YOUTUBE"
                color: prefs.secondary
                font.pixelSize: 11
                font.weight: Font.DemiBold
                font.letterSpacing: 0.8
            }

            Text {
                width: parent.width
                text: "YouTube links play at once and are saved in the background, so watching again needs no network. WAM gets yt-dlp from GitHub the first time, with your permission, and keeps it up to date."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            CheckBox {
                id: youtubeCacheCheck
                text: "Cache YouTube videos"
                Accessible.name: "Cache YouTube videos"
                // Same binding hazard, same guard as the boxes above.
                checked: appSettings.youtubeCacheEnabled
                onToggled: appSettings.youtubeCacheEnabled = checked
                palette.text: prefs.foreground
                palette.windowText: prefs.foreground

                Connections {
                    target: appSettings
                    function onYoutubeCacheEnabledChanged() {
                        youtubeCacheCheck.checked = appSettings.youtubeCacheEnabled;
                    }
                }
            }

            GridLayout {
                width: parent.width
                columns: 2
                rowSpacing: 6
                columnSpacing: 10

                Text {
                    text: "Keep downloads for"
                    color: prefs.foreground
                    font.pixelSize: 13
                    Layout.fillWidth: true
                }
                SpinBox {
                    id: keepDaysSpin
                    from: 1
                    to: 365
                    editable: true
                    Accessible.name: "Keep YouTube downloads for this many days"
                    textFromValue: (value, locale) => value + (value === 1 ? " day" : " days")
                    valueFromText: (text, locale) => {
                        const parsed = parseInt(text, 10);
                        return isNaN(parsed) ? keepDaysSpin.value : Math.max(1, Math.min(365, parsed));
                    }
                    onValueModified: appSettings.youtubeKeepDays = value
                    palette.text: prefs.foreground
                    palette.base: prefs.quietSurface
                    Binding {
                        target: keepDaysSpin
                        property: "value"
                        value: appSettings.youtubeKeepDays
                        when: !keepDaysSpin.activeFocus
                        restoreMode: Binding.RestoreNone
                    }
                }

                Text {
                    text: "Cache size limit"
                    color: prefs.foreground
                    font.pixelSize: 13
                    Layout.fillWidth: true
                }
                // Half-gigabyte steps: the spin value counts halves (15 = 7.5 GB).
                SpinBox {
                    id: cacheLimitSpin
                    from: 1
                    to: 2000
                    editable: true
                    Accessible.name: "YouTube cache size limit in gigabytes"
                    textFromValue: (value, locale) => (value / 2).toFixed(1) + " GB"
                    valueFromText: (text, locale) => {
                        const parsed = parseFloat(text);
                        return isNaN(parsed) ? cacheLimitSpin.value
                                             : Math.max(1, Math.min(2000, Math.round(parsed * 2)));
                    }
                    onValueModified: appSettings.youtubeCacheLimitGb = value / 2
                    palette.text: prefs.foreground
                    palette.base: prefs.quietSurface
                    Binding {
                        target: cacheLimitSpin
                        property: "value"
                        value: Math.round(appSettings.youtubeCacheLimitGb * 2)
                        when: !cacheLimitSpin.activeFocus
                        restoreMode: Binding.RestoreNone
                    }
                }

                Text {
                    text: "yt-dlp location"
                    color: prefs.foreground
                    font.pixelSize: 13
                    Layout.fillWidth: true
                }
                TextField {
                    id: ytDlpField
                    Layout.preferredWidth: 170
                    placeholderText: "Automatic"
                    text: appSettings.youtubeYtDlpPath
                    selectByMouse: true
                    Accessible.name: "Path to yt-dlp, empty to search automatically"
                    color: prefs.foreground
                    onEditingFinished: appSettings.youtubeYtDlpPath = text
                }

                Text {
                    // Short enough for the label column beside a 170pt combo.
                    text: "Browser cookies"
                    color: prefs.foreground
                    font.pixelSize: 13
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                ComboBox {
                    id: cookiesBrowserCombo
                    objectName: "youtubeCookiesCombo"
                    Layout.preferredWidth: 170
                    // "" is Off; the rest are the browser names yt-dlp takes.
                    readonly property var values: [""].concat(appSettings.youtubeCookieBrowsers)
                    model: values.map(name => name.length === 0 ? "Off" : name.charAt(0).toUpperCase() + name.slice(1))
                    Accessible.name: "Use YouTube cookies from this browser"
                    onActivated: index => appSettings.youtubeCookiesBrowser = values[index]
                    // The Basic popup paints its background from a palette this
                    // window does not set, so the list showed the controls under
                    // it; an opaque, theme-coloured one covers its full height.
                    popup.background: Rectangle {
                        color: prefs.dark ? "#2a2b30" : "#ffffff"
                        border.color: prefs.dark ? "#3a3b41" : "#d0d0cc"
                        radius: 6
                    }
                    delegate: ItemDelegate {
                        required property int index
                        required property string modelData
                        width: ListView.view.width
                        text: modelData
                        highlighted: cookiesBrowserCombo.highlightedIndex === index
                        palette.text: prefs.foreground
                        palette.highlightedText: prefs.foreground
                        background: Rectangle {
                            color: parent.highlighted ? prefs.quietSurface : "transparent"
                        }
                    }
                    // Same binding hazard as the check boxes: a selection detaches
                    // a plain binding, so the Binding below keeps it honest.
                    Binding {
                        target: cookiesBrowserCombo
                        property: "currentIndex"
                        value: Math.max(0, cookiesBrowserCombo.values.indexOf(appSettings.youtubeCookiesBrowser))
                        restoreMode: Binding.RestoreNone
                    }
                }
            }

            Text {
                width: parent.width
                text: "Lets yt-dlp use your YouTube sign-in when YouTube asks to confirm you’re not a bot. The first time, macOS asks for your keychain password: choose Always Allow, or it asks again for every video."
                color: prefs.secondary
                font.pixelSize: 12
                wrapMode: Text.WordWrap
            }

            RowLayout {
                width: parent.width
                spacing: 10

                Text {
                    text: youtube.tools.status
                    color: prefs.secondary
                    font.pixelSize: 12
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
                QuietButton {
                    text: youtube.tools.busy ? "Updating\u2026" : "Update now"
                    accessibleName: "Update yt-dlp now"
                    compact: true
                    enabled: youtube.tools.updatable
                    opacity: enabled ? 1 : 0.4
                    foreground: prefs.foreground
                    hoverColor: prefs.quietSurface
                    pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                    onClicked: youtube.tools.updateNow()
                }
            }

            RowLayout {
                width: parent.width
                spacing: 10

                Text {
                    text: youtube.cacheUsage + " cached"
                    color: prefs.secondary
                    font.pixelSize: 12
                    Layout.fillWidth: true
                }
                QuietButton {
                    text: "Clear Cache"
                    accessibleName: "Clear the YouTube cache"
                    compact: true
                    foreground: prefs.foreground
                    hoverColor: prefs.quietSurface
                    pressedColor: prefs.dark ? "#38ffffff" : "#18000000"
                    onClicked: youtube.clearCache()
                }
            }
        }
    }
}
