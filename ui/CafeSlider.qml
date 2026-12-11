import QtQuick
import QtQuick.Controls.Basic

Slider {
    id: control
    implicitWidth: 220
    implicitHeight: Theme.controlHeight
    padding: 0
    property string label
    activeFocusOnTab: true
    Accessible.name: label

    background: Rectangle {
        x: control.leftPadding
        y: control.topPadding + control.availableHeight / 2 - height / 2
        width: control.availableWidth
        height: 4
        radius: 2
        color: Theme.raised2
        border.color: Theme.controlEdge

        Rectangle {
            width: control.visualPosition * parent.width
            height: parent.height
            radius: 2
            color: Theme.accent
        }
    }
    handle: Rectangle {
        x: control.leftPadding + control.visualPosition * (control.availableWidth - width)
        y: control.topPadding + control.availableHeight / 2 - height / 2
        width: 20
        height: 20
        radius: 10
        color: Theme.ink
        scale: control.pressed ? 1.12 : 1
        Behavior on scale { NumberAnimation { duration: 100 } }
        FocusRing { visible: control.visualFocus; radius: parent.radius }
    }
    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
