import QtQuick
import Cafe.Ui

// One scene. With nothing running the manager fills the window. While a title runs it owns the
// window, and Escape raises the manager as a frosted pane over the live frame.
Item {
    id: root
    width: 1280
    height: 720

    Session {
        id: session
        discordId: Preferences.values.discordEnabled ? Preferences.values.discordId : ""
    }

    property bool menuOpen: false
    property string launchedId
    readonly property bool running: guest.live
    readonly property bool shellShown: !running || menuOpen
    Binding { target: Preferences; property: "menuOpen"; value: root.running && root.shellShown }

    property real veil: running && menuOpen ? 1 : 0
    Behavior on veil { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }

    onRunningChanged: {
        menuOpen = !running
        if (running) {
            session.started()
            if (Preferences.values.showMenuHint) toast.show("Press Esc for the menu")
        }
    }
    onMenuOpenChanged: if (menuOpen && running) session.refresh()
    // The guest can switch titles by itself, as HOME Menu does when it starts one.
    Timer {
        interval: 5000
        repeat: true
        running: root.running
        onTriggered: session.refresh()
    }
    onShellShownChanged: {
        if (shellShown) shell.forceActiveFocus()
        else guest.forceActiveFocus()
    }

    Shortcut {
        sequences: [StandardKey.Quit]
        onActivated: Qt.quit()
    }

    Shortcut {
        sequence: "F11"
        context: Qt.ApplicationShortcut
        enabled: !Preferences.capturing
        onActivated: Preferences.set("fullscreen", !Preferences.values.fullscreen)
    }

    Shortcut {
        sequence: "Escape"
        context: Qt.ApplicationShortcut
        enabled: root.running && !Preferences.capturing
        onActivated: root.menuOpen = !root.menuOpen
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    GuestView {
        id: guest
        anchors.fill: parent
    }

    Shortcut {
        sequence: "F3"
        context: Qt.ApplicationShortcut
        enabled: root.running && !Preferences.capturing
        onActivated: Preferences.set("performanceOverlay", !Preferences.values.performanceOverlay)
    }

    Rectangle {
        id: performance
        visible: Preferences.values.performanceOverlay && !root.shellShown
        onVisibleChanged: metrics.text = guest.performance(visible)
        x: 12
        y: 12
        width: metrics.implicitWidth + 24
        height: metrics.implicitHeight + 16
        radius: 6
        color: "#d0101620"

        Text {
            id: metrics
            anchors.centerIn: parent
            font.family: "monospace"
            font.pixelSize: 14
            color: "white"
        }
        Timer {
            interval: 500
            repeat: true
            running: performance.visible
            onTriggered: metrics.text = guest.performance(true)
        }
    }

    Rectangle {
        anchors.fill: parent
        color: "black"
        opacity: 0.3 * root.veil
    }

    Glass {
        id: panel
        readonly property bool floating: root.running
        anchors.fill: parent
        anchors.margins: floating ? Math.min(56, Math.max(0, (root.width - 760) / 2), Math.max(0, (root.height - 480) / 2)) : 0
        radius: floating ? Theme.rPanel : 0
        tintAlpha: floating && Preferences.values.transparentMenu ? Theme.glassAlpha : 1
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

        MouseArea { anchors.fill: parent }

        Shell {
            id: shell
            anchors.fill: parent
            focus: true
            running: root.running
            starting: session.starting || (!session.hasLibrary && !root.running)
            runningTitle: session.title
            runningId: session.titleId || root.launchedId
            onLaunch: (id, name) => { root.launchedId = id; session.launch(id, name) }
            onResume: root.menuOpen = false
            onStop: session.stop()
        }
    }

    // A short message at the bottom of the window: the menu hint, and how NAND commands ended.
    Rectangle {
        id: toast
        function show(message) {
            toastText.text = message
            opacity = 1
            hide.restart()
        }
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Theme.s5
        width: Math.min(toastText.implicitWidth, root.width - 4 * Theme.s5) + 2 * Theme.s4
        height: 36
        radius: Math.min(height / 2, Theme.rControl)
        color: Theme.scrim
        border.color: Theme.hairlineStrong
        opacity: 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 300 } }
        Timer { id: hide; interval: 4000; onTriggered: toast.opacity = 0 }
        Connections {
            target: NandStore
            function onFinished(message) { toast.show(message) }
        }
        Text {
            id: toastText
            anchors.centerIn: parent
            width: parent.width - 2 * Theme.s4
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideMiddle
            color: Theme.ink
            font.pixelSize: Theme.tBody
        }
    }
}
