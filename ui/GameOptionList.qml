pragma Singleton
import QtQuick
import Cafe.Ui

// The settings that a game can have its own value for, as its Options and the shared Settings name them.
QtObject {
    // How to name the running game in a sentence, and the one that Cafe started. It can have started the other.
    property string runningName
    property string startedName

    readonly property var graphics: [
        { key: "rendererMode", title: "Renderer mode", values: [0, 1], choices: ["Accurate", "Performance"], hint: "Try Accurate if its graphics look wrong." },
        { key: "resolutionScale", title: "Internal resolution", values: [0.5, 1, 1.5, 2, 3, 4], choices: ["0.5×", "1×", "1.5×", "2×", "3×", "4×"], hint: "" },
        { key: "safeMode", title: "Compatibility mode", values: [false, true], choices: ["Off", "On"], hint: "Turn on if this game crashes or looks broken.", atStart: true },
        { key: "exactMultiplyAdd", title: "Exact multiply-add", values: [false, true], choices: ["Off", "On"], hint: "Fixes rounding errors and is much slower.", atStart: true },
        { key: "fastShaderMath", title: "Fast shader math", values: [false, true], choices: ["Off", "On"], hint: "A little faster, but can break effects.", atStart: true }
    ]
    readonly property var gamepad: [
        { key: "gamepad", title: "GamePad screen", values: [0, 1, 2], choices: ["Main window", "Hidden", "Separate window"], hint: "" },
        { key: "motion", title: "Motion input", values: [0, 1, 2, 3], choices: ["Auto", "Mouse", "Stick", "Off"], hint: "" }
    ]

    function choice(option, value) { return option.choices[option.values.indexOf(value)] ?? String(value) }
    // What a shared setting adds while the running game does not follow it, or nothing.
    function note(key) {
        const value = Preferences.runningOwn[key]
        if (value === undefined) return ""
        const option = graphics.concat(gamepad).find(option => option.key === key)
        return " " + (option.atStart ? startedName : runningName) + " has its own choice: " + choice(option, value) + "."
    }
}
