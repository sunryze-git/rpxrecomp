import QtQuick
import QtQuick.Controls.Basic

// Single-line text entry matching Cafe's control height and focus ring.
TextField {
    id: field
    implicitWidth: 210
    implicitHeight: Theme.controlHeight
    leftPadding: Theme.s3
    rightPadding: Theme.s3
    color: Theme.ink
    placeholderTextColor: Theme.muted
    selectionColor: Theme.accent
    selectedTextColor: Theme.accentInk
    font.pixelSize: Theme.tBody
    verticalAlignment: TextInput.AlignVCenter
    background: Rectangle {
        color: Theme.raised2
        radius: Theme.rSmall
        border.color: field.activeFocus ? Theme.accent : Theme.controlEdge
        FocusRing { visible: field.activeFocus }
    }
}
