import QtQuick
import Cafe.Ui

// The way between pages, always in the same place: the pages at the top, quitting at the bottom, and above
// that a hidden build or a waiting restart.
Rectangle {
    id: sidebar
    property int current: 0
    property bool showBuild: false
    property bool showRestart: false
    signal picked(int page)
    signal entered
    signal quit
    color: Theme.rail

    readonly property var pages: [
        { page: 0, symbol: "library", text: "Library" },
        { page: 2, symbol: "storage", text: "Storage" },
        { page: 3, symbol: "settings", text: "Settings" },
        { page: 4, symbol: "logs", text: "Logs" }
    ]
    // A game's settings belong to the Library.
    readonly property int currentRow: Math.max(0, pages.findIndex(entry => entry.page === (current === 1 ? 0 : current)))

    function focusPage() { items.itemAt(currentRow).link.forceActiveFocus(Qt.BacktabFocusReason) }
    function pick(row) {
        picked(pages[Math.max(0, Math.min(pages.length - 1, row))].page)
        focusPage()
    }
    function step(by) {
        const stops = []
        for (let i = 0; i < pages.length; ++i) stops.push(items.itemAt(i).link)
        for (const item of [buildItem, restartItem, quitItem])
            if (item.visible) stops.push(item)
        const from = stops.findIndex(item => item.activeFocus)
        const to = Math.max(0, Math.min(stops.length - 1, from + by))
        if (to === from) return
        if (to < pages.length) pick(to)
        else stops[to].forceActiveFocus(by > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason)
    }
    Keys.onUpPressed: step(-1)
    Keys.onDownPressed: step(1)
    Keys.onRightPressed: entered()

    Item {
        width: parent.width
        height: Theme.headerHeight
        Icon {
            id: mark
            x: 23
            anchors.verticalCenter: parent.verticalCenter
            name: "cafe"
            size: 24
            color: Theme.accentText
        }
        ControlLabel {
            x: mark.x + mark.width + 5
            anchors.verticalCenter: parent.verticalCenter
            text: "Cafe"
            color: Theme.ink
            font.pixelSize: 21
            font.weight: Font.DemiBold
            font.letterSpacing: -0.7
        }
    }
    Column {
        x: Theme.s3
        y: 76
        width: parent.width - 2 * Theme.s3
        Repeater {
            id: items
            model: sidebar.pages
            delegate: Item {
                id: entry
                required property var modelData
                required property int index
                readonly property alias link: link
                // The first two are what Cafe holds, the others are about Cafe.
                readonly property bool divided: index === 2
                width: parent.width
                height: link.height + Theme.s1 + (divided ? 29 : 0)
                Rectangle {
                    visible: entry.divided
                    x: Theme.s2 + 2
                    y: 12
                    width: parent.width - 2 * x
                    height: 1
                    color: Theme.hairline
                }
                NavItem {
                    id: link
                    y: entry.divided ? 29 : 0
                    symbol: entry.modelData.symbol
                    text: entry.modelData.text
                    selected: sidebar.currentRow === entry.index
                    // Selection changes before focus moves to the new page.
                    activeFocusOnTab: selected || activeFocus
                    onTriggered: {
                        const again = sidebar.current === entry.modelData.page
                        sidebar.pick(entry.index)
                        if (again && !Preferences.pointerInput) sidebar.entered()
                    }
                }
            }
        }
    }

    Column {
        x: Theme.s3
        width: parent.width - 2 * Theme.s3
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 14
        spacing: 2

        NavItem {
            id: buildItem
            visible: sidebar.showBuild
            height: 38
            activeFocusOnTab: true
            symbol: "progress"
            text: NandStore.progressIndeterminate ? "Compiling…" : "Compiling " + NandStore.progressPercent + "%"
            onTriggered: NandStore.showProgress()
        }
        Text {
            visible: sidebar.showRestart
            leftPadding: Theme.s3
            width: parent.width
            text: NandStore.restartNeeded ? "Cafe was updated" : "To apply settings"
            color: Theme.muted
            font.pixelSize: Theme.tSmall
            elide: Text.ElideRight
        }
        NavItem {
            id: restartItem
            visible: sidebar.showRestart
            height: 38
            activeFocusOnTab: true
            symbol: "restart"
            text: "Restart"
            Accessible.description: NandStore.restartNeeded ? "Cafe was updated" : "Applies settings"
            onTriggered: Preferences.restart()
        }
        Item {
            visible: sidebar.showBuild || sidebar.showRestart
            width: parent.width
            height: 13
            Rectangle {
                x: Theme.s2 + 2
                y: 6
                width: parent.width - 2 * x
                height: 1
                color: Theme.hairline
            }
        }
        NavItem {
            id: quitItem
            activeFocusOnTab: true
            symbol: "quit"
            text: "Quit Cafe"
            onTriggered: sidebar.quit()
        }
    }
    Rectangle {
        anchors.right: parent.right
        width: 1
        height: parent.height
        color: Theme.hairline
    }
}
