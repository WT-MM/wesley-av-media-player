import QtQuick
import QtTest
import "../qml" as Wam

// Where the keys go in the queue panel and the Quick Edit sheet: the real
// panels over stub players, beside window shortcuts like the app's own.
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
        property string captionTranslation: ""
    }
    readonly property var captionModel: QtObject {
        property bool installed: false
        property bool downloading: false
        property bool verifying: false
        property real progress: 0
        property string error: ""
        property string size: "1.6 GB"
        property string source: "huggingface.co"
        property var asked: []
        function download() { asked.push("download"); }
        function cancel() { asked.push("cancel"); }
        function remove() { asked.push("remove"); }
    }
    readonly property var playbackRates: ({ minimum: 0.25, maximum: 4, grid: 64 })
    readonly property string mediaFileNameFilter: "Media files (*.mp4)"

    // The picture, as Main.qml's `stage`: it is above the panels and runs a
    // command for every bare or shifted key that none of them takes.
    property var stageKeys: []
    Keys.onPressed: event => {
        if (!(event.modifiers & (Qt.ControlModifier | Qt.MetaModifier | Qt.AltModifier)))
            root.stageKeys.push(event.key);
    }

    // Keys the window acts on when nothing with focus claims them.
    property var windowKeys: []
    Instantiator {
        model: ["Space", "Up", "Down"]
        delegate: Shortcut {
            required property string modelData
            sequence: modelData
            onActivated: root.windowKeys.push(modelData)
        }
    }

    component Queue: QtObject {
        property int count: 4
        property int currentIndex: 0
        property int revision: 0
        function titleAt(index) {
            return "File " + index;
        }
        function pathAt(index) {
            return "/file" + index;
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
        property var captionLanguages: [{ code: "", name: "Detect Automatically" }, { code: "de", name: "German" },
            { code: "el", name: "Greek" }, { code: "es", name: "Spanish" }]
        property string captionLanguage: ""
        property string detectedCaptionLanguage: ""
        property var captionTranslations: [{ code: "", name: "Off" }, { code: "en", name: "English" }, { code: "de", name: "German" }]
        property string captionTranslation: root.appSettings.captionTranslation
        property string captionTranslationNote: ""
        function setExportPreservePitch(preserve) {
            exportPreservePitch = preserve;
        }
    }

    Component {
        id: queueComponent
        Wam.QueuePanel {
            width: 300
            height: 500
            queue: Queue {}
            player: Player {}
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

    Component {
        id: preferencesComponent
        Wam.PreferencesWindow { visible: false }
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
            root.stageKeys = [];
        }

        function openQueue() {
            const panel = createTemporaryObject(queueComponent, root);
            panel.shown = true;
            tryCompare(panel, "opacity", 1);
            verify(panel.list.activeFocus, "the list has the keys");
            return panel;
        }

        // A click on a panel button leaves the keys with the list, the menu
        // that Add… opens included.
        function test_addMenuGivesTheKeysBack_data() {
            return [{ tag: "mouse", keyboard: false }, { tag: "keyboard", keyboard: true }];
        }
        function test_addMenuGivesTheKeysBack(data) {
            const panel = openQueue();
            const add = find(panel, item => item.objectName === "queueAdd");
            if (data.keyboard) {
                add.forceActiveFocus(Qt.TabFocusReason);
                keyClick(Qt.Key_Space);
            } else {
                mouseClick(add);
            }
            tryVerify(() => !panel.activeFocus, 1000, "the menu took the keys");
            keyClick(Qt.Key_Escape);
            tryVerify(() => panel.activeFocus, 1000, "Escape closed the menu");
            compare(add.activeFocus, data.keyboard);
            keyClick(Qt.Key_Down);
            compare(panel.list.currentIndex, data.keyboard ? 0 : 1);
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

        // The spoken language: opened and searched from the keyboard, without
        // the window taking a key, and following the player either way.
        function test_spokenLanguagePicker() {
            const sheet = createTemporaryObject(sheetComponent, root);
            const picker = find(sheet, item => item.Accessible.name === "Spoken language");
            compare(picker.displayText, "Detect Automatically");
            sheet.player.detectedCaptionLanguage = "es";
            compare(picker.displayText, "Spanish (detected)");
            picker.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Space);
            tryVerify(() => picker.popup.opened);
            keyClick(Qt.Key_G);
            keyClick(Qt.Key_Return);
            tryVerify(() => !picker.popup.visible);
            compare(sheet.player.captionLanguage, "de");
            compare(picker.displayText, "German");
            compare(root.windowKeys, []);
            sheet.player.captionLanguage = "el";
            compare(picker.displayText, "Greek");
            compare(picker.currentIndex, 2);
        }

        // The list owns every key while it is open, letters that are commands
        // (H hides the app, E closes Quick Edit) included, however it was
        // opened. Closed, it gives the keys back to who had them.
        function test_pickerListOwnsTheKeys_data() {
            return [{ tag: "mouse", keyboard: false }, { tag: "keyboard", keyboard: true }];
        }
        function test_pickerListOwnsTheKeys(data) {
            const sheet = createTemporaryObject(sheetComponent, root);
            sheet.player.captionLanguages = ["", "English", "French", "Hindi", "Latin", "Maltese", "Swahili", "Tatar", "Vietnamese"]
                .map(name => ({ code: name.toLowerCase(), name: name || "Detect Automatically" }));
            const picker = find(sheet, item => item.Accessible.name === "Spoken language");
            waitForRendering(sheet); // Its texts have found their heights.
            // Into view, as a user would scroll it; then the sheet has the keys.
            picker.forceActiveFocus(Qt.TabFocusReason);
            picker.focus = false;
            sheet.forceActiveFocus();
            const before = root.Window.activeFocusItem;
            verify(before && before !== picker);
            const open = () => {
                root.windowKeys = [];
                root.stageKeys = [];
                if (data.keyboard) {
                    picker.forceActiveFocus(Qt.TabFocusReason);
                    keyClick(Qt.Key_Return);
                } else {
                    mouseClick(picker);
                }
                tryVerify(() => picker.popup.opened, 1000, "the list opens");
            };
            const closed = why => {
                tryVerify(() => !picker.popup.visible, 1000, why);
                compare(root.stageKeys, [], why + ": no key was a command");
                compare(root.windowKeys, [], why + ": nor a shortcut");
                compare(root.Window.activeFocusItem, data.keyboard ? picker : before, why + ": the keys go back");
            };
            open();
            for (const [key, name] of [[Qt.Key_H, "Hindi"], [Qt.Key_F, "French"], [Qt.Key_E, "English"], [Qt.Key_M, "Maltese"],
                                       [Qt.Key_S, "Swahili"], [Qt.Key_L, "Latin"], [Qt.Key_T, "Tatar"], [Qt.Key_V, "Vietnamese"]]) {
                keyClick(key);
                compare(picker.model[picker.highlightedIndex].name, name);
            }
            keyClick(Qt.Key_H, Qt.ShiftModifier);
            keyClick(Qt.Key_Left);
            keyClick(Qt.Key_Comma);
            keyClick(Qt.Key_H);
            keyClick(Qt.Key_Return);
            closed("Return chooses");
            compare(sheet.player.captionLanguage, "hindi");

            open();
            keyClick(Qt.Key_Down);
            keyClick(Qt.Key_Escape);
            closed("Escape closes the list");
            compare(sheet.player.captionLanguage, "hindi");

            open();
            mouseClick(picker.popup.contentItem.itemAtIndex(1));
            closed("a click chooses");
            compare(sheet.player.captionLanguage, "english");

            // Closed, a letter is a command again and not a language, also for
            // the picker that still has the keys; where it has not, Space plays.
            keyClick(Qt.Key_H);
            compare(root.stageKeys, [Qt.Key_H]);
            compare(sheet.player.captionLanguage, "english");
            if (!data.keyboard) {
                keyClick(Qt.Key_Space);
                compare(root.windowKeys, ["Space"]);
            }
            // Tab leaves an open list for the next control.
            open();
            keyClick(Qt.Key_Tab);
            tryVerify(() => !picker.popup.visible, 1000, "Tab closes the list");
            verify(!picker.activeFocus && root.Window.activeFocusItem !== before, "and goes on");
        }

        // The row the keys are on shows, also with Increase Contrast.
        function test_pickerRowShows_data() {
            return [{ tag: "light", dark: false, more: false }, { tag: "dark", dark: true, more: false },
                { tag: "light, more contrast", dark: false, more: true }, { tag: "dark, more contrast", dark: true, more: true }];
        }
        function test_pickerRowShows(data) {
            root.appHost.increaseContrast = data.more;
            const sheet = createTemporaryObject(sheetComponent, root, { dark: data.dark });
            const picker = find(sheet, item => item.Accessible.name === "Spoken language");
            picker.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Space);
            tryVerify(() => picker.popup.opened);
            keyClick(Qt.Key_Down);
            const rows = picker.popup.contentItem;
            const on = rows.itemAtIndex(1).background.border, off = rows.itemAtIndex(2).background.border;
            verify(on.width >= 2 && off.width === 0, "only its row is marked");
            const [low, high] = [on.color, picker.popup.background.color].map(luminance).sort((a, b) => a - b);
            const ratio = (high + 0.05) / (low + 0.05);
            root.appHost.increaseContrast = false;
            verify(ratio >= 3, "the mark is " + ratio.toFixed(2) + ":1");
        }

        function test_translateToPicker() {
            const sheet = createTemporaryObject(sheetComponent, root);
            const picker = find(sheet, item => item.Accessible.name === "Translate to");
            compare(picker.displayText, "Off");
            picker.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Down);
            compare(root.appSettings.captionTranslation, "en");
            compare(picker.displayText, "English");
            // A file that cannot go there shows what will really happen.
            sheet.player.captionTranslations = [{ code: "", name: "Off" }];
            sheet.player.captionTranslation = "";
            compare(picker.displayText, "Off");
            sheet.player.captioning = true;
            verify(!picker.enabled, "a running job keeps its languages");
        }

        // What a download is and costs stands beside the button that starts it.
        function test_betterModelPanel() {
            const sheet = createTemporaryObject(sheetComponent, root);
            const named = name => find(sheet, item => item.visible && item.Accessible.name === name);
            const said = text => find(sheet, item => item.visible && String(item.Accessible.name).includes(text)) !== null;
            verify(said("1.6 GB download from huggingface.co"), "size and source before the click");
            compare(root.captionModel.asked, []);
            named("Download Better Model").clicked();
            root.captionModel.downloading = true;
            root.captionModel.progress = 0.419;
            verify(said("41% of 1.6 GB"));
            named("Cancel Download").clicked();
            compare(root.captionModel.asked, ["download", "cancel"]);
            root.captionModel.downloading = false;
            root.captionModel.error = "The download stopped.";
            verify(named("Resume Download") !== null && said("41% is already here") && said("The download stopped."));
            root.captionModel.error = "";
            root.captionModel.installed = true;
            root.captionModel.progress = 1;
            verify(named("Download Better Model") === null && said("use the better model"));
            verify(named("Delete Better Model") === null, "deleting is for Preferences");
            root.captionModel.installed = false;
            root.captionModel.progress = 0;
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

        // What Preferences says a file remembers, against what it does
        // (wam::FileMemory).
        function test_preferencesNameWhatAFileRemembers() {
            const prefs = createTemporaryObject(preferencesComponent, root);
            verify(prefs !== null);
            const said = (function texts(item) {
                return Array.from(item.children).reduce((all, child) => all.concat(texts(child)), item.text ? [item.text] : []);
            })(prefs.contentItem).find(text => text.startsWith("Each file remembers"));
            for (const kept of ["audio track", "subtitle choice", "subtitle delay", "loop", "volume", "speed", "rotated or flipped"])
                verify(said.includes(kept), "does not mention its " + kept + ": " + said);
        }
    }
}
