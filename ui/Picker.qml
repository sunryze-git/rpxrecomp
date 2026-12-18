import QtQuick
import QtQuick.Controls.Basic

// One of a list of names: Left and Right step through it, pressing it opens the whole list.
CafeButton {
    id: control
    property var model: []
    property int currentIndex: -1
    property string label
    // Shown when currentIndex matches no name.
    property string placeholder
    // The user picks a name. The owner moves currentIndex.
    signal activated(int index)

    width: 240
    alignment: Text.AlignLeft
    rightPadding: Theme.s6 + Theme.s1
    text: model[currentIndex] ?? placeholder
    Accessible.name: label
    Accessible.description: text
    Keys.onLeftPressed: if (currentIndex > 0) activated(currentIndex - 1)
    Keys.onRightPressed: if (currentIndex + 1 < model.length) activated(currentIndex + 1)
    onClicked: list.open()

    // Ensure long selected names elide cleanly before the right chevron.
    contentItem: Text {
        text: control.text
        color: !control.enabled ? Theme.muted : Theme.ink
        opacity: control.enabled ? 1 : 0.7
        font.pixelSize: Theme.tLabel
        font.weight: Font.Medium
        horizontalAlignment: Text.AlignLeft
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    Canvas {
        id: chevron
        anchors.right: parent.right
        anchors.rightMargin: Theme.s3 + 2
        anchors.verticalCenter: parent.verticalCenter
        width: 12
        height: 8
        Accessible.ignored: true
        readonly property color strokeColor: !control.enabled ? Theme.muted
                                           : control.hovered || control.activeFocus || list.opened ? Theme.ink
                                           : Theme.muted
        onStrokeColorChanged: requestPaint()
        onVisibleChanged: if (visible) requestPaint()
        onPaint: {
            const ctx = getContext("2d")
            ctx.reset()
            ctx.strokeStyle = strokeColor
            ctx.lineWidth = 1.75
            ctx.lineCap = "round"
            ctx.lineJoin = "round"
            ctx.beginPath()
            ctx.moveTo(2, 2)
            ctx.lineTo(6, 6)
            ctx.lineTo(10, 2)
            ctx.stroke()
        }
    }

    Popup {
        id: list
        y: control.height + Theme.s1
        width: control.width
        height: Math.min(view.contentHeight + 2 * Theme.s1, 320)
        margins: Theme.s2
        padding: Theme.s1
        focus: true
        onOpened: {
            view.currentIndex = Math.max(0, control.currentIndex)
            view.positionViewAtIndex(view.currentIndex, ListView.Center)
            view.forceActiveFocus()
        }
        onClosed: control.forceActiveFocus()
        background: Rectangle {
            color: Theme.raised
            radius: Theme.rControl
            border.color: Theme.hairlineStrong
        }
        contentItem: ListView {
            id: view
            clip: true
            model: control.model
            keyNavigationEnabled: true
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: CafeScrollBar { bottomPadding: Theme.s2 }
            function choose(index) {
                list.close()
                if (index !== control.currentIndex) control.activated(index)
            }
            Keys.onReturnPressed: choose(currentIndex)
            Keys.onEnterPressed: choose(currentIndex)
            Keys.onSpacePressed: choose(currentIndex)
            Keys.onBackPressed: list.close()
            delegate: Rectangle {
                id: entry
                required property string modelData
                required property int index
                readonly property bool chosen: entry.index === control.currentIndex
                width: ListView.view.width - Theme.s3
                height: 36
                radius: Theme.rSmall
                color: entry.ListView.isCurrentItem && view.activeFocus ? Theme.selected
                     : hover.hovered ? Theme.hovered : "transparent"
                Rectangle {
                    visible: entry.chosen
                    x: 4
                    anchors.verticalCenter: parent.verticalCenter
                    width: 3
                    height: 16
                    radius: 1.5
                    color: Theme.accent
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    x: Theme.s3 + 2
                    width: parent.width - 2 * Theme.s3 - 2
                    text: entry.modelData
                    color: entry.chosen ? Theme.ink : Theme.muted
                    font.pixelSize: Theme.tBody
                    font.weight: entry.chosen ? Font.DemiBold : Font.Normal
                    elide: Text.ElideRight
                }
                HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: view.choose(entry.index) }
            }
        }
    }
}
