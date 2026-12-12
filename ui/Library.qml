import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Effects
import Cafe.Ui

// A grid of title icons with a dock below it for the selected title.
Item {
    id: page
    signal launch(string titleId, string name)
    signal resume
    property bool running: false
    property string runningId
    readonly property bool canResume: running && runningId === currentTitle.titleId
    property bool starting: false
    property int current: 0

    readonly property real span: width - 2 * Theme.s6
    readonly property int labelHeight: 28
    readonly property int dockHeight: height < 640 ? 80 : 96
    readonly property real availableHeight: height - dockHeight - Theme.s5 - Theme.s3 - 12

    // Icons are 128 px in the dump, so tiles stop growing there instead of upscaling them. Columns
    // fill the width and the grid stays left aligned with the bar and dock.
    readonly property var geometry: {
        const gap = Theme.s4
        const size = Math.min(128, Math.floor((span - 2 * gap) / 3))
        const columns = Math.max(3, Math.floor((span + gap) / (size + gap)))
        return { columns: columns, tile: size, gap: gap }
    }
    readonly property int columns: geometry.columns
    readonly property int tile: geometry.tile
    readonly property real gap: geometry.gap
    readonly property real row: tile + labelHeight + gap

    Component.onCompleted: scroller.forceActiveFocus()

    TitleLibrary { id: titles }
    readonly property var currentTitle: ({
        name: titles.data(titles.index(current, 0), TitleLibrary.NameRole) ?? "",
        code: titles.data(titles.index(current, 0), TitleLibrary.CodeRole) ?? "",
        titleId: titles.data(titles.index(current, 0), TitleLibrary.IdRole) ?? ""
    })

    Column {
        anchors.centerIn: parent
        visible: titles.rowCount() === 0
        spacing: Theme.s2
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: page.starting ? "Starting title…" : "No titles to run"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }
        Text {
            visible: !page.starting
            text: "Run make system to build titles from your dump, then reopen Cafe."
            color: Theme.muted
            font.pixelSize: Theme.tBody
        }
    }

    // Shows whole rows, so the bottom edge never cuts a tile in half until the grid scrolls.
    Flickable {
        id: scroller
        x: Theme.s6 - 6
        y: Theme.s5 - 6
        width: page.span + 12 + Theme.s4
        height: Math.max(page.row, Math.floor((page.availableHeight + page.gap) / page.row) * page.row - page.gap + 12)
        contentWidth: width - Theme.s4
        contentHeight: flow.height + 12
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar { rightPadding: Theme.s1 }
        activeFocusOnTab: true
        Keys.onLeftPressed: page.move(-1)
        Keys.onRightPressed: page.move(1)
        Keys.onUpPressed: page.move(-page.columns)
        Keys.onDownPressed: page.move(page.columns)
        Keys.onReturnPressed: page.play()
        Keys.onEnterPressed: page.play()
        Keys.onPressed: event => {
            if (event.key === Qt.Key_Home) page.move(-page.current)
            else if (event.key === Qt.Key_End) page.move(titles.rowCount())
            else return
            event.accepted = true
        }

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
                    required property string icon
                    required property string titleId
                    required property int index
                    width: page.tile
                    height: page.tile + page.labelHeight
                    Accessible.role: Accessible.ListItem
                    Accessible.name: cell.name
                    Accessible.selected: page.current === cell.index

                    Rectangle {
                        id: art
                        width: page.tile
                        height: page.tile
                        radius: Theme.rTile
                        color: Theme.raised
                        border.color: page.current === cell.index ? "transparent" : Theme.hairline
                        Image {
                            id: iconImage
                            anchors.fill: parent
                            anchors.margins: 1
                            source: cell.icon
                            sourceSize: Qt.size(page.tile * 2, page.tile * 2)
                            smooth: true
                            mipmap: true
                            layer.enabled: true
                            layer.effect: MultiEffect {
                                maskEnabled: true
                                maskSource: ShaderEffectSource {
                                    sourceItem: Rectangle { width: art.width - 2; height: art.height - 2; radius: art.radius - 1 }
                                    textureSize: Qt.size(2 * (art.width - 2), 2 * (art.height - 2))
                                    smooth: true
                                }
                                maskThresholdMin: 0.5
                                maskSpreadAtMin: 1
                                brightness: hover.hovered ? 0.06 : 0
                            }
                        }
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
                        onDoubleTapped: { page.current = cell.index; page.play() }
                    }
                }
            }
        }
    }

    function play() {
        if (canResume) resume()
        else if (!running && !starting && !NandStore.busy && currentTitle.titleId) launch(currentTitle.titleId, currentTitle.name)
    }

    function move(step) {
        const next = Math.max(0, Math.min(titles.rowCount() - 1, current + step))
        if (next === current) return
        current = next
        const top = 6 + Math.floor(next / columns) * row
        if (top < scroller.contentY) scroller.contentY = top - 6
        else if (top + row > scroller.contentY + scroller.height) scroller.contentY = top + row - scroller.height
    }

    Item {
        id: dock
        visible: titles.rowCount() > 0
        width: parent.width
        height: page.dockHeight
        anchors.bottom: parent.bottom

        Rectangle { width: parent.width; height: 1; color: Theme.hairline }

        Column {
            x: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
                width: dock.width - 220
                elide: Text.ElideRight
                text: page.currentTitle.name
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
            }
            Text {
                text: NandStore.busy ? "Waiting for the NAND operation to finish"
                      : page.running && !page.canResume ? "Stop the running title to start this one" : page.currentTitle.code
                color: Theme.muted
                font.pixelSize: Theme.tBody
            }
        }
        Row {
            anchors.right: parent.right
            anchors.rightMargin: Theme.s6
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            CafeButton {
                text: page.canResume ? "Resume" : page.starting ? "Starting…" : "Play"
                primary: true
                enabled: page.canResume || (!page.running && !page.starting && !NandStore.busy)
                leftPadding: Theme.s6
                rightPadding: Theme.s6
                onClicked: page.play()
            }
        }
    }
}
