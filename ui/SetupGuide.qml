import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// First-time setup: the two things that only the player's Wii U has, and one button for the rest. A full dump with
// decrypted firmware works too, without a download. Used on the empty Library and at the top of the Storage page
// while the NAND is missing or incomplete.
Column {
    id: guide
    property bool running: false
    signal openLogs
    readonly property bool locked: running || NandStore.busy
    // The page the player went to (setup, files or network), or empty for the one that fits what is there.
    property string page
    readonly property string view: NandStore.complete ? "game"
        : NandStore.downloadState === "running" ? "working"
        : page === "network" || NandStore.job === "pull" ? "network"
        : page === "files" || (!page && !NandStore.downloadState && NandStore.hasDump && NandStore.hasFirmware) ? "files"
        : NandStore.downloadState === "keys" || NandStore.downloadState === "missing" ? NandStore.downloadState
        : NandStore.downloadState ? "stopped"
        : NandStore.hasKeys && NandStore.hasSettings ? "review" : "cards"
    readonly property string title: view === "game" ? "Your console is ready"
        : view === "network" ? "Copy from your Wii U"
        : view === "files" && page ? "Use a full dump" : "Set up your console"
    // Resetting was asked for, and waits for another button.
    property bool confirmingReset: false
    function endReset() {
        confirmingReset = false
        resetButton.forceActiveFocus(Qt.TabFocusReason)
    }
    // A control here was used, so the focus follows the steps.
    property bool engaged: false

    width: parent ? parent.width : 0
    spacing: Theme.s4

    function go(to) {
        engaged = true
        page = to
    }
    onViewChanged: {
        confirmingReset = false
        if (engaged) Qt.callLater(focusStep)
    }
    // With one thing chosen, the other is next.
    readonly property string given: [NandStore.hasKeys, NandStore.hasSettings, NandStore.hasDump, NandStore.hasFirmware, NandStore.region].join()
    onGivenChanged: if (engaged) Qt.callLater(focusStep)
    function focusStep() {
        const buttons = [keepButton, keysCard.button, settingsCard.button, regionPicker, downloadButton, cancelButton, retryButton, resumeButton,
                         dumpRow.button, firmwareRow.button, createButton, resetButton, pullButton, gameButton, keysRow.button]
        const next = buttons.find(button => button.visible && button.enabled && button.primary)
                  ?? buttons.find(button => button.visible && button.enabled)
        if (!visible || !next) return false
        next.forceActiveFocus(Qt.TabFocusReason)
        return true
    }
    Keys.onPressed: event => {
        if (event.key !== Qt.Key_Escape && event.key !== Qt.Key_Back) return
        if (guide.confirmingReset) guide.endReset()
        else if (guide.page && NandStore.job !== "pull") guide.page = ""
        else return
        event.accepted = true
    }

    property bool wasActive: Preferences.appActive
    Component.onCompleted: if (!NandStore.busy) NandStore.recheck()
    Connections {
        target: Preferences
        function onChanged() {
            const active = Preferences.appActive
            if (active && !guide.wasActive && !NandStore.busy) NandStore.recheck()
            guide.wasActive = active
        }
    }
    Connections {
        target: NandStore
        function onFinished() { if (NandStore.lastJob === "pull" && NandStore.succeeded) guide.page = "" }
    }

    // What a running job does, or why the last one failed.
    function working(job) { return NandStore.job === job ? (NandStore.step || "Working") + "…" : "" }
    function failure(job) {
        return NandStore.lastJob === job && !NandStore.succeeded && NandStore.job !== job ? NandStore.result : ""
    }
    function chooseKeys() { engaged = true; keysChooser.open() }
    function chooseDump() { engaged = true; dumpChooser.open() }
    function startDownload() { engaged = true; NandStore.download() }
    readonly property string tickets: "Tickets for " + NandStore.ticketGames + (NandStore.ticketGames === 1 ? " game" : " games")

    component Copy: Text {
        width: parent.width
        visible: text.length > 0
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
    }

    // Whether something is there or done: ok, no, now (in progress) or wait.
    component Mark: Item {
        id: mark
        property string status
        width: 18
        height: 18
        visible: status.length > 0
        Accessible.role: Accessible.StaticText
        Accessible.name: ({ ok: "Done", no: "Failed", now: "In progress", wait: "Waiting" })[status] ?? ""
        Icon {
            anchors.centerIn: parent
            visible: mark.status !== "wait"
            name: ({ ok: "check", no: "cross", now: "progress" })[mark.status] ?? ""
            size: 16
            color: mark.status === "ok" ? Theme.good : mark.status === "no" ? Theme.danger : Theme.accentText
        }
        Rectangle {
            anchors.centerIn: parent
            visible: mark.status === "wait"
            width: 8
            height: 2
            color: Theme.muted
        }
    }

    // One of the two things to bring.
    component Slot: Rectangle {
        id: slot
        required property string title
        property string detail
        property string path
        property string problem
        property bool ready: false
        property alias button: choose
        default property alias extra: buttons.data
        signal chosen
        width: cards.wide ? (cards.width - cards.spacing) / 2 : cards.width
        implicitHeight: copy.implicitHeight + buttons.height + 2 * Theme.s4 + Theme.s3
        height: cards.wide ? Math.max(keysCard.implicitHeight, settingsCard.implicitHeight) : implicitHeight
        radius: Theme.rTile
        color: Theme.raised
        border.color: problem ? Theme.dangerBorder : Theme.hairlineStrong
        Column {
            id: copy
            x: Theme.s4
            y: Theme.s4
            width: parent.width - 2 * x
            spacing: Theme.s1
            Item {
                width: parent.width
                height: heading.implicitHeight
                Text {
                    id: heading
                    text: slot.title
                    color: Theme.ink
                    font.pixelSize: Theme.tTitle
                    font.weight: Font.DemiBold
                }
                Mark {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    status: slot.ready ? "ok" : ""
                }
            }
            Copy { text: slot.path; wrapMode: Text.NoWrap; elide: Text.ElideMiddle }
            Copy { text: slot.problem; color: Theme.danger }
            Copy { text: slot.problem ? "" : slot.detail }
        }
        Flow {
            id: buttons
            x: Theme.s4
            y: parent.height - height - Theme.s4
            width: parent.width - 2 * x
            spacing: Theme.s1
            CafeButton {
                id: choose
                enabled: !guide.locked
                onClicked: slot.chosen()
            }
        }
    }

    // A thing that was brought, or a step, with what is wrong with it.
    component Entry: Item {
        id: entry
        property string status
        property string title
        property string path
        property string detail
        property string problem
        property bool last: false
        property alias button: action
        signal chosen
        width: parent.width
        implicitHeight: Math.max(52, words.implicitHeight + Theme.s4)
        Mark {
            id: sign
            anchors.verticalCenter: parent.verticalCenter
            status: entry.status
        }
        Column {
            id: words
            x: sign.visible ? sign.width + Theme.s3 : 0
            width: parent.width - x - (action.visible ? action.width + Theme.s4 : 0)
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Copy { text: entry.title; color: Theme.ink; font.pixelSize: Theme.tLabel }
            Copy { text: entry.path; wrapMode: Text.NoWrap; elide: Text.ElideMiddle }
            Copy { text: entry.detail }
            Copy { text: entry.problem; color: Theme.danger }
        }
        CafeButton {
            id: action
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            visible: text.length > 0
            enabled: !guide.locked
            onClicked: entry.chosen()
        }
        Rectangle {
            visible: !entry.last
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Theme.hairline
        }
    }

    Copy {
        visible: guide.view === "cards"
        text: "These two exist only on your Wii U. With them, Cafe downloads the system software and firmware from Nintendo's server."
    }
    Flow {
        id: cards
        readonly property bool wide: width >= 460
        visible: guide.view === "cards"
        width: parent.width
        spacing: Theme.s3
        Slot {
            id: keysCard
            title: "Console keys"
            ready: NandStore.hasKeys
            path: NandStore.keys
            problem: NandStore.keysStatus
            detail: ready ? "Nothing in it is sent" : "The file otp.bin. It opens the downloads. Cafe only reads it."
            button.text: ready ? "Change…" : "Choose otp.bin…"
            button.primary: !ready
            onChosen: guide.chooseKeys()
        }
        Slot {
            id: settingsCard
            title: "Settings and tickets"
            ready: NandStore.hasSettings
            path: ready || problem ? NandStore.dumps : ""
            problem: NandStore.settingsStatus
            detail: ready ? guide.tickets : "The folder that contains system/config and system/rights."
            button.text: ready ? "Change…" : "Choose folder…"
            button.primary: !ready && NandStore.hasKeys
            button.Accessible.description: title
            onChosen: guide.chooseDump()
            CafeButton {
                visible: !settingsCard.ready && NandStore.pullBlocked.length === 0
                text: "Copy over network…"
                quiet: true
                enabled: !guide.locked
                onClicked: guide.go("network")
            }
        }
    }
    Flow {
        visible: guide.view === "cards"
        // Their text lines up with the text above.
        x: -Theme.s2 - 2
        width: parent.width - x
        spacing: Theme.s2
        CafeButton {
            text: "How to get them from your Wii U"
            quiet: true
            link: true
            onClicked: Qt.openUrlExternally("https://github.com/sunryze-git/rpxrecomp/blob/main/docs/getting-started.md#system-files")
        }
        CafeButton {
            text: "Use a full dump, without downloading"
            quiet: true
            link: true
            onClicked: guide.go("files")
        }
    }

    Rectangle {
        visible: guide.view === "keys"
        width: parent.width
        height: rejected.implicitHeight + 2 * Theme.s3
        radius: Theme.rControl
        color: Theme.dangerSoft
        border.color: Theme.dangerBorder
        Copy {
            id: rejected
            x: Theme.s4
            y: Theme.s3
            width: parent.width - 2 * x
            color: Theme.danger
            text: "These keys do not open the downloaded titles. Check that otp.bin comes from a retail Wii U. Nothing was changed."
        }
    }
    Rectangle {
        visible: ["review", "keys", "missing", "stopped"].includes(guide.view)
        width: parent.width
        height: brought.height
        radius: Theme.rTile
        color: Theme.raised
        border.color: Theme.hairlineStrong
        Column {
            id: brought
            x: Theme.s4
            width: parent.width - 2 * x
            Entry {
                id: keysRow
                readonly property bool refused: guide.view === "keys"
                status: refused || !NandStore.hasKeys ? "no" : "ok"
                title: "Console keys"
                path: NandStore.keys
                problem: refused ? "Rejected" : NandStore.keysStatus
                button.text: refused ? "Choose otp.bin…" : "Change…"
                button.primary: refused
                button.quiet: !refused
                button.Accessible.description: title
                onChosen: guide.chooseKeys()
            }
            Entry {
                status: NandStore.hasSettings ? "ok" : "no"
                title: "Settings and tickets"
                path: NandStore.dumps
                detail: NandStore.hasSettings ? guide.tickets : ""
                problem: NandStore.settingsStatus
                last: true
                button.text: "Change…"
                button.quiet: true
                button.Accessible.description: title
                onChosen: guide.chooseDump()
            }
        }
    }

    Column {
        visible: guide.view === "review"
        width: parent.width
        SettingRow {
            title: "Region"
            detail: (NandStore.regionKnown ? "Read from your folder." : NandStore.region ? "" : "Your folder does not say which one your Wii U has.")
                + (NandStore.region === "usa" ? "" : " Japan and Europe have not been tested.")
            Picker {
                id: regionPicker
                readonly property var names: ["jpn", "usa", "eur"]
                width: 170
                label: "Region"
                placeholder: "Choose region…"
                model: ["Japan", "America", "Europe"]
                currentIndex: names.indexOf(NandStore.region)
                enabled: !guide.locked
                onActivated: index => {
                    guide.engaged = true
                    NandStore.setRegion(names[index])
                }
            }
        }
        SettingRow {
            title: "Download"
            detail: "System software 5.5.6 and its firmware, from Nintendo's server"
            Text {
                text: "About 700 MB"
                color: Theme.ink
                font.pixelSize: Theme.tBody
            }
        }
    }
    Copy {
        visible: guide.view === "review" && NandStore.exists
        text: "Your current storage is incomplete. It moves to a dated backup folder, with its games, saves and settings."
    }

    DownloadProgress {
        visible: guide.view === "working"
        width: parent.width
    }
    Column {
        visible: guide.view === "working"
        width: parent.width
        Entry {
            title: "Download the system software"
            status: NandStore.job === "download" && !NandStore.downloadFirmware ? "now" : "ok"
        }
        Entry {
            title: "Decrypt the firmware"
            status: NandStore.job !== "download" ? "ok" : NandStore.downloadFirmware ? "now" : "wait"
        }
        Entry {
            title: "Create the console storage"
            status: NandStore.job !== "download" ? "now" : "wait"
        }
    }

    Column {
        visible: guide.view === "missing"
        width: parent.width
        SettingGroup {
            topPadding: 0
            text: NandStore.downloadMissing.length === 1 ? "1 title is missing" : NandStore.downloadMissing.length + " titles are missing"
        }
        Copy {
            bottomPadding: Theme.s2
            text: NandStore.downloadSaved + " of " + NandStore.downloadTotal + " titles are saved. Logs says what went wrong with the others."
        }
        Repeater {
            model: guide.view === "missing" ? NandStore.downloadMissing : []
            Entry {
                required property string modelData
                title: modelData
                status: "no"
            }
        }
    }
    Entry {
        readonly property bool canceled: NandStore.downloadState === "canceled"
        visible: guide.view === "stopped"
        title: canceled ? "Download canceled" : "The download stopped"
        detail: NandStore.downloadTotal > 0 ? NandStore.downloadSaved + " of " + NandStore.downloadTotal + " titles are saved" : ""
        problem: canceled ? "" : NandStore.result
    }

    Copy {
        visible: guide.view === "review"
        text: !NandStore.canVerify ? NandStore.missingTools + "."
            : NandStore.region ? "Usually takes a few minutes. Your own files are not changed." : "Choose the region of your Wii U first."
    }
    Copy {
        visible: guide.view === "working"
        text: "You can leave this page. Tasks shows the progress."
    }
    Flow {
        visible: ["review", "working", "keys", "missing", "stopped"].includes(guide.view)
        width: parent.width
        spacing: Theme.s2
        CafeButton {
            id: downloadButton
            visible: guide.view === "review"
            text: "Download and create storage"
            primary: true
            enabled: !guide.locked && NandStore.canVerify && NandStore.region.length > 0
            onClicked: guide.startDownload()
        }
        CafeButton {
            id: cancelButton
            visible: guide.view === "working"
            text: "Cancel"
            enabled: !NandStore.canceling
            onClicked: {
                guide.engaged = true
                NandStore.cancel()
            }
        }
        CafeButton {
            id: retryButton
            visible: guide.view === "missing"
            text: NandStore.downloadMissing.length === 1 ? "Retry 1 title" : "Retry " + NandStore.downloadMissing.length + " titles"
            primary: true
            enabled: !guide.locked
            onClicked: guide.startDownload()
        }
        CafeButton {
            id: resumeButton
            visible: guide.view === "stopped" || guide.view === "keys"
            text: guide.view === "stopped" && NandStore.downloadSaved > 0 ? "Resume download" : "Try again"
            primary: guide.view === "stopped"
            enabled: !guide.locked && NandStore.hasKeys && NandStore.hasSettings
            onClicked: guide.startDownload()
        }
        CafeButton {
            visible: ["keys", "missing", "stopped"].includes(guide.view) && NandStore.downloadState !== "canceled"
            text: "Open Logs"
            quiet: true
            onClicked: guide.openLogs()
        }
    }

    Copy {
        visible: guide.view === "network"
        text: guide.working("pull") || "Cafe copies the system files, settings and game tickets to this PC. The Wii U has to run the console agent."
    }
    Copy {
        visible: guide.view === "network" && text.length > 0
        text: guide.failure("pull")
        color: Theme.danger
    }
    SettingRow {
        visible: guide.view === "network"
        title: "Console address"
        detail: "Leave this empty to search your network"
        CafeTextField {
            width: 170
            Accessible.name: "Console address"
            placeholderText: "Automatic"
            enabled: !guide.locked
            text: Preferences.values.consoleAddress
            onTextEdited: Preferences.set("consoleAddress", text)
        }
    }
    Flow {
        visible: guide.view === "network"
        width: parent.width
        spacing: Theme.s2
        CafeButton {
            id: pullButton
            text: "Copy from Wii U"
            primary: true
            enabled: !guide.locked
            onClicked: {
                guide.engaged = true
                // Into Cafe's own folder, not one of the player's.
                NandStore.setDumpPath("")
                NandStore.pull(Preferences.values.consoleAddress)
            }
        }
        CafeButton {
            text: "Cancel"
            enabled: !NandStore.canceling
            onClicked: NandStore.job === "pull" ? NandStore.cancel() : guide.go("")
        }
    }

    Copy {
        visible: guide.view === "files"
        text: "A full console dump has the system software, settings and tickets. Its firmware is encrypted, so you need a decrypted firmware file "
            + "too. Cafe keeps a copy of the firmware. Keep the dump if you want to reset the storage later."
    }
    Column {
        visible: guide.view === "files"
        width: parent.width
        Entry {
            id: dumpRow
            title: "Console dump"
            status: NandStore.hasDump ? "ok" : NandStore.dumpWrong ? "no" : ""
            path: status ? NandStore.dumps : ""
            detail: !status ? "The folder that contains storage_mlc01 and system" : NandStore.dumpWrong ? "" : NandStore.dumpStatus
            problem: NandStore.dumpWrong ? NandStore.dumpStatus : ""
            button.text: NandStore.hasDump ? "Change dump…" : "Choose folder…"
            button.primary: !NandStore.hasDump
            button.Accessible.description: title
            onChosen: guide.chooseDump()
        }
        Entry {
            id: firmwareRow
            title: "Firmware"
            status: NandStore.hasFirmware ? "ok" : NandStore.firmwareWrong ? "no" : ""
            path: status ? NandStore.firmware : ""
            detail: !status ? "A decrypted firmware file, often named fw-body.bin" : NandStore.firmwareWrong ? "" : NandStore.firmwareStatus
            problem: NandStore.firmwareWrong ? NandStore.firmwareStatus : ""
            button.text: NandStore.hasFirmware ? "Change firmware…" : "Choose file…"
            button.primary: NandStore.hasDump && !NandStore.hasFirmware
            button.Accessible.description: title
            onChosen: {
                guide.engaged = true
                fwChooser.open()
            }
        }
    }
    Copy {
        readonly property string failed: guide.failure("reset") || (NandStore.exists ? "" : guide.failure("init"))
        visible: guide.view === "files" && text.length > 0
        color: !NandStore.busy && (NandStore.exists || failed) ? Theme.danger : Theme.muted
        text: guide.working("init") || guide.working("reset")
            || (guide.confirmingReset ? "Start with empty storage? Your games, saves and settings move to a dated backup folder."
            : failed ? failed
            : NandStore.exists ? "Your console storage is incomplete. Missing: " + NandStore.nandProblem + ". "
                + (NandStore.missingTools ? NandStore.missingTools + ", then reset the storage."
                                          : "Reset it to start again from your dump. A backup is kept.")
            : NandStore.missingTools ? NandStore.missingTools + "."
            : NandStore.hasFirmware ? "Cafe creates a folder for your games, saves and settings. Your dump is not changed." : "Both are needed.")
    }
    Flow {
        visible: guide.view === "files"
        width: parent.width
        spacing: Theme.s2
        CafeButton {
            id: createButton
            visible: !NandStore.exists
            text: NandStore.job === "init" ? "Creating…" : "Create storage"
            primary: NandStore.hasDump && NandStore.hasFirmware
            enabled: !guide.locked && NandStore.hasFirmware && NandStore.missingTools.length === 0
            onClicked: {
                guide.engaged = true
                NandStore.initialize()
            }
        }
        CafeButton {
            id: resetButton
            visible: NandStore.exists && !guide.confirmingReset
            text: NandStore.job === "reset" ? "Resetting…" : "Reset storage…"
            primary: NandStore.hasDump && NandStore.hasFirmware
            enabled: !guide.locked && NandStore.missingTools.length === 0
            onClicked: {
                guide.engaged = true
                guide.confirmingReset = true
                keepButton.forceActiveFocus(Qt.TabFocusReason)
            }
        }
        // It takes the place and the focus of the button that asked, so that pressing twice changes nothing.
        CafeButton {
            id: keepButton
            visible: guide.confirmingReset
            width: Math.max(implicitWidth, resetButton.implicitWidth)
            text: "Cancel"
            onClicked: guide.endReset()
        }
        CafeButton {
            visible: guide.confirmingReset
            text: "Back up and reset"
            danger: true
            enabled: resetButton.enabled
            onClicked: {
                guide.endReset()
                NandStore.reset()
            }
        }
        CafeButton {
            visible: NandStore.dumpWrong || NandStore.firmwareWrong
            text: "Recheck"
            quiet: true
            enabled: !guide.locked
            onClicked: NandStore.recheck()
        }
        CafeButton {
            visible: !guide.confirmingReset
            text: "Download instead"
            quiet: true
            enabled: !guide.locked
            onClicked: guide.go("setup")
        }
    }

    Column {
        visible: guide.view === "game"
        width: parent.width
        SettingRow {
            title: "Add your first game"
            detail: guide.working("import") || (NandStore.importBlocked ? NandStore.importBlocked + "."
                  : "A decrypted game folder from your Wii U, with code, content and meta inside. You can also drop it here.")
            Row {
                spacing: Theme.s2
                CafeButton {
                    visible: NandStore.job === "import" && NandStore.progressHidden
                    text: "Show progress"
                    onClicked: NandStore.showProgress()
                }
                CafeButton {
                    id: gameButton
                    text: "Add game…"
                    primary: true
                    enabled: !guide.running && (!NandStore.busy || NandStore.compiling) && !NandStore.importBlocked
                    onClicked: {
                        guide.engaged = true
                        gameChooser.open()
                    }
                }
            }
        }
        SettingRow {
            visible: NandStore.systemBuilt < NandStore.systemTotal
            title: "HOME Menu and system apps"
            detail: "Optional. Without them, HOME opens Cafe's menu."
            CafeButton {
                text: "Build"
                enabled: !guide.locked && !NandStore.buildBlocked
                onClicked: NandStore.build()
            }
        }
    }
    Copy {
        visible: guide.view === "game" && text.length > 0
        text: guide.failure("import")
        color: Theme.danger
    }
    Copy {
        visible: guide.view === "game" && text.length > 0
        text: [NandStore.dumpChanged ? "Your console storage was made from the dump you had before. To use the new one, choose Reset on the Storage page." : "",
               NandStore.hasFirmware ? NandStore.firmwareStatus : ""].filter(Boolean).join("\n")
    }

    FileDialog {
        id: keysChooser
        title: "Choose the otp.bin of your Wii U"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        nameFilters: ["OTP dump (*.bin)", "All files (*)"]
        onAccepted: NandStore.setKeysPath(selectedFile.toString())
    }
    FolderDialog {
        id: dumpChooser
        title: guide.view === "files" ? "Choose your Wii U console dump folder" : "Choose the folder with your Wii U's settings and tickets"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: NandStore.setDumpPath(selectedFolder.toString())
    }
    FileDialog {
        id: fwChooser
        title: "Choose the decrypted firmware body"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        nameFilters: ["Firmware body (*.bin *.img)", "All files (*)"]
        onAccepted: NandStore.setFirmwarePath(selectedFile.toString())
    }
    FolderDialog {
        id: gameChooser
        title: "Choose a decrypted game folder"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: NandStore.importTitle(selectedFolder.toString())
    }
}
