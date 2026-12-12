import QtQuick
import Cafe.Ui

// The GamePad's own window: its screen over black. Touching it is the stylus.
Rectangle {
    color: "black"
    GuestView {
        anchors.fill: parent
        screens: GuestView.Gamepad
        focus: true
    }
}
