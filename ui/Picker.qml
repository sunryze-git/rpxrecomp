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
    text: model[currentIndex] ?? placeholder
    Accessible.name: label
    Accessible.description: text
    Keys.onLeftPressed: if (currentIndex > 0) activated(currentIndex - 1)
    Keys.onRightPressed: if (currentIndex + 1 < model.length) activated(currentIndex + 1)
    onClicked: list.open()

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
                width: ListView.view.width - Theme.s3
                height: 36
                radius: Theme.rSmall
                color: entry.ListView.isCurrentItem && view.activeFocus ? Theme.selected
                     : hover.hovered ? Theme.hovered : "transparent"
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    x: Theme.s3
                    width: parent.width - 2 * Theme.s3
                    text: entry.modelData
                    color: Theme.ink
                    font.pixelSize: Theme.tBody
                    font.weight: entry.index === control.currentIndex ? Font.DemiBold : Font.Normal
                    elide: Text.ElideRight
                }
                HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: view.choose(entry.index) }
            }
        }
    }
}
