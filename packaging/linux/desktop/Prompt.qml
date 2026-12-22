import QtQuick
import QtQuick.Controls.Basic

Rectangle {
    id: prompt
    // Cafe's own surfaces and default accent (ui/Theme.qml).
    readonly property bool dark: Qt.styleHints.colorScheme === Qt.Dark
    readonly property color ink: dark ? "#f2f2f4" : "#1b1d23"
    readonly property color muted: dark ? "#a7abb4" : "#656972"
    readonly property color edge: dark ? "#767a84" : "#868a93"
    readonly property color accent: "#316ee8"
    width: 460
    height: 216
    color: dark ? "#1b1c20" : "#fefefe"

    component Choice: Button {
        id: choice
        property bool primary: false
        property int answer
        implicitHeight: 36
        leftPadding: 14
        rightPadding: 14
        font.pixelSize: 13
        font.weight: Font.DemiBold
        onClicked: Qt.exit(answer)
        Keys.onReturnPressed: clicked()
        Keys.onEnterPressed: clicked()
        contentItem: Text {
            text: choice.text
            font: choice.font
            color: choice.primary ? "#ffffff" : prompt.ink
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
        background: Rectangle {
            radius: 5
            color: choice.primary ? (choice.hovered || choice.down ? Qt.darker(prompt.accent, 1.12) : prompt.accent)
                                  : choice.hovered || choice.down ? (prompt.dark ? "#24ffffff" : "#1a000000") : "transparent"
            border.width: choice.primary ? 0 : 1
            border.color: prompt.edge
            Rectangle {
                anchors { fill: parent; margins: -4 }
                visible: choice.visualFocus
                radius: 8
                color: "transparent"
                border { width: 2; color: prompt.ink }
            }
        }
    }

    Image {
        id: icon
        x: 24
        y: 26
        source: "qrc:/cafe.png"
        sourceSize: Qt.size(64, 64)
    }
    Column {
        anchors { left: icon.right; leftMargin: 20; right: parent.right; rightMargin: 24; top: icon.top }
        spacing: 8
        Text {
            width: parent.width
            text: "Add Cafe to your applications menu?"
            color: prompt.ink
            font { pixelSize: 17; weight: Font.DemiBold }
            wrapMode: Text.Wrap
        }
        Text {
            width: parent.width
            text: "You can then start Cafe like any other application. The menu opens the file you just opened, so keep that file. If you move it, open it once from its new place."
            color: prompt.muted
            font.pixelSize: 13
            lineHeight: 1.25
            wrapMode: Text.Wrap
        }
    }
    Choice {
        anchors { left: parent.left; leftMargin: 24; bottom: parent.bottom; bottomMargin: 24 }
        text: "Don't ask again"
        answer: 11
    }
    Row {
        anchors { right: parent.right; rightMargin: 24; bottom: parent.bottom; bottomMargin: 24 }
        spacing: 12
        Choice { text: "Not now"; answer: 12 }
        Choice { text: "Add to menu"; answer: 10; primary: true; focus: true }
    }
    Shortcut { sequence: "Escape"; onActivated: Qt.exit(12) }
}
