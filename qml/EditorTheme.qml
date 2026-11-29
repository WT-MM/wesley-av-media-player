import QtQuick

// The timeline editor's visual tokens. Light is the primary look: soft,
// slightly cool off-white panels on a darker neutral, hairline separators,
// dark text in three weights, ONE accent for selection and the playhead, and
// semantic clip colours that stay distinct on a light track. Dark mirrors
// every token deliberately rather than inverting it. Derived from WAM's
// player tokens (QuickEditSheet, PreferencesWindow), extended for density.
QtObject {
    required property bool dark
    // macOS Increase Contrast (appHost, when the host provides it): text
    // steps up a weight and separators darken. Every text token meets 4.5:1
    // on every surface either way (tests/ui_regression_test.py editora11y).
    readonly property bool highContrast: typeof appHost !== "undefined" && appHost !== null
                                         && appHost.increaseContrast === true
    readonly property bool reduceTransparency: typeof appHost !== "undefined" && appHost !== null
                                               && appHost.reduceTransparency === true

    // Surfaces, back to front.
    readonly property color window: dark ? "#141518" : "#e3e6ea"
    readonly property color panel: dark ? "#1c1e22" : "#f3f4f6"
    readonly property color raised: dark ? "#25282d" : "#fbfbfc"
    readonly property color sunken: dark ? "#17181b" : "#e9ebee"
    readonly property color laneAlt: dark ? "#1a1c1f" : "#e5e8eb"
    readonly property color hairline: highContrast ? hairlineStrong : dark ? "#2e3137" : "#d4d8de"
    readonly property color hairlineStrong: highContrast ? (dark ? "#6b717b" : "#8a909b") : dark ? "#3b3f46" : "#c2c7cf"

    // Text.
    readonly property color text: dark ? "#e7e9ed" : "#1d2026"
    readonly property color text2: highContrast ? text : dark ? "#a4aab4" : "#454b55"
    readonly property color text3: highContrast ? (dark ? "#a4aab4" : "#454b55") : dark ? "#8f95a0" : "#5d6470"
    readonly property color disabled: dark ? "#50555d" : "#b5bac2"

    // Interaction.
    readonly property color accent: dark ? "#5c8ff2" : "#2a5fcc"
    readonly property color accentText: "#ffffff"
    readonly property color accentSoft: dark ? "#335c8ff2" : "#262d68dc"
    readonly property color hover: dark ? "#14ffffff" : "#0d1d2333"
    readonly property color pressed: dark ? "#26ffffff" : "#1f1d2333"
    readonly property color focusRing: dark ? "#8fb2f7" : "#2a5fcc"
    readonly property color field: dark ? "#16181b" : "#ffffff"

    // Clips.
    readonly property color videoFill: dark ? "#2c4163" : "#cad8ef"
    readonly property color videoEdge: dark ? "#4a6894" : "#8ea6cf"
    readonly property color videoText: dark ? "#e4ecf9" : "#1a2945"
    readonly property color audioFill: dark ? "#284636" : "#cde6d6"
    readonly property color audioEdge: dark ? "#477a5d" : "#8bbb9c"
    readonly property color audioText: dark ? "#dcf1e4" : "#153723"
    readonly property color titleFill: dark ? "#43305e" : "#e2d6f3"
    readonly property color titleEdge: dark ? "#6d5293" : "#ad93d4"
    readonly property color titleText: dark ? "#efe6fb" : "#2e1a4d"
    readonly property color fadeShade: dark ? "#40000000" : "#26000000"
    readonly property color gapHatch: dark ? "#10ffffff" : "#0c000000"
    readonly property color markRange: dark ? "#1f5c8ff2" : "#1a2d68dc"
    readonly property color snapLine: dark ? "#ffd166" : "#d48a00"

    // Type: small and tabular where it counts.
    readonly property int small: 11
    readonly property int body: 12
    readonly property int title: 13
    readonly property string mono: "Menlo"

    // hh:mm:ss:ff at `fps` frames per second.
    function timecode(seconds, fps) {
        const rate = Math.max(1, Math.round(fps));
        let frames = Math.round(Math.max(0, seconds) * rate);
        const ff = frames % rate;
        frames = Math.floor(frames / rate);
        const pad = n => String(n).padStart(2, "0");
        return pad(Math.floor(frames / 3600)) + ":" + pad(Math.floor(frames / 60) % 60) + ":" + pad(frames % 60) + ":" + pad(ff);
    }

    // Motion: short, and none under Reduce Motion (the window passes the
    // system setting in).
    property bool reduceMotion: false
    readonly property int quick: reduceMotion ? 0 : 90
}
