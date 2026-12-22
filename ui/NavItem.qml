import QtQuick
import Cafe.Ui

// One line of the sidebar.
Item {
    id: item
    property string symbol
    property string text
    property bool selected: false
    signal triggered
    width: parent ? parent.width : 0
    height: 42
    Accessible.role: Accessible.Button
    Accessible.name: text
    Accessible.selected: selected
    Accessible.onPressAction: triggered()
    Keys.onReturnPressed: triggered()
    Keys.onEnterPressed: triggered()
    Keys.onSpacePressed: triggered()

    readonly property color tone: selected ? Theme.accentText : hover.hovered ? Theme.ink : Theme.label

    Rectangle {
        anchors.fill: parent
        radius: Theme.rControl
        color: item.selected ? Theme.accentSoft : tap.pressed ? Theme.pressed : hover.hovered ? Theme.hovered : "transparent"
        FocusRing { gap: 0; visible: item.activeFocus }
    }
    Icon {
        x: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        name: item.symbol
        size: 18
        color: item.tone
    }
    ControlLabel {
        x: Theme.s3 + 18 + 11
        width: parent.width - x - Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        text: item.text
        color: item.tone
        font.pixelSize: Theme.tNav
        font.weight: item.selected ? Font.DemiBold : Font.Medium
        font.letterSpacing: -0.12
        elide: Text.ElideRight
    }
    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    TapHandler { id: tap; onTapped: item.triggered() }
}
