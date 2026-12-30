import QtQuick
import Cafe.Ui

// A setting that is an amount.
SettingRow {
    id: row
    required property string key
    property alias from: slider.from
    property alias to: slider.to
    property alias format: slider.format
    // Whole steps of 5%, so that 100% is exactly neutral and costs no pass.
    property bool stepped: false
    ValueSlider {
        id: slider
        label: row.title
        value: GameOptionList.values[row.key]
        onMoved: value => Preferences.set(row.key, row.stepped ? Math.round(value * 20) / 20 : value)
    }
}
