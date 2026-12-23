import QtQuick
import Cafe.Ui

// A button that shows a key and takes the next one pressed as its replacement. Escape cancels.
CafeButton {
    id: control
    property string target
    readonly property int key: Preferences.values["bind." + target]
    property bool listening: false
    property bool reserved: false

    implicitWidth: 160
    text: listening ? (reserved ? "Reserved key" : "Press a key") : Preferences.keyName(key)
    Accessible.description: listening ? "Press Escape to cancel" : "Change key binding"
    onClicked: {
        if (listening) return
        reserved = false
        // First, as it ends another button's listening.
        catcher.forceActiveFocus()
        listening = true
    }
    onListeningChanged: Preferences.capturing = listening
    Component.onDestruction: if (listening) Preferences.capturing = false

    // The button itself turns Return and Enter into clicks, so while listening the focus sits on this item.
    Item {
        id: catcher
        onActiveFocusChanged: if (!activeFocus) control.listening = false
        Keys.onPressed: event => {
            event.accepted = true
            if (event.isAutoRepeat) return
            const modifiers = [Qt.Key_Shift, Qt.Key_Control, Qt.Key_Alt, Qt.Key_Meta, Qt.Key_AltGr, Qt.Key_unknown]
            if (modifiers.includes(event.key)) return
            // The controller's B arrives as Back, which cancels like Escape.
            const cancel = event.key === Qt.Key_Escape || event.key === Qt.Key_Back
            if (!cancel && !Preferences.bind(control.target, event.key, event.nativeScanCode)) {
                control.reserved = true
                return
            }
            control.forceActiveFocus()
        }
    }
}
