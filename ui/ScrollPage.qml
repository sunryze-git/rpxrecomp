import QtQuick
import QtQuick.Controls.Basic

// A scrolling column of rows, at the page's left margin up to a readable width. The wheel scrolls smoothly, and a row
// that keyboard or controller focus reaches below the fold scrolls into view.
Flickable {
    id: flick
    property int maxWidth: 840
    default property alias content: column.data

    function holds(item) {
        for (let parent = item; parent; parent = parent.parent)
            if (parent === column) return true
        return false
    }
    // Below the last control that takes the focus there can be rows to read. Down goes on to them.
    Keys.onDownPressed: event => {
        const item = Window.window.activeFocusItem, end = Math.max(0, contentHeight - height)
        event.accepted = holds(item) && !holds(item.nextItemInFocusChain(true)) && contentY < end
        if (!event.accepted) return
        cancelFlick()
        scroll.to = Math.min(end, (scroll.running ? scroll.to : contentY) + height / 2)
        scroll.start()
    }

    function toTop() {
        scroll.stop()
        cancelFlick()
        contentY = 0
    }

    contentHeight: column.height + Theme.s6
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    onMovementStarted: scroll.stop()
    onHeightChanged: scroll.stop()
    onContentHeightChanged: scroll.stop()
    ScrollBar.vertical: CafeScrollBar {
        onPressedChanged: if (pressed) scroll.stop()
    }

    FrameAnimation {
        id: scroll
        property real to
        onTriggered: {
            const distance = to - flick.contentY
            if (Math.abs(distance) < 0.5) {
                flick.contentY = to
                stop()
            } else {
                flick.contentY += distance * (1 - Math.exp(-frameTime / 0.025))
            }
        }
    }
    MouseArea {
        parent: flick
        anchors.fill: parent
        acceptedButtons: Qt.NoButton
        cursorShape: undefined // Let the controls underneath choose the cursor.
        scrollGestureEnabled: false
        onWheel: event => {
            // Wayland can report both deltas for a high-resolution mouse wheel.
            if (!event.angleDelta.y) {
                scroll.stop()
                event.accepted = false
                return
            }
            // Accumulate two rows per notch even while the previous step is animating.
            const start = scroll.running ? scroll.to : flick.contentY
            const end = Math.max(0, flick.contentHeight - flick.height)
            scroll.to = Math.max(0, Math.min(end, start - event.angleDelta.y * 144 / 120))
            if (!scroll.running) {
                flick.cancelFlick()
                scroll.start()
            }
            event.accepted = true
        }
    }

    Column {
        id: column
        x: Theme.gutter(flick.width)
        width: Math.min(flick.width - 2 * x, flick.maxWidth)
    }

    Connections {
        target: flick.Window.window
        function onActiveFocusItemChanged() {
            const item = flick.Window.window.activeFocusItem
            if (!flick.holds(item)) return
            scroll.stop()
            const top = item.mapToItem(flick.contentItem, 0, 0).y - Theme.s4
            const bottom = top + item.height + 2 * Theme.s4
            if (top < flick.contentY) flick.contentY = Math.max(0, top)
            else if (bottom > flick.contentY + flick.height)
                flick.contentY = Math.min(flick.contentHeight - flick.height, bottom - flick.height)
        }
    }
}
