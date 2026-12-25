import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    readonly property bool inWindow: preview.shared
    readonly property var scalingDetails: [
        "Keeps hard pixel edges. Can look uneven at some sizes.",
        "Blends nearby pixels",
        "Keeps pixel edges crisp at any size",
        "Smoother than Bilinear, with slightly sharper detail",
        "AMD FSR 1 upscales and sharpens. Shrinking uses Bilinear."
    ]
    width: parent ? parent.width : 0

    // Whole steps of 5%, so 100% is exactly neutral and costs no pass.
    function stepped(value) { return Math.round(value * 20) / 20 }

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
        detail: GameOptionList.note("gamepad").trim()
        Segmented {
            label: "GamePad screen placement"
            model: ["Main window", "Hidden", "Separate window"]
            currentIndex: values.gamepad
            onActivated: index => Preferences.set("gamepad", index)
        }
    }
    ScreenPreview { id: preview }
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
    SettingRow {
        title: "Anti-aliasing"
        detail: "FXAA smooths jagged edges before the picture is scaled"
        Segmented {
            label: "Anti-aliasing"
            model: ["Off", "FXAA"]
            currentIndex: values.antialiasing
            onActivated: index => Preferences.set("antialiasing", index)
        }
    }
    SettingRow {
        title: "Sharpening"
        detail: "AMD CAS brings out detail after scaling"
        ValueSlider {
            label: "Sharpening"
            value: values.sharpening
            format: v => v > 0 ? Math.round(v * 100) + "%" : "Off"
            onMoved: value => Preferences.set("sharpening", stepped(value))
        }
    }
    SettingRow {
        title: "Brightness"
        ValueSlider {
            label: "Brightness"
            from: 0.5
            to: 1.5
            value: values.brightness
            onMoved: value => Preferences.set("brightness", stepped(value))
        }
    }
    SettingRow {
        title: "Contrast"
        ValueSlider {
            label: "Contrast"
            from: 0.5
            to: 1.5
            value: values.contrast
            onMoved: value => Preferences.set("contrast", stepped(value))
        }
    }
    SettingRow {
        title: "Saturation"
        ValueSlider {
            label: "Saturation"
            to: 2
            value: values.saturation
            onMoved: value => Preferences.set("saturation", stepped(value))
        }
    }

    ResetRow { group: "display" }
}
