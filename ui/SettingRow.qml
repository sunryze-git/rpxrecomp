import QtQuick

// A label with its explanation on the left and its control on the right, over a hairline.
// With a progress value the hairline fills with the accent from the left.
Item {
    id: row
    property string title
    property string detail
    property real progress: -1
    // Tighter rows, for long lists.
    property bool compact: false
    default property alias control: slot.data

    width: parent ? parent.width : 0
    opacity: enabled ? 1 : 0.5
    implicitHeight: compact ? 56 : 72

    Column {
        anchors.left: parent.left
        anchors.right: slot.left
        anchors.rightMargin: Theme.s5
        anchors.verticalCenter: parent.verticalCenter
        spacing: 2
        Text { text: row.title; color: Theme.ink; font.pixelSize: Theme.tLabel; width: parent.width; elide: Text.ElideRight }
        Text { text: row.detail; color: Theme.muted; font.pixelSize: Theme.tBody; visible: text.length > 0; width: parent.width; elide: Text.ElideRight }
    }
    Item {
        id: slot
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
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
