import QtQuick
import Cafe.Ui

// A setting that is one of a few names, kept as the name's index.
SettingRow {
    id: row
    required property string key
    // What a screen reader calls the choices, where the title alone does not say enough.
    property string accessibleName: title
    property alias model: choices.model
    Segmented {
        id: choices
        label: row.accessibleName
        currentIndex: GameOptionList.values[row.key]
        onActivated: index => Preferences.set(row.key, index)
    }
}
