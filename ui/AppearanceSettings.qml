import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0

    SettingGroup { text: "Menu"; topPadding: Theme.s2 }
    SettingRow {
        title: "Theme"
        detail: "The colors of the menu"
        Segmented {
            label: "Theme"
            model: Theme.names
            currentIndex: values.theme
            onActivated: index => Preferences.set("theme", index)
        }
    }
    SettingRow {
        title: "Corners"
        detail: "How round windows, tiles and controls are"
        Segmented {
            label: "Corners"
            model: ["Square", "Soft", "Round"]
            currentIndex: values.corners
            onActivated: index => Preferences.set("corners", index)
        }
    }
    SettingRow {
        title: "Menu blur"
        detail: "How much of the game shows through the menu"
        ValueSlider {
            label: "Menu blur"
            from: 0.3
            value: values.blur
            onMoved: value => Preferences.set("blur", value)
        }
    }

    ResetRow { group: "appearance" }
}
