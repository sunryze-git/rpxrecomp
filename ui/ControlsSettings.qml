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
        title: "Stick dead zone"
        detail: "How far a stick moves before the game feels it"
        ValueSlider {
            label: "Stick dead zone"
            to: 0.5
            value: values.deadzone
            onMoved: value => Preferences.set("deadzone", value)
        }
    }
    StickPreview {}
    SettingRow {
        title: "Trigger press point"
        detail: "How far ZL and ZR are pulled to count. Lower presses sooner."
        ValueSlider {
            label: "Trigger press point"
            from: 0.1
            to: 0.9
            value: values.trigger
            onMoved: value => Preferences.set("trigger", value)
        }
    }
    SettingRow {
        title: "Face buttons"
        detail: values.faces === 0 ? "A is the button marked A, as on your controller"
                                   : "A is the right-hand button, as on the GamePad"
        Segmented {
            label: "Face buttons"
            model: ["By letter", "By position"]
            currentIndex: values.faces
            onActivated: index => Preferences.set("faces", index)
        }
    }
    SettingRow {
        title: "Swap sticks"
        detail: "Each stick does what the other one does"
        CafeSwitch {
            label: "Swap sticks"
            checked: values.swapSticks
            onToggled: Preferences.set("swapSticks", checked)
        }
    }
    SettingRow {
        title: "Invert left stick"
        detail: "Up moves down and down moves up"
        CafeSwitch {
            label: "Invert left stick"
            checked: values.invertLeftY
            onToggled: Preferences.set("invertLeftY", checked)
        }
    }
    SettingRow {
        title: "Invert right stick"
        detail: "Up moves down and down moves up"
        CafeSwitch {
            label: "Invert right stick"
            checked: values.invertRightY
            onToggled: Preferences.set("invertRightY", checked)
        }
    }
    ResetRow { group: "controls" }

    SettingGroup { text: "Mouse" }
    SettingRow {
        title: "Mouse as stylus"
        detail: "Click the GamePad screen to touch it"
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
        text: "Choose a button, then press the key you want. Escape cancels. A key already in use swaps places."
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
            KeyBinder { target: modelData[0] }
        }
    }
    ResetRow { group: "keyboard" }
}
