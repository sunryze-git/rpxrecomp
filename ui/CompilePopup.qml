import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// Follows a command that compiles titles (build, rebuild, import or play). Hide leaves it running in the
// background, and the NAND page reopens this. When the command ends it shows the outcome until closed.
Popup {
    id: popup
    signal openLogs
    signal copied
    signal play(string titleId, string name)
    signal openNand
    // Closed without starting anything, so the focus can go back.
    signal returned
    // True when no title is running and Cafe has a library, so a title may start now.
    property bool canPlay: false
    // The outcome of the command that ended while this was open, or empty while one runs.
    property string outcome
    property bool outcomeOk: false
    property bool canceling: false
    // The running command was hidden, so it does not come back by itself.
    property bool wasHidden: false
    // Why nothing was compiled: something has to be chosen on the NAND page.
    readonly property bool blocked: done && NandStore.lastJob !== "build" && outcome.includes("on the NAND page")
    // The command that failed left the game installed, so Play tries again.
    readonly property bool retryable: done && !outcomeOk && !blocked && builtId.length > 0 && NandStore.lastJob !== "rebuild"
    readonly property bool done: outcome.length > 0
    // The game the command added or rebuilt, which can start from here.
    property string builtId
    property string builtName
    // A build that replaced Cafe itself waits for a restart.
    readonly property bool needsRestart: done && NandStore.restartNeeded
    readonly property bool playable: done && outcomeOk && canPlay && builtId.length > 0 && !needsRestart && !blocked
    readonly property real fraction: NandStore.progressPercent / 100

    anchors.centerIn: parent
    width: Math.min(480, parent.width - 64)
    padding: Theme.s5
    modal: true
    focus: true
    // Escape hides it while the build runs, and closes the outcome after.
    closePolicy: Popup.CloseOnEscape
    onOpened: (done ? closeButton : hideButton).forceActiveFocus()
    onClosed: {
        if (NandStore.compiling) {
            wasHidden = true
            NandStore.hideProgress()
        }
        canceling = false
        outcome = ""
        builtId = ""
        builtName = ""
        returned()
    }

    function sync() {
        if (NandStore.compiling && !NandStore.progressHidden && !visible) {
            outcome = ""
            canceling = false
            wasHidden = false
            open()
        }
    }
    Component.onCompleted: sync()
    Connections {
        target: NandStore
        function onChanged() { popup.sync() }
        function onFinished(message) {
            // Play that ended well starts the title, and one that never ran has something to say.
            if (NandStore.lastJob === "play" && !NandStore.succeeded && !popup.visible && !popup.canceling && !popup.wasHidden) popup.open()
            popup.wasHidden = false
            if (!popup.visible) return
            if (popup.canceling || (NandStore.lastJob === "play" && NandStore.succeeded)) return popup.close()
            popup.outcome = message
            popup.outcomeOk = NandStore.succeeded
            const game = ["import", "rebuild", "play"].includes(NandStore.lastJob)
            popup.builtId = game ? NandStore.rebuildingId : ""
            popup.builtName = game ? NandStore.rebuildingName : ""
            popup.canceling = false
            const target = popup.playable ? playButton : popup.needsRestart ? restartButton : popup.blocked ? nandButton : closeButton
            target.forceActiveFocus()
        }
    }

    background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
    contentItem: Column {
        spacing: Theme.s4
        Keys.onBackPressed: popup.close()

        Text {
            width: parent.width
            text: !popup.done ? NandStore.progressTitle
                : popup.playable ? popup.builtName + " is ready to play"
                : popup.outcomeOk ? "Finished"
                : popup.builtName ? "Could not get " + popup.builtName + " ready"
                : NandStore.lastJob === "import" ? "Could not add the game" : "Build failed"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            wrapMode: Text.Wrap
            maximumLineCount: 3
            elide: Text.ElideRight
            textFormat: Text.PlainText
        }

        // While it runs.
        Column {
            visible: !popup.done
            width: parent.width
            spacing: Theme.s2

            Text {
                visible: NandStore.progressStep.length > 0
                width: parent.width
                text: NandStore.progressStep
                color: Theme.muted
                font.pixelSize: Theme.tBody
            }

            Row {
                width: parent.width
                spacing: Theme.s3

                Rectangle {
                    id: track
                    width: parent.width - percent.width - parent.spacing
                    height: 10
                    anchors.verticalCenter: parent.verticalCenter
                    radius: Math.min(height / 2, Theme.rSmall)
                    color: Theme.raised2
                    border.color: Theme.hairline
                    clip: true
                    Accessible.role: Accessible.ProgressBar
                    Accessible.name: NandStore.progressTitle
                    Accessible.description: NandStore.progressIndeterminate ? "Working" : NandStore.progressPercent + "%"

                    Rectangle {
                        id: fill
                        height: parent.height
                        radius: parent.radius
                        color: Theme.accent
                        width: NandStore.progressIndeterminate ? parent.width * 0.3 : parent.width * popup.fraction
                        Behavior on width { enabled: !NandStore.progressIndeterminate; NumberAnimation { duration: 250; easing.type: Easing.OutCubic } }
                        SequentialAnimation on x {
                            running: NandStore.progressIndeterminate && popup.visible
                            loops: Animation.Infinite
                            NumberAnimation { from: -fill.width; to: track.width; duration: 1400; easing.type: Easing.InOutQuad }
                        }
                        Binding on x { when: !NandStore.progressIndeterminate; value: 0 }
                    }
                }
                Text {
                    id: percent
                    width: 56
                    horizontalAlignment: Text.AlignRight
                    text: NandStore.progressIndeterminate ? "" : NandStore.progressPercent + "%"
                    color: Theme.ink
                    font.pixelSize: Theme.tTitle
                    font.weight: Font.Medium
                }
            }

            Text {
                width: parent.width
                text: NandStore.canceling ? "Canceling…" : NandStore.progressDetail
                color: Theme.muted
                font.pixelSize: Theme.tBody
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                text: NandStore.progressEta === "Estimating..." ? "Estimating time remaining…" : "Estimated time remaining: " + NandStore.progressEta
                color: Theme.ink
                font.pixelSize: Theme.tBody
            }
            Text {
                width: parent.width
                topPadding: Theme.s2
                text: NandStore.job === "play" ? "The game starts when this is done. If you hide this, press Play when it is ready."
                    : NandStore.job === "import" ? "You can hide this and keep using Cafe. The game will be in your library."
                    : "You can hide this and keep using Cafe."
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
        }

        // After it ends.
        Flickable {
            visible: popup.done
            width: parent.width
            height: Math.min(180, outcomeText.implicitHeight)
            contentWidth: width
            contentHeight: outcomeText.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: CafeScrollBar {}
            Text {
                id: outcomeText
                width: parent.width - Theme.s3
                text: (popup.playable ? "It is in your library." : popup.outcome) + (popup.needsRestart ? "\nCafe was updated. Restart to use the new version." : "")
                color: popup.outcomeOk ? Theme.ink : Theme.danger
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.pixelSize: Theme.tBody
            }
        }

        Text {
            visible: popup.retryable
            width: parent.width
            text: "The game is in your library. Press Play there to try again."
            color: Theme.ink
            font.pixelSize: Theme.tBody
            wrapMode: Text.WordWrap
        }

        Row {
            spacing: Theme.s2
            layoutDirection: Qt.RightToLeft
            width: parent.width

            CafeButton {
                id: playButton
                visible: popup.playable
                text: "Play"
                primary: true
                KeyNavigation.left: closeButton
                onClicked: {
                    const id = popup.builtId
                    const name = popup.builtName || id
                    popup.close()
                    popup.play(id, name)
                }
            }
            CafeButton {
                id: restartButton
                visible: popup.needsRestart
                text: "Restart"
                primary: true
                KeyNavigation.left: closeButton
                onClicked: Preferences.restart()
            }
            CafeButton {
                id: nandButton
                visible: popup.blocked
                text: "Open NAND"
                primary: true
                KeyNavigation.left: closeButton
                onClicked: {
                    popup.close()
                    popup.openNand()
                }
            }
            CafeButton {
                id: closeButton
                visible: popup.done
                text: "Close"
                primary: !popup.playable && !popup.needsRestart && !popup.blocked
                KeyNavigation.left: failedLogsButton.visible ? failedLogsButton : null
                KeyNavigation.right: playButton.visible ? playButton : restartButton.visible ? restartButton : nandButton.visible ? nandButton : null
                onClicked: popup.close()
            }
            CafeButton {
                id: failedLogsButton
                visible: popup.done && !popup.outcomeOk
                text: "Open Logs"
                KeyNavigation.left: failedCopyButton
                KeyNavigation.right: closeButton
                onClicked: {
                    popup.close()
                    popup.openLogs()
                }
            }
            CafeButton {
                id: failedCopyButton
                visible: popup.done && !popup.outcomeOk
                text: "Copy"
                quiet: true
                KeyNavigation.right: failedLogsButton
                onClicked: {
                    LogModel.copyText(popup.outcome)
                    popup.copied()
                }
            }
            CafeButton {
                id: hideButton
                visible: !popup.done
                text: "Hide"
                primary: true
                KeyNavigation.left: cancelButton
                onClicked: popup.close()
            }
            CafeButton {
                id: cancelButton
                visible: !popup.done
                text: "Cancel"
                danger: true
                enabled: !NandStore.canceling
                KeyNavigation.right: hideButton
                onClicked: {
                    popup.canceling = true
                    NandStore.cancel()
                }
            }
        }
    }
}
