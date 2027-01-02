import QtQuick

// A transient, VLC-style on-video readout: one short line of bare white
// text, shown for a moment after a value changed and then gone. A track or
// chapter name may take two lines, and stays long enough to be read.
//
// Deliberately generic in what it displays (`text` is whatever the caller
// wants to say) and deliberately NOT generic in anything else -- it is one
// card in one place, not a layout system. The volume drives it; any other
// short readout can drive the same component without a new knob.
//
// THREE PROPERTIES OF THIS COMPONENT ARE LOAD-BEARING, not incidental:
//
//   * It costs nothing once it has faded. There is no repeating timer here:
//     the hide timer is single-shot and stops itself, the opacity Behavior
//     runs once per appearance and then settles, and `visible` goes false the
//     instant opacity reaches zero, which takes the item out of the scene
//     graph entirely. A faded OSD schedules no frames.
//   * It never pins the chrome. It is not part of the transport and reports
//     nothing back into FloatingControls' interactionActive, so showing the
//     volume never keeps the transport and titlebar on screen. The two fade
//     on their own independent schedules, which is what makes a scroll over
//     bare video show only the number.
//   * It is not interactive: no HoverHandler, no MouseArea, and hit-testing
//     is off, so it can never swallow a click or a wheel event meant for the
//     video underneath it.
Item {
    id: osd

    // The line to display. Assigned imperatively by the caller on every
    // change worth showing, rather than bound to the underlying value: a
    // binding would re-lay-out this Text on every volume change even while
    // the card is invisible, which is exactly the cost this component
    // promises not to have.
    property string text: ""
    // Which client raised the card ("volume", "position"), or "" while it
    // is down: one transient card, two clients, so the volume's live-rewrite
    // handlers in Main.qml cannot stamp a level over a timecode that is still
    // on screen (press "." and nudge the volume, and the frame readout would
    // silently become "45%"). The card lowers itself `holdMs` after the last
    // show() call.
    property string owner: ""
    readonly property bool shown: owner !== ""
    // How long the card stays up after the last change. ~1s is the VLC feel:
    // long enough to read a two-digit number without thinking about it, short
    // enough that it is gone before it becomes furniture.
    property int holdMs: 1000
    property int nameHoldMs: 2500
    // The card shows a name, or something the user did not just do, rather
    // than a number. Kept through the fade, so the text does not re-wrap on
    // its way out.
    property bool showsName: false
    // Scaled from the window rather than fixed, the same rule the subtitle
    // overlay uses, so the readout is VLC-class large on a full-screen window
    // and still proportionate in a small one. The `height * 1.6` term keeps a
    // very wide, very short window from producing absurd text.
    property real referenceWidth: 0
    property real referenceHeight: 0

    // Shows (or re-shows) the card with `line`. Every call restarts the hold,
    // so a continuous scroll or slider drag keeps one card up and updates the
    // number inside it instead of flickering a new one per delta.
    function show(line, client) {
        osd.text = line;
        osd.owner = client;
        osd.showsName = ["audio", "subtitles", "chapter", "keptLoop"].includes(client);
        hideTimer.restart();
        // Volume already has a spoken slider value. Chapter, loop and delay
        // changes and frame steps otherwise have only a fleeting visual result.
        if (client !== "volume" && line && appHost.accessibilityActive)
            osd.Accessible.announce(line);
    }

    implicitWidth: label.width
    implicitHeight: label.implicitHeight
    opacity: osd.shown ? 1 : 0
    // Gone from the scene graph entirely once faded -- see the note above.
    visible: opacity > 0
    // Never a target: the video, and any chrome over it, own every event.
    enabled: false

    Behavior on opacity {
        NumberAnimation {
            // The chrome's own reveal/fade pair (FloatingControls, the
            // titlebar band): snappy 135ms in, smooth 250ms out, both
            // OutCubic, so the OSD reads as the same material.
            duration: osd.shown ? 135 : 250
            easing.type: Easing.OutCubic
        }
    }

    Timer {
        id: hideTimer
        interval: osd.showsName ? osd.nameHoldMs : osd.holdMs
        repeat: false
        onTriggered: osd.owner = ""
    }

    // Bare white text, VLC-style -- no card, no scrim. A dark edge about two
    // pixels wide is the whole legibility budget: it keeps the text readable
    // over a white shot without reading as a background. Text.Outline is only
    // one device pixel, so a ring of translucent copies carries the width.
    Repeater {
        model: 12

        Text {
            required property int index
            x: 1.5 * Math.cos(index * Math.PI / 6)
            y: 1 + 1.5 * Math.sin(index * Math.PI / 6)
            width: label.width
            text: label.text
            font: label.font
            color: appHost.increaseContrast ? "#ff000000" : "#79000000"
            wrapMode: label.wrapMode
            maximumLineCount: label.maximumLineCount
            horizontalAlignment: label.horizontalAlignment
            elide: label.elide
            Accessible.ignored: true
        }
    }

    AppText {
        id: label
        text: osd.text
        color: "#ffffff"
        style: Text.Outline
        // Increase Contrast: a full-strength outline, so the number holds
        // over a white shot.
        styleColor: appHost.increaseContrast ? "#ff000000" : "#99000000"
        font.family: ".AppleSystemUIFont"
        font.pixelSize: Math.max(
            22,
            Math.round(Math.min(osd.referenceWidth,
                                osd.referenceHeight * 1.6) * 0.030))
        font.weight: Font.DemiBold
        // A chapter title can be long; the card never runs off the window.
        width: osd.referenceWidth > 0 ? Math.min(implicitWidth, osd.referenceWidth * 0.8) : implicitWidth
        wrapMode: osd.showsName ? Text.Wrap : Text.NoWrap
        maximumLineCount: osd.showsName ? 2 : 1
        horizontalAlignment: Text.AlignRight
        elide: Text.ElideRight
        // show() announces command feedback once.
        Accessible.ignored: true
    }
}
