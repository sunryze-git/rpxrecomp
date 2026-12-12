import QtQuick
import QtQuick.Controls.Basic

// A whole number typed in a box.
TextField {
    id: field
    property string label
    property int value: 0
    signal edited(int value)
    width: 96
    height: Theme.controlHeight
    Accessible.name: label
    color: Theme.ink
    font.pixelSize: Theme.tBody
    horizontalAlignment: Text.AlignRight
    background: Rectangle {
        color: Theme.raised2
        radius: Theme.rSmall
        border.color: field.activeFocus ? Theme.accent : Theme.controlEdge
    }
    // Not bound, so clearing the box to type a new number does not put the old one back.
    Component.onCompleted: text = value
    onValueChanged: if (Number(text) !== value) text = value
    validator: IntValidator { bottom: 0; top: 100000 }
    onTextEdited: edited(text.length ? Number(text) : 0)
}
