import QtQuick
import Cafe.Ui

Item {
    id: preview
    width: parent.width
    implicitHeight: 96

    readonly property var values: Preferences.values
    readonly property bool shared: values.gamepad === 0
    readonly property bool separate: values.gamepad === 2
    readonly property real scaleFactor: shared ? values.gamepadSize : 1
    readonly property bool padFirst: shared && values.swapScreens

    // Match display::screen_layout for a 16:9 TV and an 854x480 GamePad.
    readonly property real tvRatio: 9 / 16
    readonly property real padRatio: 480 / 854
    readonly property bool horizontal: {
        if (!shared || values.arrangement === 1) return true
        if (values.arrangement === 2) return false
        const w = Window.width
        const h = Window.height
        const row = Math.min((w - 12) / (1 + scaleFactor), h / tvRatio)
        const stack = Math.min(w, (h - 12) / (tvRatio + padRatio * scaleFactor))
        return row >= stack
    }

    Column {
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s2
        Text {
            text: preview.separate ? "Separate windows" : !preview.shared ? "TV only"
                : preview.horizontal ? (preview.padFirst ? "GamePad left of TV" : "GamePad right of TV")
                : preview.padFirst ? "GamePad above TV" : "GamePad below TV"
            color: Theme.ink
            font.pixelSize: Theme.tBody
        }
        Row {
            visible: preview.shared || preview.separate
            spacing: Theme.s2
            Rectangle { width: 12; height: 12; y: 2; radius: 2; color: Theme.accent }
            Text { text: "TV"; color: Theme.muted; font.pixelSize: Theme.tSmall }
            Rectangle { width: 12; height: 12; y: 2; radius: 2; color: Theme.muted }
            Text { text: "GamePad"; color: Theme.muted; font.pixelSize: Theme.tSmall }
        }
    }

    Item {
        id: diagram
        anchors.verticalCenter: parent.verticalCenter
        anchors.right: parent.right
        width: 280
        height: 88

        readonly property real gap: preview.separate ? 20 : 3
        readonly property real pictureHeight: height - 20

        Item {
            id: screens
            anchors.centerIn: parent
            width: tv.width + (preview.horizontal && pad.visible ? diagram.gap + pad.width : 0)
            height: tv.height + (preview.horizontal ? 0 : diagram.gap + pad.height)

            Rectangle {
                anchors.fill: preview.separate ? tv : screens
                anchors.margins: -6
                radius: Theme.rSmall
                color: Theme.bg
                border.color: Theme.controlEdge
            }
            Rectangle {
                visible: preview.separate
                anchors.fill: pad
                anchors.margins: -6
                radius: Theme.rSmall
                color: Theme.bg
                border.color: Theme.controlEdge
            }
            Rectangle {
                id: tv
                width: preview.horizontal ? diagram.pictureHeight / preview.tvRatio
                    : (diagram.pictureHeight - diagram.gap) / (preview.tvRatio + preview.padRatio * preview.scaleFactor)
                height: width * preview.tvRatio
                x: preview.horizontal && preview.padFirst ? screens.width - width : 0
                y: preview.padFirst ? screens.height - height : 0
                color: Theme.accent
            }
            Rectangle {
                id: pad
                visible: preview.shared || preview.separate
                width: tv.width * preview.scaleFactor
                height: width * preview.padRatio
                x: preview.horizontal ? (preview.padFirst ? 0 : screens.width - width) : (screens.width - width) / 2
                y: preview.horizontal ? (screens.height - height) / 2 : preview.padFirst ? 0 : screens.height - height
                color: Theme.muted
            }
        }
    }
}
