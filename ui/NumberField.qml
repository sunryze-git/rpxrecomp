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
    leftPadding: Theme.s3
    rightPadding: Theme.s3
    Accessible.name: label
    color: Theme.ink
    selectionColor: Theme.accent
    selectedTextColor: Theme.accentInk
    font.pixelSize: Theme.tBody
    font.features: { "tnum": 1 }
    horizontalAlignment: Text.AlignRight
    verticalAlignment: TextInput.AlignVCenter
    background: Rectangle {
        color: Theme.raised2
        radius: Theme.rSmall
        border.color: field.activeFocus ? Theme.accent : Theme.controlEdge
        FocusRing { visible: field.activeFocus }
    }
    // Not bound, so clearing the box to type a new number does not put the old one back.
    Component.onCompleted: text = value
    onValueChanged: if (Number(text) !== value) text = value
    validator: IntValidator { bottom: 0; top: 100000 }
    onTextEdited: edited(text.length ? Number(text) : 0)
}
