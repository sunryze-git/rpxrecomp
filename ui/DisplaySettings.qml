import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    readonly property bool inWindow: values.gamepad === 0
    width: parent ? parent.width : 0

    SettingGroup { text: "Window"; topPadding: Theme.s2 }
    SettingRow {
        title: "Fullscreen"
        detail: "Also on F11"
        CafeSwitch {
            label: "Fullscreen"
            checked: values.fullscreen
            onToggled: Preferences.set("fullscreen", checked)
        }
    }

    SettingGroup { text: "GamePad screen" }
    SettingRow {
        title: "Placement"
        detail: "Beside the TV, in its own window, or hidden"
        Segmented {
            label: "GamePad placement"
            model: ["In window", "Hidden", "Separate window"]
            currentIndex: values.gamepad
            onActivated: index => Preferences.set("gamepad", index)
        }
    }
    ScreenPreview {}
    SettingRow {
        title: "Layout"
        detail: inWindow ? "How the TV and GamePad screens share the window" : "Applies while the GamePad is in the window"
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
        detail: inWindow ? "Put the GamePad on the left, or on top when stacked" : "Applies while the GamePad is in the window"
        enabled: inWindow
        CafeSwitch {
            label: "GamePad first"
            checked: values.swapScreens
            onToggled: Preferences.set("swapScreens", checked)
        }
    }
    SettingRow {
        title: "GamePad size"
        detail: inWindow ? "How large the GamePad is next to the TV" : "Applies while the GamePad is in the window"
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
        detail: "Smooth blends pixels when the picture is resized. Sharp keeps their hard edges."
        Segmented {
            label: "Scaling"
            model: ["Smooth", "Sharp"]
            currentIndex: values.sharp ? 1 : 0
            onActivated: index => Preferences.set("sharp", index === 1)
        }
    }

    ResetRow { group: "display" }
}
