import QtQuick
import Cafe.Ui

Rectangle {
    id: card
    property alias text: label.text
    property bool success: false

    width: parent.width
    implicitHeight: label.implicitHeight + Theme.s3 * 2
    radius: Theme.rSmall
    color: success ? Theme.raised2 : Theme.dangerSoft
    border.color: success ? Theme.hairlineStrong : Theme.dangerBorder
    Accessible.role: Accessible.AlertMessage

    Text {
        id: label
        anchors.left: parent.left
        anchors.leftMargin: Theme.s4
        anchors.right: parent.right
        anchors.rightMargin: Theme.s4
        anchors.verticalCenter: parent.verticalCenter
        textFormat: Text.PlainText
        color: card.success ? Theme.ink : Theme.danger
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }
}
