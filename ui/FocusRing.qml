import QtQuick

// Keyboard and controller focus marker, drawn just outside its parent.
Rectangle {
    property int gap: 3
    // The inner edge sits gap pixels outside the parent and is concentric with its corners.
    anchors.fill: parent
    anchors.margins: -(gap + border.width)
    radius: parent.radius + gap + border.width
    color: "transparent"
    border.color: Theme.accent
    border.width: 2
}
