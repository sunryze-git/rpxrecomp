import QtQuick
import Cafe.Ui

// A setting that is on or off.
SettingRow {
    id: row
    required property string key
    function focusSwitch() { toggle.forceActiveFocus() }
    CafeSwitch {
        id: toggle
        label: row.title
        checked: GameOptionList.values[row.key]
        onToggled: Preferences.set(row.key, checked)
    }
}
