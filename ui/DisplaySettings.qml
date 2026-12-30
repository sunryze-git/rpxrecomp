import QtQuick
import Cafe.Ui

Column {
    readonly property bool inWindow: preview.shared
    readonly property var scalingDetails: [
        "Keeps hard pixel edges. Can look uneven at some sizes.",
        "Blends nearby pixels",
        "Keeps pixel edges crisp at any size",
        "Smoother than Bilinear, with slightly sharper detail",
        "AMD FSR 1 upscales and sharpens. Shrinking uses Bilinear."
    ]
    width: parent ? parent.width : 0

    SettingGroup { text: "Window"; topPadding: Theme.s2 }
    SwitchRow {
        key: "fullscreen"
        title: "Fullscreen"
        detail: "Press F11 to toggle fullscreen"
    }

    SettingGroup { text: "GamePad screen" }
    ChoiceRow {
        key: "gamepad"
        title: "Placement"
        detail: GameOptionList.note("gamepad").trim()
        accessibleName: "GamePad screen placement"
        model: ["Main window", "Hidden", "Separate window"]
    }
    ScreenPreview { id: preview }
    ChoiceRow {
        key: "arrangement"
        title: "Layout"
        detail: inWindow ? "Automatic picks the layout with the largest picture" : "Select Main window to change this"
        enabled: inWindow
        accessibleName: "Screen layout"
        model: ["Automatic", "Side by side", "Stacked"]
    }
    SwitchRow {
        key: "swapScreens"
        title: "GamePad first"
        detail: inWindow ? "Show the GamePad to the left of the TV or above it" : "Select Main window to change this"
        enabled: inWindow
    }
    SliderRow {
        key: "gamepadSize"
        title: "GamePad size"
        detail: inWindow ? "100% matches the width of the TV screen" : "Select Main window to change this"
        enabled: inWindow
        from: 0.4
    }

    SettingGroup { text: "Picture" }
    ChoiceRow {
        key: "scaling"
        title: "Scaling"
        detail: scalingDetails[Preferences.values.scaling]
        accessibleName: "Picture scaling"
        model: ["Nearest", "Bilinear", "Sharp bilinear", "Bicubic", "FSR"]
    }
    ChoiceRow {
        key: "antialiasing"
        title: "Anti-aliasing"
        detail: "FXAA smooths jagged edges before the picture is scaled"
        model: ["Off", "FXAA"]
    }
    SliderRow {
        key: "sharpening"
        title: "Sharpening"
        detail: "AMD CAS brings out detail after scaling"
        format: v => v > 0 ? Math.round(v * 100) + "%" : "Off"
        stepped: true
    }
    SliderRow {
        key: "brightness"
        title: "Brightness"
        from: 0.5
        to: 1.5
        stepped: true
    }
    SliderRow {
        key: "contrast"
        title: "Contrast"
        from: 0.5
        to: 1.5
        stepped: true
    }
    SliderRow {
        key: "saturation"
        title: "Saturation"
        to: 2
        stepped: true
    }

    ResetRow { group: "display" }
}
