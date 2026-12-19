import QtQuick
import Cafe.Ui

// The settings, one section at a time under a row of section names.
Item {
    id: page
    property bool running: false
    property int section: 0
    readonly property var sectionNames: ["Display", "Graphics", "Audio", "Controls", "Appearance", "Console", "Advanced"]
    readonly property var sections: [displayPage, graphicsPage, audioPage, controlsPage, appearancePage, consolePage, advancedPage]
    readonly property bool compactNav: page.width < names.implicitWidth + 2 * Theme.s5
    onCompactNavChanged: {
        if (names.activeFocus || sectionPicker.activeFocus)
            (compactNav ? sectionPicker : names).forceActiveFocus()
    }

    function selectSection(index) {
        if (index === page.section) return
        flick.toTop()
        page.section = index
    }

    Segmented {
        id: names
        visible: !page.compactNav
        y: page.height < 540 ? Theme.s3 : Theme.s5
        anchors.horizontalCenter: parent.horizontalCenter
        label: "Settings section"
        model: page.sectionNames
        currentIndex: page.section
        onActivated: index => page.selectSection(index)
    }

    Picker {
        id: sectionPicker
        visible: page.compactNav
        y: page.height < 540 ? Theme.s3 : Theme.s5
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(280, page.width - 2 * Theme.s5)
        label: "Settings section"
        model: page.sectionNames
        currentIndex: page.section
        onActivated: index => page.selectSection(index)
    }

    ScrollPage {
        id: flick
        y: (page.compactNav ? sectionPicker.y + sectionPicker.height : names.y + names.height) + Theme.s3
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
