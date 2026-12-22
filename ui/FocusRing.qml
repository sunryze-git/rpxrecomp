import QtQuick
import Cafe.Ui

// Keyboard and controller focus marker, drawn just outside its parent. The mouse needs none.
Rectangle {
    property int gap: 2
    // The inner edge sits gap pixels outside the parent and is concentric with its corners.
    anchors.fill: parent
    anchors.margins: -(gap + border.width)
    radius: parent.radius > 0 ? parent.radius + gap + border.width : 0
    opacity: Preferences.pointerInput ? 0 : 1
    color: "transparent"
    border.color: Theme.accent
    border.width: Theme.focusWidth
}
