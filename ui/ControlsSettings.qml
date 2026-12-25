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

    readonly property var controllerButtons: buttons.concat([["stickl", "Left stick click"], ["stickr", "Right stick click"]])
    readonly property var pad: Controllers.current
    readonly property var tuning: Controllers.settings

    Component.onCompleted: Controllers.watching = true
    Component.onDestruction: Controllers.watching = false

    component Note: Text {
        width: parent.width
        bottomPadding: Theme.s2
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "Controller"; topPadding: Theme.s2 }
    Note {
        // A keyboard or another device may report a joystick too, so one that is not set up does not count.
        visible: !Controllers.list.some(pad => pad.ready)
        text: "No controller is connected. Connect one with USB or Bluetooth."
    }
    SettingRow {
        visible: Controllers.index >= 0
        title: page.pad.ready ? "Connected controller" : "Unknown device"
        detail: !page.pad.ready ? "Not set up"
              : page.pad.battery >= 0 ? "Battery " + page.pad.battery + "%" + (page.pad.charging ? ", charging" : "")
              : "Ready"
        Picker {
            label: "Connected controller"
            model: Controllers.list.map(pad => pad.name)
            currentIndex: Controllers.index
            onActivated: index => Controllers.index = index
        }
    }
    SettingRow {
        visible: Controllers.index >= 0 && (!page.pad.ready || page.pad.own)
        title: "Controller layout"
        detail: page.pad.ready ? "You set up this controller's buttons and sticks"
                               : "If this is a controller, set up its buttons and sticks. Otherwise leave it as it is."
        CafeButton {
            text: page.pad.ready ? "Set up again" : "Set up"
            onClicked: Controllers.beginSetup()
        }
    }
    ControllerSetup {}

    Column {
        visible: page.pad.ready ?? false
        width: parent.width

        ControllerPreview { buttons: page.controllerButtons }
        SettingRow {
            title: "Stick dead zone"
            detail: "Ignore small movements near the center of each stick"
            ValueSlider {
                label: "Stick dead zone"
                to: 0.5
                step: 0.01
                value: page.tuning.deadzone ?? 0
                onMoved: value => Controllers.set("deadzone", value)
            }
        }
        SettingRow {
            title: "Trigger threshold"
            detail: "How far you need to pull a trigger to register a press"
            ValueSlider {
                label: "Trigger threshold"
                from: 0.1
                to: 0.9
                value: page.tuning.trigger ?? 0.5
                onMoved: value => Controllers.set("trigger", value)
            }
        }
        SettingRow {
            title: "Swap sticks"
            detail: "Swap left and right stick movement and clicks in games"
            CafeSwitch {
                label: "Swap sticks"
                checked: page.tuning.swapSticks ?? false
                onToggled: Controllers.set("swapSticks", checked)
            }
        }
        SettingRow {
            title: "Invert left stick Y-axis"
            CafeSwitch {
                label: "Invert left stick Y-axis"
                checked: page.tuning.invertLeftY ?? false
                onToggled: Controllers.set("invertLeftY", checked)
            }
        }
        SettingRow {
            title: "Invert right stick Y-axis"
            CafeSwitch {
                label: "Invert right stick Y-axis"
                checked: page.tuning.invertRightY ?? false
                onToggled: Controllers.set("invertRightY", checked)
            }
        }
        SettingRow {
            visible: page.pad.rumble ?? false
            title: "Vibration strength"
            Row {
                spacing: Theme.s3
                CafeButton { text: "Test"; Accessible.name: "Test vibration"; onClicked: Controllers.testRumble() }
                ValueSlider {
                    anchors.verticalCenter: parent.verticalCenter
                    label: "Vibration strength"
                    value: page.tuning.rumble ?? 1
                    onMoved: value => Controllers.set("rumble", value)
                }
            }
        }

        SettingGroup { text: "Controller buttons" }
        Note {
            text: "Each GamePad button can have two buttons on your controller. Select one, then press the new button. If it is in use, the two swap. Press the same button again to clear it, or wait to cancel. The menu always uses the standard buttons."
        }
        SettingRow {
            title: "Face buttons"
            detail: page.tuning.faces ? "Use the GamePad layout (A on the right, B at the bottom)"
                                      : "Match the letters on your controller"
            Segmented {
                label: "Face buttons"
                model: ["By letter", "By position"]
                currentIndex: page.tuning.faces ?? 0
                onActivated: index => Controllers.set("faces", index)
            }
        }
        Repeater {
            model: page.controllerButtons
            delegate: SettingRow {
                id: line
                required property var modelData
                compact: true
                title: modelData[1]
                Row {
                    spacing: Theme.s2
                    ControllerBinder { slot: line.modelData[0]; Accessible.name: line.title + ", " + text }
                    ControllerBinder { slot: line.modelData[0] + "2"; Accessible.name: line.title + ", second button, " + text }
                }
            }
        }
        SettingRow {
            title: "Restore controller defaults"
            detail: "For every " + (page.pad.name ?? "controller")
            CafeButton {
                text: "Restore"
                Accessible.name: "Restore controller defaults"
                onClicked: Controllers.reset()
            }
        }
    }

    SettingGroup { text: "Motion and mouse" }
    SettingRow {
        title: "Motion input"
        detail: ["Use the sensors of the controller you used last, otherwise hold the right mouse button and drag",
                 "Hold the right mouse button and drag to tilt the GamePad",
                 "Use the right stick to tilt the GamePad instead of moving the stick in games",
                 "Keep the GamePad upright and still"][values.motion] + "." + GameOptionList.note("motion")
        Segmented {
            label: "Motion input"
            model: ["Auto", "Mouse", "Stick", "Off"]
            currentIndex: values.motion
            onActivated: index => Preferences.set("motion", index)
        }
    }
    SettingRow {
        title: "Mouse as stylus"
        detail: "Click or drag on the GamePad screen for touch input"
        CafeSwitch {
            label: "Mouse as stylus"
            checked: values.stylus
            onToggled: Preferences.set("stylus", checked)
        }
    }
    ResetRow { group: "controls" }

    SettingGroup { text: "Keyboard" }
    Text {
        width: parent.width
        bottomPadding: Theme.s2
        text: "Select a button and press a key. If the key is in use, the two bindings swap. Press Esc or B to cancel. The sticks need a controller."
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
