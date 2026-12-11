import QtQuick
import QtQuick.Controls.Basic

// A grid of title icons with a dock below it for the selected title.
Item {
    id: page
    signal launch(string title)
    property bool running: false
    property int current: 0

    readonly property real span: width - 2 * Theme.s6
    readonly property int labelHeight: 28
    readonly property int dockHeight: height < 640 ? 80 : 96
    readonly property real availableHeight: height - dockHeight - Theme.s5 - Theme.s3 - 12

    // The grid spans the same width as the bar and dock, with tiles of 120 px or more. Columns
    // are added until two rows fit, so a short window does not show one oversized row.
    readonly property var geometry: {
        const min = 12
        let columns = Math.max(3, Math.floor((span + min) / (148 + min)))
        for (; columns < 12; ++columns) {
            const size = (span - min * (columns - 1)) / columns
            const rows = Math.floor((availableHeight + min) / (size + labelHeight + min))
            if (rows >= 2 || size <= 120) break
        }
        const size = Math.floor((span - min * (columns - 1)) / columns)
        return { columns: columns, tile: size, gap: (span - size * columns) / (columns - 1) }
    }
    readonly property int columns: geometry.columns
    readonly property int tile: geometry.tile
    readonly property real gap: geometry.gap
    readonly property real row: tile + labelHeight + gap

    ListModel {
        id: titles
        ListElement { name: "Skyline Runner"; played: "Played 2 days ago"; hue: 0.60 }
        ListElement { name: "Paper Garden"; played: "Played last week"; hue: 0.40 }
        ListElement { name: "Tidepool"; played: "Never played"; hue: 0.52 }
        ListElement { name: "Ember Quest"; played: "Played 3 weeks ago"; hue: 0.04 }
        ListElement { name: "Night Market"; played: "Never played"; hue: 0.74 }
        ListElement { name: "Blockwright"; played: "Played yesterday"; hue: 0.12 }
        ListElement { name: "Lantern Hill"; played: "Never played"; hue: 0.94 }
        ListElement { name: "Salt Flats"; played: "Played 2 months ago"; hue: 0.55 }
        ListElement { name: "Orchard Keeper"; played: "Played last week"; hue: 0.30 }
        ListElement { name: "Static"; played: "Never played"; hue: 0.66 }
        ListElement { name: "Moth Light"; played: "Played yesterday"; hue: 0.85 }
        ListElement { name: "Courier"; played: "Never played"; hue: 0.08 }
        ListElement { name: "Hollow Peak"; played: "Played 5 days ago"; hue: 0.47 }
        ListElement { name: "Brine"; played: "Never played"; hue: 0.58 }
    }

    // Shows whole rows, so the bottom edge never cuts a tile in half until the grid scrolls.
    Flickable {
        id: scroller
        x: Theme.s6 - 6
        y: Theme.s5 - 6
        width: page.span + 12
        height: Math.max(page.row, Math.floor((page.availableHeight + page.gap) / page.row) * page.row - page.gap + 12)
        contentWidth: width
        contentHeight: flow.height + 12
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar {}
        activeFocusOnTab: true
        Keys.onLeftPressed: page.move(-1)
        Keys.onRightPressed: page.move(1)
        Keys.onUpPressed: page.move(-page.columns)
        Keys.onDownPressed: page.move(page.columns)
        Keys.onReturnPressed: page.launch(titles.get(page.current).name)

        Flow {
            id: flow
            x: 6
            y: 6
            width: page.span
            spacing: page.gap

            Repeater {
                model: titles
                delegate: Item {
                    id: cell
                    required property string name
                    required property real hue
                    required property int index
                    width: page.tile
                    height: page.tile + page.labelHeight

                    Rectangle {
                        id: art
                        width: page.tile
                        height: page.tile
                        radius: Theme.rTile
                        color: Qt.hsla(cell.hue, 0.36, hover.hovered ? 0.37 : 0.33, 1)
                        border.color: page.current === cell.index ? "transparent" : Theme.hairline
                        Behavior on color { ColorAnimation { duration: 90 } }
                        FocusRing {
                            visible: page.current === cell.index
                            opacity: scroller.activeFocus ? 1 : 0.55
                            radius: parent.radius
                        }
                    }
                    Text {
                        y: page.tile + 8
                        width: page.tile
                        text: cell.name
                        color: page.current === cell.index ? Theme.ink : Theme.muted
                        font.pixelSize: Theme.tBody
                        font.weight: Font.Medium
                        elide: Text.ElideRight
                    }
                    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        onTapped: { page.current = cell.index; scroller.forceActiveFocus() }
                        onDoubleTapped: page.launch(cell.name)
                    }
                }
            }
        }
    }

    function move(step) {
        const next = Math.max(0, Math.min(titles.count - 1, current + step))
        if (next === current) return
        current = next
        const top = 6 + Math.floor(next / columns) * row
        if (top < scroller.contentY) scroller.contentY = top - 6
        else if (top + row > scroller.contentY + scroller.height) scroller.contentY = top + row - scroller.height
    }

    Item {
        id: dock
        width: parent.width
        height: page.dockHeight
        anchors.bottom: parent.bottom

        Rectangle { width: parent.width; height: 1; color: Theme.hairline }

        Column {
            x: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
                text: titles.get(page.current).name
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
            }
            Text {
                text: page.running ? "Stop the running title to start this one" : titles.get(page.current).played
                color: Theme.muted
                font.pixelSize: Theme.tBody
            }
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            CafeButton { text: "Options" }
            CafeButton {
                text: "Play"
                primary: true
                enabled: !page.running
                leftPadding: Theme.s6
                rightPadding: Theme.s6
                onClicked: page.launch(titles.get(page.current).name)
            }
        }
    }
}
