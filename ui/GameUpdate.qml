import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// The installed version of a game, and its newest update from Nintendo's server.
SettingRow {
    id: row
    property string titleId
    property string name
    // Nothing can be installed now.
    property bool locked: false

    readonly property var found: NandStore.updates[titleId] ?? ({})
    readonly property int version: {
        void [NandStore.busy, NandStore.updates]
        return NandStore.titleVersion(titleId)
    }
    readonly property bool newer: found.state === "known" && found.version > version
    readonly property bool own: NandStore.updateId === titleId
    readonly property bool working: own && NandStore.job === "import"
    readonly property bool queued: NandStore.tasks.some(task => task.kind === "update" && task.titleId === titleId && !task.active)
    readonly property bool failed: own && NandStore.lastJob === "import" && !NandStore.busy && !NandStore.succeeded

    title: "Update"
    detail: {
        if (working) return NandStore.progressDetail + (NandStore.progressIndeterminate ? "…" : ", " + NandStore.progressPercent + "%")
        const installed = "Version " + version + " installed"
        if (queued) return installed + ". The update waits in Tasks."
        const parts = failed ? [NandStore.result] : []
        if (newer) parts.push(installed + ", " + found.version + " available. " + (NandStore.hasKeys
                ? "Downloads " + found.size + ", then compiles the game again."
                : "The download needs the file otp.bin from your Wii U. Cafe only reads it."))
        else if (found.state === "known") parts.push(installed + ", which is the newest.")
        else if (found.state === "none") parts.push(installed + ". Nintendo's server has no update for this game.")
        else if (found.state === "checking") parts.push("Checking…")
        else parts.push(found.error ? found.error + "." : installed)
        return parts.join("\n")
    }
    Row {
        spacing: Theme.s2
        CafeButton {
            visible: row.working
            text: "Cancel"
            Accessible.description: "Update " + row.name
            enabled: !NandStore.canceling
            onClicked: NandStore.cancel()
        }
        // It keeps the focus while it changes.
        CafeButton {
            text: row.working ? "Show progress" : row.queued ? "Queued" : !row.newer ? "Check for update"
                : NandStore.hasKeys ? "Update" : "Choose otp.bin…"
            primary: row.newer && !row.working && !row.queued
            enabled: row.working || (!row.queued && NandStore.canVerify && (!row.newer || !row.locked))
            onClicked: {
                if (row.working) NandStore.showProgress()
                else if (!row.newer) NandStore.checkUpdate(row.titleId)
                else if (NandStore.hasKeys) NandStore.updateTitle(row.titleId, row.name)
                else keysChooser.open()
            }
        }
        FileDialog {
            id: keysChooser
            title: "Choose the otp.bin of your Wii U"
            currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
            nameFilters: ["OTP dump (*.bin)", "All files (*)"]
            onAccepted: NandStore.setKeysPath(selectedFile.toString())
        }
    }
}
