import QtQuick
import Cafe.Ui

// The top of a page: its name on the left, its actions on the right, and the running game under them.
Item {
    id: header
    property string text
    // The Shell, for the running game.
    required property var shell
    readonly property Item session: strip.item
    property real gutter: Theme.gutter(width)
    default property alias actions: row.data
    readonly property alias line: line
    width: parent ? parent.width : 0
    height: Theme.headerHeight + (strip.active ? strip.height + Theme.s3 : 0)

    // Labels center in their parent, so this has one height with and without the strip.
    Item {
        id: line
        width: parent.width
        height: Theme.headerHeight
        ControlLabel {
            x: header.gutter
            width: Math.max(0, Math.min(implicitWidth, header.width - 2 * header.gutter - row.width - Theme.s3))
            anchors.verticalCenter: parent.verticalCenter
            text: header.text
            color: Theme.ink
            font.pixelSize: Theme.tDisplay
            font.weight: Font.DemiBold
            font.letterSpacing: -0.6
            elide: Text.ElideRight
            Accessible.role: Accessible.Heading
        }
        Row {
            id: row
            x: header.width - header.gutter - width
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
        }
    }
    Loader {
        id: strip
        active: header.shell.showSession
        x: header.gutter
        y: Theme.headerHeight
        width: header.width - 2 * header.gutter
        sourceComponent: SessionBar { shell: header.shell }
    }
}
