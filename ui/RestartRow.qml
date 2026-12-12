import QtQuick
import Cafe.Ui

// Offers a restart while a setting read only at start waits for one.
SettingRow {
    id: row
    property bool running: false
    visible: Preferences.restartNeeded
    title: "Restart to apply"
    detail: running ? "Stop the current title before restarting"
          : NandStore.busy ? "Wait for the NAND task to finish"
          : "Cafe will reopen in the library"
    CafeButton {
        text: "Restart now"
        primary: true
        enabled: !row.running && !NandStore.busy
        onClicked: Preferences.restart()
    }
}
