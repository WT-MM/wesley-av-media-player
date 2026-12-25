import QtQuick
import QtQuick.Controls

FocusScope {
    id: root

    required property var player
    // The window's PlayerActions; every button triggers one of its commands.
    required property var actions
    property bool revealed: true
    property bool suppressed: false
    property bool instantHide: false
    property color accentColor: "#f1f1f2"
    // The two viewing-mode toggles. Held by the window (qml/Main.qml), not by
    // the player: like Fill Screen (Padded), they are a way of looking at THIS
    // window right now rather than anything about the media.
    property bool vividActive: false
    // False for an HDR source. Such a source already occupies the display's
    // extended range; a boost on top of it would only clip its highlights, so
    // the control says so rather than pretending to work.
    property bool vividAvailable: true
    property real vividBoost: 1.6
    property bool theaterActive: false
    property bool compact: width < 560
    // When the inline slider can't fit, the speaker icon stays in place and
    // a small glass flyout with a vertical slider takes over -- QuickTime-
    // like "always reachable" volume, matched to the transport's own fade
    // timing.
    property bool volumePopupOpen: false
    // True for a moment after a scroll gesture changed the volume. It opens
    // the compact flyout, shows the percentage readout beside the wide
    // slider, and counts as transport interaction so the chrome does not fade
    // out from under the feedback it was asked to show.
    property bool volumeFeedback: false
    readonly property bool volumePopupWanted: compact
        && (muteButton.hovered || volumePopupHover.hovered
            || popupVolumeSlider.pressed || root.volumeFeedback
            || (popupVolumeSlider.activeFocus && root.keyboardFocusInside))
    // Volume runs to the window's configured "Maximum volume" (Preferences;
    // 100/125/150/200/300/400%, default 200%). Both sliders take this as
    // their `to`, so the track ALWAYS spans 0..maximum whatever it is set to
    // -- the range is re-scaled, never clipped.
    //
    // Unity therefore moves: it sits at travel 1/maximum along the track and
    // is marked there with a tick plus the magnetic snap, the same shape the
    // speed slider gives 1x. 200% puts it at the midpoint, 400% at the
    // quarter point, and 100% at the very right edge -- at which point there is no boost region left at all and the
    // tick is redundant with the end of the track, so it is dropped.
    readonly property real maximumVolume: appSettings.maximumVolume
    readonly property real volumeDetentTravel: 1 / maximumVolume
    readonly property bool volumeBoostAvailable: maximumVolume > 1.0001
    // The readout is deliberately not always on: below unity the track says
    // everything and the chrome stays as quiet as the rest of it. It appears
    // when the level is boosted -- where the number is the difference between
    // "loud" and "clipping" -- and while the level is actively being changed.
    readonly property bool volumeReadoutVisible: root.player.volume > 1.0001
        || volumeSlider.pressed || popupVolumeSlider.pressed
        || root.volumeFeedback

    function formatVolume(volume) {
        return Math.round(volume * 100) + "%";
    }

    // Called by the window when a scroll gesture over the video changed this
    // window's volume.
    function flashVolume() {
        volumeFeedback = true;
        volumeFeedbackTimer.restart();
    }
    readonly property bool hovered: panelHover.hovered
    // Keyboard (Tab, Full Keyboard Access) or VoiceOver focus on one of this
    // bar's controls. It holds the chrome up exactly like a hovering
    // pointer: a focus ring on a control that has faded out is no focus ring.
    // Focus a pointer press left behind (a scrub focuses the scrubber) must
    // not pin the bar, and the focus reason alone cannot tell: a closing
    // panel hands focus back for another reason, and so does Qt when a bar
    // disabled with focus in it is enabled again. So the control the pointer
    // took is remembered until focus moves on to another one or arrives by Tab.
    readonly property Item focusedControl: Window.activeFocusItem
    property Item pointerControl: null
    readonly property bool keyboardFocusInside: root.activeFocus && focusedControl !== null
        && focusedControl !== root && focusedControl !== pointerControl
    onFocusedControlChanged: {
        if (!root.activeFocus || focusedControl === root)
            return;
        const reason = focusedControl.focusReason;
        if (reason === Qt.MouseFocusReason)
            pointerControl = focusedControl;
        else if (focusedControl !== pointerControl || reason === Qt.TabFocusReason || reason === Qt.BacktabFocusReason)
            pointerControl = null;
    }
    // Asked to be on screen, from the first moment of the fade-in.
    readonly property bool wanted: revealed && !suppressed && player.hasMedia
    // On screen or on its way in, as opposed to faded to nothing.
    readonly property bool shown: wanted || opacity > 0.5
    // While an assistive client reads the tree the faded bar stays in it:
    // a control that leaves the tree every three seconds cannot be found
    // again. Qt reports an item at exactly zero opacity as invisible and the
    // Cocoa bridge then drops it, so "faded" is `fadedOpacity` -- a thousandth,
    // which rounds to no ink at all -- rather than 0. Pointer input to the
    // faded bar is fenced off by the press guard at the bottom of this file,
    // so nothing unseen can be clicked. Ceiling: while faded and present the
    // scrubber still takes one whole-second value update (one scene-graph
    // pass) per second.
    readonly property bool presentForAccessibility: appHost.accessibilityActive && player.hasMedia
    readonly property real fadedOpacity: presentForAccessibility ? 0.001 : 0
    // A pointer merely resting on the transport (no button down) counts as
    // "active" too -- otherwise the idle timer in Main.qml can fade the
    // panel out from directly under a stationary cursor that is parked on
    // it, which is exactly the QuickTime-style pin the transport is meant
    // to honor (see Main.qml's hideControls/transportInteractionChanged).
    readonly property bool interactionActive: hovered
        || keyboardFocusInside
        || volumePopupOpen
        || volumeFeedback
        // The speed panel lives in the window overlay, so the pointer can be
        // inside it without ever hovering the transport. Counting it as
        // activity is what stops Main.qml's idle timer fading the chrome out
        // from under an open panel.
        || speedPopup.visible
        || moreMenu.visible
        || panelDrag.pressed
        || timeline.scrubbing
        || volumeSlider.pressed
        || popupVolumeSlider.pressed
        || muteButton.down
        || backButton.down
        || playButton.down
        || forwardButton.down
        || rateButton.down
        || captionsButton.down
        || editButton.down
        || vividButton.down
        || theaterButton.down
        || fullscreenButton.down
    readonly property int elapsedWholeSeconds: Math.floor(timeline.displayPosition)
    signal interaction
    signal moveRequested(real targetX, real targetY)
    // A control on this bar changed the level (either slider, or the mute
    // button). The window puts the value on screen in its volume OSD -- the
    // same readout a scroll over the picture produces, so a drag and a scroll
    // give identical feedback. Emitted per move, so a drag updates the card
    // that is already up rather than flickering a new one.
    signal volumeOsdRequested

    // "2x" for the whole rates the presets use, "1.36x" for a grid step in
    // between -- the same rule the speed button uses.
    function formatRate(rate) {
        return Number(rate).toFixed(rate % 1 === 0 ? 0 : 2) + "×";
    }

    function formatTime(seconds) {
        if (!isFinite(seconds) || seconds < 0)
            seconds = 0;
        const total = Math.floor(seconds);
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const secs = total % 60;
        if (hours > 0)
            return hours + ":" + String(minutes).padStart(2, "0") + ":" + String(secs).padStart(2, "0");
        return minutes + ":" + String(secs).padStart(2, "0");
    }

    function formatLoopTime(seconds) {
        return formatTime(seconds) + "." + Math.floor((seconds - Math.floor(seconds)) * 10);
    }

    implicitWidth: 660
    implicitHeight: compact ? 104 : 96
    opacity: wanted ? 1 : fadedOpacity
    enabled: opacity > 0.05 || interactionActive || presentForAccessibility || wanted
    // `wanted` makes it visible in the same turn, not one animation tick
    // later, so a Tab that reveals the bar can land focus in it at once.
    visible: opacity > 0 || interactionActive || presentForAccessibility || wanted
    // A group, not a toolbar: Qt's Cocoa bridge flattens toolbars away, and
    // the name is what tells a VoiceOver user where they are.
    Accessible.role: Accessible.Grouping
    Accessible.name: "Playback controls"

    // Escape from inside the bar hands focus back to the video, unless a
    // command wants the key (leaving crop, Quick Edit or full screen).
    signal focusReleaseRequested
    Keys.onEscapePressed: event => {
        if (root.actions.dismissEdit.enabled) {
            event.accepted = false;
            return;
        }
        root.focusReleaseRequested();
    }

    Behavior on opacity {
        NumberAnimation {
            // Reveal: snappy 135ms. Idle fade-out: smooth but quick 250ms.
            // Pointer-left-window / suppressed stays instant. Matches the
            // titlebar band's own Behavior on opacity in Main.qml.
            duration: root.instantHide || root.suppressed ? 0 : (root.revealed ? 135 : 250)
            easing.type: Easing.OutCubic
        }
    }

    // A short close delay bridges the few unhovered pixels between the icon
    // and the popup above it, so moving the cursor up into the flyout
    // doesn't flicker the fade.
    onVolumePopupWantedChanged: {
        if (volumePopupWanted) {
            volumePopupCloseTimer.stop();
            volumePopupOpen = true;
        } else {
            volumePopupCloseTimer.restart();
        }
    }
    onCompactChanged: {
        if (!compact)
            volumePopupOpen = false;
    }
    // `suppressed` drives opacity straight to 0 regardless of
    // interactionActive (window deactivated, Quick Edit taking the width),
    // and the panel lives in the window overlay rather than inside the
    // faded item -- so it has to be dismissed rather than left floating over
    // a chrome that is no longer there.
    onSuppressedChanged: {
        if (suppressed)
            speedPopup.close();
    }

    Timer {
        id: volumePopupCloseTimer
        interval: 150
        onTriggered: root.volumePopupOpen = false
    }

    // How long the scroll-gesture feedback stays up after the last delta.
    // Slightly longer than PlayerController's 200 ms gesture settle so the
    // readout survives the pause between a swipe and its momentum tail.
    Timer {
        id: volumeFeedbackTimer
        interval: 900
        onTriggered: root.volumeFeedback = false
    }

    // Reduce Transparency makes the glass solid; Increase Contrast edges it.
    readonly property color glassColor: appHost.reduceTransparency ? "#1b1b1e" : "#d51b1b1e"
    readonly property color glassBorder: appHost.increaseContrast ? "#a0ffffff" : "transparent"
    readonly property color secondaryText: appHost.increaseContrast ? "#ffffff" : "#c8ffffff"
    readonly property color trackColor: appHost.increaseContrast ? "#c0ffffff" : "#70ffffff"

    Rectangle {
        id: glass
        anchors.fill: parent
        radius: root.compact ? 14 : 15
        color: root.glassColor
        border.width: appHost.increaseContrast ? 1 : 0
        border.color: root.glassBorder
    }

    // The transport is not the video surface: a wheel over the bar must never
    // reach the window's scroll-gesture handler underneath it. QtQuick
    // Controls' Slider defaults wheelEnabled to false, so without this the
    // wheel would fall straight through the volume slider onto the video's
    // handler and the bar would behave like the picture behind it.
    // acceptedButtons: Qt.NoButton leaves every press, drag and hover to the
    // real controls stacked above and below this.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.NoButton
        // ...but it stands down while a video gesture is already live. The
        // chrome reveals itself in response to the very first scroll, and
        // with the transport parked at the bottom it can appear directly
        // under a cursor that is mid-sweep. Blocking then would kill the
        // gesture the reveal was feedback for. A gesture that STARTS over the
        // bar still finds this armed, which is the case that matters.
        enabled: !root.player.scrollGestureActive && root.shown
        onWheel: wheel => wheel.accepted = true
    }

    // The blank chrome is a drag surface, like QuickTime's floating palette.
    // Interactive children are declared later and stay above this MouseArea, so
    // starting on a timeline, slider, or button never moves the panel.
    MouseArea {
        id: panelDrag
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton
        hoverEnabled: true
        preventStealing: true
        cursorShape: pressed ? Qt.ClosedHandCursor : Qt.OpenHandCursor

        property real originX: 0
        property real originY: 0
        property point pressInParent: Qt.point(0, 0)

        onPressed: mouse => {
            root.forceActiveFocus(Qt.MouseFocusReason);
            originX = root.x;
            originY = root.y;
            pressInParent = root.mapToItem(root.parent, mouse.x, mouse.y);
            root.interaction();
        }
        onPositionChanged: mouse => {
            if (!pressed)
                return;
            const point = root.mapToItem(root.parent, mouse.x, mouse.y);
            root.moveRequested(originX + point.x - pressInParent.x,
                               originY + point.y - pressInParent.y);
            root.interaction();
        }
        onReleased: root.interaction()
        onCanceled: root.interaction()
    }

    HoverHandler {
        id: panelHover
        onHoveredChanged: {
            if (hovered)
                root.interaction();
        }
    }

    Scrubber {
        id: timeline
        objectName: "timeline"
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 8
        anchors.leftMargin: 18
        anchors.rightMargin: 18
        height: 24
        to: Math.max(1, root.player.duration)
        stepSize: appSettings.seekStepSeconds
        // Once the palette has faded out, disconnect its geometry from
        // the player's frame-rate position notifications. Re-evaluating when it
        // becomes visible snaps directly to the current position. Faded but
        // kept for an assistive client, it follows whole seconds only.
        mediaPosition: root.opacity > 0.01 ? root.player.position
            : root.visible ? Math.floor(root.player.position) : 0
        accessibleValueText: root.formatTime(root.elapsedWholeSeconds) + " of " + root.formatTime(root.player.duration)
        loopDescription: loopStart >= 0 ? "Loop start " + root.formatLoopTime(loopStart)
            + (loopEnd >= 0 ? ", end " + root.formatLoopTime(loopEnd) : "") + "." : ""
        source: root.player.source
        accentColor: root.accentColor
        hoverTimeText: root.player.duration > 0 ? root.formatTime(hoverSeconds) : ""
        chapters: root.player.chapters
        loopStart: root.player.loopStart
        loopEnd: root.player.loopEnd
        onPreviewSeekRequested: seconds => {
            root.player.previewSeekTo(seconds);
        }
        onSeekRequested: seconds => {
            root.player.endScrub(seconds);
            root.interaction();
        }
        onScrubbingChanged: {
            if (scrubbing) {
                root.pointerControl = timeline;
                root.player.beginScrub();
            }
            root.interaction();
        }
    }

    Text {
        objectName: "elapsedLabel"
        anchors.left: timeline.left
        anchors.top: timeline.bottom
        anchors.topMargin: -2
        text: root.formatTime(root.elapsedWholeSeconds)
        color: root.secondaryText
        font.pixelSize: 10
        font.weight: Font.Medium
        Accessible.ignored: true
    }

    Text {
        objectName: "durationLabel"
        anchors.right: timeline.right
        anchors.top: timeline.bottom
        anchors.topMargin: -2
        text: root.formatTime(root.player.duration)
        color: root.secondaryText
        font.pixelSize: 10
        font.weight: Font.Medium
        Accessible.ignored: true
    }

    Row {
        id: volumeCluster
        anchors.left: parent.left
        anchors.leftMargin: 11
        // Every cluster shares the transport's centre line -- see the note on
        // the transport Row below.
        anchors.verticalCenter: transport.verticalCenter
        spacing: 0

        IconButton {
            id: muteButton
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: root.player.muted || root.player.volume <= 0 ? "volumeMuted" : "volume"
            accessibleName: root.actions.mute.text
            toggle: true
            on: root.player.muted
            // The flyout occupies the space the tip would be lifted into, and
            // says as much as the tip does once it is up.
            toolTip: root.volumePopupOpen ? "" : (root.player.muted ? "Unmute" : "Mute") + " (" + root.actions.mute.keyName + ")"
            onClicked: {
                root.actions.mute.trigger();
                root.interaction();
            }
        }

        Slider {
            id: volumeSlider
            anchors.verticalCenter: parent.verticalCenter
            width: 72
            height: 30
            from: 0
            to: root.maximumVolume
            visible: !root.compact
            hoverEnabled: true
            focusPolicy: Qt.TabFocus
            Accessible.name: "Volume"
            Accessible.role: Accessible.Slider
            readonly property string accessibleValueText: root.formatVolume(root.player.volume) + (root.player.muted ? ", muted" : "")
            // The window's own Volume Up/Down commands: one 5% notch with the
            // OSD, the same as the wheel. Slider's built-in increase() would
            // move the handle without changing the level, and its `stepSize`
            // would round a pointer drag to the notch as well.
            Accessible.onIncreaseAction: root.actions.volumeUp.trigger()
            Accessible.onDecreaseAction: root.actions.volumeDown.trigger()
            Keys.onLeftPressed: root.actions.volumeDown.trigger()
            Keys.onRightPressed: root.actions.volumeUp.trigger()
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Left
                || event.key === Qt.Key_Right
            onMoved: {
                // Magnetic 100% detent, on exactly the arithmetic the scroll
                // gesture uses (PlayerController::snapVolumeToDetent ->
                // ScrollGestureModel), so a drag and a scroll cannot disagree
                // about where unity is.
                const snapped = root.player.snapVolumeToDetent(value);
                if (snapped !== value)
                    value = snapped;
                root.player.setVolume(snapped);
                root.volumeOsdRequested();
                root.interaction();
            }

            Binding {
                target: volumeSlider
                property: "value"
                value: root.player.volume
                when: !volumeSlider.pressed
                restoreMode: Binding.RestoreNone
            }

            background: Item {
                x: volumeSlider.leftPadding
                y: volumeSlider.topPadding + volumeSlider.availableHeight / 2 - 1
                width: volumeSlider.availableWidth
                height: 2
                Rectangle {
                    anchors.fill: parent
                    radius: 2
                    color: root.trackColor
                }
                Rectangle {
                    width: volumeSlider.visualPosition * parent.width
                    height: parent.height
                    radius: 2
                    color: "#d8ffffff"
                }

                // The 100% notch, at 1/maximum along the track: the midpoint
                // of a 0-200% track, the quarter point of a 0-400% one.
                // Enough ink to find unity by eye, quiet enough not to read
                // as a second handle. At a 100% maximum it would land on the
                // track's own right end and say nothing, so it is dropped
                // there along with the boost region it marks.
                Rectangle {
                    visible: root.volumeBoostAvailable
                    x: root.volumeDetentTravel * parent.width - width / 2
                    y: -2
                    width: 1
                    height: 6
                    radius: 0
                    color: "#8cffffff"
                }
            }

            handle: Rectangle {
                x: volumeSlider.leftPadding + volumeSlider.visualPosition * (volumeSlider.availableWidth - width)
                y: volumeSlider.topPadding + volumeSlider.availableHeight / 2 - height / 2
                implicitWidth: 8
                implicitHeight: 8
                radius: width / 2
                color: "white"
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: width / 2
                    color: "transparent"
                    border.width: volumeSlider.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                    border.color: "#ffffff"
                }
            }
        }

        // Percentage readout. A Row skips invisible children outright, so it
        // costs no width when hidden and the rest of the bar never moves; it
        // simply appears off the end of the slider the way the elapsed and
        // duration labels sit off the timeline. (Do NOT bind its width to
        // implicitWidth to reserve space -- that is a binding loop.)
        Text {
            anchors.verticalCenter: parent.verticalCenter
            visible: !root.compact && root.volumeReadoutVisible
            leftPadding: 6
            text: root.formatVolume(root.player.volume)
            // Boost is the one state worth flagging: above unity the stage can
            // clip, so the number goes from quiet grey to the chrome's own
            // full white.
            color: root.player.volume > 1.0001 ? "#f7f7f8" : root.secondaryText
            font.pixelSize: 10
            font.weight: Font.Medium
            Accessible.ignored: true
        }
    }

    // Collapsed-width flyout: same glass card, radius and ~135ms fade as the
    // transport itself, holding a vertical slider above the speaker icon.
    Rectangle {
        id: volumePopup
        radius: 14
        color: root.glassColor
        border.width: appHost.increaseContrast ? 1 : 0
        border.color: root.glassBorder
        width: 38
        height: 120
        z: 5
        anchors.horizontalCenter: volumeCluster.horizontalCenter
        anchors.bottom: volumeCluster.top
        anchors.bottomMargin: 6
        opacity: root.volumePopupOpen ? 1 : root.compact ? root.fadedOpacity : 0
        // At compact width this is the only volume slider, so an assistive
        // client keeps it even while the flyout is closed (as with the bar).
        visible: opacity > 0 || (root.compact && root.presentForAccessibility)
        enabled: opacity > 0.05 || (root.compact && root.presentForAccessibility)

        Behavior on opacity {
            NumberAnimation {
                duration: 135
                easing.type: Easing.OutCubic
            }
        }

        HoverHandler {
            id: volumePopupHover
            enabled: root.volumePopupOpen
        }

        // Same wheel block as the bar: the flyout hangs above the transport,
        // outside its bounds, so it needs its own.
        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.NoButton
            enabled: !root.player.scrollGestureActive && root.volumePopupOpen
            onWheel: wheel => wheel.accepted = true
        }

        // The flyout is transient by construction -- it only exists while the
        // user is on the volume control or a scroll gesture is live -- so the
        // number is always shown here rather than gated the way the wide
        // bar's readout is.
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.top
            anchors.topMargin: 7
            text: root.formatVolume(root.player.volume)
            color: root.player.volume > 1.0001 ? "#f7f7f8" : root.secondaryText
            font.pixelSize: 9
            font.weight: Font.Medium
            Accessible.ignored: true
        }

        Slider {
            id: popupVolumeSlider
            orientation: Qt.Vertical
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 8
            width: 24
            height: 84
            from: 0
            to: root.maximumVolume
            hoverEnabled: true
            focusPolicy: Qt.TabFocus
            Accessible.name: "Volume"
            Accessible.role: Accessible.Slider
            readonly property string accessibleValueText: root.formatVolume(root.player.volume) + (root.player.muted ? ", muted" : "")
            // As the wide slider.
            Accessible.onIncreaseAction: root.actions.volumeUp.trigger()
            Accessible.onDecreaseAction: root.actions.volumeDown.trigger()
            Keys.onUpPressed: root.actions.volumeUp.trigger()
            Keys.onDownPressed: root.actions.volumeDown.trigger()
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Left
                || event.key === Qt.Key_Right
            onMoved: {
                const snapped = root.player.snapVolumeToDetent(value);
                if (snapped !== value)
                    value = snapped;
                root.player.setVolume(snapped);
                root.volumeOsdRequested();
                root.interaction();
            }

            Binding {
                target: popupVolumeSlider
                property: "value"
                value: root.player.volume
                when: !popupVolumeSlider.pressed
                restoreMode: Binding.RestoreNone
            }

            background: Item {
                x: popupVolumeSlider.leftPadding + popupVolumeSlider.availableWidth / 2 - 1
                y: popupVolumeSlider.topPadding
                width: 2
                height: popupVolumeSlider.availableHeight
                Rectangle {
                    anchors.fill: parent
                    radius: 2
                    color: root.trackColor
                }
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: popupVolumeSlider.visualPosition * parent.height
                    radius: 2
                    color: "#d8ffffff"
                }

                // The 100% notch, mirrored for the vertical track.
                Rectangle {
                    visible: root.volumeBoostAvailable
                    x: -2
                    y: (1 - root.volumeDetentTravel) * parent.height - height / 2
                    width: 6
                    height: 1
                    color: "#8cffffff"
                }
            }

            handle: Rectangle {
                x: popupVolumeSlider.leftPadding + popupVolumeSlider.availableWidth / 2 - width / 2
                y: popupVolumeSlider.topPadding + (1 - popupVolumeSlider.visualPosition) * (popupVolumeSlider.availableHeight - height)
                implicitWidth: 8
                implicitHeight: 8
                radius: width / 2
                color: "white"
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: width / 2
                    color: "transparent"
                    border.width: popupVolumeSlider.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                    border.color: "#ffffff"
                }
            }
        }
    }

    // The transport trio owns the bar's centre line. A Row only positions its
    // children horizontally, so without the verticalCenter anchors below the
    // two 30pt arrow buttons would hang from the top of a 42pt-tall row, 6pt
    // above the round button's centre, and the round button would read as
    // not centred between the arrows. The volume and utility clusters anchor
    // to this row's centre for the same reason.
    Row {
        id: transport
        objectName: "playCluster"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 10
        spacing: root.compact ? 1 : 3

        IconButton {
            id: backButton
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "backward5"
            accessibleName: root.actions.skipBack.text
            toolTip: accessibleName + " (" + root.actions.skipBack.keyName + ")"
            onClicked: {
                root.actions.skipBack.trigger();
                root.interaction();
            }
        }

        IconButton {
            id: playButton
            anchors.verticalCenter: parent.verticalCenter
            iconName: root.player.playing ? "pause" : "play"
            emphasized: true
            compact: true
            toolTipClearItem: glass
            accessibleName: root.actions.playPause.text
            toolTip: accessibleName + " (" + root.actions.playPause.keyName + ")"
            onClicked: {
                root.actions.playPause.trigger();
                root.interaction();
            }
        }

        IconButton {
            id: forwardButton
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "forward5"
            accessibleName: root.actions.skipForward.text
            toolTip: accessibleName + " (" + root.actions.skipForward.keyName + ")"
            onClicked: {
                root.actions.skipForward.trigger();
                root.interaction();
            }
        }
    }

    Row {
        id: utilityCluster
        // Named for the same reason Main.qml names this whole panel
        // "transport": so a verification round can measure the cluster's real
        // geometry instead of eyeballing a screenshot. At the window's minimum
        // width (560 -> transport 536, compact) the cluster measures 192pt
        // spanning x=334..526, clearing the centred play cluster (x=214..322)
        // by 12pt.
        objectName: "utilityCluster"
        anchors.right: parent.right
        anchors.rightMargin: 10
        anchors.verticalCenter: transport.verticalCenter
        spacing: 0

        QuietButton {
            id: rateButton
            visible: root.width >= 480
            anchors.verticalCenter: parent.verticalCenter
            text: root.formatRate(root.player.rate)
            accessibleName: "Playback speed " + root.formatRate(root.player.rate)
            // The panel answers the question the tip would; leaving the tip
            // up would only stack a second floating card under it.
            toolTip: speedPopup.visible ? "" : "Playback speed"
            toolTipClearItem: glass
            compact: true
            selected: speedPopup.opened
            onClicked: {
                // CloseOnPressOutsideParent deliberately excludes this
                // button, so the press that reaches onClicked while the
                // panel is up is a genuine toggle rather than the
                // close-then-reopen flicker a plain CloseOnPressOutside
                // would produce.
                if (speedPopup.opened)
                    speedPopup.close();
                else
                    speedPopup.open();
                root.interaction();
            }

            // Speed panel. A real Popup rather than a plain Rectangle like
            // the volume flyout, because this one has to answer Escape and a
            // click anywhere outside itself; closePolicy gives both for free.
            // It is parented to the button but lifted clear of the whole
            // panel, so it never covers the scrubber, and it is closed
            // explicitly whenever the chrome is taken away underneath it.
            Popup {
                id: speedPopup

                readonly property real anchorLeft: utilityCluster.x + rateButton.x

                // Narrow windows keep the panel inside the glass; the clamped
                // x expression below assumes width fits with 10px margins.
                width: Math.min(268, root.width - 20)
                padding: 14
                focus: true
                modal: false
                dim: false
                closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutsideParent
                // Centred on the speed button, then kept inside the panel's
                // own width so it never hangs off the glass.
                x: Math.max(10 - anchorLeft,
                            Math.min(root.width - width - 10 - anchorLeft,
                                     (rateButton.width - width) / 2))
                y: -(utilityCluster.y + rateButton.y) - height - 10

                background: Rectangle {
                    radius: 14
                    color: root.glassColor
                    border.width: appHost.increaseContrast ? 1 : 0
                    border.color: root.glassBorder

                    // The speed panel floats in the window overlay, above
                    // the transport's own wheel block, so it needs its own or
                    // a wheel over the speed slider would change the volume.
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.NoButton
                        onWheel: wheel => wheel.accepted = true
                    }
                }

                enter: Transition {
                    NumberAnimation {
                        property: "opacity"
                        from: 0
                        to: 1
                        duration: 135
                        easing.type: Easing.OutCubic
                    }
                }

                // Escape (closePolicy) or a preset: focus goes back to the
                // speed button the panel came from, not to the window.
                onClosed: {
                    if (root.keyboardFocusInside || speedPopup.activeFocus)
                        rateButton.forceActiveFocus(Qt.TabFocusReason);
                }

                exit: Transition {
                    NumberAnimation {
                        property: "opacity"
                        from: 1
                        to: 0
                        duration: 135
                        easing.type: Easing.OutCubic
                    }
                }

                contentItem: Column {
                    spacing: 9
                    // Popup itself takes no Accessible properties; its
                    // content is the group VoiceOver names.
                    Accessible.role: Accessible.Grouping
                    Accessible.name: "Playback speed"

                    Item {
                        width: parent.width
                        height: 14

                        Text {
                            anchors.left: parent.left
                            anchors.verticalCenter: parent.verticalCenter
                            text: "Speed"
                            color: root.secondaryText
                            font.pixelSize: 10
                            font.weight: Font.Medium
                            Accessible.ignored: true
                        }

                        Text {
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: root.formatRate(root.player.rate)
                            color: "#f7f7f8"
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                            Accessible.ignored: true
                        }
                    }

                    RateSlider {
                        id: speedSlider
                        width: parent.width
                        height: 26
                        Accessible.name: "Speed"
                        rate: root.player.rate
                        trackColor: root.trackColor
                        fillColor: "#d8ffffff"
                        // Live-apply. PlayerController::setRate is a
                        // pitch-preserved, glitch-free change on the native
                        // route and already expects a slider emitting on
                        // every motion event, so the picture and the label
                        // follow the thumb instead of waiting for release.
                        onRateMoved: rate => {
                            root.player.setRate(rate);
                            root.interaction();
                        }

                        handle: Rectangle {
                            x: speedSlider.leftPadding + speedSlider.visualPosition * (speedSlider.availableWidth - width)
                            y: speedSlider.topPadding + speedSlider.availableHeight / 2 - height / 2
                            implicitWidth: 8
                            implicitHeight: 8
                            radius: width / 2
                            color: "white"
                            Rectangle {
                    anchors.fill: parent
                    anchors.margins: -3
                    radius: width / 2
                    color: "transparent"
                    border.width: speedSlider.activeFocus ? (appHost.increaseContrast ? 3 : 2) : 0
                    border.color: "#ffffff"
                }
                        }
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 4

                        Repeater {
                            model: [0.25, 0.5, 1, 1.5, 2, 4]

                            QuietButton {
                                required property real modelData

                                text: Number(modelData).toString()
                                accessibleName: "Speed " + root.formatRate(modelData)
                                exclusive: true
                                compact: true
                                fontSize: 12
                                implicitWidth: Math.max(implicitContentWidth + 14, 34)
                                implicitHeight: 24
                                selected: Math.abs(root.player.rate - modelData) < 1e-9
                                selectedColor: "#f5f5f6"
                                selectedForeground: "#17191e"
                                onClicked: {
                                    root.player.setRate(modelData);
                                    root.interaction();
                                }
                            }
                        }
                    }
                }
            }
        }

        IconButton {
            id: captionsButton
            // Below 480 it moves into More, which takes its slot, so the
            // narrow bar holds as many buttons as it always did.
            visible: root.width >= 480
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "captions"
            selected: root.actions.captions.checked
            on: root.actions.captions.checked
            toggle: true
            accessibleName: root.actions.captions.text
            toolTip: root.actions.captions.checked ? "Hide Subtitles" : "Show Subtitles"
            onClicked: {
                root.actions.captions.trigger();
                root.interaction();
            }
        }

        IconButton {
            id: editButton
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "edit"
            accessibleName: root.actions.quickEdit.text
            toolTip: "Open Quick Edit (" + root.actions.quickEdit.keyName + ")"
            onClicked: {
                root.actions.quickEdit.trigger();
                root.interaction();
            }
        }

        // Vivid and Theater sit immediately before Full Screen so the three
        // viewing-mode controls read as one group, with fullscreen keeping the
        // rightmost slot convention gives it. Both clusters stay reachable at
        // the minimum width with no compact fallback (see utilityCluster).
        IconButton {
            id: vividButton
            visible: root.width >= 420
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "vivid"
            enabled: root.vividAvailable
            opacity: root.vividAvailable ? 1 : 0.4
            selected: root.vividActive
            on: root.vividActive
            toggle: true
            accessibleName: root.actions.vivid.text
            toolTip: !root.vividAvailable
                ? "Vivid boost \u2014 not needed, this source is already HDR"
                : root.vividActive
                    ? "Vivid boost on, " + root.vividBoost.toFixed(1) + "x (" + root.actions.vivid.keyName + ")"
                    : "Vivid boost \u2014 brighten the video past the desktop (" + root.actions.vivid.keyName + ")"
            onClicked: {
                root.actions.vivid.trigger();
                root.interaction();
            }
        }

        IconButton {
            id: theaterButton
            visible: root.width >= 480
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "theater"
            selected: root.theaterActive
            on: root.theaterActive
            toggle: true
            accessibleName: root.actions.theater.text
            toolTip: root.theaterActive
                ? "Theater dim on (" + root.actions.theater.keyName + ")"
                : "Theater dim \u2014 darken everything around the player (" + root.actions.theater.keyName + ")"
            onClicked: {
                root.actions.theater.trigger();
                root.interaction();
            }
        }

        // Narrow windows drop the speed button and Theater Dim (and, narrower
        // still, Vivid Boost). "More" keeps them reachable -- by pointer, Tab
        // and VoiceOver alike -- instead of letting them vanish.
        IconButton {
            id: moreButton
            visible: root.width < 480
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "more"
            accessibleName: "More"
            toolTip: moreMenu.visible ? "" : "Speed, subtitles, Vivid Boost and Theater Dim"
            onClicked: {
                if (moreMenu.visible)
                    moreMenu.close();
                else
                    moreMenu.popup(moreButton, 0, -moreMenu.implicitHeight - 6);
                root.interaction();
            }

            Menu {
                id: moreMenu
                title: "More"
                onClosed: {
                    if (root.keyboardFocusInside || moreMenu.activeFocus)
                        moreButton.forceActiveFocus(Qt.TabFocusReason);
                }

                Menu {
                    title: "Speed " + root.formatRate(root.player.rate)
                    Repeater {
                        model: [0.5, 1, 1.25, 1.5, 2, 4]
                        MenuItem {
                            required property real modelData
                            text: root.formatRate(modelData)
                            checkable: true
                            checked: Math.abs(root.player.rate - modelData) < 1e-9
                            // A click toggles `checked` itself; put the
                            // binding back so the mark is the real rate.
                            onToggled: checked = Qt.binding(() => Math.abs(root.player.rate - modelData) < 1e-9)
                            onTriggered: {
                                root.player.setRate(modelData);
                                root.interaction();
                            }
                        }
                    }
                }
                MenuItem {
                    // Only while the bar has no room for its own button.
                    text: root.actions.captions.text
                    checkable: true
                    checked: root.actions.captions.checked
                    onToggled: checked = Qt.binding(() => root.actions.captions.checked)
                    visible: !captionsButton.visible
                    height: visible ? implicitHeight : 0
                    onTriggered: root.actions.captions.trigger()
                }
                MenuItem {
                    text: root.actions.vivid.text
                    checkable: true
                    checked: root.actions.vivid.checked
                    onToggled: checked = Qt.binding(() => root.actions.vivid.checked)
                    enabled: root.actions.vivid.enabled
                    onTriggered: root.actions.vivid.trigger()
                }
                MenuItem {
                    text: root.actions.theater.text
                    checkable: true
                    checked: root.actions.theater.checked
                    onToggled: checked = Qt.binding(() => root.actions.theater.checked)
                    enabled: root.actions.theater.enabled
                    onTriggered: root.actions.theater.trigger()
                }
            }
        }

        IconButton {
            id: fullscreenButton
            anchors.verticalCenter: parent.verticalCenter
            compact: true
            toolTipClearItem: glass
            iconName: "fullscreen"
            accessibleName: root.actions.fullScreenToggle.text
            toolTip: accessibleName + " (" + root.actions.fullScreenToggle.keyName + ")"
            onClicked: {
                root.actions.fullScreenToggle.trigger();
                root.interaction();
            }
        }
    }

    // While faded (kept for an assistive client, or late in the fade-out) the
    // bar is drawn at next to no opacity; a press there reveals it instead of
    // reaching a control nobody can see. Declared last, so it is on top.
    MouseArea {
        anchors.fill: parent
        enabled: !root.shown
        acceptedButtons: Qt.AllButtons
        Accessible.ignored: true
        onPressed: mouse => {
            mouse.accepted = true;
            root.interaction();
        }
    }
}
