import QtQuick
import Cafe.Ui

Column {
    id: page
    property bool running: false
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0

    SettingGroup { text: "Menu"; topPadding: Theme.s2 }
    SettingRow {
        title: "Theme"
        Segmented {
            label: "Theme"
            model: Theme.names
            currentIndex: values.theme
            onActivated: index => Preferences.set("theme", index)
        }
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

    RestartRow { running: page.running }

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
        title: "Transparent menu"
        CafeSwitch {
            label: "Transparent menu"
            checked: values.transparentMenu
            onToggled: Preferences.set("transparentMenu", checked)
        }
    }
    SettingRow {
        title: "Menu blur"
        enabled: values.transparentMenu
        ValueSlider {
            label: "Menu blur"
            from: 0.3
            value: values.blur
            onMoved: value => Preferences.set("blur", value)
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
