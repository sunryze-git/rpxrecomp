pragma Singleton
import QtQuick
import Cafe.Ui

QtObject {
    // Corner style: 0 square, 1 soft, 2 round. Every radius below is a role times this scale.
    readonly property int corners: Preferences.corners
    readonly property real cornerScale: [0, 1, 1.6][corners]
    readonly property real rPanel: 24 * cornerScale
    readonly property real rTile: 14 * cornerScale
    readonly property real rControl: 10 * cornerScale
    readonly property real rSmall: 6 * cornerScale

    // Strength of the blur behind the menu, 0.3 to 1.
    readonly property real glassBlur: Preferences.blur
    readonly property real glassAlpha: 0.66
    readonly property real glassDim: -0.5

    readonly property color bg: "#0e1218"
    readonly property color raised: "#151b23"
    readonly property color raised2: "#1c232d"
    readonly property color hovered: "#252e3a"
    readonly property color pressed: "#2b3441"
    readonly property color selected: "#34404f"
    readonly property color scrim: "#cc0e1218"
    readonly property color glassTint: "#0f151d"
    readonly property color hairline: "#1affffff"
    readonly property color hairlineStrong: "#33ffffff"
    // Outline for controls with no text of their own (switch, slider), 3:1 against the panel.
    readonly property color controlEdge: "#657184"
    readonly property color ink: "#e8edf3"
    readonly property color muted: "#aeb8c6"
    readonly property color accent: "#5bb4e0"
    readonly property color accentInk: "#06131b"
    readonly property color danger: "#f0787a"
    readonly property color good: "#6cc79a"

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
}
