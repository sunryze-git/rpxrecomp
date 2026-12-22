pragma Singleton
import QtQuick
import Cafe.Ui

QtObject {
    // Corner style: 0 square, 1 soft, 2 round. Every radius below is a role times this scale.
    readonly property int corners: Preferences.values.corners
    readonly property real cornerScale: [0, 0.5, 1.6][corners]
    readonly property real rTile: 14 * cornerScale
    readonly property real rControl: 10 * cornerScale
    readonly property real rSmall: 6 * cornerScale

    readonly property bool dark: Preferences.values.mode === 1
    readonly property var palette: dark ? {
        bg: "#1b1c20", rail: "#151619", bar: "#18191d", raised: "#212227", raised2: "#25262b", pressed: "#24ffffff",
        hovered: "#0effffff", ink: "#f2f2f4", label: "#d1d2d7", muted: "#a7abb4", hairline: "#323339",
        controlBorder: "#44454c", controlEdge: "#767a84", danger: "#ff9993", good: "#7fcf9a", scrim: "#a6000000"
    } : {
        bg: "#fefefe", rail: "#f4f5f7", bar: "#fafafc", raised: "#fefefe", raised2: "#f4f5f7", pressed: "#1a000000",
        hovered: "#0a000000", ink: "#1b1d23", label: "#40434b", muted: "#656972", hairline: "#e2e4e8",
        controlBorder: "#d6d8df", controlEdge: "#868a93", danger: "#b53738", good: "#1b7a48", scrim: "#591b1d23"
    }

    // Surfaces: the content, the sidebar, the strip under the library, dialogs, and what is inset in them.
    readonly property color bg: palette.bg
    readonly property color rail: palette.rail
    readonly property color bar: palette.bar
    readonly property color raised: palette.raised
    readonly property color raised2: palette.raised2
    readonly property color scrim: palette.scrim
    // Laid over any of those.
    readonly property color hovered: palette.hovered
    readonly property color pressed: palette.pressed
    readonly property color hairline: palette.hairline
    readonly property color hairlineStrong: palette.controlBorder
    readonly property color controlBorder: palette.controlBorder
    // The outline of fields, switches and sliders, 3:1 against the surfaces.
    readonly property color controlEdge: palette.controlEdge
    readonly property color ink: palette.ink
    readonly property color label: palette.label
    readonly property color muted: palette.muted
    readonly property color danger: palette.danger
    readonly property color good: palette.good
    readonly property color dangerSoft: mix(bg, danger, 0.1)
    readonly property color dangerBorder: mix(bg, danger, 0.4)

    // Everything colored follows from the one accent the user picked, moved toward black or white only as far as
    // it takes to read. Text needs 4.5:1 and marks 3:1, with a little over for rounding.
    readonly property color chosen: Preferences.values.accent
    readonly property var surfaces: [bg, rail, bar, raised, raised2]
    // Behind what is selected.
    readonly property color accentSoft: mix(dark ? bg : rail, chosen, dark ? 0.23 : 0.12)
    readonly property color accentBorder: mix(bg, accent, 0.4)
    // Text and icons on any surface and on accentSoft.
    readonly property color accentText: readable(chosen, surfaces.concat(accentSoft), 4.6)
    // Outlines, switches, sliders and progress, and what stands on them.
    readonly property color accent: readable(chosen, surfaces.concat(accentSoft), 3.1)
    readonly property color accentInk: inkOn(accent)
    // The main button. It keeps closer to the chosen color, so where that is faint its edge marks it.
    readonly property color fill: readable(chosen, [bg, bar, raised], 1.7)
    readonly property color fillEdge: surfaces.every(surface => contrast(fill, surface) >= 3) ? fill : accent
    readonly property color fillInk: inkOn(fill)

    function luminance(color) {
        const linear = value => value <= 0.04045 ? value / 12.92 : Math.pow((value + 0.055) / 1.055, 2.4)
        return 0.2126 * linear(color.r) + 0.7152 * linear(color.g) + 0.0722 * linear(color.b)
    }
    function contrast(a, b) {
        const first = luminance(a), second = luminance(b)
        return (Math.max(first, second) + 0.05) / (Math.min(first, second) + 0.05)
    }
    function mix(from, to, amount) {
        const channel = (a, b) => Math.round(255 * (a + (b - a) * amount)) / 255
        return Qt.rgba(channel(from.r, to.r), channel(from.g, to.g), channel(from.b, to.b), 1)
    }
    function readable(color, on, ratio) {
        const end = dark ? Qt.rgba(1, 1, 1, 1) : Qt.rgba(0, 0, 0, 1)
        for (let step = 0; step < 100; ++step) {
            const candidate = mix(color, end, step / 100)
            if (on.every(surface => contrast(candidate, surface) >= ratio)) return candidate
        }
        return end
    }
    function inkOn(color) {
        const white = Qt.rgba(1, 1, 1, 1), black = Qt.rgba(0, 0, 0, 1)
        return contrast(white, color) > contrast(black, color) ? white : black
    }

    // Spacing scale.
    readonly property int s1: 4
    readonly property int s2: 8
    readonly property int s3: 12
    readonly property int s4: 16
    readonly property int s5: 24
    readonly property int s6: 32
    // The margin at a page's sides.
    function gutter(width) { return width < 690 ? 24 : 34 }

    // Type scale.
    readonly property int tSmall: 12
    readonly property int tBody: 13
    readonly property int tLabel: 14
    readonly property int tNav: 15
    readonly property int tTitle: 17
    readonly property int tDisplay: 23

    readonly property int headerHeight: 78
    readonly property int controlHeight: 36
    readonly property int focusWidth: 2
}
