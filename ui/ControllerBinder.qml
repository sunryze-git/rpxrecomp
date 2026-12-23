import QtQuick
import Cafe.Ui

// Shows the controller's button in a slot and takes the next one pressed. Escape, or waiting, keeps the old one.
CafeButton {
    id: control
    property string slot
    readonly property bool listening: Controllers.listening === slot
    readonly property string bound: Controllers.bindings[slot] ?? ""

    implicitWidth: 150
    text: listening ? "Press a button" : bound || "Not set"
    subtle: !bound && !listening
    chosen: listening
    Accessible.description: listening ? "Press Escape to cancel" : "Change button binding"
    onClicked: listening ? Controllers.cancel() : Controllers.listen(slot)
    onListeningChanged: Preferences.capturing = listening
    onActiveFocusChanged: if (!activeFocus && listening) Controllers.cancel()
    Component.onDestruction: if (listening) Preferences.capturing = false
    // Nothing else reads the keyboard meanwhile.
    Keys.priority: Keys.BeforeItem
    Keys.onPressed: event => {
        if (!listening) return
        event.accepted = true
        if (event.key === Qt.Key_Escape || event.key === Qt.Key_Back) Controllers.cancel()
    }
}
