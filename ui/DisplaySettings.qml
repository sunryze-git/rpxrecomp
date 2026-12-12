import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    readonly property bool inWindow: values.gamepad === 0
    readonly property var scalingDetails: [
        "Keeps hard pixel edges. Pixels can look uneven between whole multiples.",
        "Blends nearby pixels.",
        "Keeps pixel edges crisp at any size.",
        "Smoother than Bilinear, with slightly sharper detail.",
        "AMD FSR 1 upscales and sharpens. A shrinking picture uses Bilinear."
    ]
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
        detail: scalingDetails[values.scaling]
        Segmented {
            label: "Picture scaling"
            model: ["Nearest", "Bilinear", "Sharp bilinear", "Bicubic", "FSR"]
            currentIndex: values.scaling
            onActivated: index => Preferences.set("scaling", index)
        }
    }

    ResetRow { group: "display" }
}
