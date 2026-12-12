import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

Column {
    id: page
    property bool running: false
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

    SettingGroup { text: "Output" }
    SettingRow {
        title: "Latency"
        detail: "Lower is more responsive but can crackle on a slow device"
        Segmented {
            label: "Latency"
            model: ["Low", "Normal", "High"]
            currentIndex: values.audioLatency
            onActivated: index => Preferences.set("audioLatency", index)
        }
    }
    SettingRow {
        title: "Resampling"
        detail: "How sounds played at a different rate are interpolated. Cubic costs a little more CPU."
        Segmented {
            label: "Resampling"
            model: ["Linear", "Cubic"]
            currentIndex: values.resampler
            onActivated: index => Preferences.set("resampler", index)
        }
    }
    SettingRow {
        title: "Play audio on"
        detail: "Hear the TV, the GamePad or both mixed together"
        Segmented {
            label: "Play audio on"
            model: ["Both", "TV", "GamePad"]
            currentIndex: values.routing
            onActivated: index => Preferences.set("routing", index)
        }
    }
    SettingRow {
        title: "Output device"
        detail: "Part of the device's name, as listed in the log. Empty uses the system default."
        TextField {
            width: 260
            height: Theme.controlHeight
            Accessible.name: "Output device"
            placeholderText: "System default"
            color: Theme.ink
            placeholderTextColor: Theme.muted
            font.pixelSize: Theme.tBody
            background: Rectangle {
                color: Theme.raised2
                radius: Theme.rSmall
                border.color: parent.activeFocus ? Theme.accent : Theme.controlEdge
            }
            text: values.outputDevice
            onTextEdited: Preferences.set("outputDevice", text)
            // Show the start of a long name, not the end.
            onActiveFocusChanged: if (!activeFocus) cursorPosition = 0
            Component.onCompleted: cursorPosition = 0
        }
    }
    RestartRow { running: page.running }

    ResetRow { group: "audio" }
}
