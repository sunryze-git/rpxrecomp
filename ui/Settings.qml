import QtQuick
import Cafe.Ui

// The settings, one section at a time under a row of section names.
Item {
    id: page
    property bool running: false
    property int section: 0
    readonly property var sections: [displayPage, graphicsPage, audioPage, controlsPage, appearancePage, consolePage, advancedPage]

    Segmented {
        id: names
        y: page.height < 540 ? Theme.s3 : Theme.s5
        anchors.horizontalCenter: parent.horizontalCenter
        label: "Settings section"
        model: ["Display", "Graphics", "Audio", "Controls", "Appearance", "Console", "Advanced"]
        currentIndex: page.section
        onActivated: index => {
            if (index === page.section) return
            flick.toTop()
            page.section = index
        }
    }

    ScrollPage {
        id: flick
        y: names.y + names.height + Theme.s3
        width: parent.width
        height: parent.height - y

        Loader {
            width: parent.width
            sourceComponent: page.sections[page.section]
        }
    }

    Component { id: displayPage; DisplaySettings {} }
    Component { id: graphicsPage; GraphicsSettings { running: page.running } }
    Component { id: audioPage; AudioSettings { running: page.running } }
    Component { id: controlsPage; ControlsSettings {} }
    Component { id: appearancePage; AppearanceSettings { running: page.running } }
    Component { id: consolePage; ConsoleSettings { running: page.running } }
    Component { id: advancedPage; AdvancedSettings { running: page.running } }
}
