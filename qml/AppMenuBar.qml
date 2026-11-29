import QtQuick
import QtQuick.Window
import Qt.labs.platform as Platform

// WAM's real desktop menu bar. Qt.labs.platform's MenuBar (unlike QtQuick
// Controls' in-window one) installs itself as the actual macOS top menu, the
// way every other native app does.
//
// Player commands come from the focused window's PlayerActions (labels, keys,
// enabled rules, check marks, handlers); only Cmd-modified sequences are set
// here as menu key equivalents -- see PlayerActions.qml for why bare keys are
// not.
Platform.MenuBar {
    id: root

    // The FOCUSED window's player controller, or null when no window is open.
    // This bar is app-level (see qml/AppMenu.qml), so both of these change as
    // the user moves between windows and both go null when the last window
    // closes -- every item below guards on that rather than assuming a
    // controller exists.
    required property var controller
    // The focused window's ApplicationWindow (qml/Main.qml's `root`), for the
    // handful of window-level actions (resizeToActualSize, resizeToFitScreen,
    // visibility) that live there rather than on the player controller. Null
    // with no window open.
    required property var appRoot
    // The app-level WindowManager (context property `appHost`). Preferences,
    // About, Quit and Hide and Pause All are application actions, not
    // window actions, so they address this and keep working with no window
    // open at all.
    required property var host
    readonly property bool hasController: root.controller !== null && root.controller !== undefined
    readonly property bool hasWindow: root.appRoot !== null && root.appRoot !== undefined
    readonly property bool mediaLoaded: root.hasController && root.controller.hasMedia
    // The focused window's commands, or every command disabled with no window.
    readonly property PlayerActions commands: root.hasWindow ? root.appRoot.actions : idleCommands
    readonly property PlayerActions idleCommands: PlayerActions { window: null }

    Platform.Menu {
        // macOS replaces this title with the application's real name in the
        // menu bar; Qt.labs.platform still requires a non-empty title to
        // recognize this as the app menu.
        title: "WAM"

        Platform.MenuItem {
            text: "Preferences…"
            shortcut: StandardKey.Preferences
            role: Platform.MenuItem.PreferencesRole
            onTriggered: root.host.showPreferences()
        }
        Platform.MenuItem {
            text: "About WAM"
            role: Platform.MenuItem.AboutRole
            onTriggered: aboutDialog.open()
        }
        Platform.MenuItem {
            objectName: "wamQuitMenuItem"
            text: "Quit WAM"
            shortcut: StandardKey.Quit
            role: Platform.MenuItem.QuitRole
            onTriggered: Qt.quit()
        }
    }

    Platform.Menu {
        title: "File"

        Platform.MenuItem {
            text: "Open…"
            shortcut: StandardKey.Open
            // Deliberately the app-level open, not the focused window's:
            // File > Open is one of the three gestures (with Finder-open and
            // argv) that must produce a NEW window unless an empty one is
            // already sitting there to claim it. Loading into the window you
            // are looking at is the drag-and-drop gesture, and the empty
            // player's own click.
            onTriggered: root.host.openMedia()
        }
        // Newest first, a fixed pool like the Subtitles menu. A file that is
        // gone is greyed; a click opens like File > Open (a new window
        // unless an empty one claims it). App-level, so it works with no
        // window open.
        Platform.Menu {
            id: recentMenu
            title: "Open Recent"

            readonly property var recentSlots: [
                recent0, recent1, recent2, recent3, recent4, recent5, recent6, recent7, recent8, recent9
            ]

            function rebuild() {
                const files = appSettings.recentFiles;
                for (let i = 0; i < recentSlots.length; ++i) {
                    const item = recentSlots[i];
                    const path = i < files.length ? files[i] : "";
                    item.visible = path.length > 0;
                    item.text = path.length > 0 ? path.substring(path.lastIndexOf("/") + 1) : "";
                    item.enabled = path.length > 0 && appSettings.recentFileAvailable(path);
                }
                clearRecentItem.enabled = files.length > 0;
            }

            onAboutToShow: rebuild()
            Component.onCompleted: rebuild()

            Platform.MenuItem { id: recent0; visible: false; onTriggered: root.host.openRecent(0) }
            Platform.MenuItem { id: recent1; visible: false; onTriggered: root.host.openRecent(1) }
            Platform.MenuItem { id: recent2; visible: false; onTriggered: root.host.openRecent(2) }
            Platform.MenuItem { id: recent3; visible: false; onTriggered: root.host.openRecent(3) }
            Platform.MenuItem { id: recent4; visible: false; onTriggered: root.host.openRecent(4) }
            Platform.MenuItem { id: recent5; visible: false; onTriggered: root.host.openRecent(5) }
            Platform.MenuItem { id: recent6; visible: false; onTriggered: root.host.openRecent(6) }
            Platform.MenuItem { id: recent7; visible: false; onTriggered: root.host.openRecent(7) }
            Platform.MenuItem { id: recent8; visible: false; onTriggered: root.host.openRecent(8) }
            Platform.MenuItem { id: recent9; visible: false; onTriggered: root.host.openRecent(9) }
            Platform.MenuSeparator {}
            Platform.MenuItem {
                id: clearRecentItem
                text: "Clear Menu"
                onTriggered: {
                    appSettings.clearRecentFiles();
                    recentMenu.rebuild();
                }
            }

            readonly property Connections watcher: Connections {
                target: appSettings
                function onRecentFilesChanged() {
                    recentMenu.rebuild();
                }
            }
        }
        Platform.MenuSeparator {}
        // Cmd-Option-S is VLC's snapshot key; nothing else binds Cmd-Option.
        ActionMenuItem {
            command: root.commands.saveScreenshot
            shortcut: "Ctrl+Alt+S"
        }
        ActionMenuItem {
            command: root.commands.copyScreenshot
            shortcut: "Ctrl+Alt+C"
        }
        Platform.MenuSeparator {}
        ActionMenuItem {
            command: root.commands.closeWindow
            shortcut: StandardKey.Close
        }
    }

    Platform.Menu {
        title: "Playback"

        ActionMenuItem { command: root.commands.mute }
        ActionMenuItem { command: root.commands.playPause }
        ActionMenuItem { command: root.commands.skipForward }
        ActionMenuItem { command: root.commands.skipBack }
        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.nextFrame }
        ActionMenuItem { command: root.commands.previousFrame }
        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.seekToStart }
        // Cmd-J is VLC's; nothing else binds it.
        ActionMenuItem {
            command: root.commands.goToTime
            shortcut: "Ctrl+J"
        }
        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.setLoopPoint }
        ActionMenuItem { command: root.commands.clearLoop }

        // Built like the Subtitles menu below, for the same reasons: a fixed
        // pool of items re-synced imperatively, a radio mark on the chapter
        // the playhead is in, and an honest overflow line. Cmd-Shift-Right/
        // Left are QuickTime's chapter keys; nothing else binds them.
        Platform.Menu {
            id: chaptersMenu
            title: "Chapters"
            enabled: root.commands.hasChapters

            readonly property int slotCount: 16
            readonly property var list: root.hasController ? root.controller.chapters : []
            readonly property var chapterSlots: [
                chapter0, chapter1, chapter2, chapter3, chapter4, chapter5, chapter6, chapter7,
                chapter8, chapter9, chapter10, chapter11, chapter12, chapter13, chapter14, chapter15
            ]

            // Every path out of a click re-syncs, because the item has
            // already flipped its own check mark (see subtitlesMenu.selectSlot).
            function selectSlot(index) {
                const controller = root.controller;
                if (controller && root.appRoot)
                    root.appRoot.showChapterOsd(controller.seekToChapter(index));
                root.rebuildChapterItems();
            }

            ActionMenuItem {
                command: root.commands.nextChapter
                shortcut: "Ctrl+Shift+Right"
            }
            ActionMenuItem {
                command: root.commands.previousChapter
                shortcut: "Ctrl+Shift+Left"
            }
            Platform.MenuSeparator {}

            Platform.MenuItem { id: chapter0; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(0) }
            Platform.MenuItem { id: chapter1; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(1) }
            Platform.MenuItem { id: chapter2; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(2) }
            Platform.MenuItem { id: chapter3; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(3) }
            Platform.MenuItem { id: chapter4; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(4) }
            Platform.MenuItem { id: chapter5; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(5) }
            Platform.MenuItem { id: chapter6; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(6) }
            Platform.MenuItem { id: chapter7; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(7) }
            Platform.MenuItem { id: chapter8; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(8) }
            Platform.MenuItem { id: chapter9; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(9) }
            Platform.MenuItem { id: chapter10; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(10) }
            Platform.MenuItem { id: chapter11; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(11) }
            Platform.MenuItem { id: chapter12; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(12) }
            Platform.MenuItem { id: chapter13; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(13) }
            Platform.MenuItem { id: chapter14; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(14) }
            Platform.MenuItem { id: chapter15; checkable: true; visible: false; onTriggered: chaptersMenu.selectSlot(15) }

            Platform.MenuItem {
                enabled: false
                visible: chaptersMenu.list.length > chaptersMenu.slotCount
                text: visible
                    ? (chaptersMenu.list.length - chaptersMenu.slotCount) + " more chapters not listed"
                    : ""
            }
        }

        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.nextFile }
        ActionMenuItem { command: root.commands.previousFile }

        // The focused window's queue, as a fixed pool of rows for the same
        // reasons as the Subtitles menu below: a window of slotCount entries
        // around the playing one, the playing one checked, and a row saying
        // how many are not listed. A click plays that entry.
        Platform.Menu {
            id: upNextMenu
            title: "Up Next"
            enabled: root.queue !== null && root.queue.count > 0

            readonly property int slotCount: 20
            property int firstIndex: 0
            readonly property var upNextSlots: [
                upNext0, upNext1, upNext2, upNext3, upNext4, upNext5, upNext6, upNext7, upNext8, upNext9,
                upNext10, upNext11, upNext12, upNext13, upNext14, upNext15, upNext16, upNext17, upNext18, upNext19
            ]

            function select(slot) {
                const queue = root.queue;
                if (queue !== null)
                    queue.jumpTo(upNextMenu.firstIndex + slot);
                root.rebuildUpNextItems();
            }

            Platform.MenuItem { id: upNext0; checkable: true; visible: false; onTriggered: upNextMenu.select(0) }
            Platform.MenuItem { id: upNext1; checkable: true; visible: false; onTriggered: upNextMenu.select(1) }
            Platform.MenuItem { id: upNext2; checkable: true; visible: false; onTriggered: upNextMenu.select(2) }
            Platform.MenuItem { id: upNext3; checkable: true; visible: false; onTriggered: upNextMenu.select(3) }
            Platform.MenuItem { id: upNext4; checkable: true; visible: false; onTriggered: upNextMenu.select(4) }
            Platform.MenuItem { id: upNext5; checkable: true; visible: false; onTriggered: upNextMenu.select(5) }
            Platform.MenuItem { id: upNext6; checkable: true; visible: false; onTriggered: upNextMenu.select(6) }
            Platform.MenuItem { id: upNext7; checkable: true; visible: false; onTriggered: upNextMenu.select(7) }
            Platform.MenuItem { id: upNext8; checkable: true; visible: false; onTriggered: upNextMenu.select(8) }
            Platform.MenuItem { id: upNext9; checkable: true; visible: false; onTriggered: upNextMenu.select(9) }
            Platform.MenuItem { id: upNext10; checkable: true; visible: false; onTriggered: upNextMenu.select(10) }
            Platform.MenuItem { id: upNext11; checkable: true; visible: false; onTriggered: upNextMenu.select(11) }
            Platform.MenuItem { id: upNext12; checkable: true; visible: false; onTriggered: upNextMenu.select(12) }
            Platform.MenuItem { id: upNext13; checkable: true; visible: false; onTriggered: upNextMenu.select(13) }
            Platform.MenuItem { id: upNext14; checkable: true; visible: false; onTriggered: upNextMenu.select(14) }
            Platform.MenuItem { id: upNext15; checkable: true; visible: false; onTriggered: upNextMenu.select(15) }
            Platform.MenuItem { id: upNext16; checkable: true; visible: false; onTriggered: upNextMenu.select(16) }
            Platform.MenuItem { id: upNext17; checkable: true; visible: false; onTriggered: upNextMenu.select(17) }
            Platform.MenuItem { id: upNext18; checkable: true; visible: false; onTriggered: upNextMenu.select(18) }
            Platform.MenuItem { id: upNext19; checkable: true; visible: false; onTriggered: upNextMenu.select(19) }

            Platform.MenuItem {
                id: upNextOverflowItem
                enabled: false
                visible: false
            }
        }

        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.repeatOff }
        ActionMenuItem { command: root.commands.repeatOne }
        ActionMenuItem { command: root.commands.repeatAll }

    }

    // The Chapters submenu's labels and radio mark, from the focused
    // controller directly (the ordering reason rebuildSubtitleItems gives).
    function rebuildChapterItems() {
        const controller = root.controller;
        const list = controller ? controller.chapters : [];
        const current = controller ? controller.currentChapter : -1;
        for (let i = 0; i < chaptersMenu.chapterSlots.length; ++i) {
            const item = chaptersMenu.chapterSlots[i];
            if (i >= list.length) {
                item.visible = false;
                item.text = "";
                item.checked = false;
                continue;
            }
            item.visible = true;
            item.text = list[i].title.length > 0 ? list[i].title : "Chapter " + (i + 1);
            item.checked = i === current;
        }
    }

    Connections {
        target: root.controller

        function onChaptersChanged() {
            root.rebuildChapterItems();
        }

        function onCurrentChapterChanged() {
            root.rebuildChapterItems();
        }
    }

    // The focused window's queue, or null.
    readonly property var queue: root.hasWindow ? root.appRoot.queue : null

    // Re-writes the Up Next rows from the queue: labels, visibility and the
    // check mark (which a click flips on its own, see ActionMenuItem.qml).
    // Reads appRoot directly for the ordering reason rebuildSubtitleItems
    // gives.
    function rebuildUpNextItems() {
        const queue = root.appRoot ? root.appRoot.queue : null;
        const count = queue ? queue.count : 0;
        const current = queue ? queue.currentIndex : -1;
        const slots = upNextMenu.upNextSlots;
        // Two rows of context before the playing entry, then what follows.
        const first = Math.max(0, Math.min(current - 2, count - slots.length));
        upNextMenu.firstIndex = first;
        for (let i = 0; i < slots.length; ++i) {
            const index = first + i;
            const item = slots[i];
            if (index >= count) {
                item.visible = false;
                item.text = "";
                item.checked = false;
                continue;
            }
            item.visible = true;
            item.text = queue.titleAt(index);
            item.checked = index === current;
        }
        const hidden = count - Math.min(count, slots.length);
        upNextOverflowItem.visible = hidden > 0;
        upNextOverflowItem.text = hidden > 0
            ? (hidden === 1 ? "1 more file is not listed" : hidden + " more files are not listed")
            : "";
    }

    Connections {
        target: root.queue
        function onChanged() {
            root.rebuildUpNextItems();
        }
    }

    // ---------------------------------------------------------------------
    // Subtitles.
    //
    // VLC-shaped: Off, then one radio item per subtitle SOURCE the focused
    // window has for the file it is playing -- embedded text tracks first,
    // then generated captions, then anything the user loaded -- then a way to
    // add a file. The list is rebuilt from the engine that is actually
    // playing (the container on the native route, mpv's track-list on the
    // compatibility route), so the same menu works either way.
    //
    // A FIXED POOL of items rather than an Instantiator. Qt.labs.platform
    // mutates the real NSMenu and writes a checkable item's `checked` itself
    // on a click (see ActionMenuItem.qml). A static pool keeps every item's
    // identity stable across focus changes and file changes, so the one
    // imperative re-sync below is the whole story; creating and destroying
    // native menu items on every open would add a second, harder failure
    // mode for no user-visible gain.
    Platform.Menu {
        id: subtitlesMenu
        title: "Subtitles"

        // Number of track slots. Files carry a handful; Matroska's own track
        // budget is 64. Sources past this are not listed -- see the label on
        // the overflow item, which says so rather than silently hiding them.
        readonly property int slotCount: 16
        // Bindings, used only for `visible` on the overflow row. Everything
        // that has to be CORRECT at the instant it is written -- the item
        // labels and the radio marks -- reads the controller directly instead;
        // see rebuildSubtitleItems below for why.
        readonly property var tracks: root.hasController ? root.controller.subtitleTracks : []

        // Re-writes every item's `checked` from the controller's real
        // selection. Called on any change and after every click, because
        // Qt.labs.platform writes `checked` itself on a click and a plain
        // binding would not survive it.
        function syncChecks() {
            const active = root.controller ? root.controller.activeSubtitleTrack : -1;
            const list = root.controller ? root.controller.subtitleTracks : [];
            offMenuItem.checked = active === -1;
            for (let i = 0; i < subtitleSlots.length; ++i) {
                const entry = i < list.length ? list[i] : null;
                subtitleSlots[i].checked = entry !== null && entry.id === active;
            }
        }

        readonly property var subtitleSlots: [
            slot0, slot1, slot2, slot3, slot4, slot5, slot6, slot7,
            slot8, slot9, slot10, slot11, slot12, slot13, slot14, slot15
        ]

        // What a click on track slot `index` does.
        //
        // Every slot MUST have this. A checkable Qt.labs.platform item flips
        // its own `checked` when it is activated, so a slot with no handler
        // does not merely fail to select the track -- it puts a check mark
        // next to it and leaves the real selection alone. Nothing then fires
        // activeSubtitleTrackChanged, so the imperative re-sync that carries
        // the radio semantics never runs, `Off` stays checked, and a second
        // click on the other track adds a third check mark.
        //
        // syncChecks() runs on EVERY path out of here, including the ones
        // that change nothing (a click on the already-selected row, a slot
        // whose track vanished in a rebuild between the menu opening and the
        // click). Those paths emit no signal, so without this call the item's
        // self-toggled `checked` would survive as a phantom mark.
        function selectSlot(index) {
            const controller = root.controller;
            const list = controller ? controller.subtitleTracks : [];
            if (controller && index >= 0 && index < list.length) {
                controller.selectSubtitleTrack(list[index].id);
            }
            subtitlesMenu.syncChecks();
        }

        Platform.MenuItem {
            id: offMenuItem
            text: "Off"
            checkable: true
            checked: true
            enabled: root.mediaLoaded
            onTriggered: {
                root.controller.selectSubtitleTrack(-1);
                subtitlesMenu.syncChecks();
            }
        }

        Platform.MenuItem { id: slot0; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(0) }
        Platform.MenuItem { id: slot1; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(1) }
        Platform.MenuItem { id: slot2; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(2) }
        Platform.MenuItem { id: slot3; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(3) }
        Platform.MenuItem { id: slot4; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(4) }
        Platform.MenuItem { id: slot5; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(5) }
        Platform.MenuItem { id: slot6; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(6) }
        Platform.MenuItem { id: slot7; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(7) }
        Platform.MenuItem { id: slot8; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(8) }
        Platform.MenuItem { id: slot9; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(9) }
        Platform.MenuItem { id: slot10; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(10) }
        Platform.MenuItem { id: slot11; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(11) }
        Platform.MenuItem { id: slot12; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(12) }
        Platform.MenuItem { id: slot13; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(13) }
        Platform.MenuItem { id: slot14; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(14) }
        Platform.MenuItem { id: slot15; checkable: true; visible: false; onTriggered: subtitlesMenu.selectSlot(15) }

        Platform.MenuItem {
            id: subtitleOverflowItem
            enabled: false
            visible: subtitlesMenu.tracks.length > subtitlesMenu.slotCount
            text: visible
                ? (subtitlesMenu.tracks.length - subtitlesMenu.slotCount) + " more tracks are not listed"
                : ""
        }

        Platform.MenuSeparator {}

        ActionMenuItem { command: root.commands.loadSubtitles }

        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.subtitleDelayLater }
        ActionMenuItem { command: root.commands.subtitleDelayEarlier }
        ActionMenuItem { command: root.commands.subtitleDelayReset }

        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.subtitleBigger }
        ActionMenuItem { command: root.commands.subtitleSmaller }
        ActionMenuItem { command: root.commands.subtitleSizeReset }
        ActionMenuItem { command: root.commands.subtitleRaise }
        ActionMenuItem { command: root.commands.subtitleLower }
        ActionMenuItem { command: root.commands.subtitlePositionReset }
    }

    // Keeps the Subtitles menu's items following the focused controller: their
    // labels when a new file is opened or the route flips, their radio marks
    // when the selection changes from anywhere (the menu, the transport
    // button, a generated caption selecting itself). Imperative for the
    // reason ActionMenuItem's check mark is.
    function rebuildSubtitleItems() {
        // Reads root.controller DIRECTLY rather than the derived `tracks` and
        // `hasController` bindings. This runs from onControllerChanged, and a
        // handler on a property fires without any guarantee that the bindings
        // depending on that same property have been re-evaluated yet, so the
        // derived bindings can still hold the previous window's tracks and
        // check mark after focus moves. Reading the thing that actually
        // changed is the only ordering-independent fix.
        const controller = root.controller;
        const list = controller ? controller.subtitleTracks : [];
        const active = controller ? controller.activeSubtitleTrack : -1;
        const loaded = controller ? controller.hasMedia : false;
        for (let i = 0; i < subtitlesMenu.subtitleSlots.length; ++i) {
            const item = subtitlesMenu.subtitleSlots[i];
            const entry = i < list.length ? list[i] : null;
            if (entry === null) {
                item.visible = false;
                item.text = "";
                item.enabled = false;
                item.checked = false;
                continue;
            }
            item.visible = true;
            item.enabled = loaded;
            item.text = entry.label;
            item.checked = entry.id === active;
        }
        offMenuItem.checked = active === -1;
    }

    Connections {
        target: root.controller

        function onSubtitleTracksChanged() {
            root.rebuildSubtitleItems();
        }

        function onActiveSubtitleTrackChanged() {
            root.rebuildSubtitleItems();
        }

        function onHasMediaChanged() {
            root.rebuildSubtitleItems();
        }
    }

    Component.onCompleted: {
        root.rebuildSubtitleItems();
        root.rebuildChapterItems();
        root.rebuildAudioItems();
        root.rebuildOutputItems();
    }

    // ---------------------------------------------------------------------
    // Audio: one radio item per audio track of the focused window's file,
    // built like the Subtitles menu above (a fixed pool re-synced
    // imperatively) for the same reasons. On the native route a switch
    // re-opens the file; the mark moves once the engine reports the track it
    // actually plays, and goes back (with a notice) when it did not take it.
    Platform.Menu {
        id: audioMenu
        title: "Audio"

        readonly property int slotCount: 16
        readonly property var tracks: root.hasController ? root.controller.audioTracks : []
        readonly property var audioSlots: [
            audio0, audio1, audio2, audio3, audio4, audio5, audio6, audio7,
            audio8, audio9, audio10, audio11, audio12, audio13, audio14, audio15
        ]

        // Every path out of a click re-syncs (see subtitlesMenu.selectSlot).
        function selectSlot(index) {
            if (root.controller && index !== root.controller.activeAudioTrack && root.appRoot)
                root.appRoot.showAudioTrackOsd(index);
            if (root.controller)
                root.controller.selectAudioTrack(index);
            root.rebuildAudioItems();
        }

        Platform.MenuItem {
            id: noAudioItem
            text: "No Audio Tracks"
            enabled: false
            visible: audioMenu.tracks.length === 0
        }
        Platform.MenuItem { id: audio0; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(0) }
        Platform.MenuItem { id: audio1; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(1) }
        Platform.MenuItem { id: audio2; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(2) }
        Platform.MenuItem { id: audio3; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(3) }
        Platform.MenuItem { id: audio4; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(4) }
        Platform.MenuItem { id: audio5; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(5) }
        Platform.MenuItem { id: audio6; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(6) }
        Platform.MenuItem { id: audio7; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(7) }
        Platform.MenuItem { id: audio8; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(8) }
        Platform.MenuItem { id: audio9; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(9) }
        Platform.MenuItem { id: audio10; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(10) }
        Platform.MenuItem { id: audio11; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(11) }
        Platform.MenuItem { id: audio12; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(12) }
        Platform.MenuItem { id: audio13; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(13) }
        Platform.MenuItem { id: audio14; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(14) }
        Platform.MenuItem { id: audio15; checkable: true; visible: false; onTriggered: audioMenu.selectSlot(15) }
        Platform.MenuItem {
            enabled: false
            visible: audioMenu.tracks.length > audioMenu.slotCount
            text: visible ? (audioMenu.tracks.length - audioMenu.slotCount) + " more tracks are not listed" : ""
        }

        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.audioDelayLater }
        ActionMenuItem { command: root.commands.audioDelayEarlier }
        ActionMenuItem { command: root.commands.audioDelayReset }
        // Why the three above are greyed on the native route.
        Platform.MenuItem {
            enabled: false
            visible: root.mediaLoaded && !root.controller.loading && !root.controller.audioDelayAvailable
            text: "Audio delay needs the compatibility engine (native playback keeps audio as its clock)"
        }

        Platform.MenuSeparator {}
        // App-wide: System Default follows the system's default output as it
        // changes; a device is remembered by its UID. A chosen device that is
        // not connected is listed, greyed, while the default plays.
        Platform.Menu {
            id: outputMenu
            title: "Output Device"

            readonly property var deviceSlots: [
                output0, output1, output2, output3, output4, output5, output6, output7,
                output8, output9, output10, output11, output12, output13, output14, output15
            ]

            function selectSlot(index) {
                const model = root.audioOutput;
                const list = model ? model.devices : [];
                if (model && index >= 0 && index < list.length)
                    model.select(list[index].uid);
                root.rebuildOutputItems();
            }

            Platform.MenuItem {
                id: systemDefaultItem
                checkable: true
                text: "System Default"
                onTriggered: {
                    if (root.audioOutput)
                        root.audioOutput.select("");
                    root.rebuildOutputItems();
                }
            }
            Platform.MenuSeparator {}
            Platform.MenuItem { id: output0; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(0) }
            Platform.MenuItem { id: output1; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(1) }
            Platform.MenuItem { id: output2; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(2) }
            Platform.MenuItem { id: output3; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(3) }
            Platform.MenuItem { id: output4; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(4) }
            Platform.MenuItem { id: output5; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(5) }
            Platform.MenuItem { id: output6; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(6) }
            Platform.MenuItem { id: output7; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(7) }
            Platform.MenuItem { id: output8; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(8) }
            Platform.MenuItem { id: output9; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(9) }
            Platform.MenuItem { id: output10; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(10) }
            Platform.MenuItem { id: output11; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(11) }
            Platform.MenuItem { id: output12; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(12) }
            Platform.MenuItem { id: output13; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(13) }
            Platform.MenuItem { id: output14; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(14) }
            Platform.MenuItem { id: output15; checkable: true; visible: false; onTriggered: outputMenu.selectSlot(15) }
            Platform.MenuItem {
                id: missingOutputItem
                enabled: false
                visible: false
            }
        }
    }

    // The app's output device model (WindowManager::audioOutput).
    readonly property var audioOutput: root.host ? root.host.audioOutput : null

    // The Output Device rows from the model directly (the ordering reason
    // rebuildSubtitleItems gives).
    function rebuildOutputItems() {
        const model = root.host ? root.host.audioOutput : null;
        const list = model ? model.devices : [];
        const selected = model ? model.selectedUid : "";
        const missing = model ? model.selectedMissing : false;
        systemDefaultItem.text = model && model.defaultName.length > 0
            ? "System Default (" + model.defaultName + ")" : "System Default";
        systemDefaultItem.checked = selected === "" || missing;
        for (let i = 0; i < outputMenu.deviceSlots.length; ++i) {
            const item = outputMenu.deviceSlots[i];
            if (i >= list.length) {
                item.visible = false;
                item.text = "";
                item.checked = false;
                continue;
            }
            item.visible = true;
            item.text = list[i].name;
            item.checked = list[i].uid === selected;
        }
        missingOutputItem.visible = missing;
        missingOutputItem.text = missing ? model.selectedName + " (not connected)" : "";
    }

    Connections {
        target: root.audioOutput
        function onChanged() { root.rebuildOutputItems(); }
    }

    // The Audio menu's labels and radio mark, from the focused controller
    // directly (the ordering reason rebuildSubtitleItems gives). Disabled
    // while a native switch is re-opening the file.
    function rebuildAudioItems() {
        const controller = root.controller;
        const list = controller ? controller.audioTracks : [];
        const active = controller ? controller.activeAudioTrack : -1;
        const usable = controller ? controller.hasMedia && !controller.audioTrackSwitching : false;
        for (let i = 0; i < audioMenu.audioSlots.length; ++i) {
            const item = audioMenu.audioSlots[i];
            if (i >= list.length) {
                item.visible = false;
                item.text = "";
                item.checked = false;
                continue;
            }
            item.visible = true;
            item.enabled = usable;
            item.text = list[i].label;
            item.checked = i === active;
        }
    }

    Connections {
        target: root.controller
        function onAudioTracksChanged() { root.rebuildAudioItems(); }
        function onActiveAudioTrackChanged() { root.rebuildAudioItems(); }
        function onHasMediaChanged() { root.rebuildAudioItems(); }
    }

    Platform.Menu {
        title: "View"

        ActionMenuItem { command: root.commands.actualSize }
        ActionMenuItem { command: root.commands.fitToScreen }
        // Grows the window to the screen's visible frame and letterboxes the
        // video inside it, overriding Window Hugs Video for this window; a
        // second trigger restores the exact frame. Nothing else binds any
        // Cmd-Shift sequence.
        ActionMenuItem {
            command: root.commands.fillScreenPadded
            shortcut: "Ctrl+Shift+F"
        }
        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.fullScreenToggle }
        Platform.MenuSeparator {}
        // QuickTime-style floating window: the windowed frame hugs the
        // video's aspect ratio (no letterbox bars).
        ActionMenuItem { command: root.commands.windowHugsVideo }
        ActionMenuItem { command: root.commands.floatOnTop }
        Platform.MenuSeparator {}
        // Two independent viewing modes, useful apart: one is about the
        // picture, the other about everything that is not the picture.
        ActionMenuItem { command: root.commands.vivid }
        ActionMenuItem { command: root.commands.theater }
        Platform.MenuSeparator {}
        ActionMenuItem { command: root.commands.hideAndPauseAll }
        Platform.MenuSeparator {}
        // QuickTime's inspector key.
        ActionMenuItem {
            command: root.commands.mediaInfo
            shortcut: "Ctrl+I"
        }
        ActionMenuItem { command: root.commands.queuePanel }
        Platform.MenuSeparator {}
        ActionMenuItem {
            command: root.commands.rotateLeft
            shortcut: "Ctrl+L"
        }
        ActionMenuItem {
            command: root.commands.rotateRight
            shortcut: "Ctrl+R"
        }
        ActionMenuItem {
            command: root.commands.flipHorizontal
            shortcut: "Ctrl+Shift+H"
        }
        ActionMenuItem {
            command: root.commands.flipVertical
            shortcut: "Ctrl+Shift+V"
        }
        ActionMenuItem { command: root.commands.resetTransform }
        ActionMenuItem { command: root.commands.deinterlace }
    }

    onControllerChanged: {
        // The Subtitles menu is per focused window: moving focus between two
        // windows must show each one's own tracks and its own selection.
        root.rebuildSubtitleItems();
        root.rebuildChapterItems();
        root.rebuildAudioItems();
    }
    onAudioOutputChanged: root.rebuildOutputItems()
    onAppRootChanged: root.rebuildUpNextItems()

    Platform.MessageDialog {
        id: aboutDialog
        title: "About " + Qt.application.name
        text: Qt.application.name + "\nVersion " + Qt.application.version
    }
}
