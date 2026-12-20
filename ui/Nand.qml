import QtQuick
import QtQuick.Dialogs
import Cafe.Ui

// The virtual NAND, its saves, and the console dump the titles are built from. Commands that touch the
// NAND wait while a title runs, and one command runs at a time.
ScrollPage {
    id: page
    property bool running: false
    property bool confirming: false
    readonly property bool locked: running || NandStore.busy
    readonly property bool setupIncomplete: !NandStore.exists || NandStore.built === 0
    maxWidth: 760

    Keys.onPressed: event => {
        if (page.confirming && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.confirming = false
            event.accepted = true
        }
    }

    Component.onCompleted: if (!page.setupIncomplete && !NandStore.busy) NandStore.recheck()

    // A row's detail: the step or outcome of its command, else what the row is for.
    function detail(job, idle) {
        if (NandStore.job === job) return (NandStore.step || "Working") + "…"
        if (NandStore.lastJob === job && NandStore.result.length > 0) return NandStore.result
        return idle
    }

    SettingGroup {
        visible: page.setupIncomplete
        text: "First-time setup"
        topPadding: Theme.s4
    }
    SetupGuide {
        visible: page.setupIncomplete
        running: page.running
        showHeading: false
    }

    SettingGroup { text: "Virtual NAND"; topPadding: page.setupIncomplete ? Theme.s5 : Theme.s4 }
    SettingRow {
        title: "Location"
        detail: NandStore.path
        CafeButton { text: "Show in files"; onClicked: NandStore.showInFiles() }
    }
    SettingRow {
        // The status shows creating and verifying.
        readonly property string job: ["verify", "init"].includes(NandStore.job) ? NandStore.job
                                    : ["verify", "init"].includes(NandStore.lastJob) ? NandStore.lastJob : ""
        title: "Status"
        detail: page.running ? "In use by the running title" : job ? page.detail(job, "")
              : NandStore.exists ? "Ready" : "Not created yet"
        // One button for both, so that the focus stays when creating ends.
        CafeButton {
            text: NandStore.exists ? "Verify" : "Create"
            primary: !NandStore.exists
            enabled: !page.locked && (NandStore.exists ? NandStore.canVerify : NandStore.missingTools.length === 0)
            onClicked: NandStore.exists ? NandStore.verify() : NandStore.initialize()
        }
    }
    SettingRow {
        visible: NandStore.staleBundle.length > 0
        title: "Outdated bundle"
        detail: NandStore.staleBundle
        CafeButton {
            readonly property string game: (NandStore.staleBundle.match(/\/(00050000[0-9a-fA-F]{8})\//) || [])[1] || ""
            text: game ? "Rebuild game" : "Rebuild system"
            enabled: !page.locked && (game ? !NandStore.importBlocked : !NandStore.buildBlocked)
            onClicked: game ? NandStore.rebuildTitle(game, "") : NandStore.build()
        }
    }
    SettingRow {
        title: "Titles"
        detail: NandStore.titles + " installed in the NAND, " + NandStore.built + " built to run"
    }
    SettingRow {
        visible: NandStore.exists || NandStore.lastJob === "reset"
        title: "Reset"
        detail: page.confirming ? "Keep the current NAND as a dated backup and create a fresh one?"
              : page.detail("reset", "Keep the current NAND as a backup and start again from your dump")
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
                enabled: !page.locked && NandStore.exists && NandStore.missingTools.length === 0
                onClicked: {
                    if (!page.confirming) { page.confirming = true; return }
                    page.confirming = false
                    NandStore.reset()
                }
            }
        }
    }
    Text {
        visible: NandStore.missingTools.length > 0
        width: parent.width
        topPadding: Theme.s4
        text: "Creating and resetting are unavailable: " + NandStore.missingTools + "."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "Games" }
    SettingRow {
        id: importRow
        readonly property bool restart: NandStore.lastJob === "import" && NandStore.succeeded && NandStore.staleBuild && !NandStore.busy
        title: "Add a game"
        detail: page.detail("import", NandStore.importBlocked
                || "Choose a decrypted game, update or DLC dump (code, content and meta), or drop its folder on the window")
        Row {
            spacing: Theme.s2
            CafeButton {
                visible: importRow.restart
                text: "Restart"
                primary: true
                onClicked: Preferences.restart()
            }
            CafeButton {
                visible: NandStore.job === "import" && NandStore.progressHidden
                text: "Show progress"
                onClicked: NandStore.showProgress()
            }
            CafeButton {
                text: NandStore.job === "import" ? "Cancel" : "Add game…"
                enabled: NandStore.job === "import" || (!page.locked && NandStore.importBlocked.length === 0)
                onClicked: NandStore.job === "import" ? NandStore.cancel() : chooser.open()
            }
        }
    }
    FolderDialog {
        id: chooser
        title: "Choose a decrypted game dump"
        onAccepted: NandStore.importTitle(selectedFolder.toString())
    }

    SettingGroup { text: "Saves" }
    SettingRow {
        title: "Back up saves"
        detail: page.detail("backup", "Copy every title's saves into a dated archive")
        CafeButton {
            text: "Back up"
            enabled: !page.locked
            onClicked: NandStore.backupSaves()
        }
    }
    SettingRow {
        title: "Backups"
        detail: NandStore.backups
        CafeButton { text: "Show in files"; onClicked: NandStore.showBackups() }
    }

    SettingGroup { text: "Console dump" }
    SettingRow {
        title: "Dump folder"
        detail: NandStore.hasDump ? NandStore.dumps : "Not found at " + NandStore.dumps
        Row {
            spacing: Theme.s2
            CafeButton {
                text: "Choose…"
                enabled: !page.locked
                onClicked: dumpChooser.open()
            }
            CafeButton {
                text: "Show in files"
                quiet: true
                enabled: !page.locked
                onClicked: NandStore.showDumps()
            }
            CafeButton {
                text: "Recheck"
                quiet: true
                enabled: !page.locked
                onClicked: NandStore.recheck()
            }
        }
    }
    SettingRow {
        title: "Firmware body"
        detail: NandStore.hasFirmware ? NandStore.firmware : "Not found at " + NandStore.firmware
        CafeButton {
            text: "Choose…"
            enabled: !page.locked
            onClicked: fwChooser.open()
        }
    }
    FolderDialog {
        id: dumpChooser
        title: "Choose your Wii U console dump folder"
        onAccepted: NandStore.setDumpPath(selectedFolder.toString())
    }
    FileDialog {
        id: fwChooser
        title: "Choose decrypted fw-body.bin"
        nameFilters: ["Firmware body (fw-body.bin *.bin)", "All files (*)"]
        onAccepted: NandStore.setFirmwarePath(selectedFile.toString())
    }
    SettingRow {
        title: "Console address"
        detail: "Leave empty to find the console on your network"
        enabled: NandStore.pullBlocked.length === 0
        CafeTextField {
            width: 210
            Accessible.name: "Console address"
            placeholderText: "Automatic"
            text: Preferences.values.consoleAddress
            onTextEdited: Preferences.set("consoleAddress", text)
        }
    }
    SettingRow {
        title: "Pull from console"
        detail: page.detail("pull", NandStore.pullBlocked || "Copy the system files from a Wii U running the console agent")
        CafeButton {
            text: NandStore.job === "pull" ? "Cancel" : "Pull"
            enabled: NandStore.job === "pull" || (!page.locked && NandStore.pullBlocked.length === 0)
            onClicked: NandStore.job === "pull" ? NandStore.cancel() : NandStore.pull(Preferences.values.consoleAddress)
        }
    }
    SettingRow {
        id: buildRow
        readonly property bool restart: NandStore.restartNeeded && !NandStore.busy
        title: "Build titles"
        detail: page.detail("build", NandStore.buildBlocked || "Recompile the system titles from the dump. This takes a while.")
        Row {
            spacing: Theme.s2
            CafeButton {
                visible: NandStore.job === "build" && NandStore.progressHidden
                text: "Show progress"
                onClicked: NandStore.showProgress()
            }
            CafeButton {
                text: NandStore.job === "build" ? "Cancel" : buildRow.restart ? "Restart" : "Build"
                primary: buildRow.restart
                enabled: NandStore.job === "build" || (!page.locked && (buildRow.restart || NandStore.buildBlocked.length === 0))
                onClicked: {
                    if (NandStore.job === "build") NandStore.cancel()
                    else if (buildRow.restart) Preferences.restart()
                    else NandStore.build()
                }
            }
        }
    }
}
