import QtQuick
import QtQuick.Effects

// A title's icon with the interface's corners, or its first letter if it has none.
Rectangle {
    id: cover
    property string icon
    property string name
    property bool highlighted: false
    height: width
    radius: Theme.rTile
    color: Theme.raised2

    Text {
        anchors.centerIn: parent
        visible: !cover.icon || image.status === Image.Error
        text: cover.name.charAt(0).toUpperCase()
        textFormat: Text.PlainText
        font.pixelSize: cover.width / 2
        font.weight: Font.Medium
        color: Theme.muted
    }
    Image {
        id: image
        anchors.fill: parent
        source: cover.icon
        sourceSize: Qt.size(cover.width * 2, cover.width * 2)
        smooth: true
        mipmap: true
        layer.enabled: true
        layer.smooth: true
        layer.textureSize: Qt.size(2 * width, 2 * height)
        layer.effect: MultiEffect {
            maskEnabled: true
            maskSource: ShaderEffectSource {
                sourceItem: Rectangle { width: cover.width; height: cover.height; radius: cover.radius }
                textureSize: Qt.size(2 * cover.width, 2 * cover.height)
                smooth: true
            }
            maskThresholdMin: 0.5
            maskSpreadAtMin: 1
            brightness: cover.highlighted ? 0.06 : 0
        }
    }
    // Keeps a white icon apart from a white page.
    Rectangle {
        anchors.fill: parent
        radius: parent.radius
        color: "transparent"
        border.color: Theme.dark ? "#14ffffff" : "#14000000"
    }
}
