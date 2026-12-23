import QtQuick
import Cafe.Ui

// The GamePad's own window: its screen over black. Touching it is the stylus.
Rectangle {
    id: pad
    color: "black"
    // The menu is in the main window. It takes the keyboard from this one, which gets it back when play goes on.
    readonly property bool menuOpen: Preferences.menuOpen
    readonly property bool active: Window.active
    property bool interrupted: false
    onActiveChanged: interrupted = !active && menuOpen
    onMenuOpenChanged: if (!menuOpen) Qt.callLater(comeBack)
    function comeBack() {
        if (interrupted && Window.window.visible) Window.window.requestActivate()
        interrupted = false
    }
    GuestView {
        anchors.fill: parent
        screens: GuestView.Gamepad
        focus: !pad.menuOpen
    }
}
