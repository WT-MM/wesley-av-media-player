import QtQuick

// The text of WAM's interface.
//
// Without the GPU, Core Graphics draws macOS's text and thickens every stroke by
// a fraction of a pixel, more in a dark appearance than in a light one. The
// system font is variable, so it is asked for a weight that is lighter by as
// much, and wider by what its letters lose with the weight: strokes, widths and
// line breaks stay those of the weight given here. The numbers are fitted to
// sizes 9 to 55 at 1x and 2x (tests/app_text_test.cpp).
Text {
    // Of their own, so that the font these are for does not depend on itself.
    readonly property int weight: font.weight
    readonly property int size: font.pixelSize
    // Loading such a font takes a few milliseconds, and most labels are hidden when
    // the app starts.
    readonly property bool showing: visible && opacity > 0 && text.length > 0 && Window.visibility !== Window.Hidden
    onShowingChanged: if (showing) shown = true
    property bool shown: false
    // Not Bold: with so light a letter Qt emboldens it itself. Nor another family
    // (a caption style may name one), which need not be variable.
    readonly property bool thickened: shown && Qt.platform.os === "osx" && font.family.startsWith(".AppleSystemUIFont") && weight < Font.Bold
    readonly property real excess: thickened
        ? Math.min(Application.styleHints.colorScheme === Qt.ColorScheme.Dark ? 280 : 115, 5900 / (size * Screen.devicePixelRatio))
        : 0

    font.variableAxes: {
        if (excess === 0)
            return {};
        // Where the system font puts Regular, Medium and Semibold.
        const asked = weight < Font.Medium ? 400 : weight < Font.DemiBold ? 510 : 590;
        const drawn = asked - excess;
        // Its letters are spaced more loosely up to size 17, tighter from 28.
        const tight = Math.max(0, Math.min(1, (size - 17) / 11));
        return {
            "wght": drawn,
            "wdth": 100 + (Math.min(asked, 400) - Math.min(drawn, 400)) * (0.0148 + 0.0067 * tight)
                        + (asked - Math.max(drawn, 400)) * (asked > 400 ? 0.0265 + 0.0038 * tight : 0)
        };
    }
}
