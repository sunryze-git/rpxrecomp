import QtQuick
import Cafe.Ui

// Puts a group of settings back to their defaults.
SettingRow {
    id: row
    property string group
    title: ({
        display: "Restore display defaults",
        graphics: "Restore graphics defaults",
        audio: "Restore audio defaults",
        controls: "Restore controller and mouse defaults",
        keyboard: "Restore default key bindings",
        appearance: "Restore appearance defaults",
        engine: "Restore rendering defaults",
        debug: "Restore debug defaults"
    })[group] ?? "Restore defaults"
    CafeButton {
        text: "Restore"
        Accessible.name: row.title
        onClicked: Preferences.reset(group)
    }
}
