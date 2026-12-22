import QtQuick
import QtQuick.Controls.Basic

Switch {
    id: control
    implicitWidth: 40
    implicitHeight: 32
    padding: 0
    property string label
    activeFocusOnTab: true
    Accessible.name: label
    // click() reports the change through toggled, which toggle() does not.
    Keys.onReturnPressed: click()
    Keys.onEnterPressed: click()

    opacity: enabled ? 1 : 0.6

    // Smaller than what takes the click.
    indicator: Rectangle {
        x: 2
        y: 6
        width: 36
        height: 20
        radius: height / 2
        color: control.checked ? Theme.accent : Theme.controlEdge
        Behavior on color { ColorAnimation { duration: 140 } }

        Rectangle {
            x: control.checked ? parent.width - width - 3 : 3
            y: 3
            width: 14
            height: 14
            radius: 7
            color: control.checked ? Theme.accentInk : Theme.inkOn(Theme.controlEdge)
            Behavior on x { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
        }
        FocusRing { visible: control.activeFocus }
    }
    contentItem: Item {}
    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
