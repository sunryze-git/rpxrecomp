import QtQuick
import QtQuick.Shapes

// The interface's icons, drawn on a 24 unit grid. Each has the stroke, scale and offset that make it as heavy
// and as centered as its neighbors at the sizes used here, so nobody else has to adjust one.
Item {
    id: icon
    property string name
    property color color: Theme.ink
    property real size: 18
    readonly property var art: ({
        cafe: { path: "M3 9h15v5a6 6 0 0 1-6 6H9a6 6 0 0 1-6-6z M18 10h1a3 3 0 0 1 0 6h-1 M8 5V3 M13 5V3", stroke: 1.7, y: -0.7 },
        library: { path: "M3 3h7v7H3z M14 3h7v7h-7z M3 14h7v7H3z M14 14h7v7h-7z", stroke: 1.85, scale: 0.96 },
        storage: { path: "M3 13l3-9h12l3 9v6a1 1 0 0 1-1 1H4a1 1 0 0 1-1-1z M3 13h18 M6 16.5h1 M10 16.5h1", stroke: 1.95, y: -0.5 },
        settings: { path: "M2.7 6.7h3.3 M11.4 6.7h9.9 M2.7 17.3h10 M18 17.3h3.3 M11.4 6.7a2.7 2.7 0 1 1-5.4 0a2.7 2.7 0 1 1 5.4 0z M18 17.3a2.65 2.65 0 1 1-5.3 0a2.65 2.65 0 1 1 5.3 0z", stroke: 2.05 },
        logs: { path: "M2.5 4h19v16h-19z M6.5 9l3.5 3l-3.5 3 M13 15h4", stroke: 1.9 },
        quit: { path: "M12 2v9 M6 5.5a9 9 0 1 0 12 0", stroke: 1.9 },
        mods: { path: "M12 3l10 5l-10 5l-10-5z M2 12l10 5l10-5 M2 16l10 5l10-5", stroke: 1.9, scale: 0.96 },
        plus: { path: "M12 4v16 M4 12h16", stroke: 2 },
        search: { path: "M17 10.5a6.5 6.5 0 1 1-13 0a6.5 6.5 0 1 1 13 0z M16 16l5 5", stroke: 1.8 },
        list: { path: "M4 6h1 M9 6h11 M4 12h1 M9 12h11 M4 18h1 M9 18h11", stroke: 1.8 },
        back: { path: "M14 6l-6 6l6 6", stroke: 2 },
        forward: { path: "M10 6l6 6l-6 6", stroke: 2 },
        down: { path: "M6 9.5l6 6l6-6", stroke: 2 },
        check: { path: "M5 12.5l4.7 4.7l9.6-10.4", stroke: 2.4 },
        cross: { path: "M6.5 6.5l11 11 M17.5 6.5l-11 11", stroke: 2.3 },
        restart: { path: "M20 11a8 8 0 1 0-2.3 6.7 M20 4.5v6.5h-6.5", stroke: 1.9 },
        progress: { path: "M12 3a9 9 0 1 0 9 9", stroke: 1.9 },
        play: { path: "M4 2.5L20 12L4 21.5z", solid: true, x: 1.3 },
        stop: { path: "M4 4h16v16h-16z", solid: true, scale: 0.94 }
    })[name] ?? { path: "" }
    implicitWidth: size
    implicitHeight: size
    Accessible.ignored: true

    Shape {
        width: 24
        height: 24
        preferredRendererType: Shape.CurveRenderer
        transform: [
            Scale { origin.x: 12; origin.y: 12; xScale: icon.art.scale ?? 1; yScale: icon.art.scale ?? 1 },
            Translate { x: icon.art.x ?? 0; y: icon.art.y ?? 0 },
            Scale { xScale: icon.width / 24; yScale: icon.height / 24 }
        ]
        ShapePath {
            strokeColor: icon.art.solid ? "transparent" : icon.color
            strokeWidth: icon.art.solid ? -1 : icon.art.stroke ?? 1.9
            fillColor: icon.art.solid ? icon.color : "transparent"
            capStyle: ShapePath.RoundCap
            joinStyle: ShapePath.RoundJoin
            PathSvg { path: icon.art.path }
        }
    }
}
