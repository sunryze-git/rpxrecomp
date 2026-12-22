import QtQuick
import Cafe.Ui

// Why the controls below it wait.
Item {
    property alias text: label.text
    visible: text.length > 0
    width: parent ? parent.width : 0
    implicitHeight: visible ? card.height + Theme.s4 : 0
    Rectangle {
        id: card
        width: parent.width
        height: label.implicitHeight + 2 * Theme.s3
        radius: Theme.rControl
        color: Theme.raised2
        border.color: Theme.hairlineStrong
        Text {
            id: label
            x: Theme.s4
            width: parent.width - 2 * Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.ink
            font.pixelSize: Theme.tBody
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
        }
    }
}
