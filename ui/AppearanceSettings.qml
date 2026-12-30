import QtQuick
import Cafe.Ui

Column {
    width: parent ? parent.width : 0

    ChoiceRow {
        key: "mode"
        title: "Mode"
        model: ["Light", "Dark"]
    }
    SettingRow {
        title: "Accent color"
        AccentPicker {}
    }
    ChoiceRow {
        key: "corners"
        title: "Corners"
        model: ["Square", "Soft", "Round"]
    }

    SettingGroup { text: "In game" }
    SwitchRow {
        key: "pauseWhileMenu"
        title: "Pause while the menu is open"
    }
    SwitchRow {
        key: "showMenuHint"
        title: "Show the menu hint at launch"
    }

    ResetRow { group: "appearance" }
}
