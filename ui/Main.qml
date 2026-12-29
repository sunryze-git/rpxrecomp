import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// One scene. Cafe fills the window until a title runs. Then the title has the window, and Escape puts Cafe
// over it, laid out as before.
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
                runtimeError.report = session.failureReport(Preferences.lastSent())
                runtimeError.open()
            } else root.focusShell()
        }
        onMenuRequested: if (root.running) root.menuOpen = true
        onNotice: message => toast.show(message)
        // The running title starts a game that is not compiled, and waits until compiled() says how it went.
        // It can have written the game's files itself, so others than the added ones are compiled only on request.
        onCompileRequested: (id, name) => {
            gameQuestion.close()
            if (NandStore.programAsAdded(id)) root.compileHeld(id, name)
            else gameQuestion.ask("compile", id, name)
        }
        // Nobody waits any more when the run ends meanwhile.
        onCompilingChanged: {
            if (compilingId) return
            NandStore.releaseGuest()
            if (gameQuestion.compileAsked) {
                gameQuestion.compileAsked = false
                gameQuestion.close()
            }
        }
        discordEnabled: Preferences.values.discordEnabled
    }

    // Every start goes through NandStore, which first compiles what the title lacks, and ends in launch(). A
    // title runs in a new process of the Cafe on disk, which has to be the one this window came from, so a
    // Cafe built since then needs a restart first.
    function start(id, name) {
        if (!mayLaunch(name)) return
        ModStore.refresh() // Another open Cafe can have changed the mods.
        NandStore.play(id, name, ModStore.titleNeedsRebuild(id))
        if (NandStore.pendingPlay === id && !shell.warming(id))
            toast.show(name + " needs compiling. It’s in the queue and will start automatically when ready.")
    }
    Connections {
        target: NandStore
        function onLaunchReady(id, name) {
            if (compile.visible) compile.close()
            root.launch(id, name)
        }
        function onTitlePrepared(id, name) {
            toast.show(name + " is ready to play.")
            toast.readyId = id
            toast.readyName = name
        }
        function onGuestReady(ok) { session.compiled(ok) }
    }
    // Compiles the game that the running title waits for.
    function compileHeld(id, name) {
        NandStore.play(id, name, false, true)
        if (session.compilingId && !NandStore.held) toast.show(name + " is queued and will start when it is ready.")
    }
    function launch(id, name) {
        if (!mayLaunch(name)) return
        launchedId = id
        launchedName = name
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
    readonly property bool dialogOpen: runtimeError.visible || compile.visible || updateNotice.visible || quitQuestion.visible || gameQuestion.visible
    function focusShell() { if (!dialogOpen) shell.forceActiveFocus() }

    property bool menuOpen: false
    property string launchedId
    property string launchedName
    property string pendingLaunchId
    property string pendingLaunchName
    readonly property bool running: guest.live
    readonly property bool shellShown: !running || menuOpen
    // From the launch on, so that the settings a title gets as it starts are its own.
    readonly property bool occupied: running || session.starting
    Binding { target: NandStore; property: "sessionActive"; value: root.occupied || session.stopping || !!root.launchedId }
    Binding { target: Preferences; property: "startedTitle"; value: root.occupied ? root.launchedId : "" }
    Binding { target: Preferences; property: "runningTitle"; value: root.occupied ? session.titleId || root.launchedId : "" }
    Binding { target: GameOptionList; property: "runningName"; value: shell.runningName }
    Binding {
        target: GameOptionList
        property: "startedName"
        value: session.titleId && session.titleId !== root.launchedId ? root.launchedName || root.launchedId : shell.runningName
    }
    Binding { target: Preferences; property: "menuOpen"; value: root.running && root.shellShown }

    onRunningChanged: {
        menuOpen = !running || session.stopping
        if (!running) toast.dropHint()
        else {
            session.started()
            const hint = !Preferences.values.showMenuHint ? ""
                : (session.hasLibrary ? controllerLaunch : Preferences.controllerInput) ? "Press Guide or L3 + R3 for the menu" : "Press Esc for the menu"
            if (!Preferences.isolates) toast.show("This game runs without isolation and has no network." + (hint && " " + hint))
            else if (hint) toast.showHint(hint)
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
        if (shellShown) {
            // The GamePad's own window can have the keyboard.
            if (Qt.application.state === Qt.ApplicationActive && !root.Window.active) root.Window.window.requestActivate()
            focusShell()
        } else guest.forceActiveFocus()
    }

    // Quitting ends the running task. Verifying changes nothing, so it may just end.
    readonly property bool working: NandStore.busy && NandStore.job !== "verify"
    // The application is ending, so the window closes without a question.
    property bool quitting: false
    function quit() {
        if (running && !session.stopping && !(gameQuestion.visible && gameQuestion.action === "quit")) gameQuestion.ask("quit")
        else if (!running && working && !quitQuestion.visible) quitQuestion.open()
        else Qt.quit()
    }
    Shortcut {
        sequences: [StandardKey.Quit]
        context: Qt.ApplicationShortcut
        onActivated: root.quit()
    }
    Connections {
        target: root.Window.window
        // While a title runs or starts, this stops the title and keeps the window. Closing again while a
        // question is open means it.
        function onClosing(close) {
            if (root.quitting) return
            const title = session.hasLibrary && (root.running || session.starting || session.stopping)
            const ask = !title && !root.running && root.working && !quitQuestion.visible
            close.accepted = !title && !root.running && !ask
            if (title && !(gameQuestion.visible && gameQuestion.action === "quit")) root.stop()
            else if (ask) quitQuestion.open()
            else root.quit()
        }
    }
    CafeDialog {
        id: quitQuestion
        property Item returnFocus
        readonly property bool copying: NandStore.job === "import" && !NandStore.rebuildingName
        readonly property bool compiling: NandStore.compiling && !copying && !NandStore.preparingShaders
        readonly property string loss: !NandStore.job ? "Quitting clears the remaining queue."
            : compiling ? (NandStore.job !== "build" && NandStore.rebuildingName || "A system app")
                                                   + " is still compiling. If you quit, it starts over next time. Finished builds are kept."
            : NandStore.preparingShaders ? "The shaders of " + NandStore.rebuildingName + " are still being prepared. If you quit, the game stays compiled, and finished shaders are kept."
            : copying ? "Your game is still being copied. If you quit, it is not added."
            : NandStore.job === "init" ? "The console storage is still being created. If you quit, you have to create it again."
            : NandStore.job === "reset" ? "The new storage is still being created. If you quit, you keep the storage you have."
            : NandStore.job === "restore" ? "A backup is still being restored. If you quit, the game has either its current saves or the restored ones."
            : NandStore.job === "backup" ? "Your saves are still being backed up. If you quit, this backup is not kept."
            : "Cafe is still copying from your console. If you quit, the dump can be incomplete until you pull it again."
        z: 10
        onAboutToShow: returnFocus = root.Window.window.activeFocusItem
        onOpened: keepButton.forceActiveFocus()
        onClosed: if (returnFocus) returnFocus.forceActiveFocus()
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: quitQuestion.close()
            // The compile can end while this asks.
            Connections {
                target: NandStore
                function onFinished() { quitQuestion.close() }
            }
            DialogHeading {
                text: quitQuestion.compiling ? "Stop compiling and quit?" : "Stop and quit?"
            }
            Text {
                width: parent.width
                text: quitQuestion.loss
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
                    text: quitQuestion.compiling ? "Keep compiling" : "Keep going"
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

    // A title that has not drawn yet has nothing to lose.
    function stop() {
        if (session.stopping) return
        if (running && !(gameQuestion.visible && gameQuestion.action === "stop")) gameQuestion.ask("stop")
        else endTitle("", "")
    }
    // Ends the running title, then starts this one, if any.
    function endTitle(nextId, nextName) {
        pendingLaunchId = nextId
        pendingLaunchName = nextName
        gameQuestion.close()
        // Shows that it is stopping.
        menuOpen = true
        session.stop()
    }

    // Asks before the running title ends: to start another ("switch"), to stop it or to quit Cafe. Also before
    // Cafe compiles a changed game that the running title waits for ("compile").
    CafeDialog {
        id: gameQuestion
        property string action
        property string titleId
        property string name
        property Item returnFocus
        readonly property bool switching: action === "switch"
        readonly property bool compiling: action === "compile"
        // A title waits for the answer about compiling.
        property bool compileAsked: false
        function declineCompile() {
            if (!compileAsked) return
            compileAsked = false
            session.compiled(false)
            toast.show(name + " was not compiled, so it did not start.")
        }
        function ask(what, id, title) {
            declineCompile()
            compileAsked = what === "compile"
            action = what
            titleId = id ?? ""
            name = title ?? ""
            if (visible) switchCancel.forceActiveFocus()
            else open()
        }
        onAboutToShow: {
            returnFocus = root.Window.window.activeFocusItem
            switchNames.contentY = 0
        }
        onOpened: switchCancel.forceActiveFocus()
        onClosed: {
            declineCompile()
            if (root.dialogOpen) return
            if (root.shellShown && returnFocus === guest) root.focusShell()
            else returnFocus?.forceActiveFocus()
        }
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: gameQuestion.close()
            Keys.onUpPressed: switchNames.scroll(-60)
            Keys.onDownPressed: switchNames.scroll(60)
            // The running title can end while this asks.
            Connections {
                target: root
                function onRunningChanged() { if (!gameQuestion.compileAsked) gameQuestion.close() }
            }
            Column {
                width: parent.width
                spacing: Theme.s1
                // Only the names scroll, so that the warning and the buttons always show.
                Flickable {
                    id: switchNames
                    readonly property real room: root.height - 64 - 2 * gameQuestion.padding
                                                 - switchWarning.height - Theme.s1 - Theme.s4 - switchActions.height
                    function scroll(by) { contentY = Math.max(0, Math.min(contentHeight - height, contentY + by)) }
                    width: parent.width
                    height: Math.max(0, Math.min(room, contentHeight))
                    contentWidth: width
                    contentHeight: switchText.height
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    ScrollBar.vertical: CafeScrollBar {}
                    Column {
                        id: switchText
                        width: parent.width - Theme.s3
                        spacing: Theme.s4
                        DialogHeading {
                            text: gameQuestion.switching ? "Play " + gameQuestion.name + "?"
                                : gameQuestion.compiling ? "Compile " + gameQuestion.name + "?"
                                : gameQuestion.action === "quit" ? "Quit Cafe?" : "Stop " + shell.runningName + "?"
                            textFormat: Text.PlainText
                        }
                        Text {
                            visible: gameQuestion.action !== "stop"
                            width: parent.width
                            text: gameQuestion.compiling
                                ? "The game's files changed since it was added, or Cafe has no record of them."
                                : "This stops " + (session.title || "the running game") + "."
                            textFormat: Text.PlainText
                            color: Theme.muted
                            font.pixelSize: Theme.tBody
                            wrapMode: Text.Wrap
                        }
                        Text {
                            visible: gameQuestion.action === "quit" && root.working
                            width: parent.width
                            text: quitQuestion.loss
                            textFormat: Text.PlainText
                            color: Theme.muted
                            font.pixelSize: Theme.tBody
                            wrapMode: Text.Wrap
                        }
                    }
                }
                Text {
                    id: switchWarning
                    width: parent.width
                    text: gameQuestion.compiling ? "Compile it only if you changed them yourself." : "Progress that is not saved is lost."
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    wrapMode: Text.Wrap
                }
            }
            Row {
                id: switchActions
                width: parent.width
                spacing: Theme.s2
                layoutDirection: Qt.RightToLeft
                CafeButton {
                    id: switchConfirm
                    text: gameQuestion.switching ? "Switch game" : gameQuestion.compiling ? "Compile anyway"
                        : gameQuestion.action === "quit" ? "Quit" : "Stop game"
                    primary: gameQuestion.switching
                    danger: !gameQuestion.switching
                    KeyNavigation.left: switchCancel
                    onClicked: {
                        if (gameQuestion.action === "quit") return Qt.quit()
                        if (gameQuestion.compiling) {
                            gameQuestion.compileAsked = false
                            gameQuestion.close()
                            return root.compileHeld(gameQuestion.titleId, gameQuestion.name)
                        }
                        if (gameQuestion.switching) root.noteInput()
                        root.endTitle(gameQuestion.titleId, gameQuestion.name)
                    }
                }
                CafeButton {
                    id: switchCancel
                    text: gameQuestion.switching ? "Cancel" : gameQuestion.compiling ? "Don't compile" : "Keep playing"
                    primary: !gameQuestion.switching
                    KeyNavigation.right: switchConfirm
                    onClicked: gameQuestion.close()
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
        enabled: root.running && !session.stopping && !Preferences.capturing && !root.dialogOpen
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
        color: Theme.bg
        opacity: root.shellShown ? 1 : 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: 160 } }

        MouseArea { anchors.fill: parent }

        Shell {
            id: shell
            anchors.fill: parent
            focus: true
            running: root.running
            starting: session.starting || (!session.hasLibrary && !root.running)
            canCancel: session.starting && !session.stopping
            stopping: session.stopping
            nextTitle: root.pendingLaunchName
            runningTitle: session.title
            runningId: session.titleId || root.launchedId
            onLaunch: (id, name) => {
                root.noteInput()
                root.start(id, name)
            }
            onSwitchTitle: (id, name) => gameQuestion.ask("switch", id, name)
            onResume: if (!session.stopping) root.menuOpen = false
            onQuit: root.quit()
            onStop: root.stop()
            onNotice: message => toast.show(message)
        }
    }

    // Shown when a title stops with an error.
    CafeDialog {
        id: runtimeError
        property string report
        property bool details: false
        readonly property bool canRetry: session.canRestartFailed
        width: Math.min(540, root.width - 64)
        onAboutToShow: details = false
        onOpened: (canRetry ? retry : dismiss).forceActiveFocus()
        onClosed: if (!root.dialogOpen) shell.focusResult()
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: runtimeError.close()
            DialogHeading {
                text: (session.failedTitle || "The game") + (session.failedToStart ? " could not start" : " stopped")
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
                // No log says more about a title without a program.
                visible: !session.failedUncompiled
                x: -leftPadding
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
                    text: session.failedToStart ? "Try again" : "Restart game"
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
                    visible: detailsButton.visible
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
                    visible: detailsButton.visible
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
    CafeDialog {
        id: updateNotice
        property string title
        onOpened: (updateRestart.enabled ? updateRestart : updateClose).forceActiveFocus()
        onClosed: root.focusShell()
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: updateNotice.close()
            DialogHeading {
                text: "Restart Cafe to play"
                wrapMode: Text.NoWrap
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
        onReturned: {
            // Not from the dialog that says how the title ended.
            if (!root.shellShown) guest.forceActiveFocus()
            else if (!root.dialogOpen) shell.focusResult()
            if (NandStore.held && NandStore.compiling) toast.show(NandStore.rebuildingName + " starts when it is compiled.")
        }
        canPlay: !root.running && !session.starting && session.hasLibrary
        onPlay: (id, name) => {
            shell.showTitle(id)
            root.noteInput()
            root.start(id, name)
        }
        onOpenStorage: shell.openStorage()
        onOpenLogs: {
            root.menuOpen = true
            shell.openLogs()
        }
        onCopied: toast.show("Copied")
    }

    // A short message at the bottom of the window: the menu hint, and how NAND commands ended.
    Rectangle {
        id: toast
        // It shows how to open the menu, which only helps while a title runs without it.
        property string readyId
        property string readyName
        property bool hint: false
        function showHint(message) {
            show(message)
            hint = true
        }
        // How a command ended. It goes when the user comes to a page that says the same.
        property bool result: false
        readonly property bool repeated: result && !NandStore.busy && shell.showsResult()
        onRepeatedChanged: {
            if (!repeated) return
            fade.enabled = false
            opacity = 0
            fade.enabled = true
        }
        function dropHint() { if (hint) opacity = 0 }
        function show(message) {
            readyId = ""
            hint = result = false
            toastText.text = message
            opacity = 1
            hide.restart()
        }
        // In the middle of the page.
        x: shell.contentX + (root.width - shell.contentX - width) / 2
        anchors.bottom: parent.bottom
        // Above the Library's dock.
        anchors.bottomMargin: Theme.s5 + shell.dockHeight
        readonly property real actionWidth: playReady.visible ? playReady.width + Theme.s3 : 0
        width: Math.min(toastText.implicitWidth + actionWidth, root.width - shell.contentX - 4 * Theme.s5) + 2 * Theme.s4
        height: Math.max(52, toastText.implicitHeight + 2 * Theme.s3)
        radius: Math.min(height / 2, Theme.rControl)
        color: Theme.raised
        border.color: Theme.hairlineStrong
        opacity: 0
        visible: opacity > 0
        Behavior on opacity { id: fade; NumberAnimation { duration: 300 } }
        Timer { id: hide; interval: 6000; onTriggered: toast.opacity = 0 }
        Connections {
            target: NandStore
            function onFinished(message) {
                if (shell.showsResult() || NandStore.held && NandStore.succeeded) return
                toast.show(message)
                toast.result = true
            }
        }
        CafeButton {
            id: playReady
            visible: !!toast.readyId && root.running && !session.stopping
            enabled: !root.dialogOpen
            anchors.right: parent.right
            anchors.rightMargin: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            text: "Play"
            primary: true
            onClicked: {
                gameQuestion.ask("switch", toast.readyId, toast.readyName)
                toast.readyId = ""
                toast.opacity = 0
            }
        }
        Text {
            id: toastText
            anchors.verticalCenter: parent.verticalCenter
            x: Theme.s4
            width: parent.width - 2 * Theme.s4 - toast.actionWidth
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            maximumLineCount: 4
            elide: Text.ElideRight
            textFormat: Text.PlainText
            color: Theme.ink
            font.pixelSize: Theme.tTitle
        }
    }
}
