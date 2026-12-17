import QtQuick
import Cafe.Ui

// Pairing a GamePad on Cafe's own radio: the symbols to tap on the GamePad's screen, the time left, and the result.
// Opens when the owner calls start, or when a pairing is already under way.
Item {
    id: panel
    property bool open: false
    readonly property int seconds: 600
    property var status: Preferences.pairing()
    readonly property int phase: status.state
    readonly property bool waiting: phase === 2
    readonly property bool done: phase >= 3
    // The radio would not start a pairing.
    signal refused
    signal closed

    function start() {
        if (!Preferences.pair(seconds)) {
            refused()
            return false
        }
        status = Preferences.pairing()
        open = true
        Qt.callLater(focusFirst)
        return true
    }
    function close() {
        open = false
        closed()
    }
    function focusFirst() {
        if (cancel.visible) cancel.forceActiveFocus(Qt.TabFocusReason)
        else if (retry.visible) retry.forceActiveFocus(Qt.TabFocusReason)
        else if (dismiss.visible) dismiss.forceActiveFocus(Qt.TabFocusReason)
    }
    function clock(total) {
        const s = Math.max(0, total)
        return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0")
    }

    visible: open
    width: parent ? parent.width : 0
    height: open ? body.implicitHeight + Theme.s3 + Theme.s5 : 0
    Component.onCompleted: if (phase === 1 || phase === 2) open = true
    onPhaseChanged: if (open) Qt.callLater(focusFirst)

    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Theme.hairline
    }

    Timer {
        interval: 250
        running: panel.open && panel.visible
        repeat: true
        onTriggered: panel.status = Preferences.pairing()
    }

    Column {
        id: body
        y: Theme.s3
        width: parent.width
        spacing: Theme.s4

        Text {
            width: parent.width
            color: Theme.ink
            font.pixelSize: Theme.tLabel
            wrapMode: Text.Wrap
            text: panel.phase === 3 ? "Paired. The GamePad connects in a moment."
                : panel.phase === 4 ? "Pairing timed out."
                : panel.phase === 5 ? "Pairing cancelled."
                : panel.phase === 0 ? "The pairing stopped."
                : panel.phase === 6 ? "Pairing failed" + (panel.status.message ? ": " + panel.status.message : ".")
                : panel.waiting ? "Press the SYNC button on the GamePad, then tap these symbols on its screen"
                : "Preparing the radio..."
        }

        Row {
            visible: panel.waiting
            spacing: Theme.s3
            Accessible.role: Accessible.Grouping
            Accessible.name: "Pairing symbols"
            Repeater {
                model: panel.waiting ? panel.status.code.split("") : []
                delegate: Rectangle {
                    required property string modelData
                    width: 96
                    height: 96
                    radius: Theme.rTile
                    color: Theme.raised2
                    border.color: Theme.hairlineStrong
                    SuitSymbol {
                        anchors.centerIn: parent
                        width: 60
                        height: 60
                        suit: Number(parent.modelData)
                    }
                }
            }
        }

        Text {
            visible: panel.waiting
            color: Theme.muted
            font.pixelSize: Theme.tBody
            text: "Time left " + panel.clock(panel.status.secondsLeft)
        }

        Row {
            spacing: Theme.s3
            CafeButton {
                id: cancel
                visible: panel.phase === 1 || panel.waiting
                text: "Cancel"
                onClicked: {
                    Preferences.pair(0)
                    panel.close()
                }
            }
            CafeButton {
                id: retry
                visible: panel.phase === 4 || panel.phase === 5 || panel.phase === 6
                text: "Try again"
                onClicked: panel.start()
            }
            CafeButton {
                id: dismiss
                visible: panel.done || panel.phase === 0
                text: panel.phase === 3 ? "Done" : "Close"
                onClicked: panel.close()
            }
        }
    }
}
