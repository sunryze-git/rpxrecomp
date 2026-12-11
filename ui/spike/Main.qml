import QtQuick
import Cafe.Spike

// One scene. With nothing running the manager fills the window. While a title runs it owns the
// window, and Escape raises the manager as a frosted pane over the live frame.
Item {
    id: root
    width: 1280
    height: 720
    focus: true

    Session { id: session }

    property bool menuOpen: true
    readonly property bool shellShown: !session.running || menuOpen
    property real veil: session.running && menuOpen ? 1 : 0
    Behavior on veil { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }

    Shortcut {
        sequence: "Escape"
        enabled: session.running
        onActivated: root.menuOpen = !root.menuOpen
    }

    Connections {
        target: session
        function onRunningChanged() {
            root.menuOpen = !session.running
            if (session.running) hint.show()
        }
    }

    Component.onCompleted: {
        shell.page = session.demoPage
        Theme.corners = session.demoCorners
        if (session.demo === "running" || session.demo === "overlay") {
            session.start("Skyline Runner")
            if (session.demo === "overlay") Qt.callLater(() => root.menuOpen = true)
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    GuestView {
        id: guest
        anchors.fill: parent
        visible: session.running
    }

    Rectangle {
        anchors.fill: parent
        color: "black"
        opacity: 0.3 * root.veil
    }

    Glass {
        id: panel
        readonly property bool floating: session.running
        anchors.fill: parent
        anchors.margins: floating ? 56 : 0
        radius: floating ? Theme.rPanel : 0
        tintAlpha: floating ? Theme.glassAlpha : 1
        blur: Theme.glassBlur
        backdropItem: guest
        backdropRect: Qt.rect(x, y, width, height)
        opacity: root.shellShown ? 1 : 0
        scale: root.shellShown ? 1 : 0.97
        visible: opacity > 0
        Behavior on anchors.margins { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
        Behavior on radius { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
        Behavior on tintAlpha { NumberAnimation { duration: 260 } }
        Behavior on opacity { NumberAnimation { duration: 180 } }
        Behavior on scale { NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }

        Shell {
            id: shell
            anchors.fill: parent
            running: session.running
            runningTitle: session.title
            onLaunch: title => session.start(title)
            onResume: root.menuOpen = false
            onStop: session.stop()
        }
    }

    Rectangle {
        id: hint
        function show() { opacity = 1; hide.restart() }
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Theme.s5
        width: hintText.implicitWidth + 2 * Theme.s4
        height: 36
        radius: height / 2
        color: "#cc0e1218"
        border.color: Theme.hairlineStrong
        opacity: 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 300 } }
        Timer { id: hide; interval: 3000; onTriggered: hint.opacity = 0 }
        Text {
            id: hintText
            anchors.centerIn: parent
            text: "Press Esc for the menu"
            color: Theme.ink
            font.pixelSize: Theme.tBody
        }
    }
}
