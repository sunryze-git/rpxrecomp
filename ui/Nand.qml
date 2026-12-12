import QtQuick
import Cafe.Ui

// The virtual NAND. Its commands need the NAND unlocked, so they wait while a title runs.
Item {
    id: page
    property bool running: false
    property bool confirming: false
    readonly property bool locked: running || NandStore.busy
    readonly property bool ready: NandStore.missingTools.length === 0

    Column {
        y: Theme.s5
        width: Math.min(parent.width - 2 * Theme.s6, 760)
        x: Math.max(Theme.s6, (parent.width - width) / 2)

        SettingRow {
            title: "Location"
            detail: NandStore.path
            CafeButton { text: "Show in files"; onClicked: NandStore.showInFiles() }
        }
        SettingRow {
            title: "Status"
            detail: NandStore.busy ? "Working, see Logs"
                  : page.running ? "In use by the running title"
                  : NandStore.result.length > 0 ? NandStore.result
                  : NandStore.exists ? "Ready" : "Not created yet"
            CafeButton {
                visible: NandStore.exists
                text: "Verify"
                enabled: !page.locked && NandStore.canVerify
                onClicked: NandStore.verify()
            }
            CafeButton {
                visible: !NandStore.exists
                text: "Create"
                primary: true
                enabled: !page.locked && page.ready
                onClicked: NandStore.initialize()
            }
        }
        SettingRow {
            title: "Titles"
            detail: NandStore.titles + " installed in the NAND, " + NandStore.built + " built to run"
        }
        SettingRow {
            visible: NandStore.exists
            title: "Reset"
            detail: page.confirming ? "Keep the current NAND as a .backup and create a fresh one?"
                                    : "Back up saves and settings, then start again from your dump"
            Row {
                spacing: Theme.s2
                CafeButton {
                    visible: page.confirming
                    text: "Cancel"
                    onClicked: page.confirming = false
                }
                CafeButton {
                    text: page.confirming ? "Back up and reset" : "Reset…"
                    danger: true
                    enabled: !page.locked && page.ready
                    onClicked: {
                        if (!page.confirming) { page.confirming = true; return }
                        page.confirming = false
                        NandStore.reset()
                    }
                }
            }
        }
        Text {
            visible: !page.ready
            width: parent.width
            topPadding: Theme.s4
            text: "Creating and resetting are unavailable: " + NandStore.missingTools + "."
            color: Theme.muted
            font.pixelSize: Theme.tBody
            wrapMode: Text.WordWrap
        }
    }
}
