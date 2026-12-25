import QtQuick
import QtTest
import "../qml" as Wam

// Where the keys go in the Quick Edit sheet: the real sheet over a stub
// player, beside window shortcuts like the app's own.
Item {
    id: root
    width: 700
    height: 700

    readonly property var appHost: QtObject {
        property bool accessibilityActive: false
        property bool increaseContrast: false
        property bool reduceTransparency: false
        property bool reduceMotion: false
    }
    readonly property var appSettings: QtObject {
        property int seekStepSeconds: 5
    }
    readonly property var playbackRates: ({ minimum: 0.25, maximum: 4, grid: 64 })

    // Keys the window acts on when nothing with focus claims them.
    property var windowKeys: []
    Instantiator {
        model: ["Space"]
        delegate: Shortcut {
            required property string modelData
            sequence: modelData
            onActivated: root.windowKeys.push(modelData)
        }
    }

    component Player: QtObject {
        property bool hasMedia: true
        property bool playing: false
        property real duration: 100
        property real position: 10
        property real loopStart: -1
        property real loopEnd: -1
        property real trimIn: 0
        property real trimOut: 100
        property real exportSpeed: 1
        property bool exportPreservePitch: true
        property int exportFormat: 0
        property bool exportStreamCopies: false
        property bool exporting: false
        property bool captioning: false
        property bool cropActive: false
        property string exportObstacle: ""
        property string exportStatus: ""
        property string captionStatus: ""
        property url source: "file:///a.mp4"
        property var chapters: []
        property var audioTracks: []
        property int activeAudioTrack: 0
        function setExportPreservePitch(preserve) {
            exportPreservePitch = preserve;
        }
    }

    Component {
        id: sheetComponent
        Wam.QuickEditSheet {
            width: 320
            height: 680
            shown: true
            player: Player {}
            actions: ({ playPause: { text: "Play", keyName: "Space" } })
        }
    }

    TestCase {
        name: "PanelKeys"
        when: windowShown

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

        function init() {
            root.windowKeys = [];
        }

        function test_spaceFlipsThePitchSwitch() {
            const sheet = createTemporaryObject(sheetComponent, root);
            const pitch = find(sheet, item => item.Accessible.name === "Preserve audio pitch in the export");
            pitch.forceActiveFocus(Qt.TabFocusReason);
            verify(pitch.checked);
            keyClick(Qt.Key_Space);
            compare(root.windowKeys, []);
            verify(!sheet.player.exportPreservePitch);
        }

        function luminance(colour) {
            const linear = part => part <= 0.04045 ? part / 12.92 : Math.pow((part + 0.055) / 1.055, 2.4);
            return 0.2126 * linear(colour.r) + 0.7152 * linear(colour.g) + 0.0722 * linear(colour.b);
        }

        function test_pitchKnobShowsWhenOn_data() {
            return [{ tag: "light", dark: false }, { tag: "dark", dark: true }];
        }
        function test_pitchKnobShowsWhenOn(data) {
            const sheet = createTemporaryObject(sheetComponent, root, { dark: data.dark });
            const pitch = find(sheet, item => item.Accessible.name === "Preserve audio pitch in the export");
            verify(pitch.checked);
            const [low, high] = [pitch.indicator.color, pitch.indicator.children[0].color].map(luminance).sort((a, b) => a - b);
            const ratio = (high + 0.05) / (low + 0.05);
            verify(ratio >= 3, "the knob is " + ratio.toFixed(2) + ":1 on its track");
        }
    }
}
