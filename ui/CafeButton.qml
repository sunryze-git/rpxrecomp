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
    // For a button that turns something on and stays pressed while it is.
    property bool chosen: false
    // Goes to another page.
    property bool link: false
    // An Icon's name, before the text or alone.
    property string symbol
    // The controller button that does the same, shown after the text while a controller is used.
    property string padButton
    property int alignment: Text.AlignHCenter

    readonly property bool bare: text.length === 0
    implicitHeight: Theme.controlHeight
    implicitWidth: bare ? implicitHeight : leftPadding + content.implicitWidth + rightPadding
    leftPadding: bare ? 0 : quiet ? Theme.s2 + 2 : Theme.s3 + 2
    rightPadding: leftPadding
    // The label's row starts on a whole pixel at any scale.
    topPadding: 0
    bottomPadding: 0
    activeFocusOnTab: true
    // A held key presses once, also when the focus moves to another button meanwhile.
    Keys.onReturnPressed: event => { if (enabled && !event.isAutoRepeat) clicked() }
    Keys.onEnterPressed: event => { if (enabled && !event.isAutoRepeat) clicked() }
    Keys.onPressed: event => { if (event.key === Qt.Key_Space && event.isAutoRepeat) event.accepted = true }
    Keys.onReleased: event => { if (event.key === Qt.Key_Space && event.isAutoRepeat) event.accepted = true }
    readonly property bool accented: primary && enabled
    readonly property bool activeVisual: hovered || down || activeFocus
    readonly property color tone: !enabled ? Theme.muted
                                : accented ? Theme.fillInk
                                : chosen || link ? Theme.accentText
                                : danger ? Theme.danger
                                : subtle && !activeVisual ? Theme.muted
                                : quiet && !activeVisual ? Theme.label
                                : Theme.ink

    contentItem: Item {
        id: content
        readonly property real gap: icon.visible && !control.bare ? 7 : 0
        implicitWidth: (icon.visible ? icon.width : 0) + gap + (control.bare ? 0 : label.implicitWidth)
                       + (badge.visible ? badge.width + 7 : 0)
        implicitHeight: label.implicitHeight
        opacity: control.enabled ? 1 : 0.6
        Icon {
            id: icon
            visible: control.symbol.length > 0
            x: control.alignment === Text.AlignLeft ? 0 : Math.round((parent.width - Math.min(parent.width, content.implicitWidth)) / 2)
            anchors.verticalCenter: parent.verticalCenter
            name: control.symbol
            size: control.symbol === "play" || control.symbol === "stop" ? 14 : control.bare ? 18 : 16
            color: control.tone
        }
        ControlLabel {
            id: label
            visible: !control.bare
            x: icon.visible ? icon.x + icon.width + content.gap : 0
            width: icon.visible ? Math.min(implicitWidth, parent.width - x) : parent.width
            anchors.verticalCenter: parent.verticalCenter
            text: control.text
            color: control.tone
            font.pixelSize: Theme.tBody
            font.weight: control.primary ? Font.DemiBold : Font.Medium
            horizontalAlignment: control.alignment
            elide: Text.ElideRight
        }
        Rectangle {
            id: badge
            visible: control.padButton.length > 0 && Preferences.controllerInput
            x: label.x + label.width + 7
            anchors.verticalCenter: parent.verticalCenter
            width: 18
            height: 18
            radius: 9
            color: "transparent"
            border.color: Theme.controlEdge
            ControlLabel {
                anchors.centerIn: parent
                text: control.padButton
                color: control.tone
                font.pixelSize: Theme.tSmall
                font.weight: Font.DemiBold
            }
        }
    }
    background: Rectangle {
        radius: Theme.rControl
        border.color: control.accented ? Theme.fillEdge
                    : control.quiet || control.chosen ? "transparent"
                    : control.danger && control.enabled ? Theme.dangerBorder
                    : Theme.controlBorder
        color: control.accented ? Theme.fill : control.chosen ? Theme.accentSoft : "transparent"

        // Away from the label's color, so that it stays readable.
        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            color: control.accented ? Qt.alpha(Theme.fillInk.r > 0.5 ? "black" : "white", control.down ? 0.2 : 0.1)
                 : control.danger ? Qt.alpha(Theme.danger, control.down ? 0.18 : 0.09)
                 : control.down ? Theme.pressed : Theme.hovered
            opacity: control.enabled && (control.hovered || control.down) ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: 100 } }
        }
        FocusRing { visible: control.activeFocus }
    }
    HoverHandler { cursorShape: Qt.PointingHandCursor }
}
