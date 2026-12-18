import QtQuick
import Cafe.Ui

Item {
    id: preview
    width: parent.width
    implicitHeight: 96
    readonly property real deadzone: Preferences.values.deadzone
    readonly property real travel: 0.3
    readonly property real output: Math.max(0, (travel - deadzone) / (1 - deadzone))

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: Theme.s3
        anchors.bottomMargin: Theme.s1
        radius: Theme.rControl
        color: Theme.surfaceSubtle
        border.color: Theme.hairline

        Column {
            x: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            Text {
                text: "Example at " + Math.round(preview.travel * 100) + "% stick travel"
                color: Theme.ink
                font.pixelSize: Theme.tBody
                font.weight: Font.Medium
            }
            Text {
                text: preview.output === 0 ? "Inside the dead zone"
                    : preview.output < 0.01 ? "Game receives less than 1%"
                    : "Game receives " + Math.round(preview.output * 100) + "%"
                color: Theme.muted
                font.pixelSize: Theme.tSmall
                font.features: { "tnum": 1 }
            }
        }

        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            anchors.right: parent.right
            anchors.rightMargin: Theme.s4 + 84
            width: 60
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
}
