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
    // Loading such a font takes a few milliseconds, and most labels are hidden when
    // the app starts. One that only lends its font to a control is told so.
    readonly property bool showing: visible && opacity > 0 && text.length > 0 && Window.visibility !== Window.Hidden
    property bool shown: false
    // Qt thickens by the appearance, whatever a text's own colour. Less is taken off
    // than is put on: the scene graph's stems were sturdier than the font's own, most
    // of all at 1x.
    readonly property real thickening: Application.styleHints.colorScheme === Qt.ColorScheme.Dark
        ? (pixelRatio < 1.5 ? 196 : 224) : (pixelRatio < 1.5 ? 46 : 97)
    readonly property real pixelRatio: Screen.devicePixelRatio

    // Not bindings: what they would write is part of what they read.
    property bool matching: false
    function match() {
        // Not Bold: with so light a letter Qt emboldens it itself. Nor another family
        // (a caption style may name one), which need not be variable.
        if (matching || !shown || Qt.platform.os !== "osx" || font.weight >= Font.Bold
                || !font.family.startsWith(".AppleSystemUIFont"))
            return;
        // Where the system font puts Regular, Medium and Semibold.
        const asked = font.weight < Font.Medium ? 400 : font.weight < Font.DemiBold ? 510 : 590;
        const drawn = asked - Math.min(thickening, 4800 / (font.pixelSize * pixelRatio));
        // Its letters are spaced more loosely up to size 17, tighter from 28.
        const tight = Math.max(0, Math.min(1, (font.pixelSize - 17) / 11));
        matching = true;
        font.variableAxes = {
            "wght": drawn,
            "wdth": 100 + (Math.min(asked, 400) - Math.min(drawn, 400)) * (0.0148 + 0.0067 * tight)
                        + (asked - Math.max(drawn, 400)) * (asked > 400 ? 0.0265 + 0.0038 * tight : 0)
        };
        matching = false;
    }
    onShowingChanged: if (showing) shown = true
    onShownChanged: match()
    onFontChanged: match()
    onThickeningChanged: match()
    onPixelRatioChanged: match()
}
