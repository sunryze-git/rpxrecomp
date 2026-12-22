import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// One scene. With nothing running the manager fills the window. While a title runs it owns the
// window, and Escape raises the manager as a frosted pane over the live frame.
Item {
    id: root
    width: 1280
    height: 720

    Session {
        id: session
        onReturnedToLibrary: error => {
            root.launchedId = ""
            if (!error && root.pendingLaunchId.length > 0) {
                const id = root.pendingLaunchId
                const name = root.pendingLaunchName
                root.pendingLaunchId = ""
                root.pendingLaunchName = ""
                root.start(id, name)
                return
            }
            root.pendingLaunchId = ""
            root.pendingLaunchName = ""
            if (error) {
                runtimeError.report = session.failureReport(Preferences.values)
                runtimeError.open()
            } else root.focusShell()
        }
        discordEnabled: Preferences.values.discordEnabled
    }

    // Every start goes through NandStore, which first compiles what the title lacks, and ends in launch(). A
    // title runs in a new process of the Cafe on disk, which has to be the one this window came from, so a
    // Cafe built since then needs a restart first.
    function start(id, name) { if (mayLaunch(name)) NandStore.play(id, name) }
    Connections {
        target: NandStore
        function onLaunchReady(id, name) { root.launch(id, name) }
    }
    function launch(id, name) {
        if (!mayLaunch(name)) return
        launchedId = id
        session.launch(id, name)
    }
    function mayLaunch(name) {
        if (!NandStore.programReplaced()) return true
        updateNotice.title = name
        updateNotice.open()
        return false
    }
    // Whether the input that asked for the title came from a controller, for the menu hint.
    property bool controllerLaunch: false
    function noteInput() { controllerLaunch = Preferences.controllerInput }

    // A dialog keeps the focus when the guest's last frame goes after it opened.
    readonly property bool dialogOpen: runtimeError.visible || compile.visible || updateNotice.visible || quitQuestion.visible
    function focusShell() { if (!dialogOpen) shell.forceActiveFocus() }

    property bool menuOpen: false
    property string launchedId
    property string pendingLaunchId
    property string pendingLaunchName
    readonly property bool running: guest.live
    readonly property bool shellShown: !running || menuOpen
    Binding { target: Preferences; property: "menuOpen"; value: root.running && root.shellShown }

    property real veil: running && menuOpen ? 1 : 0
    Behavior on veil { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }

    onRunningChanged: {
        menuOpen = !running
        if (!running) toast.dropHint()
        else {
            session.started()
            if (Preferences.values.showMenuHint)
                toast.showHint((session.hasLibrary ? controllerLaunch : Preferences.controllerInput) ? "Press Guide or L3 + R3 for the menu" : "Press Esc for the menu")
        }
    }
    onMenuOpenChanged: {
        if (!menuOpen || !running) return
        toast.dropHint()
        session.refresh()
    }
    // The guest can switch titles by itself, as HOME Menu does when it starts one.
    Timer {
        interval: 5000
        repeat: true
        running: root.running
        onTriggered: session.refresh()
    }
    onShellShownChanged: {
        if (shellShown) focusShell()
        else guest.forceActiveFocus()
    }

    // Quitting ends a running compile, which starts over next time.
    function quit() {
        if (NandStore.compiling && !quitQuestion.visible) quitQuestion.open()
        else Qt.quit()
    }
    Shortcut {
        sequences: [StandardKey.Quit]
        context: Qt.ApplicationShortcut
        onActivated: root.quit()
    }
    Connections {
        target: root.Window.window
        // Closing again while the question is open means it.
        function onClosing(close) {
            if (!NandStore.compiling || quitQuestion.visible) return
            close.accepted = false
            quitQuestion.open()
        }
    }
    Popup {
        id: quitQuestion
        property Item returnFocus
        anchors.centerIn: parent
        width: Math.min(480, root.width - 64)
        padding: Theme.s5
        z: 10
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape
        onAboutToShow: returnFocus = root.Window.window.activeFocusItem
        onOpened: keepButton.forceActiveFocus()
        onClosed: if (returnFocus) returnFocus.forceActiveFocus()
        background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: quitQuestion.close()
            // The compile can end while this asks.
            Connections {
                target: NandStore
                function onFinished() { quitQuestion.close() }
            }
            Text {
                width: parent.width
                text: "Stop compiling and quit?"
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                wrapMode: Text.Wrap
            }
            Text {
                width: parent.width
                text: (NandStore.job !== "build" && NandStore.rebuildingName || "A system app")
                    + " is still compiling. If you quit, it starts over next time. Finished builds are kept."
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            Row {
                width: parent.width
                spacing: Theme.s2
                layoutDirection: Qt.RightToLeft
                CafeButton {
                    id: keepButton
                    text: "Keep compiling"
                    primary: true
                    KeyNavigation.left: stopButton
                    onClicked: quitQuestion.close()
                }
                CafeButton {
                    id: stopButton
                    text: "Quit"
                    danger: true
                    KeyNavigation.right: keepButton
                    onClicked: Qt.quit()
                }
            }
        }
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
        enabled: root.running && !Preferences.capturing && !compile.visible
        onActivated: root.menuOpen = !root.menuOpen
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // The theme's pixel art, scaled by the smallest whole factor that covers the window so every
    // pixel stays square, and centered.
    Item {
        id: wallpaper
        readonly property bool shown: !root.running && Theme.wallpaper.toString() !== ""
        anchors.fill: parent
        visible: shown
        clip: true
        Image {
            readonly property int factor: Math.max(1, Math.ceil(Math.max(root.width / implicitWidth, root.height / implicitHeight)))
            anchors.centerIn: parent
            width: implicitWidth * factor
            height: implicitHeight * factor
            source: Theme.wallpaper
            smooth: false
            mipmap: false
        }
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

    PerformanceOverlay {
        id: performance
        readonly property int corner: Preferences.values.overlayCorner
        visible: Preferences.values.performanceOverlay && !empty && !root.shellShown
        onVisibleChanged: stats = guest.performance(visible)
        titleId: session.titleId || root.launchedId
        x: corner === 1 || corner === 2 ? parent.width - width - 12 : 12
        y: corner === 2 || corner === 3 ? parent.height - height - 12 : 12
        Timer {
            interval: 500
            repeat: true
            running: performance.visible
            onTriggered: performance.stats = guest.performance(true)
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
        tintAlpha: (floating || wallpaper.shown) && Preferences.values.transparentMenu ? Theme.glassAlpha : 1
        blur: Theme.glassBlur
        backdropItem: wallpaper.shown ? wallpaper : guest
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
            onLaunch: (id, name) => {
                root.noteInput()
                root.start(id, name)
            }
            onSwitchTitle: (id, name) => {
                root.noteInput()
                root.pendingLaunchId = id
                root.pendingLaunchName = name
                session.stop()
            }
            onResume: root.menuOpen = false
            onQuit: root.quit()
            onStop: {
                root.pendingLaunchId = ""
                root.pendingLaunchName = ""
                session.stop()
            }
            onNotice: message => toast.show(message)
        }
    }

    // Shown when a title stops with an error.
    Popup {
        id: runtimeError
        property string report
        property bool details: false
        readonly property bool canRetry: session.canRestartFailed
        anchors.centerIn: parent
        width: Math.min(540, root.width - 64)
        padding: Theme.s5
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape
        onAboutToShow: details = false
        onOpened: (canRetry ? retry : dismiss).forceActiveFocus()
        onClosed: if (!root.dialogOpen) shell.focusResult()
        background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: runtimeError.close()
            Text {
                width: parent.width
                text: (session.failedTitle || "The title") + (session.failedToStart ? " could not start" : " stopped")
                color: Theme.ink
                font.pixelSize: 20
                wrapMode: Text.Wrap
                maximumLineCount: 3
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            Text {
                width: parent.width
                text: session.failureCause
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
                maximumLineCount: 3
                elide: Text.ElideRight
                textFormat: Text.PlainText
            }
            CafeButton {
                id: detailsButton
                text: runtimeError.details ? "Hide details" : "Show details"
                quiet: true
                KeyNavigation.down: retry.visible ? retry : dismiss
                Accessible.description: "The text Copy puts on the clipboard"
                onClicked: runtimeError.details = !runtimeError.details
            }
            Flickable {
                visible: runtimeError.details
                width: parent.width
                height: Math.min(180, reportText.implicitHeight)
                contentWidth: width
                contentHeight: reportText.implicitHeight
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: CafeScrollBar {}
                Text {
                    id: reportText
                    width: parent.width - Theme.s3
                    text: runtimeError.report
                    color: Theme.ink
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.pixelSize: Theme.tBody
                }
            }
            Row {
                width: parent.width
                spacing: Theme.s2
                layoutDirection: Qt.RightToLeft
                CafeButton {
                    id: retry
                    visible: runtimeError.canRetry
                    text: session.failedToStart ? "Try again" : "Restart title"
                    primary: true
                    KeyNavigation.left: dismiss
                    KeyNavigation.up: detailsButton
                    onClicked: {
                        const id = session.failedTitleId
                        const name = session.failedTitle || id
                        runtimeError.close()
                        root.noteInput()
                        root.start(id, name)
                    }
                }
                CafeButton {
                    id: dismiss
                    text: "Close"
                    primary: !runtimeError.canRetry
                    KeyNavigation.left: logsButton
                    KeyNavigation.up: detailsButton
                    KeyNavigation.right: retry.visible ? retry : null
                    onClicked: runtimeError.close()
                }
                CafeButton {
                    id: logsButton
                    text: "Open Logs"
                    KeyNavigation.left: copyButton
                    KeyNavigation.up: detailsButton
                    KeyNavigation.right: dismiss
                    onClicked: {
                        runtimeError.close()
                        shell.openLogs()
                    }
                }
                CafeButton {
                    id: copyButton
                    text: "Copy"
                    quiet: true
                    KeyNavigation.right: logsButton
                    KeyNavigation.up: detailsButton
                    onClicked: {
                        LogModel.copyText(runtimeError.report)
                        toast.show("Copied")
                    }
                }
            }
        }
    }

    // Shown instead of a start when this window is older than the Cafe on disk.
    Popup {
        id: updateNotice
        property string title
        anchors.centerIn: parent
        width: Math.min(480, root.width - 64)
        padding: Theme.s5
        modal: true
        focus: true
        closePolicy: Popup.CloseOnEscape
        onOpened: (updateRestart.enabled ? updateRestart : updateClose).forceActiveFocus()
        onClosed: root.focusShell()
        background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: updateNotice.close()
            Text {
                width: parent.width
                text: "Restart Cafe to play"
                color: Theme.ink
                font.pixelSize: Theme.tTitle
            }
            Text {
                width: parent.width
                text: "Cafe was updated while it was open. "
                    + (NandStore.busy ? "When the running task ends, restart Cafe, then start " : "Restart it, then start ")
                    + updateNotice.title + " again."
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
                textFormat: Text.PlainText
            }
            Row {
                width: parent.width
                spacing: Theme.s2
                layoutDirection: Qt.RightToLeft
                CafeButton {
                    id: updateRestart
                    text: "Restart Cafe"
                    primary: true
                    enabled: !NandStore.busy
                    KeyNavigation.left: updateClose
                    onClicked: Preferences.restart()
                }
                CafeButton {
                    id: updateClose
                    text: "Not now"
                    KeyNavigation.right: updateRestart
                    onClicked: updateNotice.close()
                }
            }
        }
    }

    CompilePopup {
        id: compile
        onReturned: shell.focusResult()
        canPlay: !root.running && !session.starting && session.hasLibrary
        onPlay: (id, name) => {
            shell.showTitle(id)
            root.noteInput()
            root.start(id, name)
        }
        onOpenNand: shell.openNand()
        onOpenLogs: shell.openLogs()
        onCopied: toast.show("Copied")
    }

    // A short message at the bottom of the window: the menu hint, and how NAND commands ended.
    Rectangle {
        id: toast
        // It shows how to open the menu, which only helps while a title runs without it.
        property bool hint: false
        function showHint(message) {
            show(message)
            hint = true
        }
        function dropHint() { if (hint) opacity = 0 }
        function show(message) {
            hint = false
            toastText.text = message
            opacity = 1
            hide.restart()
        }
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        // Above the Library's dock.
        anchors.bottomMargin: Theme.s5 + shell.dockHeight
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
            function onFinished(message) { if (!shell.showsResult()) toast.show(message) }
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
