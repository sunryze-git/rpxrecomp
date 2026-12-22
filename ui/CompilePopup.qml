import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// Follows a command that compiles titles (build, rebuild or import). Hide leaves it running in the
// background, and the NAND page reopens this. When the command ends it shows the outcome until closed.
Popup {
    id: popup
    signal openLogs
    signal copied
    signal play(string titleId, string name)
    // True when no title is running and Cafe has a library, so a title may start now.
    property bool canPlay: false
    // The outcome of the command that ended while this was open, or empty while one runs.
    property string outcome
    property bool outcomeOk: false
    property bool canceling: false
    // Where the focus goes when this closes.
    property Item returnFocus
    readonly property bool done: outcome.length > 0
    // The game the command added or rebuilt, which can start from here.
    property string builtId
    property string builtName
    // A build that replaced Cafe itself waits for a restart.
    readonly property bool needsRestart: done && NandStore.restartNeeded
    readonly property bool playable: done && outcomeOk && canPlay && builtId.length > 0 && !needsRestart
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
        if (NandStore.compiling) NandStore.hideProgress()
        outcome = ""
        builtId = ""
        builtName = ""
        if (returnFocus) returnFocus.forceActiveFocus()
    }

    function sync() {
        if (NandStore.compiling && !NandStore.progressHidden && !visible) {
            outcome = ""
            canceling = false
            open()
        }
    }
    Component.onCompleted: sync()
    Connections {
        target: NandStore
        function onChanged() { popup.sync() }
        function onFinished(message) {
            if (!popup.visible) return
            if (popup.canceling) return popup.close()
            popup.outcome = message
            popup.outcomeOk = NandStore.succeeded
            const game = NandStore.lastJob === "import" || NandStore.lastJob === "rebuild"
            popup.builtId = game ? NandStore.rebuildingId : ""
            popup.builtName = game ? NandStore.rebuildingName : ""
            const target = popup.playable ? playButton : popup.needsRestart ? restartButton : closeButton
            target.forceActiveFocus()
        }
    }

    background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
    contentItem: Column {
        spacing: Theme.s4
        Keys.onBackPressed: popup.close()

        Text {
            width: parent.width
            text: popup.done ? (popup.outcomeOk ? "Build finished" : "Build failed") : NandStore.progressTitle
            color: Theme.ink
            font.pixelSize: Theme.tTitle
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
                text: popup.outcome + (popup.needsRestart ? "\nCafe was updated. Restart to use the new version." : "")
                color: popup.outcomeOk ? Theme.ink : Theme.danger
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.pixelSize: Theme.tBody
            }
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
                id: closeButton
                visible: popup.done
                text: "Close"
                primary: !popup.playable && !popup.needsRestart
                KeyNavigation.left: failedLogsButton.visible ? failedLogsButton : null
                KeyNavigation.right: playButton.visible ? playButton : restartButton.visible ? restartButton : null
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
