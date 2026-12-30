import QtQuick
import Cafe.Ui

Column {
    id: page
    property bool running: false
    width: parent ? parent.width : 0

    SettingGroup { text: "Volume"; topPadding: Theme.s2 }
    SliderRow {
        key: "volume"
        title: "Master volume"
    }
    SliderRow {
        key: "volumeTv"
        title: "TV volume"
    }
    SliderRow {
        key: "volumeGamepad"
        title: "GamePad volume"
    }

    SettingGroup { text: "Muting" }
    SwitchRow {
        key: "muteAll"
        title: "Mute all audio"
    }
    SwitchRow {
        key: "muteWhileMenu"
        title: "Mute while the menu is open"
    }
    SwitchRow {
        key: "muteInBackground"
        title: "Mute in the background"
        detail: "Mute when all Cafe windows lose focus"
    }

    SettingGroup { text: "Output" }
    ChoiceRow {
        key: "audioLatency"
        title: "Latency"
        detail: "Lower is more responsive but can crackle on a slow device"
        model: ["Low", "Normal", "High"]
    }
    ChoiceRow {
        key: "resampler"
        title: "Resampling"
        detail: "How voices without an explicit AX type are interpolated. Console uses the Wii U four-tap filter."
        model: ["Console", "Linear", "Cubic"]
    }
    ChoiceRow {
        key: "routing"
        title: "Play audio on"
        detail: "Hear the TV, the GamePad or both mixed together"
        model: ["Both", "TV", "GamePad"]
    }
    SettingRow {
        title: "Output device"
        detail: "Part of the device's name, as listed in the log. Empty uses the system default. Applies the next time a game starts."
        CafeTextField {
            width: 260
            Accessible.name: "Output device"
            placeholderText: "System default"
            text: Preferences.values.outputDevice
            onTextEdited: Preferences.set("outputDevice", text)
            // Show the start of a long name, not the end.
            onActiveFocusChanged: if (!activeFocus) cursorPosition = 0
            Component.onCompleted: cursorPosition = 0
        }
    }
    RestartRow { running: page.running }

    ResetRow { group: "audio" }
}
