import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// The virtual NAND, its saves, and the console dump the titles are built from. Commands that touch the
// NAND wait while a title runs, and one command runs at a time.
Item {
    id: page
    property bool running: false
    property bool confirming: false
    function endReset() {
        confirming = false
        resetButton.forceActiveFocus(Qt.TabFocusReason)
    }
    readonly property bool locked: running || NandStore.busy
    readonly property bool setupIncomplete: !NandStore.complete

    Keys.onPressed: event => {
        if (page.confirming && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.endReset()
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

    // The Shell.
    required property var host
    property alias pageHeader: header
    // Past the running game's Stop.
    function focusFirst() {
        const next = rows.contentItem.nextItemInFocusChain(true)
        next?.forceActiveFocus(Qt.TabFocusReason)
        return !!next
    }

    PageHeader { id: header; text: "Storage"; shell: page.host }
    ScrollPage {
        id: rows
        y: header.height
        width: parent.width
        height: parent.height - y

        Notice {
            text: page.running ? "Stop the game to " + (page.setupIncomplete ? "finish setup and " : "") + "change storage." : ""
        }
        SettingGroup {
            visible: page.setupIncomplete && !page.running
            text: guide.title
            topPadding: 0
        }
        SetupGuide {
            id: guide
            visible: page.setupIncomplete && !page.running
            onOpenLogs: page.host.openLogs()
        }

        SettingGroup { text: "Console storage"; topPadding: page.setupIncomplete && !page.running ? Theme.s5 : 0 }
        SettingRow {
            title: "Location"
            detail: NandStore.path
            CafeButton {
                text: "Show in files"
                Accessible.name: "Show in files, console storage"
                enabled: NandStore.exists
                onClicked: NandStore.showInFiles()
            }
        }
        SettingRow {
            // The status shows creating and verifying, and how that went until the storage is repaired.
            readonly property bool working: ["verify", "init"].includes(NandStore.job)
            readonly property string job: working ? NandStore.job
                                        : NandStore.lastJob === "verify" && NandStore.exists
                                          || NandStore.lastJob === "init" && NandStore.succeeded === NandStore.exists
                                        ? NandStore.lastJob : ""
            title: "Status"
            detail: NandStore.exists && !NandStore.complete && !working ? "Incomplete. Missing: " + NandStore.nandProblem + "."
                  : page.running && NandStore.exists ? "In use by the running game"
                  : job && !page.running ? page.detail(job, "")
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
            title: "Outdated build"
            detail: "Needs compiling again: " + NandStore.staleName
            CafeButton {
                readonly property string game: NandStore.staleId
                text: game ? "Rebuild game" : "Rebuild system"
                enabled: !page.running && page.host.canPrepare && (game ? !NandStore.importBlocked : !NandStore.buildBlocked)
                onClicked: game ? NandStore.rebuildTitle(game, NandStore.staleName) : NandStore.build()
            }
        }
        SettingRow {
            title: "System software"
            detail: NandStore.titles + (NandStore.titles === 1 ? " system app" : " system apps") + " copied from your dump"
        }
        SettingRow {
            visible: NandStore.exists || NandStore.lastJob === "reset"
            title: "Reset"
            detail: page.confirming ? "Start with empty storage? Your games, saves and settings move to a dated backup folder."
                  : NandStore.exists && NandStore.missingTools ? NandStore.missingTools + "."
                  : page.detail("reset", "Keep the current storage as a backup and start again from your dump")
            Row {
                spacing: Theme.s2
                CafeButton {
                    visible: page.confirming
                    text: "Back up and reset"
                    danger: true
                    enabled: resetButton.enabled
                    onClicked: {
                        page.endReset()
                        NandStore.reset()
                    }
                }
                // It takes the place and the focus of the button that asked, so that pressing twice changes nothing.
                CafeButton {
                    id: keepButton
                    visible: page.confirming
                    width: Math.max(implicitWidth, resetButton.implicitWidth)
                    text: "Cancel"
                    onClicked: page.endReset()
                }
                CafeButton {
                    id: resetButton
                    visible: !page.confirming
                    text: "Reset…"
                    danger: true
                    enabled: !page.locked && NandStore.exists && NandStore.missingTools.length === 0
                    onClicked: {
                        page.confirming = true
                        keepButton.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
            }
        }
        Text {
            visible: !NandStore.exists && NandStore.missingTools.length > 0
            width: parent.width
            topPadding: Theme.s4
            text: "Creating is unavailable: " + NandStore.missingTools + "."
            color: Theme.muted
            font.pixelSize: Theme.tBody
            wrapMode: Text.WordWrap
        }

        SettingGroup { text: "Games" }
        SettingRow {
            title: "Add a game"
            detail: page.detail("import", NandStore.importBlocked
                    || "Choose a decrypted game, update or DLC dump (code, content and meta), or drop its folder on the window")
            Row {
                spacing: Theme.s2
                CafeButton {
                    visible: NandStore.job === "import" && NandStore.progressHidden
                    text: "Show progress"
                    onClicked: NandStore.showProgress()
                }
                CafeButton {
                    text: "Add game…"
                    enabled: !page.running && page.host.canPrepare && !NandStore.importBlocked
                    onClicked: chooser.open()
                }
            }
        }
        FolderDialog {
            id: chooser
            title: "Choose a decrypted game dump"
            currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
            onAccepted: NandStore.importTitle(selectedFolder.toString())
        }

        SettingGroup { text: "Saves" }
        SettingRow {
            title: "Back up saves"
            detail: page.detail(NandStore.backupId ? "none" : "backup", "Copy every game's saves into a dated archive")
            CafeButton {
                text: "Back up"
                enabled: !page.locked
                onClicked: NandStore.backupSaves()
            }
        }
        SettingRow {
            title: "Backups"
            detail: NandStore.backups
            CafeButton {
                text: "Show in files"
                Accessible.name: "Show in files, backups"
                onClicked: NandStore.showBackups()
            }
        }

        SettingGroup { text: "Console dump" }
        SettingRow {
            title: "Dump folder"
            detail: [NandStore.dumpStatus, NandStore.hasDump || NandStore.dumpWrong ? NandStore.dumps : ""].filter(text => text).join("\n")
            Row {
                spacing: Theme.s2
                CafeButton {
                    text: "Choose…"
                    Accessible.name: "Choose dump folder"
                    enabled: !page.locked
                    onClicked: dumpChooser.open()
                }
                CafeButton {
                    text: "Show in files"
                    Accessible.name: "Show in files, dump folder"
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
            title: "Firmware"
            detail: [NandStore.firmwareStatus, NandStore.firmwareCopyDiffers ? "Cafe still keeps its copy of another firmware." : "",
                     NandStore.hasFirmware || NandStore.firmwareWrong ? NandStore.firmware : ""].filter(text => text).join("\n")
            CafeButton {
                text: "Replace copy"
                visible: NandStore.firmwareCopyDiffers
                enabled: !page.locked
                onClicked: NandStore.replaceFirmwareCopy()
            }
            CafeButton {
                text: "Choose…"
                Accessible.name: "Choose firmware"
                enabled: !page.locked
                onClicked: fwChooser.open()
            }
        }
        FolderDialog {
            id: dumpChooser
            title: "Choose your Wii U console dump folder"
            currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
            onAccepted: NandStore.setDumpPath(selectedFolder.toString())
        }
        FileDialog {
            id: fwChooser
            title: "Choose the decrypted firmware body"
            currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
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
            title: "HOME Menu and system apps"
            detail: page.detail("build", (NandStore.systemTotal > 0 ? NandStore.systemBuilt + " of " + NandStore.systemTotal + " built. " : "")
                    + (NandStore.systemUnavailable ? "Missing programs: " + NandStore.systemUnavailable + ". " : "")
                    + (NandStore.buildBlocked ? NandStore.buildBlocked + "." : "Games run without them, and HOME opens Cafe's menu. This takes a while."))
            Row {
                spacing: Theme.s2
                CafeButton {
                    visible: NandStore.job === "build" && NandStore.progressHidden
                    text: "Show progress"
                    onClicked: NandStore.showProgress()
                }
                CafeButton {
                    readonly property bool queued: NandStore.tasks.some(task => task.kind === "build" && !task.active)
                    text: queued ? "Queued" : NandStore.job === "build" ? "Cancel" : NandStore.systemBuilt === 0 ? "Build"
                        : NandStore.systemBuilt < NandStore.systemTotal ? "Resume" : "Rebuild"
                    enabled: NandStore.job === "build" || (!queued && !page.running && page.host.canPrepare && !NandStore.buildBlocked)
                    onClicked: NandStore.job === "build" ? NandStore.cancel() : NandStore.build()
                }
            }
        }
    }
}
