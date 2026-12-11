import QtQuick

// Keyboard and controller focus marker, drawn just outside its parent.
Rectangle {
    property int gap: 3
    anchors.fill: parent
    anchors.margins: -gap
    radius: parent.radius + gap
    color: "transparent"
    border.color: Theme.accent
    border.width: 2
}
