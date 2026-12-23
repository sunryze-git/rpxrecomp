import QtQuick
import Cafe.Ui

// The parts of a page, one shown at a time, as a row of names over a line.
Item {
    id: control
    property var model: []
    property int currentIndex: 0
    property string label
    signal activated(int index)
    // Closer together where the row is short of room.
    readonly property real names: {
        let sum = 0
        for (const item of row.children) if (item.isTab) sum += item.width
        return sum
    }
    width: parent ? parent.width : 0
    height: 42
    activeFocusOnTab: true
    Accessible.role: Accessible.PageTabList
    Accessible.name: label
    Accessible.description: model[currentIndex] ?? ""
    // Left on the first one leaves, but a held key stops there.
    Keys.onLeftPressed: event => {
        event.accepted = currentIndex > 0 || event.isAutoRepeat
        if (currentIndex > 0) activated(currentIndex - 1)
    }
    Keys.onRightPressed: if (currentIndex + 1 < model.length) activated(currentIndex + 1)

    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Theme.hairline
    }
    Row {
        id: row
        height: parent.height
        spacing: Math.max(Theme.s2, Math.min(Theme.s5, Math.floor((control.width - control.names) / Math.max(1, control.model.length - 1))))
        Repeater {
            id: repeater
            model: control.model
            delegate: Item {
                id: tab
                required property string modelData
                required property int index
                readonly property bool isTab: true
                readonly property bool selected: control.currentIndex === index
                // As wide as the heavier weight, so choosing a tab moves nothing.
                width: Math.ceil(widest.advanceWidth)
                height: row.height
                Accessible.role: Accessible.PageTab
                Accessible.name: modelData
                Accessible.selected: selected
                Accessible.onPressAction: control.activated(index)
                TextMetrics {
                    id: widest
                    text: tab.modelData
                    font.family: label.font.family
                    font.pixelSize: label.font.pixelSize
                    font.weight: Font.DemiBold
                }
                ControlLabel {
                    id: label
                    anchors.verticalCenter: parent.verticalCenter
                    text: tab.modelData
                    color: tab.selected ? Theme.accentText : hover.hovered ? Theme.ink : Theme.muted
                    font.pixelSize: Theme.tLabel
                    font.weight: tab.selected ? Font.DemiBold : Font.Medium
                }
                Rectangle {
                    visible: tab.selected
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: 2
                    color: Theme.accent
                }
                Rectangle {
                    x: -Theme.s1
                    width: parent.width + 2 * Theme.s1
                    height: 28
                    anchors.verticalCenter: parent.verticalCenter
                    radius: Theme.rControl
                    color: "transparent"
                    FocusRing { gap: 0; visible: tab.selected && control.activeFocus }
                }
                HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: { control.activated(tab.index); control.forceActiveFocus() } }
            }
        }
    }
}
