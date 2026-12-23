import QtQuick
import Cafe.Ui

// Offers a restart while a setting read only at start waits for one.
SettingRow {
    id: row
    property bool running: false
    visible: Preferences.restartNeeded
    title: "Restart to apply"
    detail: running ? "Stop the running game before restarting"
          : NandStore.busy ? "Wait for the running task to finish"
          : "Cafe will reopen here"
    CafeButton {
        text: "Restart now"
        primary: true
        enabled: !row.running && !NandStore.busy
        onClicked: Preferences.restart()
    }
}
