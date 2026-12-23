import QtQuick
import Cafe.Ui

// What the console's system software and games read from the settings files in the console storage.
Column {
    id: page
    property bool running: false
    readonly property var values: ConsoleStore.values
    readonly property bool editable: !running && ConsoleStore.exists
    width: parent ? parent.width : 0
    Component.onCompleted: ConsoleStore.refresh()
    onRunningChanged: ConsoleStore.refresh()

    Connections {
        target: NandStore
        function onChanged() { ConsoleStore.refresh() }
    }

    Item {
        visible: ConsoleStore.problem.length > 0
        width: parent.width
        implicitHeight: visible ? problemCard.implicitHeight + Theme.s3 : 0
        Rectangle {
            id: problemCard
            y: Theme.s3
            width: parent.width
            implicitHeight: problemText.implicitHeight + Theme.s3 * 2
            radius: Theme.rSmall
            color: Theme.dangerSoft
            border.color: Theme.dangerBorder
            Accessible.role: Accessible.AlertMessage
            Accessible.name: ConsoleStore.problem
            Text {
                id: problemText
                anchors.left: parent.left
                anchors.leftMargin: Theme.s4
                anchors.right: parent.right
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                text: ConsoleStore.problem
                color: Theme.danger
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
        }
    }

    Text {
        width: parent.width
        topPadding: Theme.s2
        bottomPadding: Theme.s2
        text: !ConsoleStore.exists ? "Create the console storage on the Storage page to change these settings."
            : page.running ? "Stop the running game to change these settings."
            : "Games read these settings when they start. Each file is copied to the backups folder before it changes."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "System"; topPadding: Theme.s3 }
    SettingRow {
        title: "Language"
        detail: "The language of the Wii U Menu and of games that support it"
        enabled: page.editable
        Picker {
            label: "Language"
            model: ConsoleStore.languages
            currentIndex: ConsoleStore.languageCodes.indexOf(values.language)
            placeholder: "Code " + values.language
            onActivated: index => ConsoleStore.set("language", ConsoleStore.languageCodes[index])
        }
    }
    SettingRow {
        title: "Country"
        detail: "Cafe presents a North American console, so it offers the countries of the Americas"
        enabled: page.editable
        Picker {
            label: "Country"
            model: ConsoleStore.countries
            currentIndex: ConsoleStore.countryCodes.indexOf(values.country)
            placeholder: "Code " + values.country
            onActivated: index => ConsoleStore.set("country", ConsoleStore.countryCodes[index])
        }
    }
    SettingRow {
        title: "Run initial setup"
        detail: "Start the Wii U Menu with System Settings' first-time setup"
        enabled: page.editable
        CafeSwitch {
            label: "Run initial setup"
            checked: !values.setupDone
            onToggled: {
                ConsoleStore.set("setupDone", checked ? 0 : 1)
                checked = Qt.binding(() => !values.setupDone)
            }
        }
    }
    SettingRow {
        title: "Parental controls"
        detail: values.parental ? "On. Turning them off here keeps the PIN."
              : "Off. Set them up in System Settings on the Wii U Menu."
        CafeSwitch {
            label: "Parental controls"
            enabled: page.editable && values.parental
            opacity: enabled ? 1 : 0.5
            checked: values.parental
            onToggled: {
                if (!checked) ConsoleStore.set("parental", 0)
                checked = Qt.binding(() => values.parental)
            }
        }
    }

    SettingGroup { text: "GamePad" }
    SettingRow {
        title: "Rumble"
        detail: "The setting games read. Cafe does not rumble your controller."
        enabled: page.editable
        CafeSwitch {
            label: "Rumble"
            checked: values.rumble
            onToggled: {
                ConsoleStore.set("rumble", checked ? 1 : 0)
                checked = Qt.binding(() => values.rumble)
            }
        }
    }
    SettingRow {
        title: "Connection"
        detail: "Paired, and the only GamePad"
        Text { text: "Connected"; color: Theme.muted; font.pixelSize: Theme.tBody }
    }
    SettingRow {
        title: "TV remote"
        detail: "The GamePad cannot control a TV here"
        Text { text: "Not set up"; color: Theme.muted; font.pixelSize: Theme.tBody }
    }
    SettingRow {
        title: "Microphone"
        detail: "Records silence"
        Text { text: "Present"; color: Theme.muted; font.pixelSize: Theme.tBody }
    }
}
