import QtQuick
import Cafe.Ui

// Puts a group of settings back to their defaults.
SettingRow {
    property string group
    title: "Restore defaults"
    detail: "Put these settings back as they were at the start"
    CafeButton {
        text: "Restore"
        onClicked: Preferences.reset(group)
    }
}
