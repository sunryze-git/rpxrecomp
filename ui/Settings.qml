import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// The settings, one section at a time under a row of section names.
Item {
    id: page
    property bool running: false
    property int section: 0
    readonly property var sections: [displayPage, audioPage, controlsPage, appearancePage, advancedPage]

    Segmented {
        id: names
        y: Theme.s4
        anchors.horizontalCenter: parent.horizontalCenter
        label: "Settings section"
        model: ["Display", "Audio", "Controls", "Appearance", "Advanced"]
        currentIndex: page.section
        onActivated: index => { page.section = index; flick.contentY = 0 }
    }

    Flickable {
        id: flick
        y: names.y + names.height + Theme.s2
        width: parent.width
        height: parent.height - y
        contentHeight: content.height + Theme.s6
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar {}

        Loader {
            id: content
            width: Math.min(flick.width - 2 * Theme.s6, 760)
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
            const top = item.mapToItem(flick.contentItem, 0, 0).y - Theme.s4
            const bottom = top + item.height + 2 * Theme.s4
            if (top < flick.contentY) flick.contentY = Math.max(0, top)
            else if (bottom > flick.contentY + flick.height)
                flick.contentY = Math.min(flick.contentHeight - flick.height, bottom - flick.height)
        }
    }

    Component { id: displayPage; DisplaySettings {} }
    Component { id: audioPage; AudioSettings {} }
    Component { id: controlsPage; ControlsSettings {} }
    Component { id: appearancePage; AppearanceSettings {} }
    Component { id: advancedPage; AdvancedSettings { running: page.running } }
}
