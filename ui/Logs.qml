import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

Item {
    id: root
    signal notice(string message)
    // The Shell.
    required property var host
    property alias pageHeader: toolbar
    readonly property int gutter: Theme.gutter(width)

    function focusFirst() {
        filterField.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    PageHeader {
        id: toolbar
        text: "Logs"
        shell: root.host

        CafeTextField {
            id: filterField
            width: Math.max(120, Math.min(240, root.width - 2 * root.gutter - tools.width - 90))
            placeholderText: "Filter logs…"
            Accessible.name: "Filter logs"
            text: LogModel.filter
            onTextEdited: LogModel.filter = text
            Keys.onDownPressed: event => {
                if (log.count > 0) {
                    log.forceActiveFocus(Qt.TabFocusReason)
                    event.accepted = true
                }
            }
            Keys.onEscapePressed: event => {
                if (text.length > 0) {
                    LogModel.filter = ""
                    event.accepted = true
                }
            }
        }

        Row {
            id: tools
            spacing: Theme.s2

            CafeButton {
                text: LogModel.errorCount > 0 ? "Errors (" + LogModel.errorCount + ")" : "Errors"
                chosen: LogModel.errorsOnly
                Accessible.checked: LogModel.errorsOnly
                onClicked: LogModel.errorsOnly = !LogModel.errorsOnly
            }
            CafeButton {
                text: "Copy"
                quiet: true
                enabled: log.count > 0
                onClicked: {
                    LogModel.copyAll()
                    root.notice("Copied logs")
                }
            }
            CafeButton {
                text: "Clear"
                quiet: true
                enabled: LogModel.totalCount > 0
                onClicked: LogModel.clear()
            }
        }
    }

    Rectangle {
        y: toolbar.height
        width: parent.width
        height: 1
        color: Theme.hairline
    }

    ListView {
        id: log
        y: toolbar.height + 1
        width: parent.width
        height: parent.height - y
        leftMargin: root.gutter
        rightMargin: root.gutter
        topMargin: Theme.s4
        bottomMargin: Theme.s4
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar { focused: log.activeFocus }
        model: LogModel
        // Follows the newest line until the reader scrolls up.
        property bool following: true
        onMovementEnded: following = atYEnd

        // Up and down scroll a few lines; up at the top goes back to the toolbar/tabs.
        activeFocusOnTab: count > 0
        function scrollLines(lines) {
            contentY = Math.max(originY - topMargin, Math.min(contentY + lines * 28, originY + contentHeight - height + bottomMargin))
            following = atYEnd
        }
        Keys.onUpPressed: event => {
            event.accepted = !atYBeginning
            if (event.accepted) scrollLines(-3)
        }
        Keys.onDownPressed: scrollLines(3)
        onCountChanged: if (following) Qt.callLater(positionViewAtEnd)
        Component.onCompleted: positionViewAtEnd()

        Text {
            anchors.centerIn: parent
            visible: log.count === 0
            text: LogModel.totalCount === 0 ? "No logs" : "No matching logs"
            color: Theme.muted
            font.pixelSize: Theme.tBody
        }

        delegate: Item {
            id: row
            required property string time
            required property string text
            required property bool error
            width: log.width - log.leftMargin - log.rightMargin
            height: Math.max(28, messageText.implicitHeight + 6)

            Rectangle {
                anchors.fill: parent
                radius: Theme.rSmall
                color: rowHover.hovered ? Theme.hovered : "transparent"
            }

            Row {
                anchors.fill: parent
                spacing: Theme.s4
                Text {
                    text: row.time
                    width: 72
                    topPadding: 3
                    color: Theme.muted
                    opacity: 0.75
                    font.family: "monospace"
                    font.pixelSize: Theme.tBody
                }
                Text {
                    id: messageText
                    text: row.text
                    width: parent.width - 72 - Theme.s4
                    topPadding: 3
                    color: row.error ? Theme.danger : Theme.ink
                    font.family: "monospace"
                    font.pixelSize: Theme.tBody
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                }
            }

            HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
            TapHandler {
                onTapped: {
                    LogModel.copyText(row.time + "  " + row.text)
                    root.notice("Copied line")
                }
            }
        }
    }
}
