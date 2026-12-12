import QtQuick
import QtQuick.Controls.Basic

Switch {
    id: control
    implicitWidth: 48
    implicitHeight: 28
    padding: 0
    property string label
    activeFocusOnTab: true
    Accessible.name: label
    // click() reports the change through toggled, which toggle() does not.
    Keys.onReturnPressed: click()
    Keys.onEnterPressed: click()

    indicator: Rectangle {
        width: control.implicitWidth
        height: control.implicitHeight
        radius: height / 2
        color: control.checked ? Theme.accent : Theme.raised2
        border.color: control.checked ? "transparent" : Theme.controlEdge
        Behavior on color { ColorAnimation { duration: 140 } }

        Rectangle {
            x: control.checked ? parent.width - width - 4 : 4
            y: 4
            width: 20
            height: 20
            radius: 10
            color: control.checked ? Theme.accentInk : Theme.ink
            Behavior on x { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
        }
        FocusRing { visible: control.visualFocus; radius: parent.radius }
    }
    contentItem: Item {}
    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
