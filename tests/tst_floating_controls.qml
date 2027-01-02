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
    readonly property var playbackRates: ({ minimum: 0.25, maximum: 4, grid: 64 })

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
        property var volumes: []
        function snapVolumeToDetent(value) {
            return value;
        }
        function setVolume(value) {
            volumes.push(value);
            volume = value;
        }
        function beginScrub() {}
        function previewSeekTo(seconds) {}
        function endScrub(seconds) {
            position = seconds;
        }
        function setLoop(start, end) {
            loopStart = start;
            loopEnd = end;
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

    // The window's skip keys, for when no control has claimed them.
    property var windowKeys: []
    Instantiator {
        model: ["Left", "Right"]
        delegate: Shortcut {
            required property string modelData
            sequence: modelData
            onActivated: root.windowKeys.push(modelData)
        }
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

    Component {
        id: rateComponent
        Wam.RateSlider {
            property var rates: []
            width: 240
            height: 26
            rate: 1
            onRateMoved: moved => {
                rates.push(moved);
                rate = moved;
            }
        }
    }

    Component {
        id: spyComponent
        SignalSpy {}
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

        // L clears the loop, or Set Loop Start past its end drops the end,
        // while the keyboard is on one of its ends: the end is gone, so it may
        // keep neither the arrow keys nor the bar.
        function test_aLoopEndThatGoesLetsGo_data() {
            return [{ tag: "cleared", start: -1, hidden: false }, { tag: "only a start left", start: 90, hidden: false },
                    { tag: "cleared behind another window", start: -1, hidden: true }];
        }
        function test_aLoopEndThatGoesLetsGo(data) {
            bar.player.setLoop(20, 60);
            const end = find(bar, item => item.objectName === "loopEndHandle");
            end.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Right);
            fuzzyCompare(bar.player.loopEnd, 60.1, 1e-9);
            verify(bar.interactionActive, "on an end, the keyboard holds the bar");
            bar.suppressed = data.hidden;
            tryCompare(bar, "opacity", data.hidden ? 0 : 1);
            bar.player.setLoop(data.start, -1);
            bar.suppressed = false;
            tryCompare(bar, "opacity", 1);
            verify(!end.activeFocus);
            root.windowKeys = [];
            const before = bar.player.position;
            keyClick(Qt.Key_Right);
            compare(bar.player.loopEnd, -1, "the arrow makes no new loop");
            compare(bar.player.position + 5 * root.windowKeys.length, before + 5, "it skips forward again");
            verify(!bar.interactionActive, "and the bar may fade");
            fade();
        }

        // A bar on its way in already takes clicks; one that is faded, or
        // fading, is not clicked blind but asked to come back.
        function test_clicksDuringTheFades() {
            const play = button("Play");
            fade();
            bar.revealed = true;
            verify(bar.opacity < 0.5, "caught at the start of the fade-in");
            mouseClick(play);
            compare(bar.actions.playPause.count, 1);
            leaveBar();

            root.appHost.accessibilityActive = true;
            bar.revealed = false;
            tryCompare(bar, "opacity", 0.001);
            const asked = createTemporaryObject(spyComponent, root, { target: bar, signalName: "interaction" });
            mouseClick(play);
            compare(bar.actions.playPause.count, 1, "nothing unseen is clicked");
            verify(asked.count > 0, "the press asks for the bar instead");
        }

        // A drag follows the pointer; only the arrow keys and VoiceOver step.
        // Slider rounds a drag to `stepSize`, so neither slider may set it.
        function distinct(values) {
            return values.filter((value, index) => values.indexOf(value) === index).length;
        }

        // Presses at `from` (0..1 of the width) and drags right pixel by pixel.
        function dragRight(slider, from, pixels) {
            const x = slider.width * from;
            mousePress(slider, x, slider.height / 2);
            for (let i = 1; i <= pixels; ++i)
                mouseMove(slider, x + i, slider.height / 2);
            mouseRelease(slider, x + pixels, slider.height / 2);
        }

        function test_speedDragReachesEverySpeed() {
            const slider = createTemporaryObject(rateComponent, root);
            dragRight(slider, 0.5, 50);
            verify(distinct(slider.rates) >= 40, distinct(slider.rates) + " speeds in a 50 px drag");
            for (const wanted of [1.25, 1.5])
                verify(slider.rates.some(rate => Math.abs(rate - wanted) <= 1 / 64), "a drag reaches " + wanted);
        }

        function test_speedKeysStepAQuarterOctave() {
            const slider = createTemporaryObject(rateComponent, root);
            slider.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Right);
            fuzzyCompare(slider.rate, 1.19, 0.01);
            for (let i = 0; i < 3; ++i)
                keyClick(Qt.Key_Right);
            fuzzyCompare(slider.rate, 2, 1 / 64);
            for (let i = 0; i < 4; ++i)
                keyClick(Qt.Key_Left);
            fuzzyCompare(slider.rate, 1, 1 / 64);
            fuzzyCompare(slider.value, 0.5, 0.01);
        }

        function test_volumeDragIsContinuous_data() {
            return [{ tag: "bar", width: 660 }, { tag: "flyout", width: 500 }];
        }
        function test_volumeDragIsContinuous(data) {
            bar.width = data.width;
            const vertical = data.width < 560;
            const slider = find(bar, item => item.orientation === (vertical ? Qt.Vertical : Qt.Horizontal)
                && item.to === 2);
            const across = slider.width / 2;
            if (vertical) {
                bar.flashVolume();
                tryCompare(slider.parent, "opacity", 1);
                mousePress(slider, across, 60);
                for (let y = 59; y >= 30; --y)
                    mouseMove(slider, across, y);
                mouseRelease(slider, across, 30);
            } else {
                dragRight(slider, 0.2, 30);
            }
            verify(distinct(bar.player.volumes) >= 28, distinct(bar.player.volumes) + " levels in a 30 px drag");
        }

        // The flyout's handle and fill once ran the wrong way: empty at 200%.
        function test_flyoutHandleRisesWithTheVolume() {
            bar.width = 500;
            const slider = find(bar, item => item.orientation === Qt.Vertical && item.to === 2);
            const fill = slider.background.children[1];
            for (const level of [0, 0.5, 2]) {
                bar.player.volume = level;
                tryCompare(slider, "value", level);
                fuzzyCompare(slider.handle.y - slider.topPadding,
                             (1 - level / 2) * (slider.availableHeight - slider.handle.height), 0.5);
                fuzzyCompare(fill.height, level / 2 * slider.availableHeight, 0.5);
            }
        }

        function test_volumeKeysRunTheVolumeCommands_data() {
            return [{ tag: "bar", width: 660, up: Qt.Key_Right, down: Qt.Key_Left, orientation: Qt.Horizontal },
                    { tag: "flyout", width: 500, up: Qt.Key_Up, down: Qt.Key_Down, orientation: Qt.Vertical }];
        }
        function test_volumeKeysRunTheVolumeCommands(data) {
            bar.width = data.width;
            const slider = find(bar, item => item.orientation === data.orientation && item.to === 2);
            if (data.width < 560) {
                bar.flashVolume();
                tryCompare(slider.parent, "opacity", 1);
            }
            slider.forceActiveFocus(Qt.TabFocusReason);
            keyClick(data.up);
            keyClick(data.up);
            keyClick(data.down);
            compare(bar.actions.volumeUp.count, 2);
            compare(bar.actions.volumeDown.count, 1);
            compare(bar.player.volumes.length, 0, "the commands change the level, not the slider");
            // Left and Right skip, unless this slider moves by them.
            root.windowKeys = [];
            keyClick(Qt.Key_Left);
            keyClick(Qt.Key_Right);
            compare(root.windowKeys, data.orientation === Qt.Vertical ? ["Left", "Right"] : []);
        }
    }
}
