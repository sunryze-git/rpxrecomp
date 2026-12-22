import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0

    SettingRow {
        title: "Mode"
        Segmented {
            label: "Mode"
            model: ["Light", "Dark"]
            currentIndex: values.mode
            onActivated: index => Preferences.set("mode", index)
        }
    }
    SettingRow {
        title: "Accent color"
        AccentPicker {}
    }
    SettingRow {
        title: "Corners"
        Segmented {
            label: "Corners"
            model: ["Square", "Soft", "Round"]
            currentIndex: values.corners
            onActivated: index => Preferences.set("corners", index)
        }
    }

    SettingGroup { text: "In game" }
    SettingRow {
        title: "Pause while the menu is open"
        CafeSwitch {
            label: "Pause while the menu is open"
            checked: values.pauseWhileMenu
            onToggled: Preferences.set("pauseWhileMenu", checked)
        }
    }
    SettingRow {
        title: "Show the menu hint at launch"
        CafeSwitch {
            label: "Show the menu hint at launch"
            checked: values.showMenuHint
            onToggled: Preferences.set("showMenuHint", checked)
        }
    }

    ResetRow { group: "appearance" }
}
