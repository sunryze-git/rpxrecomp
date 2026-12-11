import QtQuick
import QtQuick.Controls.Basic

ScrollBar {
    id: control
    implicitWidth: 10
    policy: size < 1 ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
    minimumSize: 0.08
    // Keeps the thumb off the panel's rounded bottom corners.
    topPadding: Theme.s2
    bottomPadding: Theme.rPanel
    rightPadding: Theme.s2

    contentItem: Rectangle {
        implicitWidth: 4
        radius: 2
        color: Theme.muted
        opacity: control.pressed ? 0.7 : control.hovered ? 0.5 : 0.3
        Behavior on opacity { NumberAnimation { duration: 120 } }
    }
    background: Item {}
}
