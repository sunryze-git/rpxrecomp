import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// The virtual NAND: what is in it, its saves and its upkeep. The files that it came from have a page below this one.
// Commands that touch the NAND wait while a title runs, and one command runs at a time.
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
    // The page below this one: files or network, or empty for this one.
    property string view
    function go(to) {
        const from = page.view
        page.view = to
        if (to === "network") consoleFiles.focusNetwork()
        else if (from === "network" && to) consoleFiles.focusTickets()
        else if (to) crumb.button.forceActiveFocus(Qt.TabFocusReason)
        else filesButton.forceActiveFocus(Qt.TabFocusReason)
    }
    function goBack() { page.go(page.view === "network" ? "files" : "") }
    // Without a complete storage, the guide has all of that.
    onSetupIncompleteChanged: if (setupIncomplete) view = ""

    Keys.onPressed: event => {
        if (page.confirming && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.endReset()
            event.accepted = true
        } else if (page.view && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.goBack()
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

    // Which games a check in their settings found an update for.
    readonly property string updates: {
        const known = NandStore.updates
        const ids = Object.keys(known).filter(id => known[id].state === "known" && known[id].version > NandStore.titleVersion(id))
        return ids.length === 0 ? "" : ids.length > 1 ? ". " + ids.length + " have updates."
             : ". " + (page.host.lookUp(ids[0]).name || "One") + " has an update."
    }

    // The Shell.
    required property var host
    property alias pageHeader: header
    // Past the running game's Stop.
    function focusFirst() {
        const next = (page.view ? below : rows).contentItem.nextItemInFocusChain(true)
        next?.forceActiveFocus(Qt.TabFocusReason)
        return !!next
    }

    PageHeader {
        id: header
        text: page.view ? "" : "Storage"
        shell: page.host
        Breadcrumb {
            id: crumb
            parent: header.line
            visible: !!page.view
            gutter: header.gutter
            from: page.view === "network" ? "Console files" : "Storage"
            text: page.view === "network" ? "Copy from your Wii U" : "Console files"
            onBack: page.goBack()
        }
    }
    ScrollPage {
        id: below
        visible: !!page.view
        y: header.height
        width: parent.width
        height: parent.height - y

        Notice { text: page.running ? "Stop the game to change storage." : "" }
        ConsoleFiles {
            id: consoleFiles
            locked: page.locked
            network: page.view === "network"
            onOpenNetwork: page.go("network")
            onCloseNetwork: page.go("files")
        }
    }
    ScrollPage {
        id: rows
        visible: !page.view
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

        // Until there is a storage, setting it up is all there is to do.
        Column {
            visible: NandStore.exists
            width: parent.width
            topPadding: page.setupIncomplete && !page.running ? Theme.s5 : 0

            SettingRow {
                title: "System software"
                detail: page.setupIncomplete ? "Incomplete. Missing: " + NandStore.nandProblem + "." : NandStore.systemDetail
                CafeButton {
                    id: filesButton
                    visible: !page.setupIncomplete
                    text: "Console files…"
                    onClicked: page.go("files")
                }
            }
            SettingRow {
                title: "Games"
                detail: page.detail("import", NandStore.importBlocked
                        || (NandStore.games === 0 ? "Choose a decrypted game folder from your Wii U, or drop it on the window"
                            : NandStore.games + (NandStore.games === 1 ? " game" : " games") + page.updates))
                Row {
                    spacing: Theme.s2
                    CafeButton {
                        text: "Open Library"
                        quiet: true
                        onClicked: page.host.open(page.host.libraryPage)
                    }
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
            SettingRow {
                title: "Saves"
                detail: page.detail(NandStore.backupId ? "none" : "backup", NandStore.lastBackup ? "Last backup " + NandStore.lastBackup : "Not backed up yet")
                Row {
                    spacing: Theme.s2
                    CafeButton {
                        text: "Show backups"
                        quiet: true
                        onClicked: NandStore.showBackups()
                    }
                    CafeButton {
                        text: "Back up"
                        enabled: !page.locked
                        onClicked: NandStore.backupSaves()
                    }
                }
            }
            SettingRow {
                title: "Location"
                detail: NandStore.path
                CafeButton {
                    text: "Show in files"
                    Accessible.name: "Show in files, console storage"
                    onClicked: NandStore.showInFiles()
                }
            }

            SettingGroup { text: "Maintenance" }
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
            SettingRow {
                title: "Check for damage"
                detail: page.detail("verify", "Compares the installed files with their checksums")
                CafeButton {
                    text: "Verify"
                    enabled: !page.locked && NandStore.canVerify
                    onClicked: NandStore.verify()
                }
            }
            SettingRow {
                title: "Reset"
                detail: page.confirming ? "Start with empty storage? Your games, saves and settings move to a dated backup folder."
                      : NandStore.missingTools ? NandStore.missingTools + (NandStore.canVerify ? " under Console files." : ".")
                      : page.detail("reset", "Start again with empty storage. Games, saves and settings move to a backup folder.")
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
                        enabled: !page.locked && NandStore.missingTools.length === 0
                        onClicked: {
                            page.confirming = true
                            keepButton.forceActiveFocus(Qt.TabFocusReason)
                        }
                    }
                }
            }
        }
        FolderDialog {
            id: chooser
            title: "Choose a decrypted game dump"
            currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
            onAccepted: NandStore.importTitle(selectedFolder.toString())
        }
    }
}
