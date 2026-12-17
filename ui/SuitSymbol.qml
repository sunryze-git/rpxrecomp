import QtQuick
import QtQuick.Shapes

// A card suit drawn as a path, since the interface font has no suit glyphs: 0 spade, 1 heart, 2 diamond, 3 club.
Item {
    id: symbol
    property int suit: 0
    property color color: Theme.ink
    readonly property var names: ["Spade", "Heart", "Diamond", "Club"]
    readonly property var outlines: [
        "M50 6 C50 6 90 38 90 58 C90 70 81 78 70 78 C62 78 55 74 52 68 C53 80 57 88 66 94 L34 94 C43 88 47 80 48 68 C45 74 38 78 30 78 C19 78 10 70 10 58 C10 38 50 6 50 6 Z",
        "M50 92 C20 66 6 48 6 30 C6 16 17 8 28 8 C38 8 46 14 50 22 C54 14 62 8 72 8 C83 8 94 16 94 30 C94 48 80 66 50 92 Z",
        "M50 4 C58 20 78 38 90 50 C78 62 58 80 50 96 C42 80 22 62 10 50 C22 38 42 20 50 4 Z",
        "M30 28 A20 20 0 1 1 70 28 A20 20 0 1 1 30 28 Z M8 62 A20 20 0 1 1 48 62 A20 20 0 1 1 8 62 Z M52 62 A20 20 0 1 1 92 62 A20 20 0 1 1 52 62 Z M36 50 L64 50 L64 66 L36 66 Z M50 56 C50 76 46 86 36 94 L64 94 C54 86 50 76 50 56 Z"
    ]

    implicitWidth: 56
    implicitHeight: 56
    Accessible.role: Accessible.StaticText
    Accessible.name: names[suit]

    Shape {
        width: 100
        height: 100
        scale: Math.min(symbol.width, symbol.height) / 100
        transformOrigin: Item.TopLeft
        x: (symbol.width - 100 * scale) / 2
        y: (symbol.height - 100 * scale) / 2
        preferredRendererType: Shape.CurveRenderer
        ShapePath {
            fillColor: symbol.color
            strokeColor: "transparent"
            fillRule: ShapePath.WindingFill
            PathSvg { path: symbol.outlines[symbol.suit] }
        }
    }
}
