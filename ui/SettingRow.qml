import QtQuick

// A label with its explanation on the left and its control on the right, over a hairline.
// With a progress value the hairline fills with the accent from the left. A disabled row keeps its explanation
// readable, since that can say why.
Item {
    id: row
    property string title
    property string detail
    property real progress: -1
    // Tighter rows, for long lists.
    property bool compact: false
    default property alias control: slot.data
    readonly property bool stacked: !compact && slot.width > 0 && (width - slot.width - Theme.s5) < 220

    width: parent ? parent.width : 0
    implicitHeight: stacked
        ? copy.implicitHeight + slot.height + Theme.s3 * 2 + Theme.s2
        : Math.max(compact ? 48 : 58, copy.implicitHeight + Theme.s5, slot.height + Theme.s3)

    Column {
        id: copy
        x: 0
        y: row.stacked ? Theme.s3 : Math.round((row.height - implicitHeight) / 2)
        width: row.stacked ? row.width : Math.max(0, row.width - slot.width - Theme.s5)
        spacing: 3
        Text { text: row.title; textFormat: Text.PlainText; color: row.enabled ? Theme.ink : Theme.muted; font.pixelSize: Theme.tLabel; width: parent.width; elide: Text.ElideRight }
        Text {
            width: parent.width
            visible: text.length > 0
            text: row.detail
            textFormat: Text.PlainText
            color: Theme.muted
            font.pixelSize: Theme.tBody
            wrapMode: Text.Wrap
            maximumLineCount: 3
            elide: Text.ElideRight
        }
    }
    Item {
        id: slot
        opacity: row.enabled ? 1 : 0.5
        x: row.stacked ? 0 : row.width - width
        y: row.stacked ? copy.y + copy.implicitHeight + Theme.s2 : Math.round((row.height - height) / 2)
        width: childrenRect.width
        height: childrenRect.height
    }
    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: 1
        color: Theme.hairline
    }
    Rectangle {
        visible: row.progress >= 0
        anchors.bottom: parent.bottom
        width: parent.width * Math.min(1, row.progress)
        height: 2
        radius: 1
        color: Theme.accent
    }
}
