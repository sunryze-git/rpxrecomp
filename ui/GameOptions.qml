import QtQuick
import Cafe.Ui

// The settings that one game can have for itself. The first choice of each follows the shared Settings.
Column {
    id: page
    property string titleId
    property bool isRunning: false
    // The button that had the focus has nothing left to do.
    signal shared
    readonly property var own: Preferences.games[titleId] ?? ({})
    readonly property int ownCount: Object.keys(own).length
    width: parent ? parent.width : 0

    component Option: SettingRow {
        id: row
        required property var modelData
        readonly property var value: page.own[modelData.key]
        // None for a value that the settings file has and the list does not.
        readonly property int index: value === undefined ? 0 : modelData.values.indexOf(value) + 1 || -1
        readonly property string common: GameOptionList.choice(modelData, Preferences.values[modelData.key])
        readonly property var names: ["Shared"].concat(modelData.choices)
        function choose(index) {
            if (index === 0) Preferences.shareFor(page.titleId, modelData.key)
            else Preferences.setFor(page.titleId, modelData.key, modelData.values[index - 1])
        }
        title: modelData.title
        detail: [value === undefined ? common + ", from Settings." : "Only for this game. Settings has " + common + ".",
                 modelData.hint,
                 modelData.atStart && page.isRunning ? "Applies the next time this game starts." : ""].filter(part => part).join(" ")
        Segmented {
            visible: row.names.length <= 3
            label: row.title
            model: visible ? row.names : []
            currentIndex: row.index
            onActivated: index => row.choose(index)
        }
        Picker {
            visible: row.names.length > 3
            width: visible ? 180 : 0
            label: row.title
            model: row.names
            currentIndex: row.index
            onActivated: index => row.choose(index)
        }
    }

    Text {
        width: parent.width
        topPadding: Theme.s4
        text: "Shared follows Settings. Any other choice is only for this game."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
    }
    SettingGroup { text: "Graphics"; topPadding: Theme.s4 }
    Repeater {
        model: GameOptionList.graphics
        delegate: Option {}
    }
    SettingGroup { text: "GamePad" }
    Repeater {
        model: GameOptionList.gamepad
        delegate: Option {}
    }
    SettingRow {
        title: "Follow Settings again"
        detail: page.ownCount === 0 ? "Every option of this game is shared"
              : page.ownCount === 1 ? "1 option is only for this game" : page.ownCount + " options are only for this game"
        CafeButton {
            text: "Share all"
            enabled: page.ownCount > 0
            onClicked: {
                Preferences.shareFor(page.titleId)
                page.shared()
            }
        }
    }
}
