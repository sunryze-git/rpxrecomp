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
    }

    Column {
        id: column
        width: Math.min(page.width - 2 * Theme.s6, 760)
        x: Math.max(Theme.s6, (page.width - width) / 2)

        Group { text: "GamePad"; topPadding: Theme.s6 }
        SettingRow {
            title: "Placement"
            detail: "Show the GamePad screen beside the TV or hide it"
            Segmented {
                model: ["In window", "Hidden"]
                currentIndex: Preferences.gamepad
                onCurrentIndexChanged: Preferences.gamepad = currentIndex
            }
        }
        SettingRow {
            title: "Layout"
            detail: "How the TV and GamePad screens share the window"
            Segmented {
                model: ["Automatic", "Side by side", "Stacked"]
                currentIndex: Preferences.arrangement
                onCurrentIndexChanged: Preferences.arrangement = currentIndex
            }
        }

        Group { text: "Audio" }
        SettingRow {
            title: "Volume"
            CafeSlider {
                value: Preferences.volume
                onMoved: Preferences.volume = value
            }
        }
        SettingRow {
            title: "Mute while the menu is open"
            CafeSwitch {
                checked: Preferences.muteWhileMenu
                onToggled: Preferences.muteWhileMenu = checked
            }
        }

        Group { text: "Appearance" }
        SettingRow {
            title: "Corners"
            detail: "How round windows, tiles and controls are"
            Segmented {
                model: ["Square", "Soft", "Round"]
                currentIndex: Preferences.corners
                onCurrentIndexChanged: Preferences.corners = currentIndex
            }
        }
        SettingRow {
            title: "Menu blur"
            detail: "How much of the game shows through the menu"
            CafeSlider {
                from: 0.3
                to: 1
                value: Preferences.blur
                onMoved: Preferences.blur = value
            }
        }
    }
}
