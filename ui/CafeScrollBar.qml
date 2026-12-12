import QtQuick
import QtQuick.Controls.Basic

ScrollBar {
    id: control
    implicitWidth: 4 + rightPadding
    policy: size < 1 ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
    // The view scrolls with the keyboard or controller: the thumb marks the focus.
    property bool focused: false
    minimumSize: 0.08
    // Keeps the thumb off the panel's rounded bottom corners.
    topPadding: Theme.s2
    bottomPadding: Theme.rPanel
    rightPadding: Theme.s2

    contentItem: Rectangle {
        implicitWidth: 4
        radius: 2
        color: control.focused ? Theme.accent : Theme.muted
        opacity: control.focused || control.pressed ? 0.9 : control.hovered ? 0.75 : 0.55
        Behavior on opacity { NumberAnimation { duration: 120 } }
    }
    background: Item {}
}
