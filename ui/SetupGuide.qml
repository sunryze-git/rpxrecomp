import QtQuick
import QtQuick.Dialogs
import Cafe.Ui

// Step-by-step first-time setup for Cafe: console dump & firmware, virtual NAND, system build, and
// adding games. Used on the empty Library and at the top of the NAND page while setup is incomplete.
Column {
    id: guide
    property bool running: false
    property bool showHeading: true
    readonly property bool locked: running || NandStore.busy
    readonly property bool step1Done: NandStore.hasDump && NandStore.hasFirmware
    readonly property bool step2Done: NandStore.exists
    readonly property bool step3Done: NandStore.built > 0 || NandStore.restartNeeded
    readonly property int activeStep: !NandStore.hasDump ? 1
                                    : !step2Done ? 2
                                    : !step1Done ? 1
                                    : !step3Done ? 3
                                    : 4

    width: parent ? parent.width : 0
    spacing: Theme.s2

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

    function jobDetail(job, idle) {
        if (NandStore.job === job) return (NandStore.step || "Working") + "…"
        if (NandStore.lastJob === job && NandStore.result.length > 0) return NandStore.result
        return idle
    }

    Text {
        visible: guide.showHeading
        width: parent.width
        bottomPadding: Theme.s1
        text: "Set up Cafe"
        color: Theme.ink
        font.pixelSize: Theme.tTitle
        font.weight: Font.DemiBold
    }

    component StepCard: Rectangle {
        id: card
        required property int number
        required property string title
        required property string detail
        property bool done: false
        property bool active: false
        default property alias actions: actionRow.data

        width: parent.width
        implicitHeight: body.implicitHeight + 2 * Theme.s3
        radius: Theme.rTile
        color: active ? Theme.surfaceSubtle : "transparent"
        border.color: active ? Theme.accentBorder : Theme.hairline
        clip: false

        // Left rail marks the current next step.
        Rectangle {
            visible: card.active
            x: 1
            y: Theme.s2
            width: 3
            height: parent.height - 2 * Theme.s2
            radius: 1.5
            color: Theme.accent
            Accessible.ignored: true
        }

        Row {
            id: body
            x: Theme.s4
            y: Theme.s3
            width: parent.width - 2 * Theme.s4
            spacing: Theme.s3

            Rectangle {
                width: 28
                height: 28
                radius: Math.min(14, Theme.rControl)
                color: card.done ? Qt.alpha(Theme.good, 0.16)
                     : card.active ? Theme.accentSoft : Theme.raised2
                border.color: card.done ? Qt.alpha(Theme.good, 0.45)
                            : card.active ? Theme.accentBorder : Theme.hairline
                Accessible.ignored: true

                Text {
                    anchors.centerIn: parent
                    text: card.done ? "✓" : String(card.number)
                    color: card.done ? Theme.good : card.active ? Theme.accent : Theme.muted
                    font.pixelSize: Theme.tBody
                    font.weight: Font.DemiBold
                    font.features: { "tnum": 1 }
                }
            }

            Column {
                width: parent.width - 28 - Theme.s3
                spacing: Theme.s2

                Text {
                    width: parent.width
                    text: card.title
                    color: card.done || card.active ? Theme.ink : Theme.muted
                    font.pixelSize: Theme.tLabel
                    font.weight: Font.DemiBold
                    wrapMode: Text.WordWrap
                }
                Text {
                    visible: card.detail.length > 0
                    width: parent.width
                    text: card.detail
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    wrapMode: Text.WordWrap
                }
                Flow {
                    id: actionRow
                    width: parent.width
                    spacing: Theme.s2
                }
            }
        }
    }

    // Step 1: Console dump and firmware body.
    StepCard {
        number: 1
        title: "Console dump and firmware"
        done: guide.step1Done
        active: guide.activeStep === 1
        detail: {
            if (NandStore.job === "pull") return guide.jobDetail("pull", "")
            const dumpState = "Dump: " + (NandStore.hasDump ? NandStore.dumps : "Not found")
            const fwState = "fw-body.bin: " + (NandStore.hasFirmware ? NandStore.firmware : "Not found")
            return dumpState + "\n" + fwState
        }

        CafeButton {
            text: NandStore.hasDump ? "Change dump…" : "Choose dump…"
            primary: !NandStore.hasDump
            quiet: guide.step1Done
            enabled: !guide.locked
            onClicked: dumpChooser.open()
        }
        CafeButton {
            text: NandStore.hasFirmware ? "Change fw-body.bin…" : "Choose fw-body.bin…"
            primary: NandStore.hasDump && !NandStore.hasFirmware
            quiet: guide.step1Done
            enabled: !guide.locked
            onClicked: fwChooser.open()
        }
        CafeButton {
            text: "Open dump folder"
            quiet: true
            enabled: !guide.locked
            onClicked: NandStore.showDumps()
        }
        CafeButton {
            visible: NandStore.pullBlocked.length === 0
            text: NandStore.job === "pull" ? "Cancel pull" : "Pull from console"
            quiet: true
            enabled: NandStore.job === "pull" || !guide.locked
            onClicked: NandStore.job === "pull" ? NandStore.cancel() : NandStore.pull(Preferences.values.consoleAddress)
        }
        CafeButton {
            text: "Recheck"
            quiet: true
            enabled: !guide.locked
            onClicked: NandStore.recheck()
        }
    }

    // Step 2: Virtual NAND.
    StepCard {
        number: 2
        title: "Virtual NAND"
        done: guide.step2Done
        active: guide.activeStep === 2
        detail: NandStore.exists
            ? NandStore.path
            : guide.jobDetail("init", !NandStore.hasDump
                ? "Needs console dump"
                : NandStore.missingTools.length > 0
                    ? NandStore.missingTools
                    : NandStore.path)

        CafeButton {
            visible: !NandStore.exists
            text: NandStore.job === "init" ? "Creating…" : "Create NAND"
            primary: guide.activeStep === 2
            enabled: !guide.locked && NandStore.missingTools.length === 0
            onClicked: NandStore.initialize()
        }
        CafeButton {
            visible: NandStore.exists
            text: "Show in files"
            quiet: true
            onClicked: NandStore.showInFiles()
        }
    }

    // Step 3: Build initial system titles.
    StepCard {
        number: 3
        title: "System titles"
        done: guide.step3Done
        active: guide.activeStep === 3
        detail: NandStore.built > 0
            ? NandStore.built + (NandStore.built === 1 ? " title built" : " titles built")
            : NandStore.restartNeeded
                ? "Restart to load the system titles"
                : guide.jobDetail("build", !NandStore.hasDump
                    ? "Needs console dump"
                    : !NandStore.hasFirmware
                        ? "Needs fw-body.bin"
                        : NandStore.buildBlocked.length > 0
                            ? NandStore.buildBlocked
                            : "HOME Menu and system applets")

        CafeButton {
            visible: NandStore.job === "build" && NandStore.progressHidden
            text: "Show progress"
            onClicked: NandStore.showProgress()
        }
        CafeButton {
            visible: NandStore.restartNeeded && !NandStore.busy
            text: "Restart Cafe"
            primary: true
            onClicked: Preferences.restart()
        }
        CafeButton {
            visible: !NandStore.restartNeeded
            text: NandStore.job === "build" ? "Cancel" : NandStore.built > 0 ? "Rebuild system" : "Build system"
            primary: guide.activeStep === 3 && NandStore.job !== "build"
            danger: NandStore.job === "build"
            enabled: NandStore.job === "build" || (!guide.locked && NandStore.buildBlocked.length === 0)
            onClicked: NandStore.job === "build" ? NandStore.cancel() : NandStore.build()
        }
    }

    // Step 4: Add games or apps.
    StepCard {
        number: 4
        title: "Games and apps"
        done: false
        active: guide.activeStep === 4
        detail: guide.jobDetail("import", !NandStore.exists
            ? "Needs virtual NAND"
            : NandStore.importBlocked.length > 0
                ? NandStore.importBlocked
                : "Decrypted folders (code, content, meta) or drag and drop")

        CafeButton {
            visible: NandStore.job === "import" && NandStore.progressHidden
            text: "Show progress"
            onClicked: NandStore.showProgress()
        }
        CafeButton {
            text: NandStore.job === "import" ? "Cancel" : "Add game…"
            primary: guide.activeStep === 4 && NandStore.job !== "import"
            danger: NandStore.job === "import"
            enabled: NandStore.job === "import" || (!guide.locked && NandStore.importBlocked.length === 0)
            onClicked: NandStore.job === "import" ? NandStore.cancel() : gameChooser.open()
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
    FolderDialog {
        id: gameChooser
        title: "Choose a decrypted game, update or DLC folder"
        onAccepted: NandStore.importTitle(selectedFolder.toString())
    }
}
