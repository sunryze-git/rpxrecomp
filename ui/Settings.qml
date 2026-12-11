import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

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
        Accessible.role: Accessible.Heading
    }

    Column {
        id: column
        width: Math.min(page.width - 2 * Theme.s6, 760)
        x: Math.max(Theme.s6, (page.width - width) / 2)

        Group { text: "GamePad"; topPadding: Theme.s6 }
        SettingRow {
            title: "Placement"
            detail: "Show the GamePad screen beside the TV, in a window of its own, or hide it"
            Segmented {
                label: "GamePad placement"
                model: ["In window", "Hidden", "Separate window"]
                currentIndex: Preferences.gamepad
                onCurrentIndexChanged: Preferences.gamepad = currentIndex
            }
        }
        SettingRow {
            title: "Layout"
            detail: enabled ? "How the TV and GamePad screens share the window" : "Applies while the GamePad is in the window"
            enabled: Preferences.gamepad === 0
            Segmented {
                label: "Screen layout"
                model: ["Automatic", "Side by side", "Stacked"]
                currentIndex: Preferences.arrangement
                onCurrentIndexChanged: Preferences.arrangement = currentIndex
            }
        }

        Group { text: "Audio" }
        SettingRow {
            title: "Volume"
            CafeSlider {
                label: "Volume"
                value: Preferences.volume
                onMoved: Preferences.volume = value
            }
        }
        SettingRow {
            title: "Mute while the menu is open"
            CafeSwitch {
                label: "Mute while the menu is open"
                checked: Preferences.muteWhileMenu
                onToggled: Preferences.muteWhileMenu = checked
            }
        }

        Group { text: "Appearance" }
        SettingRow {
            title: "Theme"
            detail: "The colors of the menu"
            Segmented {
                label: "Theme"
                model: Theme.names
                currentIndex: Preferences.theme
                onCurrentIndexChanged: Preferences.theme = currentIndex
            }
        }
        SettingRow {
            title: "Corners"
            detail: "How round windows, tiles and controls are"
            Segmented {
                label: "Corners"
                model: ["Square", "Soft", "Round"]
                currentIndex: Preferences.corners
                onCurrentIndexChanged: Preferences.corners = currentIndex
            }
        }
        SettingRow {
            title: "Menu blur"
            detail: "How much of the game shows through the menu"
            CafeSlider {
                label: "Menu blur"
                from: 0.3
                to: 1
                value: Preferences.blur
                onMoved: Preferences.blur = value
            }
        }
    }
}
