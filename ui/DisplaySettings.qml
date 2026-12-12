import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    readonly property bool inWindow: values.gamepad === 0
    width: parent ? parent.width : 0

    SettingGroup { text: "Window"; topPadding: Theme.s2 }
    SettingRow {
        title: "Fullscreen"
        detail: "Press F11 to toggle fullscreen"
        CafeSwitch {
            label: "Fullscreen"
            checked: values.fullscreen
            onToggled: Preferences.set("fullscreen", checked)
        }
    }

    SettingGroup { text: "GamePad screen" }
    SettingRow {
        title: "Placement"
        Segmented {
            label: "GamePad screen placement"
            model: ["Main window", "Hidden", "Separate window"]
            currentIndex: values.gamepad
            onActivated: index => Preferences.set("gamepad", index)
        }
    }
    ScreenPreview {}
    SettingRow {
        title: "Layout"
        detail: inWindow ? "Automatic picks the layout with the largest picture" : "Select Main window to change this"
        enabled: inWindow
        Segmented {
            label: "Screen layout"
            model: ["Automatic", "Side by side", "Stacked"]
            currentIndex: values.arrangement
            onActivated: index => Preferences.set("arrangement", index)
        }
    }
    SettingRow {
        title: "GamePad first"
        detail: inWindow ? "Show the GamePad to the left of the TV or above it" : "Select Main window to change this"
        enabled: inWindow
        CafeSwitch {
            label: "GamePad first"
            checked: values.swapScreens
            onToggled: Preferences.set("swapScreens", checked)
        }
    }
    SettingRow {
        title: "GamePad size"
        detail: inWindow ? "100% matches the width of the TV screen" : "Select Main window to change this"
        enabled: inWindow
        ValueSlider {
            label: "GamePad size"
            from: 0.4
            value: values.gamepadSize
            onMoved: value => Preferences.set("gamepadSize", value)
        }
    }

    SettingGroup { text: "Picture" }
    SettingRow {
        title: "Scaling"
        detail: "Smooth blends nearby pixels. Sharp keeps pixel edges crisp."
        Segmented {
            label: "Picture scaling"
            model: ["Smooth", "Sharp"]
            currentIndex: values.sharp ? 1 : 0
            onActivated: index => Preferences.set("sharp", index === 1)
        }
    }

    ResetRow { group: "display" }
}
