import QtQuick
import Cafe.Ui

Column {
    id: page
    readonly property var values: Preferences.values
    readonly property var buttons: [
        ["a", "A"], ["b", "B"], ["x", "X"], ["y", "Y"],
        ["up", "Up"], ["down", "Down"], ["left", "Left"], ["right", "Right"],
        ["l", "L"], ["r", "R"], ["zl", "ZL"], ["zr", "ZR"],
        ["plus", "Plus"], ["minus", "Minus"], ["home", "HOME"]
    ]
    width: parent ? parent.width : 0

    SettingGroup { text: "Controller"; topPadding: Theme.s2 }
    SettingRow {
        id: physical
        visible: Qt.platform.os === "linux"
        property int connection: 0
        title: "Physical Wii U GamePad"
        property int mode: Number(values.barista)
        detail: mode === 2
            ? ["Cafe runs the paired GamePad's radio on a dedicated Wi-Fi adapter",
               "Starting the GamePad radio. Approve the system prompt, then turn on the GamePad.",
               "Radio ready. Turn on the paired GamePad.",
               "Receiving GamePad input. Waiting for video playback.",
               "GamePad connected. Video playback is active.",
               "The GamePad radio stopped. Check the log, then turn it off and on to retry."][connection]
            : ["Pair in Barista using Screen + controller mode",
               "Waiting for Barista. Start a Screen + controller session.",
               "Connected to Barista. Waiting for GamePad input.",
               "Receiving GamePad input. Waiting for video playback.",
               "GamePad connected. Video playback is active.",
               ""][connection]
        Timer {
            interval: 500
            running: physical.visible
            triggeredOnStart: true
            repeat: true
            onTriggered: physical.connection = Preferences.gamepadStatus()
        }
        Segmented {
            label: "Physical Wii U GamePad"
            model: ["Off", "Barista", "Cafe radio"]
            currentIndex: physical.mode
            onActivated: index => Preferences.set("barista", index)
        }
    }
    SettingRow {
        title: "Stick dead zone"
        detail: "Ignore small movements near the center of each stick"
        ValueSlider {
            label: "Stick dead zone"
            to: 0.5
            value: values.deadzone
            onMoved: value => Preferences.set("deadzone", value)
        }
    }
    StickPreview {}
    SettingRow {
        title: "Trigger threshold"
        detail: "How far you need to pull ZL or ZR to register a press"
        ValueSlider {
            label: "Trigger threshold"
            from: 0.1
            to: 0.9
            value: values.trigger
            onMoved: value => Preferences.set("trigger", value)
        }
    }
    SettingRow {
        title: "Face buttons"
        detail: values.faces === 0 ? "Match the letters on your controller"
                                   : "Use the GamePad layout (A on the right, B at the bottom)"
        Segmented {
            label: "Face buttons"
            model: ["By letter", "By position"]
            currentIndex: values.faces
            onActivated: index => Preferences.set("faces", index)
        }
    }
    SettingRow {
        title: "Swap sticks"
        detail: "Swap left and right stick movement and clicks in games"
        CafeSwitch {
            label: "Swap sticks"
            checked: values.swapSticks
            onToggled: Preferences.set("swapSticks", checked)
        }
    }
    SettingRow {
        title: "Invert left stick Y-axis"
        CafeSwitch {
            label: "Invert left stick Y-axis"
            checked: values.invertLeftY
            onToggled: Preferences.set("invertLeftY", checked)
        }
    }
    SettingRow {
        title: "Invert right stick Y-axis"
        CafeSwitch {
            label: "Invert right stick Y-axis"
            checked: values.invertRightY
            onToggled: Preferences.set("invertRightY", checked)
        }
    }
    SettingRow {
        title: "Motion input"
        detail: ["Use controller sensors if available, otherwise hold the right mouse button and drag",
                 "Hold the right mouse button and drag to tilt the GamePad",
                 "Use the right stick to tilt the GamePad instead of moving the stick in games",
                 "Keep the GamePad upright and still"][values.motion]
        Segmented {
            label: "Motion input"
            model: ["Auto", "Mouse", "Stick", "Off"]
            currentIndex: values.motion
            onActivated: index => Preferences.set("motion", index)
        }
    }
    ResetRow { group: "controls" }

    SettingGroup { text: "Mouse" }
    SettingRow {
        title: "Mouse as stylus"
        detail: "Click or drag on the GamePad screen for touch input"
        CafeSwitch {
            label: "Mouse as stylus"
            checked: values.stylus
            onToggled: Preferences.set("stylus", checked)
        }
    }

    SettingGroup { text: "Keyboard" }
    Text {
        width: parent.width
        bottomPadding: Theme.s2
        text: "Select a button and press a key. If the key is in use, the two bindings swap. Press Esc or B to cancel."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }
    Repeater {
        model: page.buttons
        delegate: SettingRow {
            required property var modelData
            compact: true
            title: modelData[1]
            KeyBinder {
                target: modelData[0]
                Accessible.name: modelData[1] + ", " + text
            }
        }
    }
    ResetRow { group: "keyboard" }
}
