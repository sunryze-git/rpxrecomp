import QtQuick
import Cafe.Ui

Item {
    id: preview
    width: parent.width
    implicitHeight: 80
    readonly property real deadzone: Preferences.values.deadzone
    readonly property real travel: 0.3
    readonly property real output: Math.max(0, (travel - deadzone) / (1 - deadzone))

    Column {
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s1
        Text {
            text: "Example at " + Math.round(preview.travel * 100) + "% stick travel"
            color: Theme.ink
            font.pixelSize: Theme.tBody
        }
        Text {
            text: preview.output === 0 ? "Inside the dead zone"
                : preview.output < 0.01 ? "Game receives less than 1%"
                : "Game receives " + Math.round(preview.output * 100) + "%"
            color: Theme.muted
            font.pixelSize: Theme.tSmall
        }
    }

    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        anchors.right: parent.right
        anchors.rightMargin: 108
        width: 64
        height: width
        radius: width / 2
        color: Theme.bg
        border.color: Theme.controlEdge
        Rectangle {
            anchors.centerIn: parent
            width: parent.width * preview.deadzone
            height: width
            radius: width / 2
            color: Theme.selected
            border.color: Theme.controlEdge
        }
        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            x: parent.radius * (1 + preview.travel) - radius
            width: 8
            height: width
            radius: width / 2
            color: preview.output > 0 ? Theme.accent : Theme.muted
        }
    }
}
