pragma ComponentBehavior: Bound

import QtCore
import QtQuick
import QtQuick.Controls

// The inspector: the selected clip's timing and source, and its effects --
// sound (gain, fades), speed, placement on upper video tracks, its link, and
// a title's look. Each control commits one undoable edit when its value is
// changed (typed, stepped or arrowed); export honours all of them.
Item {
    id: panel

    required property var theme
    required property var editor
    readonly property real fps: 1 / Math.max(1e-6, editor.frameDuration)
    // Folded groups by name (remembered).
    property var folded: ({})
    function isOpen(group) { return folded[group] !== true; }
    function toggleGroup(group) {
        const next = Object.assign({}, folded);
        next[group] = !(folded[group] === true);
        folded = next;
        remembered.folded = JSON.stringify(next);
    }
    Settings {
        id: remembered
        category: "editorInspector"
        property string folded: "{}"
    }
    Component.onCompleted: {
        try { folded = JSON.parse(remembered.folded); } catch (e) { folded = {}; }
    }

    readonly property var clip: {
        const id = editor.selectedClip;
        for (const track of editor.tracks)
            for (const c of track.clips)
                if (c.id === id)
                    return Object.assign({ track: track.name, trackKind: track.kind, upper: track.upper }, c);
        return null;
    }
    readonly property var source: {
        if (clip === null)
            return null;
        for (const m of editor.media)
            if (m.id === clip.mediaId)
                return m;
        return null;
    }
    readonly property real selectedSeconds: {
        let total = 0;
        const ids = editor.selection;
        for (const track of editor.tracks)
            for (const c of track.clips)
                if (ids.indexOf(c.id) >= 0)
                    total += c.duration;
        return total;
    }

    Rectangle {
        anchors.fill: parent
        color: panel.theme.panel
    }

    Text {
        x: 10
        y: 7
        text: "Inspector"
        color: panel.theme.text
        font.pixelSize: panel.theme.title
        font.weight: Font.DemiBold
    }

    Flickable {
        id: scroller
        x: 10
        y: 36
        width: parent.width - 20
        height: parent.height - y - 4
        contentHeight: details.implicitHeight + 8
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        visible: panel.clip !== null
        ScrollBar.vertical: ScrollBar { Accessible.name: "Inspector scroll bar" }
    Column {
        id: details
        width: scroller.width - 8
        spacing: 3

        Text {
            width: parent.width
            text: panel.clip ? panel.clip.name : ""
            color: panel.theme.text
            font.pixelSize: panel.theme.title
            font.weight: Font.Medium
            elide: Text.ElideMiddle
        }
        Text {
            width: parent.width
            text: panel.source ? panel.source.path : ""
            color: panel.theme.text3
            font.pixelSize: panel.theme.small
            elide: Text.ElideMiddle
            ToolTip.visible: pathHover.hovered
            ToolTip.text: text
            HoverHandler {
                id: pathHover
            }
        }
        Text {
            visible: panel.editor.selection.length > 1
            text: panel.editor.selection.length + " clips selected · " + panel.theme.timecode(panel.selectedSeconds, panel.fps)
            color: panel.theme.accent
            font.pixelSize: panel.theme.small
        }
        Item { width: 1; height: 8 }

        Section { label: "TIMING" }
        Field { visible: panel.isOpen("TIMING"); label: "Track"; value: panel.clip ? panel.clip.track : "" }
        Field { visible: panel.isOpen("TIMING"); label: "Start"; value: panel.clip ? panel.theme.timecode(panel.clip.start, panel.fps) : ""; mono: true }
        Field { visible: panel.isOpen("TIMING"); label: "End"; value: panel.clip ? panel.theme.timecode(panel.clip.start + panel.clip.duration, panel.fps) : ""; mono: true }
        Field { visible: panel.isOpen("TIMING"); label: "Duration"; value: panel.clip ? panel.theme.timecode(panel.clip.duration, panel.fps) : ""; mono: true }
        Field { visible: panel.isOpen("TIMING"); label: "Source In"; value: panel.clip ? panel.theme.timecode(panel.clip.inPoint, panel.fps) : ""; mono: true }
        Field { visible: panel.isOpen("TIMING"); label: "Source Out"; value: panel.clip ? panel.theme.timecode(panel.clip.outPoint, panel.fps) : ""; mono: true }
        Item { visible: panel.isOpen("TIMING"); width: 1; height: 8 }

        Section { label: "SOURCE"; visible: !details.isTitle }
        Field { visible: (!details.isTitle) && panel.isOpen("SOURCE"); label: "Format"; value: panel.source ? (panel.source.hasVideo ? panel.source.width + "×" + panel.source.height : "Audio only") : "" }
        Field { visible: (!details.isTitle) && panel.isOpen("SOURCE"); label: "Codec"; value: panel.source ? panel.source.codec : "" }
        Field { visible: (!details.isTitle) && panel.isOpen("SOURCE"); label: "Sound"; value: panel.source ? (panel.source.hasAudio ? "Yes" : "None") : "" }
        Item { visible: panel.isOpen("SOURCE"); width: 1; height: 8 }

        readonly property bool isTitle: panel.clip !== null && panel.clip.title
        // Sound: audio clips, and pictures with sound (a linked pair shares it).
        readonly property bool hasSound: panel.clip !== null && panel.source !== null
                                         && (panel.clip.trackKind === "audio" || (panel.source.hasAudio && !panel.clip.title))
        Section { label: "SOUND"; visible: details.hasSound }
        NumberField {
            visible: (details.hasSound) && panel.isOpen("SOUND")
            label: "Gain"; unit: "dB"; from: -60; to: 12; step: 0.5; decimals: 1
            keyParam: "gain"
            value: panel.clip ? panel.clip.gainDb : 0
            onCommit: v => panel.editor.setClipSound(panel.clip.id, v, panel.clip.fadeIn, panel.clip.fadeOut)
        }
        NumberField {
            visible: (details.hasSound || (panel.clip !== null && panel.clip.title)) && panel.isOpen("SOUND")
            label: "Fade In"; unit: "s"; from: 0; to: panel.clip ? panel.clip.duration : 0; step: 0.1; decimals: 2
            value: panel.clip ? panel.clip.fadeIn : 0
            onCommit: v => panel.editor.setClipSound(panel.clip.id, panel.clip.gainDb, v, panel.clip.fadeOut)
        }
        NumberField {
            visible: (details.hasSound || (panel.clip !== null && panel.clip.title)) && panel.isOpen("SOUND")
            label: "Fade Out"; unit: "s"; from: 0; to: panel.clip ? panel.clip.duration : 0; step: 0.1; decimals: 2
            value: panel.clip ? panel.clip.fadeOut : 0
            onCommit: v => panel.editor.setClipSound(panel.clip.id, panel.clip.gainDb, panel.clip.fadeIn, v)
        }
        Item { width: 1; height: 8; visible: (details.hasSound) && panel.isOpen("SOUND")}

        Section { label: "SPEED"; visible: panel.clip !== null && !panel.clip.title }
        NumberField {
            visible: (panel.clip !== null && !panel.clip.title) && panel.isOpen("SPEED")
            // The native engine's 1/64 grid, so preview speed = export speed.
            label: "Speed"; unit: "%"; from: 25; to: 400; step: 100 / 64; decimals: 1
            value: panel.clip ? panel.clip.speed : 100
            onCommit: v => panel.editor.setClipSpeed(panel.clip.id, v)
            hint: "Constant speed; sound keeps its pitch."
        }
        Item { width: 1; height: 8; visible: (panel.clip !== null && !panel.clip.title) && panel.isOpen("SPEED")}

        Section { label: "PICTURE"; visible: panel.clip !== null && panel.clip.upper }
        NumberField {
            visible: (panel.clip !== null && panel.clip.upper) && panel.isOpen("PICTURE")
            label: "Position X"; unit: "%"; from: -100; to: 100; step: 1; decimals: 1
            keyParam: "x"; keyScale: 100
            value: panel.clip ? panel.clip.x * 100 : 0
            onCommit: v => panel.editor.setClipPlacement(panel.clip.id, v / 100, panel.clip.y, panel.clip.scale, panel.clip.opacity)
        }
        NumberField {
            visible: (panel.clip !== null && panel.clip.upper) && panel.isOpen("PICTURE")
            label: "Position Y"; unit: "%"; from: -100; to: 100; step: 1; decimals: 1
            keyParam: "y"; keyScale: 100
            value: panel.clip ? panel.clip.y * 100 : 0
            onCommit: v => panel.editor.setClipPlacement(panel.clip.id, panel.clip.x, v / 100, panel.clip.scale, panel.clip.opacity)
        }
        NumberField {
            visible: (panel.clip !== null && panel.clip.upper) && panel.isOpen("PICTURE")
            label: "Scale"; unit: "%"; from: 5; to: 400; step: 5; decimals: 0
            keyParam: "scale"; keyScale: 100
            value: panel.clip ? panel.clip.scale * 100 : 100
            onCommit: v => panel.editor.setClipPlacement(panel.clip.id, panel.clip.x, panel.clip.y, v / 100, panel.clip.opacity)
        }
        NumberField {
            visible: (panel.clip !== null && panel.clip.upper) && panel.isOpen("PICTURE")
            label: "Opacity"; unit: "%"; from: 0; to: 100; step: 5; decimals: 0
            keyParam: "opacity"; keyScale: 100
            value: panel.clip ? panel.clip.opacity * 100 : 100
            onCommit: v => panel.editor.setClipPlacement(panel.clip.id, panel.clip.x, panel.clip.y, panel.clip.scale, v / 100)
        }
        Item { width: 1; height: 8; visible: (panel.clip !== null && panel.clip.upper) && panel.isOpen("PICTURE")}

        Section { label: "TITLE"; visible: panel.source !== null && panel.source.title }
        TitleEditor {
            visible: (panel.source !== null && panel.source.title) && panel.isOpen("TITLE")
            width: parent.width
        }

        Item { width: 1; height: 8; visible: (panel.source !== null && panel.source.title) && panel.isOpen("TITLE")}
        // Effects (pictures): colour, then transform -- shown live in the
        // program monitor with the export's own maths.
        readonly property bool picture: panel.clip !== null && panel.clip.trackKind === "video"
        function fx(key, v) {
            const change = {};
            change[key] = v;
            panel.editor.setClipEffects(panel.clip.id, change);
        }
        Section { label: "COLOUR"; visible: details.picture }
        NumberField {
            visible: (details.picture) && panel.isOpen("COLOUR")
            label: "Exposure"; unit: "EV"; from: -4; to: 4; step: 0.1; decimals: 2
            value: panel.clip ? panel.clip.exposure : 0
            onCommit: v => details.fx("exposure", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("COLOUR")
            label: "Contrast"; unit: "%"; from: 0; to: 200; step: 5; decimals: 0
            value: panel.clip ? panel.clip.contrast : 100
            onCommit: v => details.fx("contrast", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("COLOUR")
            label: "Saturation"; unit: "%"; from: 0; to: 200; step: 5; decimals: 0
            value: panel.clip ? panel.clip.saturation : 100
            onCommit: v => details.fx("saturation", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("COLOUR")
            label: "Temperature"; unit: ""; from: -100; to: 100; step: 5; decimals: 0
            value: panel.clip ? panel.clip.temperature : 0
            onCommit: v => details.fx("temperature", v)
            hint: "Negative is cooler, positive warmer."
        }
        Item { width: 1; height: 8; visible: (details.picture) && panel.isOpen("COLOUR")}
        Section { label: "TRANSFORM"; visible: details.picture }
        NumberField {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            label: "Crop Left"; unit: "%"; from: 0; to: 45; step: 1; decimals: 1
            value: panel.clip ? panel.clip.cropL : 0
            onCommit: v => details.fx("cropL", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            label: "Crop Top"; unit: "%"; from: 0; to: 45; step: 1; decimals: 1
            value: panel.clip ? panel.clip.cropT : 0
            onCommit: v => details.fx("cropT", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            label: "Crop Right"; unit: "%"; from: 0; to: 45; step: 1; decimals: 1
            value: panel.clip ? panel.clip.cropR : 0
            onCommit: v => details.fx("cropR", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            label: "Crop Bottom"; unit: "%"; from: 0; to: 45; step: 1; decimals: 1
            value: panel.clip ? panel.clip.cropB : 0
            onCommit: v => details.fx("cropB", v)
        }
        NumberField {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            label: "Rotation"; unit: "°"; from: -180; to: 180; step: 1; decimals: 1
            value: panel.clip ? panel.clip.rotation : 0
            onCommit: v => details.fx("rotation", v)
        }
        Item {
            visible: (details.picture) && panel.isOpen("TRANSFORM")
            width: parent.width
            height: 26
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "Flip"
                color: panel.theme.text2
                font.pixelSize: panel.theme.small
            }
            Row {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: 2
                EditorButton {
                    theme: panel.theme
                    label: "Horizontal"
                    tip: "Flip Horizontal"
                    checkable: true
                    checked: panel.clip !== null && panel.clip.flipH
                    onClicked: details.fx("flipH", !panel.clip.flipH)
                }
                EditorButton {
                    theme: panel.theme
                    label: "Vertical"
                    tip: "Flip Vertical"
                    checkable: true
                    checked: panel.clip !== null && panel.clip.flipV
                    onClicked: details.fx("flipV", !panel.clip.flipV)
                }
            }
        }
        Item { width: 1; height: 8; visible: (details.picture) && panel.isOpen("TRANSFORM")}

        Section { label: "LINK"; visible: panel.clip !== null && !panel.clip.title }
        Item {
            visible: (panel.clip !== null && !panel.clip.title) && panel.isOpen("LINK")
            width: parent.width
            height: 26
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: panel.clip && panel.clip.link ? "Linked to its " + (panel.clip.trackKind === "video" ? "sound" : "picture")
                                                    : "Not linked"
                color: panel.theme.text2
                font.pixelSize: panel.theme.small
            }
            EditorButton {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                theme: panel.theme
                label: panel.clip && panel.clip.link ? "Unlink" : "Link"
                onClicked: panel.clip && panel.clip.link ? panel.editor.unlinkSelection() : panel.editor.linkSelection()
            }
        }
    }
    }

    Text {
        anchors.centerIn: parent
        visible: panel.clip === null
        width: parent.width - 32
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap
        text: "Select a clip to see its timing and source."
        color: panel.theme.text3
        font.pixelSize: panel.theme.small
    }

    // A group's header: click (or Space/Return) to fold its fields away.
    component Section: Item {
        id: section
        property string label
        readonly property bool open: panel.isOpen(label)
        width: parent ? parent.width : 0
        height: 22
        activeFocusOnTab: true
        Accessible.role: Accessible.Button
        Accessible.name: (open ? "Collapse " : "Expand ") + label.charAt(0) + label.slice(1).toLowerCase()
        Accessible.onPressAction: panel.toggleGroup(label)
        Keys.onSpacePressed: panel.toggleGroup(label)
        Keys.onReturnPressed: panel.toggleGroup(label)
        Keys.onShortcutOverride: event => event.accepted = activeFocus && (event.key === Qt.Key_Space || event.key === Qt.Key_Return)
        EditorIcon {
            id: chevron
            anchors.verticalCenter: parent.verticalCenter
            name: "play"
            size: 10
            rotation: section.open ? 90 : 0
            color: panel.theme.text3
        }
        Text {
            x: chevron.width + 4
            anchors.verticalCenter: parent.verticalCenter
            text: section.label
            color: section.activeFocus ? panel.theme.accent : panel.theme.text3
            font.pixelSize: 10
            font.weight: Font.DemiBold
            font.letterSpacing: 0.6
        }
        TapHandler { onTapped: panel.toggleGroup(section.label) }
    }
    component Field: Item {
        property string label
        property string value
        property bool mono: false
        width: parent ? parent.width : 0
        height: 20
        Accessible.role: Accessible.StaticText
        Accessible.name: label + " " + value
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: parent.label
            color: panel.theme.text2
            font.pixelSize: panel.theme.small
        }
        Text {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - 80
            horizontalAlignment: Text.AlignRight
            text: parent.value
            color: panel.theme.text
            font.pixelSize: panel.theme.small
            font.family: parent.mono ? panel.theme.mono : ""
            elide: Text.ElideLeft
        }
    }
    // A labelled number: a SpinBox (keyboard, VoiceOver value and stepping
    // come with it) on a fixed-point scale; commits when changed by the user.
    component NumberField: Item {
        id: number
        property string label
        property string unit
        property string hint
        property real from
        property real to
        property real step: 1
        property int decimals: 0
        property real value
        signal commit(real v)
        // Keyframes: the property name (EditorController::toggleKeyframe) and
        // the factor from its keyed value to this field's units. Once keyed,
        // the field shows the value at the playhead and edits the key there.
        property string keyParam: ""
        property real keyScale: 1
        readonly property bool keyed: keyParam !== "" && panel.clip !== null && panel.clip.keys[keyParam] !== undefined
        readonly property bool keyHere: keyed && (panel.editor.playhead, panel.editor.hasKeyAtPlayhead(panel.clip.id, keyParam))
        readonly property real shown: keyed ? (panel.editor.playhead, panel.editor.keyedValue(panel.clip.id, keyParam)) * keyScale : value
        readonly property var keyHereData: {
            if (!keyHere)
                return null;
            const local = panel.editor.playhead - panel.clip.start;
            let best = null;
            for (const k of panel.clip.keys[keyParam])
                if (best === null || Math.abs(k.at - local) < Math.abs(best.at - local))
                    best = k;
            return best;
        }
        readonly property real scale: Math.pow(10, Math.max(decimals, 2))
        width: parent ? parent.width : 0
        height: 26
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: number.label
            color: panel.theme.text2
            font.pixelSize: panel.theme.small
        }
        // The keyframe diamond (filled: a key here) and, on a key, its ease.
        EditorButton {
            id: diamond
            visible: number.keyParam !== ""
            anchors.right: spin.left
            anchors.rightMargin: 2
            anchors.verticalCenter: parent.verticalCenter
            theme: panel.theme
            glyph: number.keyHere ? "keyframeOn" : "keyframe"
            tip: (number.keyHere ? "Remove the " : "Add a ") + number.label + " keyframe at the playhead"
            active: number.keyHere
            onClicked: panel.editor.toggleKeyframe(panel.clip.id, number.keyParam)
        }
        EditorButton {
            visible: number.keyHere && number.keyHereData !== null
            anchors.right: diamond.left
            anchors.rightMargin: 2
            anchors.verticalCenter: parent.verticalCenter
            theme: panel.theme
            label: "Ease"
            tip: number.label + " keyframe: ease into the next"
            checkable: true
            checked: number.keyHereData !== null && number.keyHereData.ease
            onClicked: panel.editor.setKeyframeEase(panel.clip.id, number.keyParam, number.keyHereData.at, !number.keyHereData.ease)
        }
        SpinBox {
            id: spin
            objectName: "inspector" + number.label.replace(/ /g, "")
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            width: number.keyParam !== "" ? 124 : 140
            height: 24
            editable: true
            from: Math.round(number.from * number.scale)
            to: Math.round(Math.max(number.from, number.to) * number.scale)
            stepSize: Math.max(1, Math.round(number.step * number.scale))
            value: Math.round(number.shown * number.scale)
            font.pixelSize: panel.theme.small
            textFromValue: (v, locale) => Number(v / number.scale).toLocaleString(locale, "f", number.decimals) + " " + number.unit
            valueFromText: (text, locale) => {
                const n = Number.fromLocaleString(locale, text.replace(number.unit, "").trim());
                return isNaN(n) ? spin.value : Math.round(n * number.scale);
            }
            validator: RegularExpressionValidator { regularExpression: /[-+]?[0-9]*[.,]?[0-9]*\s*[a-zA-Z%]*/ }
            // Its own text field, named, so VoiceOver does not meet an
            // anonymous one inside the stepper.
            contentItem: TextInput {
                text: spin.displayText
                font: spin.font
                color: panel.theme.text
                selectionColor: panel.theme.accentSoft
                horizontalAlignment: Qt.AlignHCenter
                verticalAlignment: Qt.AlignVCenter
                readOnly: !spin.editable
                validator: spin.validator
                inputMethodHints: Qt.ImhFormattedNumbersOnly
                selectByMouse: true
                Accessible.name: number.label + " value"
            }
            onValueModified: number.keyed ? panel.editor.setKeyedValue(panel.clip.id, number.keyParam, value / number.scale / number.keyScale)
                                          : number.commit(value / number.scale)
            Accessible.name: number.label
            Accessible.description: number.hint
            ToolTip.visible: number.hint !== "" && hovered
            ToolTip.delay: 400
            ToolTip.text: number.hint
        }
    }

    // A title's look: text, font, size, colour, alignment and placement
    // (inside the title-safe area). Committed as the user changes each.
    component TitleEditor: Column {
        id: titleEditor
        spacing: 4
        readonly property var look: panel.source
        function set(key, v) {
            const change = {};
            change[key] = v;
            panel.editor.setTitle(panel.source.id, change);
        }
        TextArea {
            id: words
            objectName: "titleText"
            width: parent.width
            height: Math.max(48, implicitHeight)
            text: titleEditor.look ? titleEditor.look.text : ""
            wrapMode: TextEdit.Wrap
            font.pixelSize: panel.theme.body
            placeholderText: "Title text"
            Accessible.name: "Title text"
            onEditingFinished: if (titleEditor.look && text !== titleEditor.look.text) titleEditor.set("text", text)
            Keys.onShortcutOverride: event => event.accepted = true  // typing never fires editor shortcuts
        }
        ComboBox {
            id: family
            objectName: "titleFont"
            width: parent.width
            model: ["System"].concat(panel.editor.fontFamilies())
            currentIndex: titleEditor.look && titleEditor.look.font !== "" ? Math.max(0, model.indexOf(titleEditor.look.font)) : 0
            font.pixelSize: panel.theme.small
            Accessible.name: "Title font"
            contentItem: Text {
                leftPadding: 8
                rightPadding: family.indicator ? family.indicator.width + 4 : 8
                text: family.displayText
                font: family.font
                color: panel.theme.text
                verticalAlignment: Text.AlignVCenter
                elide: Text.ElideRight
            }
            onActivated: index => titleEditor.set("font", index === 0 ? "" : model[index])
        }
        NumberField {
            label: "Size"; unit: "px"; from: 8; to: 600; step: 2; decimals: 0
            value: titleEditor.look ? titleEditor.look.size : 72
            onCommit: v => titleEditor.set("size", Math.round(v))
        }
        Item {
            width: parent.width
            height: 26
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "Colour"
                color: panel.theme.text2
                font.pixelSize: panel.theme.small
            }
            Row {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4
                Repeater {
                    model: ["#ffffffff", "#000000ff", "#ffd60aff", "#ff453aff", "#0a84ffff"]
                    delegate: Rectangle {
                        id: swatch
                        required property string modelData
                        readonly property bool chosen: titleEditor.look !== null && titleEditor.look.color === modelData
                        width: 20
                        height: 20
                        radius: 10
                        color: "#" + modelData.slice(1, 7)
                        border.width: chosen ? 2 : 1
                        border.color: chosen ? panel.theme.accent : panel.theme.hairline
                        activeFocusOnTab: true
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: ({ "#ffffffff": "White", "#000000ff": "Black", "#ffd60aff": "Yellow",
                                            "#ff453aff": "Red", "#0a84ffff": "Blue" })[modelData]
                        Accessible.checkable: true
                        Accessible.checked: chosen
                        Accessible.onPressAction: titleEditor.set("color", modelData)
                        Keys.onSpacePressed: titleEditor.set("color", modelData)
                        TapHandler { onTapped: titleEditor.set("color", swatch.modelData) }
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: -3
                            radius: 13
                            color: "transparent"
                            border.width: 2
                            border.color: panel.theme.accent
                            visible: swatch.activeFocus
                        }
                    }
                }
            }
        }
        Choice {
            label: "Align"
            options: ["Left", "Centre", "Right"]
            chosen: titleEditor.look ? titleEditor.look.align : 1
            onPicked: i => titleEditor.set("align", i)
        }
        Choice {
            label: "Place"
            options: ["Top", "Middle", "Bottom"]
            chosen: titleEditor.look ? titleEditor.look.place : 2
            onPicked: i => titleEditor.set("place", i)
        }
    }

    // A labelled set of mutually exclusive buttons.
    component Choice: Item {
        id: choice
        property string label
        property var options: []
        property int chosen: 0
        signal picked(int i)
        width: parent ? parent.width : 0
        height: 26
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: choice.label
            color: panel.theme.text2
            font.pixelSize: panel.theme.small
        }
        Row {
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Repeater {
                model: choice.options
                delegate: EditorButton {
                    required property string modelData
                    required property int index
                    theme: panel.theme
                    label: modelData
                    checkable: true
                    checked: choice.chosen === index
                    Accessible.name: choice.label + " " + modelData
                    onClicked: choice.picked(index)
                }
            }
        }
    }
}
