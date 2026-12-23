import QtQuick
import Cafe.Ui

// The settings, one section at a time under their names.
Item {
    id: page
    property bool running: false
    property int section: 0
    readonly property var sectionNames: ["Display", "Graphics", "Audio", "Controls", "Appearance", "Console", "Advanced"]
    readonly property var sections: [displayPage, graphicsPage, audioPage, controlsPage, appearancePage, consolePage, advancedPage]
    readonly property int gutter: Theme.gutter(width)

    function focusFirst() {
        names.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    // The Shell.
    required property var host
    property alias pageHeader: header

    PageHeader { id: header; text: "Settings"; shell: page.host }
    Tabs {
        id: names
        x: page.gutter
        y: header.height - Theme.s2
        width: page.width - 2 * page.gutter
        label: "Settings section"
        model: page.sectionNames
        currentIndex: page.section
        onActivated: index => {
            if (index === page.section) return
            flick.toTop()
            page.section = index
        }
    }

    ScrollPage {
        id: flick
        y: names.y + names.height
        width: parent.width
        height: parent.height - y
        topMargin: Theme.s2

        Loader {
            width: parent.width
            sourceComponent: page.sections[page.section]
        }
        Text {
            topPadding: Theme.s5
            text: "Cafe " + Qt.application.version
            color: Theme.muted
            font.pixelSize: Theme.tBody
        }
    }

    Component { id: displayPage; DisplaySettings {} }
    Component { id: graphicsPage; GraphicsSettings { running: page.running } }
    Component { id: audioPage; AudioSettings { running: page.running } }
    Component { id: controlsPage; ControlsSettings {} }
    Component { id: appearancePage; AppearanceSettings {} }
    Component { id: consolePage; ConsoleSettings { running: page.running } }
    Component { id: advancedPage; AdvancedSettings { running: page.running } }
}
