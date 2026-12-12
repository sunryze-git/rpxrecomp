import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// The settings, one section at a time under a row of section names.
Item {
    id: page
    property bool running: false
    property int section: 0
    readonly property var sections: [displayPage, graphicsPage, audioPage, controlsPage, appearancePage, advancedPage]

    Segmented {
        id: names
        y: page.height < 540 ? Theme.s3 : Theme.s5
        anchors.horizontalCenter: parent.horizontalCenter
        label: "Settings section"
        model: ["Display", "Graphics", "Audio", "Controls", "Appearance", "Advanced"]
        currentIndex: page.section
        onActivated: index => {
            if (index === page.section) return
            scroll.stop()
            flick.cancelFlick()
            page.section = index
            flick.contentY = 0
        }
    }

    Flickable {
        id: flick
        y: names.y + names.height + Theme.s3
        width: parent.width
        height: parent.height - y
        contentHeight: content.height + Theme.s6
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

        Loader {
            id: content
            width: Math.min(flick.width - 2 * Theme.s6, 840)
            x: Math.max(Theme.s6, (flick.width - width) / 2)
            sourceComponent: page.sections[page.section]
        }
    }

    // Keyboard and controller navigation can reach a row below the fold: scroll it into view.
    Connections {
        target: page.Window.window
        function onActiveFocusItemChanged() {
            const item = page.Window.window.activeFocusItem
            let inside = false
            for (let parent = item; parent && !inside; parent = parent.parent) inside = parent === content
            if (!inside) return
            scroll.stop()
            const top = item.mapToItem(flick.contentItem, 0, 0).y - Theme.s4
            const bottom = top + item.height + 2 * Theme.s4
            if (top < flick.contentY) flick.contentY = Math.max(0, top)
            else if (bottom > flick.contentY + flick.height)
                flick.contentY = Math.min(flick.contentHeight - flick.height, bottom - flick.height)
        }
    }

    Component { id: displayPage; DisplaySettings {} }
    Component { id: graphicsPage; GraphicsSettings { running: page.running } }
    Component { id: audioPage; AudioSettings {} }
    Component { id: controlsPage; ControlsSettings {} }
    Component { id: appearancePage; AppearanceSettings {} }
    Component { id: advancedPage; AdvancedSettings { running: page.running } }
}
