import QtQuick

// Shared by the editor window, its controls, and its popups. Keep the
// monitor surround achromatic; reserve colour for edits, media and feedback.
QtObject {
    // Matches AppearanceTheme in state_store.hpp.
    enum Appearance { Light, Dark, System }
    required property bool dark
    // macOS Increase Contrast (appHost, when the host provides it): text
    // steps up a weight and separators darken. Every text token meets 4.5:1
    // on every surface either way (ui_editortheme).
    readonly property bool highContrast: typeof appHost !== "undefined" && appHost !== null
                                         && appHost.increaseContrast === true
    readonly property bool reduceTransparency: typeof appHost !== "undefined" && appHost !== null
                                               && appHost.reduceTransparency === true

    // The title band, workspace panels, controls and recessed timeline lanes.
    readonly property color window: dark ? "#191919" : "#dcdcdc"
    readonly property color panel: dark ? "#282828" : "#eeeeee"
    readonly property color raised: dark ? "#343434" : "#fafafa"
    readonly property color sunken: dark ? "#1a1a1a" : "#e6e6e6"
    readonly property color laneAlt: dark ? "#202020" : "#dedede"
    readonly property color field: dark ? "#181818" : "#ffffff"
    readonly property color hairline: highContrast ? hairlineStrong : dark ? "#414141" : "#cccccc"
    readonly property color hairlineStrong: highContrast ? (dark ? "#909090" : "#717171") : dark ? "#575757" : "#ababab"

    readonly property color text: dark ? "#f2f2f2" : "#202020"
    readonly property color text2: highContrast ? text : dark ? "#d0d0d0" : "#363636"
    readonly property color text3: highContrast ? text2 : dark ? "#b9b9b9" : "#515151"
    readonly property color disabled: dark ? "#a1a1a1" : "#606060"

    readonly property color clear: "transparent"
    readonly property color accent: dark ? "#a0c5ff" : "#194d97"
    readonly property color accentText: dark ? "#101c2c" : "#ffffff"
    readonly property color accentPressed: dark ? "#83a9e2" : "#123e7e"
    readonly property color progressFill: dark ? "#c3dbff" : "#315fa5"
    readonly property color accentSoft: dark ? "#24578ee6" : "#16194d97"
    readonly property color hover: dark ? "#12ffffff" : "#0c000000"
    readonly property color pressed: dark ? "#16ffffff" : "#18000000"
    readonly property color focusRing: dark ? "#c4e0ff" : "#153f7b"
    readonly property color errorText: dark ? "#ff9b93" : "#a72b31"
    readonly property color modalScrim: dark ? "#80000000" : "#48000000"

    // Opaque label bands keep both names and timecodes readable over footage.
    readonly property color videoFill: dark ? "#304762" : "#d0dff1"
    readonly property color videoEdge: dark ? "#617fa1" : "#839dbd"
    readonly property color videoText: dark ? "#eff6ff" : "#1b314d"
    readonly property color audioFill: dark ? "#28483b" : "#cee5d8"
    readonly property color waveInk: dark ? monitorWaveInk : "#37694b"
    readonly property color audioEdge: dark ? "#598773" : "#80a58f"
    readonly property color audioText: dark ? "#e3f6e9" : "#173c29"
    readonly property color titleFill: dark ? "#4e395d" : "#e6d9ee"
    readonly property color titleEdge: dark ? "#8c6b9f" : "#aa8ab9"
    readonly property color titleText: dark ? "#f7eefa" : "#432752"
    readonly property color fadeShade: dark ? "#40000000" : "#26000000"
    readonly property color gapHatch: dark ? "#10ffffff" : "#0c000000"
    readonly property color markRange: dark ? "#246ba8fc" : "#19194d97"
    readonly property color playhead: dark ? "#ff9e94" : "#902a38"
    readonly property color snapLine: dark ? "#ffd166" : "#986100"
    readonly property color soloText: dark ? "#302206" : "#ffffff"

    // Picture mattes, guides, thumbnail captions and meter scales have the
    // same meaning in either workspace.
    readonly property color monitorBlack: "#000000"
    readonly property color monitorWaveInk: "#aad9bb"
    readonly property color monitorMuted: "#aeaeae"
    readonly property color captionScrim: "#bd000000"
    readonly property color overlayText: "#ffffff"
    readonly property color safeGuide: "#99ffffff"
    readonly property color meterPeak: "#e5484d"
    readonly property color meterWarning: "#f5a524"
    readonly property color meterSignal: "#30a46c"
    readonly property color handleOutline: "#99000000"

    // Project label indices and keyframe parameters come from the model.
    readonly property var labelColors: [clear, meterPeak, meterWarning, "#ffd60a",
                                        meterSignal, "#498ff1", "#a077da", "#e95c98"]
    function markerColor(index) {
        return index > 0 && index < labelColors.length ? labelColors[index] : meterWarning;
    }
    readonly property var keyColors: ({opacity: meterWarning, x: accent, y: accent,
                                       scale: meterSignal, gain: meterPeak})
    // Title colours are output colours. The file format stores RGB + alpha.
    readonly property var titleSwatches: [
        {name: "White", rgb: "#ffffff"}, {name: "Black", rgb: "#000000"},
        {name: "Yellow", rgb: "#ffd60a"}, {name: "Red", rgb: "#ff453a"},
        {name: "Blue", rgb: "#0a84ff"}
    ]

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
