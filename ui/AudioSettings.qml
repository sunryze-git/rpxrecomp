import QtQuick
import Cafe.Ui

Column {
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0

    SettingGroup { text: "Volume"; topPadding: Theme.s2 }
    SettingRow {
        title: "Master volume"
        ValueSlider {
            label: "Master volume"
            value: values.volume
            onMoved: value => Preferences.set("volume", value)
        }
    }
    SettingRow {
        title: "TV"
        detail: "The sound meant for the TV"
        ValueSlider {
            label: "TV volume"
            value: values.volumeTv
            onMoved: value => Preferences.set("volumeTv", value)
        }
    }
    SettingRow {
        title: "GamePad"
        detail: "The sound meant for the GamePad's speakers"
        ValueSlider {
            label: "GamePad volume"
            value: values.volumeGamepad
            onMoved: value => Preferences.set("volumeGamepad", value)
        }
    }

    SettingGroup { text: "Muting" }
    SettingRow {
        title: "Mute while the menu is open"
        CafeSwitch {
            label: "Mute while the menu is open"
            checked: values.muteWhileMenu
            onToggled: Preferences.set("muteWhileMenu", checked)
        }
    }
    SettingRow {
        title: "Mute in the background"
        detail: "Silence the game while no Cafe window has the focus"
        CafeSwitch {
            label: "Mute in the background"
            checked: values.muteInBackground
            onToggled: Preferences.set("muteInBackground", checked)
        }
    }

    ResetRow { group: "audio" }
}
