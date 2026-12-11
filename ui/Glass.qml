import QtQuick
import QtQuick.Effects

// A pane that blurs what is behind it: the backdrop item's pixels under the pane are blurred,
// dimmed and tinted, with fine grain on top and a one pixel edge.
Item {
    id: glass
    property Item backdropItem
    property rect backdropRect
    property real radius: 24
    property real blur: 1
    property real tintAlpha: Theme.glassAlpha
    property real dim: Theme.glassDim
    // 1 while the pane is glass, falling to 0 as the tint goes opaque.
    readonly property real glassiness: 1 - Math.max(0, (tintAlpha - Theme.glassAlpha) / (1 - Theme.glassAlpha))
    default property alias content: inner.data

    Item {
        id: mask
        anchors.fill: parent
        layer.enabled: true
        visible: false
        Rectangle {
            anchors.fill: parent
            radius: glass.radius
            color: "black"
        }
    }

    ShaderEffectSource {
        id: snapshot
        width: glass.width
        height: glass.height
        sourceItem: glass.backdropItem
        sourceRect: glass.backdropRect
        textureSize: Qt.size(Math.max(1, width / 2), Math.max(1, height / 2))
        visible: false
    }

    Item {
        anchors.fill: parent
        layer.enabled: true
        layer.effect: MultiEffect {
            maskEnabled: true
            maskSource: mask
            maskThresholdMin: 0.5
            maskSpreadAtMin: 1
        }

        MultiEffect {
            anchors.fill: parent
            source: snapshot
            blurEnabled: true
            blurMax: 64
            blur: glass.blur
            saturation: 0.5
            brightness: glass.dim
        }
        Rectangle {
            anchors.fill: parent
            color: Qt.rgba(Theme.glassTint.r, Theme.glassTint.g, Theme.glassTint.b, glass.tintAlpha)
        }
        Image {
            anchors.fill: parent
            source: "noise.png"
            fillMode: Image.Tile
            opacity: 0.06 * glass.glassiness
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: glass.radius
        color: "transparent"
        border.color: Theme.hairlineStrong
        opacity: glass.glassiness
    }
    Rectangle {
        x: Math.max(glass.radius, 24)
        width: parent.width - 2 * x
        height: 1
        opacity: glass.glassiness
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0; color: "#00ffffff" }
            GradientStop { position: 0.5; color: "#59ffffff" }
            GradientStop { position: 1; color: "#00ffffff" }
        }
    }

    Item {
        id: inner
        anchors.fill: parent
    }
}
