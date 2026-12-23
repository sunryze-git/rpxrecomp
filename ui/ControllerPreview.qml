import QtQuick
import Cafe.Ui

// What the shown controller does now: its sticks over their dead zones, its triggers against their press points,
// and the GamePad's buttons that games get.
Item {
    id: preview
    // The GamePad's buttons as [id, name].
    required property var buttons
    readonly property var live: Controllers.live
    readonly property var settings: Controllers.settings
    readonly property string pressed: buttons.filter(button => live.pressed?.[button[0]]).map(button => button[1]).join(", ")
    width: parent.width
    implicitHeight: 96

    component Stick: Rectangle {
        id: stick
        property real valueX: 0
        property real valueY: 0
        readonly property real length: Math.hypot(valueX, valueY)
        readonly property real scale1: length > 1 ? 1 / length : 1
        anchors.verticalCenter: parent.verticalCenter
        width: 60
        height: width
        radius: width / 2
        color: Theme.bg
        border.color: Theme.controlEdge
        Rectangle {
            anchors.centerIn: parent
            width: parent.width * (preview.settings.deadzone ?? 0)
            height: width
            radius: width / 2
            color: Theme.hairline
            border.color: Theme.controlEdge
        }
        Rectangle {
            x: parent.radius * (1 + stick.valueX * stick.scale1) - radius
            y: parent.radius * (1 - stick.valueY * stick.scale1) - radius
            width: 8
            height: width
            radius: width / 2
            color: stick.length > (preview.settings.deadzone ?? 0) ? Theme.accent : Theme.muted
        }
    }
    component Trigger: Rectangle {
        id: trigger
        property real value: 0
        anchors.verticalCenter: parent.verticalCenter
        width: 10
        height: 60
        color: Theme.bg
        border.color: Theme.controlEdge
        Rectangle {
            x: 1
            width: parent.width - 2
            height: (parent.height - 2) * Math.max(0, trigger.value)
            y: parent.height - 1 - height
            color: trigger.value >= (preview.settings.trigger ?? 1) ? Theme.accent : Theme.muted
        }
        Rectangle {
            x: -3
            y: parent.height * (1 - (preview.settings.trigger ?? 0.5))
            width: parent.width + 6
            height: 1
            color: Theme.ink
        }
    }

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: Theme.s3
        anchors.bottomMargin: Theme.s1
        radius: Theme.rControl
        color: Theme.raised2
        border.color: Theme.hairline

        Column {
            x: Theme.s4
            width: meters.x - x - Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            Text {
                width: parent.width
                text: preview.pressed || "Nothing pressed"
                color: Theme.ink
                font.pixelSize: Theme.tBody
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                width: parent.width
                text: "What games get from this controller"
                color: Theme.muted
                font.pixelSize: Theme.tSmall
                elide: Text.ElideRight
            }
        }
        Row {
            id: meters
            anchors.right: parent.right
            anchors.rightMargin: Theme.s4
            height: parent.height
            spacing: Theme.s4
            Trigger { value: preview.live.leftTrigger ?? 0 }
            Stick { valueX: preview.live.leftX ?? 0; valueY: preview.live.leftY ?? 0 }
            Stick { valueX: preview.live.rightX ?? 0; valueY: preview.live.rightY ?? 0 }
            Trigger { value: preview.live.rightTrigger ?? 0 }
        }
    }
}
