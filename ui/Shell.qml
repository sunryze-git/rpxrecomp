import QtQuick
import Cafe.Ui

// The manager: a top bar with the sections, and the current section below it.
Item {
    id: shell
    property alias page: nav.current
    property bool running: false
    property bool starting: false
    property string runningTitle
    property string runningId
    signal launch(string titleId, string name)
    signal resume
    signal stop

    QtObject {
        id: nav
        property int current: 0
    }

    // Controller and keyboard navigation: up and down walk the page's controls, B steps back to the
    // tabs and then closes the menu, and L and R change tabs.
    function inPage(item) {
        for (let parent = item; parent; parent = parent.parent)
            if (parent === pages) return true
        return false
    }
    function focusTab() { tabItems.itemAt(nav.current).forceActiveFocus(Qt.BacktabFocusReason) }
    function step(forward) {
        const current = Window.window.activeFocusItem
        const from = current && inPage(current) ? current : pages.item
        const next = from?.nextItemInFocusChain(forward)
        if (next && inPage(next)) next.forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
        else if (!forward) focusTab()
    }
    function switchTab(by) {
        nav.current = Math.max(0, Math.min(tabItems.count - 1, nav.current + by))
        focusTab()
    }
    Keys.onPressed: event => {
        event.accepted = true
        if (event.key === Qt.Key_Down) step(true)
        else if (event.key === Qt.Key_Up) step(false)
        else if (event.key === Qt.Key_PageUp) switchTab(-1)
        else if (event.key === Qt.Key_PageDown) switchTab(1)
        else if (event.key === Qt.Key_Back) {
            const current = Window.window.activeFocusItem
            if (current && inPage(current)) focusTab()
            else if (running) resume()
        } else event.accepted = false
    }

    Item {
        id: bar
        width: parent.width
        height: 64

        Text {
            id: brand
            x: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            text: "Cafe"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }

        Row {
            id: tabs
            x: brand.x + brand.width + Theme.s5
            height: parent.height
            Repeater {
                id: tabItems
                model: ["Library", "NAND", "Settings", "Logs"]
                delegate: Item {
                    id: tab
                    required property string modelData
                    required property int index
                    readonly property bool selected: nav.current === index
                    width: label.implicitWidth + 2 * Theme.s4
                    height: tabs.height
                    activeFocusOnTab: true
                    Keys.onReturnPressed: nav.current = index
                    Keys.onSpacePressed: nav.current = index
                    Keys.onDownPressed: shell.step(true)
                    Keys.onLeftPressed: tabItems.itemAt(Math.max(0, index - 1)).forceActiveFocus()
                    Keys.onRightPressed: tabItems.itemAt(Math.min(tabItems.count - 1, index + 1)).forceActiveFocus()
                    Accessible.role: Accessible.PageTab
                    Accessible.name: modelData
                    Accessible.selected: selected
                    Accessible.onPressAction: nav.current = index

                    Text {
                        id: label
                        anchors.centerIn: parent
                        text: tab.modelData
                        color: tab.selected ? Theme.ink : Theme.muted
                        font.pixelSize: Theme.tLabel
                        font.weight: Font.Medium
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        width: parent.width - Theme.s2
                        height: 36
                        radius: Theme.rControl
                        color: "transparent"
                        FocusRing { visible: tab.activeFocus; radius: parent.radius }
                    }
                    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: { nav.current = tab.index; tab.forceActiveFocus() } }
                }
            }
        }

        Rectangle {
            readonly property Item target: tabItems.count > nav.current ? tabItems.itemAt(nav.current) : null
            y: bar.height - 2
            height: 2
            radius: 1
            color: Theme.accent
            x: target ? tabs.x + target.x + Theme.s4 : 0
            width: target ? target.width - 2 * Theme.s4 : 0
            Behavior on x { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
            Behavior on width { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
        }

        Row {
            anchors.right: parent.right
            anchors.rightMargin: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2

            Row {
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s2
                rightPadding: Theme.s2
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 8
                    height: 8
                    radius: 4
                    Accessible.ignored: true
                    color: shell.running || NandStore.exists ? Theme.good : Theme.danger
                }
                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.min(implicitWidth, Math.max(0, shell.width - tabs.x - tabs.width - (shell.running ? 310 : 150)))
                    elide: Text.ElideRight
                    visible: width > 40
                    text: shell.running ? shell.runningTitle : NandStore.exists ? "NAND ready" : "No NAND"
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                }
            }
            CafeButton {
                visible: shell.running
                text: "Resume"
                primary: true
                onClicked: shell.resume()
            }
            CafeButton {
                visible: shell.running
                text: "Stop"
                danger: true
                quiet: true
                onClicked: shell.stop()
            }
            CafeButton {
                text: "Quit"
                quiet: true
                onClicked: Qt.quit()
            }
        }

        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Theme.hairline
        }
    }

    Loader {
        id: pages
        y: bar.height
        width: parent.width
        height: parent.height - bar.height
        sourceComponent: [library, nandPage, settingsPage, logsPage][nav.current]
        onLoaded: { item.opacity = 0; fade.restart() }
        NumberAnimation { id: fade; target: pages.item; property: "opacity"; to: 1; duration: 140 }
    }
    Component {
        id: library
        Library {
            running: shell.running
            runningId: shell.runningId
            starting: shell.starting
            onLaunch: (id, name) => shell.launch(id, name)
            onResume: shell.resume()
        }
    }
    Component { id: nandPage; Nand { running: shell.running || shell.starting } }
    Component { id: settingsPage; Settings { running: shell.running || shell.starting } }
    Component { id: logsPage; Logs {} }
}
