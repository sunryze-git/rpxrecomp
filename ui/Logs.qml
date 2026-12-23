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
    function focusLog(event) {
        event.accepted = log.count > 0
        if (event.accepted) log.forceActiveFocus(Qt.TabFocusReason)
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
            Keys.onDownPressed: event => root.focusLog(event)
            Keys.onRightPressed: event => {
                event.accepted = cursorPosition === length
                if (event.accepted) errorsButton.forceActiveFocus(Qt.TabFocusReason)
            }
            // Before the menu's shortcut takes it.
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape && text.length > 0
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
            Keys.onDownPressed: event => root.focusLog(event)

            CafeButton {
                id: errorsButton
                KeyNavigation.left: filterField
                KeyNavigation.right: copyButton
                text: LogModel.errorCount > 0 ? "Errors (" + LogModel.errorCount + ")" : "Errors"
                chosen: LogModel.errorsOnly
                Accessible.checked: LogModel.errorsOnly
                onClicked: LogModel.errorsOnly = !LogModel.errorsOnly
            }
            CafeButton {
                id: copyButton
                KeyNavigation.right: clearButton
                text: "Copy"
                quiet: true
                enabled: log.count > 0
                onClicked: {
                    LogModel.copyAll()
                    root.notice("Copied logs")
                }
            }
            CafeButton {
                id: clearButton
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
        ScrollBar.vertical: CafeScrollBar {
            id: bar
            focused: log.activeFocus
            onPressedChanged: if (!pressed) log.following = log.atYEnd
        }
        model: LogModel
        // Without a current line, which would take the focus from the list.
        currentIndex: -1
        // Follows the newest line until the reader scrolls up.
        property bool following: true
        onMovementEnded: following = atYEnd

        // Up and down scroll a few lines; up at the top goes back to the toolbar/tabs, but a held key stops there.
        activeFocusOnTab: count > 0
        function scrollLines(lines) {
            contentY = Math.max(originY - topMargin, Math.min(contentY + lines * 28, originY + contentHeight - height + bottomMargin))
            following = atYEnd
        }
        // positionViewAtEnd stops short of the margin, which is not atYEnd.
        function showEnd() {
            positionViewAtEnd()
            contentY = Math.max(originY - topMargin, originY + contentHeight - height + bottomMargin)
        }
        Keys.onUpPressed: event => {
            event.accepted = !atYBeginning || event.isAutoRepeat
            if (!atYBeginning) scrollLines(-3)
        }
        Keys.onDownPressed: scrollLines(3)
        onCountChanged: {
            if (count === 0) following = true
            if (following && !bar.pressed) Qt.callLater(showEnd)
        }
        Component.onCompleted: showEnd()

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
