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
        title: "TV volume"
        ValueSlider {
            label: "TV volume"
            value: values.volumeTv
            onMoved: value => Preferences.set("volumeTv", value)
        }
    }
    SettingRow {
        title: "GamePad volume"
        ValueSlider {
            label: "GamePad volume"
            value: values.volumeGamepad
            onMoved: value => Preferences.set("volumeGamepad", value)
        }
    }

    SettingGroup { text: "Muting" }
    SettingRow {
        title: "Mute all audio"
        CafeSwitch {
            label: "Mute all audio"
            checked: values.muteAll
            onToggled: Preferences.set("muteAll", checked)
        }
    }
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
        detail: "Mute when all Cafe windows lose focus"
        CafeSwitch {
            label: "Mute in the background"
            checked: values.muteInBackground
            onToggled: Preferences.set("muteInBackground", checked)
        }
    }

    ResetRow { group: "audio" }
}
