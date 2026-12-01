import QtQuick
import QtQuick.Shapes

// The editor's icons: simple original glyphs on a 16-unit grid, a stroked
// path and a filled path each, drawn by the curve renderer (antialiased
// without multisampling, and blended -- which this window needs, having no
// depth buffer).
Item {
    id: icon

    property string name
    required property var theme
    property color color: theme.text
    property real size: 16

    implicitWidth: size
    implicitHeight: size

    readonly property var glyphs: ({
        select: { f: "M4 2 L4 13.2 L6.9 10.4 L8.9 14.6 L10.7 13.8 L8.7 9.7 L12.6 9.7 Z" },
        blade: { s: "M2.5 13.5 L8.6 7.4", f: "M8 6.2 L11.3 2.9 L13.6 5.2 L10.3 8.5 Z" },
        play: { f: "M5 2.8 L13.2 8 L5 13.2 Z" },
        pause: { f: "M4.3 3 H7 V13 H4.3 Z M9 3 H11.7 V13 H9 Z" },
        stepBack: { s: "M3.5 3.5 V12.5", f: "M12 3 L5.5 8 L12 13 Z" },
        stepForward: { s: "M12.5 3.5 V12.5", f: "M4 3 L10.5 8 L4 13 Z" },
        toStart: { s: "M3 3 V13", f: "M8.8 3.2 L4 8 L8.8 12.8 Z M13.8 3.2 L9 8 L13.8 12.8 Z" },
        toEnd: { s: "M13 3 V13", f: "M7.2 3.2 L12 8 L7.2 12.8 Z M2.2 3.2 L7 8 L2.2 12.8 Z" },
        loop: { s: "M2.8 8.5 V7 A3.5 3.5 0 0 1 6.3 3.5 H12 M10 1.5 L12 3.5 L10 5.5 M13.2 7.5 V9 A3.5 3.5 0 0 1 9.7 12.5 H4 M6 10.5 L4 12.5 L6 14.5" },
        markIn: { s: "M8 3 H4.5 V13 H8", f: "M9 5.5 L12.5 8 L9 10.5 Z" },
        markOut: { s: "M8 3 H11.5 V13 H8", f: "M7 5.5 L3.5 8 L7 10.5 Z" },
        snap: { s: "M4 3 V8.6 A4 4 0 0 0 12 8.6 V3 M6.6 3 V8.6 A1.4 1.4 0 0 0 9.4 8.6 V3 M3 5.4 H7.6 M8.4 5.4 H13" },
        lock: { s: "M5.8 7.4 V5.4 A2.2 2.2 0 0 1 10.2 5.4 V7.4", f: "M4.3 7.4 H11.7 V13.6 H4.3 Z" },
        unlock: { s: "M5.8 7.4 V5.4 A2.2 2.2 0 0 1 10.2 5.4", f: "M4.3 7.4 H11.7 V13.6 H4.3 Z" },
        eye: { s: "M1.5 8 Q8 1.8 14.5 8 Q8 14.2 1.5 8 Z", f: "M8 6 A2 2 0 1 1 7.99 6 Z" },
        eyeOff: { s: "M1.5 8 Q8 1.8 14.5 8 Q8 14.2 1.5 8 Z M2.5 13.5 L13.5 2.5" },
        speaker: { s: "M10.4 5.8 A3 3 0 0 1 10.4 10.2 M12 4.2 A5.2 5.2 0 0 1 12 11.8", f: "M2.5 6 H5 L8.5 3 V13 L5 10 H2.5 Z" },
        speakerOff: { s: "M10.5 6 L14 9.8 M14 6 L10.5 9.8", f: "M2.5 6 H5 L8.5 3 V13 L5 10 H2.5 Z" },
        list: { s: "M5.5 4 H14 M5.5 8 H14 M5.5 12 H14 M2 4 H3 M2 8 H3 M2 12 H3" },
        grid: { s: "M2.5 2.5 H7 V7 H2.5 Z M9 2.5 H13.5 V7 H9 Z M2.5 9 H7 V13.5 H2.5 Z M9 9 H13.5 V13.5 H9 Z" },
        search: { s: "M7 2.8 A4.2 4.2 0 1 1 6.99 2.8 Z M10.1 10.1 L13.6 13.6" },
        undo: { s: "M5.8 3.8 L2.8 6.8 L5.8 9.8 M3.2 6.8 H10 A3.2 3.2 0 0 1 10 13.2 H7.5" },
        redo: { s: "M10.2 3.8 L13.2 6.8 L10.2 9.8 M12.8 6.8 H6 A3.2 3.2 0 0 0 6 13.2 H8.5" },
        zoomIn: { s: "M7 2.8 A4.2 4.2 0 1 1 6.99 2.8 Z M10.1 10.1 L13.6 13.6 M5 7 H9 M7 5 V9" },
        zoomOut: { s: "M7 2.8 A4.2 4.2 0 1 1 6.99 2.8 Z M10.1 10.1 L13.6 13.6 M5 7 H9" },
        fit: { s: "M2 6 V2 H6 M10 2 H14 V6 M14 10 V14 H10 M6 14 H2 V10" },
        safe: { s: "M1.5 3.5 H14.5 V12.5 H1.5 Z M4 5.5 H12 V10.5 H4 Z" },
        export: { s: "M8 1.8 V9.5 M5 4.8 L8 1.8 L11 4.8 M3 8.5 V13.8 H13 V8.5" },
        importMedia: { s: "M8 1.8 V9.5 M5 6.5 L8 9.5 L11 6.5 M3 8.5 V13.8 H13 V8.5" },
        keyframe: { s: "M8 2.5 L13.5 8 L8 13.5 L2.5 8 Z" },
        keyframeOn: { s: "M8 2.5 L13.5 8 L8 13.5 L2.5 8 Z M8 5 L11 8 L8 11 L5 8 Z" },
        trash: { s: "M2.8 4.5 H13.2 M6 4.5 V2.8 H10 V4.5 M4.4 4.5 L5.2 13.6 H10.8 L11.6 4.5" },
        inspector: { s: "M2.5 2.5 H13.5 V13.5 H2.5 Z M10 2.5 V13.5" },
        plus: { s: "M8 3 V13 M3 8 H13" },
        film: { s: "M2 3 H14 V13 H2 Z M5 3 V13 M11 3 V13 M2 6 H5 M2 10 H5 M11 6 H14 M11 10 H14" },
        wave: { s: "M1.5 8 H3 M4.5 5 V11 M7 3 V13 M9.5 5.5 V10.5 M12 6.5 V9.5 M14.5 8 H13.5" },
        close: { s: "M4 4 L12 12 M12 4 L4 12" },
        insertEdit: { s: "M1.5 9 H5.5 V14 H1.5 M14.5 9 H10.5 V14 H14.5 M8 1.8 V9 M5.6 6.6 L8 9 L10.4 6.6" },
        overwriteEdit: { s: "M1.8 10 H14.2 V14 H1.8 Z M8 1.8 V7.8 M5.6 5.4 L8 7.8 L10.4 5.4" },
        sync: { s: "M2.5 3.5 H13.5 M2.5 12.5 H13.5 M8 5.5 V10.5 M6.2 7.2 L8 5.4 L9.8 7.2 M6.2 8.8 L8 10.6 L9.8 8.8" },
        fitFill: { s: "M1.8 9.5 H14.2 V14 H1.8 Z M2.5 5 H13.5 M4.6 2.9 L2.5 5 L4.6 7.1 M11.4 2.9 L13.5 5 L11.4 7.1" }
    })
    readonly property var glyph: glyphs[name] !== undefined ? glyphs[name] : ({})

    Shape {
        width: 16
        height: 16
        scale: icon.size / 16
        transformOrigin: Item.TopLeft
        preferredRendererType: Shape.CurveRenderer

        ShapePath {
            strokeColor: icon.glyph.s ? icon.color : icon.theme.clear
            strokeWidth: 1.4
            fillColor: icon.theme.clear
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin
            PathSvg {
                path: icon.glyph.s ? icon.glyph.s : ""
            }
        }
        ShapePath {
            strokeColor: icon.theme.clear
            fillColor: icon.glyph.f ? icon.color : icon.theme.clear
            PathSvg {
                path: icon.glyph.f ? icon.glyph.f : ""
            }
        }
    }
}
