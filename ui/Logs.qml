import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

ListView {
    id: log
    leftMargin: Theme.s6
    rightMargin: Theme.s6
    topMargin: Theme.s5
    bottomMargin: Theme.s5
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: CafeScrollBar { focused: log.activeFocus }
    model: LogModel
    // Follows the newest line until the reader scrolls up.
    property bool following: true
    onMovementEnded: following = atYEnd

    // Up and down scroll a few lines; up at the top goes back to the tabs.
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
        text: "Nothing logged yet"
        color: Theme.muted
        font.pixelSize: Theme.tBody
    }

    delegate: Row {
        required property string time
        required property string text
        required property bool error
        height: 28
        spacing: Theme.s4
        Text {
            text: parent.time
            width: 72
            color: Theme.muted
            opacity: 0.75
            font.family: "monospace"
            font.pixelSize: Theme.tBody
        }
        Text {
            text: parent.text
            width: log.width - log.leftMargin - log.rightMargin - 72 - Theme.s4
            color: parent.error ? Theme.danger : Theme.ink
            font.family: "monospace"
            font.pixelSize: Theme.tBody
            elide: Text.ElideRight
        }
    }
}
