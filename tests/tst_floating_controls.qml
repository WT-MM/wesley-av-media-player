import QtQuick
import QtTest
import "../qml" as Wam

// The real transport bar over a stub player. `appHost`, `appSettings` and
// `playbackRates` are context properties in the app; here the bar finds them
// as properties of this file's root.
Item {
    id: root
    width: 700
    height: 400

    readonly property var appHost: QtObject {
        property bool accessibilityActive: false
        property bool increaseContrast: false
        property bool reduceTransparency: false
        property bool reduceMotion: false
    }
    readonly property var appSettings: QtObject {
        property real maximumVolume: 2
        property int seekStepSeconds: 5
    }
    readonly property var playbackRates: ({ minimum: 0.25, maximum: 4, grid: 100 })

    component Command: QtObject {
        property string text: "Command"
        property string keyName: "K"
        property bool enabled: true
        property bool checked: false
        property int count: 0
        function trigger() {
            count += 1;
            return true;
        }
    }

    component Player: QtObject {
        property bool hasMedia: true
        property bool playing: false
        property bool muted: false
        property bool scrollGestureActive: false
        property real volume: 1
        property real rate: 1
        property real duration: 100
        property real position: 10
        property real loopStart: -1
        property real loopEnd: -1
        property url source: "file:///a.mp4"
        property var chapters: []
        function beginScrub() {}
        function previewSeekTo(seconds) {}
        function endScrub(seconds) {
            position = seconds;
        }
    }

    component Actions: QtObject {
        property Command mute: Command { text: "Mute" }
        property Command volumeUp: Command {}
        property Command volumeDown: Command {}
        property Command playPause: Command { text: "Play" }
        property Command skipBack: Command {}
        property Command skipForward: Command {}
        property Command captions: Command {}
        property Command quickEdit: Command { text: "Quick Edit" }
        property Command vivid: Command {}
        property Command theater: Command {}
        property Command fullScreenToggle: Command {}
        property Command dismissEdit: Command { enabled: false }
    }

    // The picture: where focus starts, and where Escape returns it.
    Item {
        id: picture
        width: 1
        height: 1
        focus: true
    }

    Component {
        id: barComponent
        Wam.FloatingControls {
            x: 20
            y: 250
            width: 660
            height: 90
            player: Player {}
            actions: Actions {}
            onFocusReleaseRequested: picture.forceActiveFocus(Qt.OtherFocusReason)
        }
    }

    TestCase {
        name: "FloatingControls"
        when: windowShown
        property var bar: null

        // The first item under `item` that `matches`, depth first.
        function find(item, matches) {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                const hit = matches(child) ? child : find(child, matches);
                if (hit)
                    return hit;
            }
            return null;
        }

        function scrubber() {
            return find(bar, item => item.scrubbing !== undefined);
        }

        function button(name) {
            return find(bar, item => item.accessibleName === name);
        }

        // Off the bar, so hover never holds it up.
        function leaveBar() {
            mouseMove(root, 5, 5);
            tryCompare(bar, "hovered", false);
        }

        function fade() {
            bar.revealed = false;
            tryCompare(bar, "opacity", 0);
        }

        function reveal() {
            bar.revealed = true;
            tryCompare(bar, "opacity", 1);
        }

        function scrub() {
            const line = scrubber();
            mousePress(line, line.width * 0.3, line.height / 2);
            mouseMove(line, line.width * 0.6, line.height / 2);
            mouseRelease(line, line.width * 0.6, line.height / 2);
            leaveBar();
        }

        function init() {
            root.appHost.accessibilityActive = false;
            picture.forceActiveFocus();
            bar = createTemporaryObject(barComponent, root);
            verify(bar !== null, "the bar must instantiate");
            leaveBar();
        }

        // Focus a press left on the scrubber is not keyboard use, and it is
        // still not when Qt hands it back: the bar loses focus as it fades
        // and gets it again, for another reason, as it reappears.
        function test_mouseScrubDoesNotHoldTheBar() {
            scrub();
            verify(scrubber().activeFocus, "the press focused the scrubber");
            verify(!bar.interactionActive, "released, the bar may fade");
            fade();
            verify(!scrubber().activeFocus, "a faded bar has no focus");
            reveal();
            verify(scrubber().activeFocus, "Qt returned the focus");
            verify(!bar.interactionActive, "and the bar may fade again");
            fade();
        }

        // The same for focus a closing panel or dialog returns to the scrubber.
        function test_returnedMouseFocusDoesNotHoldTheBar_data() {
            return [{ tag: "popup", reason: Qt.PopupFocusReason }, { tag: "other", reason: Qt.OtherFocusReason },
                    { tag: "window", reason: Qt.ActiveWindowFocusReason }];
        }
        function test_returnedMouseFocusDoesNotHoldTheBar(data) {
            scrub();
            picture.forceActiveFocus();
            scrubber().forceActiveFocus(data.reason);
            verify(!bar.interactionActive);
        }

        // Pressing a control the keyboard had reached hands the bar back to
        // the pointer, even though the focus itself does not move.
        function test_mouseTakesOverFromTheKeyboard() {
            scrubber().forceActiveFocus(Qt.TabFocusReason);
            verify(bar.interactionActive);
            scrub();
            verify(!bar.interactionActive);
        }

        function test_draggingThePaletteDoesNotHoldTheBar() {
            button("Quick Edit").forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Escape);
            verify(!bar.activeFocus);
            mousePress(bar, 200, 80);
            mouseRelease(bar, 200, 80);
            leaveBar();
            verify(!bar.interactionActive);
        }

        // The speed panel gives focus back to its button only when the
        // keyboard was there: after a click, Space must still play and pause.
        function test_speedPanelReturnsFocusToWhereItWas_data() {
            return [{ tag: "clicked", scrubFirst: false, keyboard: false },
                    { tag: "clicked after scrub", scrubFirst: true, keyboard: false },
                    { tag: "from the keyboard", scrubFirst: false, keyboard: true },
                    { tag: "from the keyboard after scrub", scrubFirst: true, keyboard: true }];
        }
        function test_speedPanelReturnsFocusToWhereItWas(data) {
            const speed = button("Playback speed 1×");
            if (data.scrubFirst)
                scrub();
            if (data.keyboard) {
                speed.forceActiveFocus(Qt.TabFocusReason);
                keyClick(Qt.Key_Space);
            } else {
                mouseClick(speed);
                leaveBar();
            }
            tryCompare(speed, "selected", true);
            keyClick(Qt.Key_Escape);
            tryCompare(speed, "activeFocus", data.keyboard);
            tryCompare(bar, "interactionActive", data.keyboard);
            compare(speed.activeFocus, data.keyboard);
            if (!data.keyboard)
                verify(data.scrubFirst ? scrubber().activeFocus : picture.activeFocus);
        }

        // What the bar must keep holding for: Tab, and an assistive client
        // (Qt's accessibility focus action is forceActiveFocus() with the
        // default reason), also after a mouse scrub.
        function test_keyboardFocusHoldsTheBar_data() {
            return [{ tag: "tab", reason: Qt.TabFocusReason, scrubFirst: false },
                    { tag: "backtab", reason: Qt.BacktabFocusReason, scrubFirst: false },
                    { tag: "assistive", reason: Qt.OtherFocusReason, scrubFirst: false },
                    { tag: "tab after scrub", reason: Qt.TabFocusReason, scrubFirst: true },
                    { tag: "assistive after scrub", reason: Qt.OtherFocusReason, scrubFirst: true }];
        }
        function test_keyboardFocusHoldsTheBar(data) {
            if (data.scrubFirst)
                scrub();
            button("Quick Edit").forceActiveFocus(data.reason);
            verify(bar.interactionActive, "focus on a button holds the bar");
            // The scrubber counts too once focus reaches it without a press.
            scrubber().forceActiveFocus(data.reason);
            verify(bar.interactionActive, "and so does focus on the scrubber");
            // A window that goes to the background hides the bar and returns.
            bar.suppressed = true;
            tryCompare(bar, "opacity", 0);
            bar.suppressed = false;
            tryCompare(bar, "opacity", 1);
            verify(bar.interactionActive, "and still does after the window comes back");
            keyClick(Qt.Key_Escape);
            verify(picture.activeFocus);
            verify(!bar.interactionActive, "Escape lets go");
        }
    }
}
