import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// First-time setup for Cafe: three steps to a first game, one open at a time. Used on the empty Library
// and at the top of the Storage page while the NAND is missing or incomplete. A step is done only while its
// files pass their checks.
Column {
    id: guide
    property bool running: false
    property bool showHeading: true
    readonly property bool locked: running || NandStore.busy
    readonly property bool step1Done: NandStore.hasDump && NandStore.hasFirmware
    readonly property bool step2Done: NandStore.complete
    readonly property int activeStep: !step1Done ? 1 : !step2Done ? 2 : 3
    // Step 1 was opened again after it was done.
    property bool revisiting: false
    readonly property int openStep: revisiting ? 1 : activeStep
    // Resetting was asked for, and waits for another button.
    property bool confirmingReset: false
    function endReset() {
        confirmingReset = false
        resetButton.forceActiveFocus(Qt.TabFocusReason)
    }
    // A control here was used, so the focus follows the steps.
    property bool engaged: false

    width: parent ? parent.width : 0
    spacing: Theme.s2

    onActiveStepChanged: {
        revisiting = false
        confirmingReset = false
    }
    // With the dump chosen, the firmware is next.
    readonly property bool dumpChosen: NandStore.hasDump
    onDumpChosenChanged: if (engaged && dumpChosen) Qt.callLater(focusStep)
    onOpenStepChanged: if (engaged) Qt.callLater(focusStep)
    function focusStep() {
        const buttons = openStep === 1 ? [dumpButton, firmwareButton] : openStep === 2 ? [createButton, resetButton] : [gameButton]
        const next = buttons.find(button => button.visible && button.enabled && button.primary)
                  ?? buttons.find(button => button.visible && button.enabled)
        if (!visible || !next) return false
        next.forceActiveFocus(Qt.TabFocusReason)
        return true
    }
    Keys.onPressed: event => {
        if (event.key !== Qt.Key_Escape && event.key !== Qt.Key_Back) return
        if (!guide.confirmingReset && !guide.revisiting) return
        guide.confirmingReset = false
        guide.revisiting = false
        Qt.callLater(guide.focusStep)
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

    // What a running job does, or why the last one failed.
    function working(job) { return NandStore.job === job ? (NandStore.step || "Working") + "…" : "" }
    function failure(job) {
        return NandStore.lastJob === job && !NandStore.succeeded && NandStore.job !== job ? NandStore.result : ""
    }

    Row {
        width: parent.width
        bottomPadding: Theme.s1
        spacing: Theme.s3
        Text {
            id: heading
            visible: guide.showHeading
            text: "Set up Cafe"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }
        Text {
            y: guide.showHeading ? heading.baselineOffset - baselineOffset : 0
            text: "Step " + guide.activeStep + " of 3"
            color: Theme.muted
            font.pixelSize: Theme.tLabel
        }
    }

    // A problem with its remedy first, then the path it is about.
    component Status: Column {
        id: status
        property string message
        property bool wrong: false
        property string path
        width: parent.width
        visible: message.length > 0 || path.length > 0
        spacing: 2
        Text {
            visible: status.message.length > 0
            width: parent.width
            text: status.message
            color: status.wrong ? Theme.danger : Theme.muted
            font.pixelSize: Theme.tBody
            wrapMode: Text.Wrap
            textFormat: Text.PlainText
        }
        Text {
            visible: status.path.length > 0
            width: parent.width
            text: status.path
            color: Theme.muted
            font.pixelSize: Theme.tBody
            elide: Text.ElideMiddle
            textFormat: Text.PlainText
        }
    }

    component Step: Rectangle {
        id: card
        required property int number
        required property string title
        required property string purpose
        readonly property bool open: guide.openStep === number
        readonly property bool done: number === 1 ? guide.step1Done : number === 2 && guide.step2Done
        // Opens a finished step again.
        property bool canRevisit: false
        default property alias content: body.data

        width: parent.width
        implicitHeight: open ? Math.max(48, copy.y + copy.implicitHeight + Theme.s3) : 48
        radius: Theme.rTile
        color: open ? Theme.raised : "transparent"
        border.color: open ? Theme.accentBorder : Theme.hairline

        Rectangle {
            id: badge
            x: Theme.s4
            y: card.open ? Theme.s3 : (card.height - height) / 2
            width: 28
            height: 28
            radius: Math.min(14, Theme.rControl)
            color: card.done ? Qt.alpha(Theme.good, 0.16) : card.open ? Theme.accentSoft : Theme.raised2
            border.color: card.done ? Qt.alpha(Theme.good, 0.45) : card.open ? Theme.accentBorder : Theme.hairline
            Accessible.ignored: true
            ControlLabel {
                visible: !card.done
                anchors.centerIn: parent
                text: card.number
                color: card.open ? Theme.accentText : Theme.muted
                font.pixelSize: Theme.tBody
                font.weight: Font.DemiBold
                font.features: { "tnum": 1 }
            }
            // Drawn, since not every typeface has a check mark. As heavy as the title beside it.
            Canvas {
                visible: card.done
                anchors.centerIn: parent
                width: 14
                height: 12
                readonly property color strokeColor: Theme.good
                onStrokeColorChanged: requestPaint()
                onVisibleChanged: if (visible) requestPaint()
                onPaint: {
                    const ctx = getContext("2d")
                    ctx.reset()
                    ctx.strokeStyle = strokeColor
                    ctx.lineWidth = 2
                    ctx.lineCap = "round"
                    ctx.lineJoin = "round"
                    ctx.beginPath()
                    ctx.moveTo(2.5, 6.5)
                    ctx.lineTo(5.5, 9.5)
                    ctx.lineTo(11.5, 2.5)
                    ctx.stroke()
                }
            }
        }
        Column {
            id: copy
            x: badge.x + badge.width + Theme.s3
            y: card.open ? Theme.s3 + (badge.height - title.implicitHeight) / 2 : (card.height - title.implicitHeight) / 2
            width: card.width - x - Theme.s4
            spacing: Theme.s3
            Text {
                id: title
                width: parent.width - (changeButton.visible ? changeButton.width : 0)
                text: card.title
                color: card.done || card.open ? Theme.ink : Theme.muted
                font.pixelSize: Theme.tLabel
                font.weight: Font.DemiBold
                elide: Text.ElideRight
            }
            Text {
                visible: card.open
                width: parent.width
                text: card.purpose
                color: Theme.ink
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
            Column {
                id: body
                visible: card.open
                width: parent.width
                spacing: Theme.s3
            }
        }
        CafeButton {
            id: changeButton
            visible: card.canRevisit && card.done && !card.open
            anchors.right: parent.right
            anchors.rightMargin: 2
            anchors.verticalCenter: parent.verticalCenter
            text: "Change"
            quiet: true
            enabled: !guide.locked
            Accessible.name: "Change " + card.title.toLowerCase()
            onClicked: {
                guide.engaged = true
                guide.revisiting = true
            }
        }
    }

    Step {
        number: 1
        title: "Console files"
        purpose: "Cafe runs your own console's software. Choose your Wii U dump and its decrypted firmware. Cafe keeps its own copy of the "
            + "firmware in the console storage. Keep the dump, because an update of Cafe can need it again."
        canRevisit: true

        Status {
            message: guide.working("pull") || guide.failure("pull")
            wrong: NandStore.job !== "pull"
        }
        Status {
            message: NandStore.dumpStatus
            wrong: NandStore.dumpWrong
            path: NandStore.hasDump ? "Dump: " + NandStore.dumps : NandStore.dumpWrong ? NandStore.dumps : ""
        }
        Status {
            message: NandStore.firmwareStatus
            wrong: NandStore.firmwareWrong
            path: NandStore.hasFirmware ? "Firmware: " + NandStore.firmware : NandStore.firmwareWrong ? NandStore.firmware : ""
        }
        Flow {
            width: parent.width
            spacing: Theme.s2
            CafeButton {
                id: dumpButton
                text: NandStore.hasDump ? "Change dump…" : "Choose dump…"
                primary: !NandStore.hasDump
                enabled: !guide.locked
                onClicked: {
                    guide.engaged = true
                    dumpChooser.open()
                }
            }
            CafeButton {
                id: firmwareButton
                text: NandStore.hasFirmware ? "Change firmware…" : "Choose firmware…"
                primary: NandStore.hasDump && !NandStore.hasFirmware
                enabled: !guide.locked
                onClicked: {
                    guide.engaged = true
                    fwChooser.open()
                }
            }
            CafeButton {
                visible: NandStore.pullBlocked.length === 0
                text: NandStore.job === "pull" ? "Cancel pull" : "Pull from console"
                quiet: true
                enabled: NandStore.job === "pull" || !guide.locked
                onClicked: NandStore.job === "pull" ? NandStore.cancel() : NandStore.pull(Preferences.values.consoleAddress)
            }
            CafeButton {
                visible: NandStore.dumpWrong || NandStore.firmwareWrong
                text: "Recheck"
                quiet: true
                enabled: !guide.locked
                onClicked: NandStore.recheck()
            }
            CafeButton {
                text: "How to get these files"
                quiet: true
                link: true
                onClicked: Qt.openUrlExternally("https://github.com/sunryze-git/rpxrecomp/blob/main/docs/getting-started.md")
            }
            CafeButton {
                visible: guide.revisiting
                text: "Done"
                quiet: true
                onClicked: guide.revisiting = false
            }
        }
    }

    Step {
        number: 2
        title: "Console storage"
        purpose: "Cafe keeps your games, saves and settings in a folder on this PC. Your dump is not changed."

        Status {
            readonly property string failed: guide.failure("reset") || (NandStore.exists ? "" : guide.failure("init"))
            message: guide.working("init") || guide.working("reset")
                || (guide.confirmingReset ? "Start with empty storage? Your games, saves and settings move to a dated backup folder."
                : failed ? failed
                : NandStore.exists ? "This storage was made from an incomplete dump. Missing: " + NandStore.nandProblem + ". "
                    + (NandStore.missingTools ? NandStore.missingTools + ", then reset the storage."
                                              : "Reset it to start again from your dump. A backup is kept.")
                : NandStore.missingTools ? NandStore.missingTools + "." : "")
            wrong: !NandStore.busy && (NandStore.exists || failed.length > 0)
            path: NandStore.path
        }
        Flow {
            width: parent.width
            spacing: Theme.s2
            CafeButton {
                id: createButton
                visible: !NandStore.exists
                text: NandStore.job === "init" ? "Creating…" : "Create storage"
                primary: true
                enabled: !guide.locked && NandStore.missingTools.length === 0
                onClicked: {
                    guide.engaged = true
                    NandStore.initialize()
                }
            }
            CafeButton {
                id: resetButton
                visible: NandStore.exists && !guide.confirmingReset
                text: NandStore.job === "reset" ? "Resetting…" : "Reset storage…"
                primary: true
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
        }
    }

    Step {
        number: 3
        title: "Your first game"
        purpose: "Choose a game folder. Cafe will copy the game and compile it for this PC, which can take several minutes."

        Status {
            message: guide.working("import") || guide.failure("import")
                || (NandStore.importBlocked ? NandStore.importBlocked + "."
                    : NandStore.dumpChanged ? "Your console storage was made from the dump you had before. To use the new one, choose Reset on the Storage page."
                                            : "It is the decrypted folder with code, content and meta inside. You can also drop it here.")
            wrong: guide.failure("import").length > 0
        }
        // The first step says this too, but is folded by now.
        Status { message: NandStore.hasFirmware ? NandStore.firmwareStatus : "" }
        Flow {
            width: parent.width
            spacing: Theme.s2
            CafeButton {
                id: gameButton
                text: NandStore.job === "import" ? "Cancel" : "Add game…"
                primary: NandStore.job !== "import"
                danger: NandStore.job === "import"
                enabled: NandStore.job === "import" || (!guide.locked && NandStore.importBlocked.length === 0)
                onClicked: {
                    guide.engaged = true
                    if (NandStore.job === "import") NandStore.cancel()
                    else gameChooser.open()
                }
            }
            CafeButton {
                visible: NandStore.job === "import" && NandStore.progressHidden
                text: "Show progress"
                onClicked: NandStore.showProgress()
            }
        }
    }

    // The system apps wait on the Storage page, out of the way of the first game.
    Text {
        visible: guide.activeStep === 3
        width: parent.width
        topPadding: Theme.s1
        text: "The HOME Menu and other system apps are optional. Without them, HOME opens Cafe's menu. You can build them later on the Storage page."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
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
