import QtQuick

// Keyboard and controller focus marker, drawn just outside its parent.
Rectangle {
    property int gap: 2
    // The inner edge sits gap pixels outside the parent and is concentric with its corners.
    anchors.fill: parent
    anchors.margins: -(gap + border.width)
    radius: parent.radius > 0 ? parent.radius + gap + border.width : 0
    color: "transparent"
    border.color: Theme.accent
    border.width: Theme.focusWidth
}
