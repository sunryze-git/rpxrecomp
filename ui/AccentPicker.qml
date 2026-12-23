import QtQuick
import QtQuick.Dialogs
import Cafe.Ui

// The accent color: six to pick from, any other from the color dialog, or its six hex digits.
Row {
    id: picker
    readonly property color accent: Preferences.values.accent
    readonly property var presets: [
        ["Blue", "#316ee8"], ["Violet", "#7955da"], ["Berry", "#cb437c"], ["Orange", "#e57424"], ["Green", "#168663"], ["Teal", "#088eaa"]
    ]
    readonly property bool custom: !presets.some(preset => Qt.colorEqual(preset[1], accent))
    spacing: 2

    component Swatch: Item {
        id: swatch
        property string name
        property bool current: false
        signal picked
        default property alias content: disc.data
        width: 30
        height: Theme.controlHeight
        activeFocusOnTab: true
        Accessible.role: Accessible.RadioButton
        Accessible.name: name
        Accessible.checked: current
        Accessible.onPressAction: picked()
        Keys.onReturnPressed: picked()
        Keys.onEnterPressed: picked()
        Keys.onSpacePressed: picked()
        Item {
            id: disc
            anchors.centerIn: parent
            width: 20
            height: 20
        }
        Rectangle {
            visible: swatch.current
            anchors.centerIn: parent
            width: 28
            height: 28
            radius: 14
            color: "transparent"
            border.color: Theme.ink
            border.width: 2
        }
        Rectangle {
            anchors.centerIn: parent
            width: 28
            height: 28
            radius: 14
            color: "transparent"
            FocusRing { gap: 0; visible: swatch.activeFocus }
        }
        HoverHandler { cursorShape: Qt.PointingHandCursor }
        TapHandler { onTapped: { swatch.forceActiveFocus(); swatch.picked() } }
    }

    Repeater {
        id: swatches
        model: picker.presets
        delegate: Swatch {
            id: preset
            required property var modelData
            required property int index
            name: modelData[0]
            current: Qt.colorEqual(modelData[1], picker.accent)
            KeyNavigation.right: index + 1 < swatches.count ? swatches.itemAt(index + 1) : customSwatch
            onPicked: Preferences.set("accent", modelData[1])
            Rectangle {
                anchors.fill: parent
                radius: 10
                color: preset.modelData[1]
            }
        }
    }
    Swatch {
        id: customSwatch
        name: "Custom color"
        current: picker.custom
        KeyNavigation.right: hex
        onPicked: {
            dialog.selectedColor = picker.accent
            dialog.open()
        }
        // Every hue, so it reads as any color.
        Canvas {
            anchors.fill: parent
            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()
                for (let hue = 0; hue < 360; hue += 3) {
                    ctx.fillStyle = Qt.hsva(hue / 360, 0.65, 0.95, 1)
                    ctx.beginPath()
                    ctx.moveTo(10, 10)
                    ctx.arc(10, 10, 10, (hue - 1) * Math.PI / 180, (hue + 4) * Math.PI / 180)
                    ctx.fill()
                }
            }
        }
    }
    Item { width: Theme.s2; height: 1 }
    CafeTextField {
        id: hex
        readonly property bool valid: /^#?[0-9a-fA-F]{6}$/.test(text.trim())
        readonly property string saved: Preferences.values.accent.toUpperCase()
        width: 86
        text: saved
        color: valid || activeFocus ? Theme.ink : Theme.danger
        horizontalAlignment: TextInput.AlignHCenter
        maximumLength: 7
        Accessible.name: "Accent color in hex"
        Accessible.description: "Six digits, such as 316EE8"
        onSavedChanged: if (!activeFocus) text = saved
        onTextEdited: if (valid) Preferences.set("accent", text)
        // What is not a color goes back to the one in use.
        onEditingFinished: text = saved
        onActiveFocusChanged: if (!activeFocus) text = saved
    }
    ColorDialog {
        id: dialog
        title: "Accent color"
        // Escape closes this alone, and not the menu over a game too.
        onVisibleChanged: Preferences.capturing = visible
        onAccepted: Preferences.set("accent", selectedColor.toString())
    }
}
