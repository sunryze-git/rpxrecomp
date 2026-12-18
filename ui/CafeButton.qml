import QtQuick
import QtQuick.Controls.Basic

Button {
    id: control
    property bool primary: false
    property bool danger: false
    // No fill or border until hovered, for actions that should not compete with the main one.
    property bool quiet: false
    // Quieter label at rest that lifts on hover or keyboard/controller focus.
    property bool subtle: false
    property int alignment: Text.AlignHCenter

    implicitHeight: Theme.controlHeight
    leftPadding: Theme.s4
    rightPadding: Theme.s4
    activeFocusOnTab: true
    Keys.onReturnPressed: if (enabled) clicked()
    Keys.onEnterPressed: if (enabled) clicked()
    readonly property bool accented: primary && enabled
    readonly property bool activeVisual: hovered || down || activeFocus

    contentItem: Text {
        text: control.text
        color: !control.enabled ? Theme.muted
             : control.accented ? Theme.accentInk
             : control.danger ? Theme.danger
             : control.subtle && !control.activeVisual ? Theme.muted
             : Theme.ink
        opacity: control.enabled ? 1 : 0.7
        font.pixelSize: Theme.tLabel
        font.weight: Font.Medium
        horizontalAlignment: control.alignment
        verticalAlignment: Text.AlignVCenter
    }
    background: Rectangle {
        radius: Theme.rControl
        border.color: control.accented || control.quiet ? "transparent"
                    : control.danger && control.enabled ? Theme.dangerBorder
                    : Theme.controlBorder
        color: control.accented
            ? (control.down ? Qt.darker(Theme.accent, 1.15) : control.hovered ? Qt.lighter(Theme.accent, 1.08) : Theme.accent)
            : control.danger && control.enabled && (control.hovered || control.down)
            ? (control.down ? Qt.alpha(Theme.danger, 0.24) : Theme.dangerSoft)
            : control.quiet && !control.hovered && !control.down ? "transparent"
            : (control.down ? Theme.pressed : control.hovered ? Theme.hovered : Theme.raised2)
        Behavior on color { ColorAnimation { duration: 100 } }

        FocusRing { visible: control.activeFocus }
    }
    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
