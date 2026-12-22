pragma Singleton
import QtQuick
import Cafe.Ui

QtObject {
    // Corner style: 0 square, 1 soft, 2 round. Every radius below is a role times this scale.
    readonly property int corners: Preferences.values.corners
    readonly property real cornerScale: [0, 0.5, 1.6][corners]
    readonly property real rPanel: 24 * cornerScale
    readonly property real rTile: 14 * cornerScale
    readonly property real rControl: 10 * cornerScale
    readonly property real rSmall: 6 * cornerScale

    // Strength of the blur behind the menu, 0.3 to 1.
    readonly property real glassBlur: Preferences.values.blur
    readonly property real glassAlpha: palette.glassAlpha ?? 0.78
    readonly property real glassDim: palette.glassDim ?? -0.5
    readonly property real glassSaturation: palette.glassSaturation ?? 0.5
    // The highlight along the pane's top edge: a centered fade, or one flat line from corner to corner.
    readonly property bool glassHighlightFlat: palette.glassHighlightFlat ?? false
    readonly property color glassHighlight: palette.glassHighlight ?? "#59ffffff"
    // Drawn behind the manager while nothing runs, when the theme has one.
    readonly property url wallpaper: palette.wallpaper ?? ""

    // Built-in color themes, all dark: the glass dims whatever is behind it. Frostline follows the
    // Frostline design language (github.com/sunryze-git/frostline): its palette, glass tier, state
    // fills, edges and wallpaper; its typeface is chosen at start (Preferences::fontFamily).
    readonly property var names: ["Midnight", "Graphite", "Moss", "Dusk", "Frostline"]
    readonly property var palettes: [
        { bg: "#0e1218", raised: "#151b23", raised2: "#1c232d", hovered: "#252e3a", pressed: "#2b3441", selected: "#34404f",
          glassTint: "#0f151d", scrim: "#cc0e1218", ink: "#e8edf3", muted: "#aeb8c6", accent: "#5bb4e0",
          accentInk: "#06131b", danger: "#f0787a", good: "#6cc79a", controlEdge: "#657184" },
        { bg: "#131313", raised: "#1b1b1b", raised2: "#242424", hovered: "#2d2d2d", pressed: "#353535", selected: "#3d3d3d",
          glassTint: "#151515", scrim: "#cc131313", ink: "#ececec", muted: "#b5b5b5", accent: "#e2b04a",
          accentInk: "#1a1204", danger: "#f0787a", good: "#7fcf9a", controlEdge: "#6e6e6e" },
        { bg: "#0e1411", raised: "#151d18", raised2: "#1c2620", hovered: "#25312a", pressed: "#2b3a32", selected: "#34463b",
          glassTint: "#0f1612", scrim: "#cc0e1411", ink: "#e8f0ea", muted: "#aebfb4", accent: "#7ccf8e",
          accentInk: "#08160c", danger: "#f0787a", good: "#7ccf8e", controlEdge: "#627a69" },
        { bg: "#14111c", raised: "#1c1826", raised2: "#251f31", hovered: "#2f2840", pressed: "#382f4b", selected: "#433858",
          glassTint: "#17131f", scrim: "#cc14111c", ink: "#ede9f5", muted: "#bab2cc", accent: "#b9a2f2",
          accentInk: "#140c26", danger: "#f08a8c", good: "#78cfa6", controlEdge: "#75698d" },
        { bg: "#141824", raised: "#161b26", raised2: "#1c2230", hovered: "#14ffffff", pressed: "#21ffffff", selected: "#337fb4d8",
          glassTint: "#0c101a", scrim: "#bc121622", ink: "#e8ecf2", muted: "#cdd4df", accent: "#7fb4d8",
          accentInk: "#0e1420", danger: "#ec9494", good: "#8fd0a9", controlEdge: "#7d889f",
          glassAlpha: 0.80, glassDim: 0, glassSaturation: 0.35, glassHighlightFlat: true, glassHighlight: "#14ffffff",
          hairlineStrong: "#29ffffff", focusWidth: 2, wallpaper: "qrc:/images/frostline.png" }
    ]
    readonly property var palette: palettes[Preferences.values.theme]

    readonly property color bg: palette.bg
    readonly property color raised: palette.raised
    readonly property color raised2: palette.raised2
    readonly property color hovered: palette.hovered
    readonly property color pressed: palette.pressed
    readonly property color selected: palette.selected
    readonly property color scrim: palette.scrim
    readonly property color glassTint: palette.glassTint
    readonly property color hairline: "#1affffff"
    readonly property color hairlineStrong: palette.hairlineStrong ?? "#33ffffff"
    readonly property color controlBorder: "#26ffffff"
    // Outline for controls with no text of their own (switch, slider), 3:1 against the panel.
    readonly property color controlEdge: palette.controlEdge
    readonly property color ink: palette.ink
    readonly property color muted: palette.muted
    readonly property color accent: palette.accent
    readonly property color accentInk: palette.accentInk
    readonly property color danger: palette.danger
    readonly property color good: palette.good
    // Low-alpha semantic tints that stay legible on opaque surfaces and translucent Glass alike.
    readonly property color accentSoft: Qt.alpha(palette.accent, 0.14)
    readonly property color accentBorder: Qt.alpha(palette.accent, 0.38)
    readonly property color dangerSoft: Qt.alpha(palette.danger, 0.14)
    readonly property color dangerBorder: Qt.alpha(palette.danger, 0.36)
    readonly property color surfaceSubtle: Qt.alpha(palette.raised, 0.72)

    // Spacing scale.
    readonly property int s1: 4
    readonly property int s2: 8
    readonly property int s3: 12
    readonly property int s4: 16
    readonly property int s5: 24
    readonly property int s6: 32

    // Type scale.
    readonly property int tSmall: 13
    readonly property int tBody: 14
    readonly property int tLabel: 16
    readonly property int tTitle: 20
    readonly property int tDisplay: 28

    readonly property int controlHeight: 44
    readonly property int focusWidth: palette.focusWidth ?? 3
}
