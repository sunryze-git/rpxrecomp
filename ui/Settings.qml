import QtQuick
import QtQuick.Controls.Basic

Flickable {
    id: page
    contentHeight: column.height + Theme.s6 * 2
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: CafeScrollBar {}

    component Group: Text {
        color: Theme.ink
        font.pixelSize: Theme.tTitle
        font.weight: Font.DemiBold
        topPadding: Theme.s6
        bottomPadding: Theme.s2
    }

    Column {
        id: column
        width: Math.min(page.width - 2 * Theme.s6, 760)
        x: Math.max(Theme.s6, (page.width - width) / 2)

        Group { text: "Graphics"; topPadding: Theme.s6 }
        SettingRow {
            title: "Resolution scale"
            detail: "Render at a multiple of the console's resolution"
            Segmented { model: ["1x", "2x", "3x"]; currentIndex: 1 }
        }
        SettingRow {
            title: "Vertical sync"
            detail: "Wait for the display to refresh before showing a frame"
            CafeSwitch { checked: true }
        }
        SettingRow {
            title: "Shader cache"
            detail: "Keep compiled shaders on disk to avoid stutter"
            CafeSwitch { checked: true }
        }

        Group { text: "GamePad" }
        SettingRow {
            title: "Placement"
            detail: "Show the GamePad screen in the main window or in its own"
            Segmented { model: ["In window", "Separate window", "Hidden"]; currentIndex: 0 }
        }
        SettingRow {
            title: "Layout"
            detail: "How the TV and GamePad screens share the window"
            Segmented { model: ["Side by side", "Stacked", "Inset"]; currentIndex: 0 }
        }

        Group { text: "Audio" }
        SettingRow {
            title: "Volume"
            CafeSlider { value: 0.7 }
        }
        SettingRow {
            title: "Mute while the menu is open"
            CafeSwitch { checked: false }
        }

        Group { text: "Appearance" }
        SettingRow {
            title: "Corners"
            detail: "How round windows, tiles and controls are"
            Segmented {
                model: ["Square", "Soft", "Round"]
                currentIndex: Theme.corners
                onCurrentIndexChanged: Theme.corners = currentIndex
            }
        }
        SettingRow {
            title: "Menu blur"
            detail: "How much of the game shows through the menu"
            CafeSlider {
                from: 0.3
                to: 1
                value: Theme.glassBlur
                onMoved: Theme.glassBlur = value
            }
        }
    }
}
