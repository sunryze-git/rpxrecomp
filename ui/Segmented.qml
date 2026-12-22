import QtQuick

Item {
    id: control
    property var model: []
    property int currentIndex: 0
    property string label
    // The user picks a segment. The owner moves currentIndex, so it can stay bound to a preference.
    signal activated(int index)
    implicitHeight: Theme.controlHeight
    implicitWidth: row.implicitWidth + 2 * Theme.s1
    activeFocusOnTab: true
    Accessible.role: Accessible.Grouping
    Accessible.name: label
    Accessible.description: model[currentIndex] ?? ""
    Keys.onLeftPressed: activated(Math.max(0, currentIndex - 1))
    Keys.onRightPressed: activated(Math.min(model.length - 1, currentIndex + 1))

    Rectangle {
        id: track
        anchors.fill: parent
        radius: Theme.rControl
        color: Theme.raised2
        border.color: Theme.hairline
        FocusRing { visible: control.activeFocus }
    }
    Rectangle {
        readonly property Item target: repeater.count > control.currentIndex ? repeater.itemAt(control.currentIndex) : null
        y: Theme.s1
        height: parent.height - 2 * Theme.s1
        radius: Math.max(0, Theme.rControl - Theme.s1)
        color: Theme.selected
        x: target ? row.x + target.x : 0
        width: target ? target.width : 0
        Behavior on x { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
        Behavior on width { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
    }
    Row {
        id: row
        x: Theme.s1
        y: Theme.s1
        height: parent.height - 2 * Theme.s1
        Repeater {
            id: repeater
            model: control.model
            delegate: Item {
                required property string modelData
                required property int index
                width: Math.max(56, label.implicitWidth + 2 * Theme.s4)
                height: row.height
                Accessible.role: Accessible.RadioButton
                Accessible.name: modelData
                Accessible.checked: control.currentIndex === index
                Accessible.onPressAction: control.activated(index)
                ControlLabel {
                    id: label
                    anchors.centerIn: parent
                    text: parent.modelData
                    font.pixelSize: Theme.tBody
                    font.weight: control.currentIndex === parent.index ? Font.DemiBold : Font.Medium
                    color: control.currentIndex === parent.index ? Theme.ink : Theme.muted
                }
                TapHandler { onTapped: { control.activated(parent.index); control.forceActiveFocus() } }
                HoverHandler { cursorShape: Qt.PointingHandCursor }
            }
        }
    }
}
