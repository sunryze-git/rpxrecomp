import QtQuick
import Cafe.Ui

// Cafe itself: the sidebar with the pages, and the current page beside it.
Item {
    id: shell
    readonly property bool narrow: width < 900
    // The panel becomes visible on the first frame of its fade-in.
    onVisibleChanged: if (visible && running) focusResume()
    // It stays visible when the menu opens again while it fades out.
    onActiveFocusChanged: if (activeFocus) Qt.callLater(focusIfEmpty)
    // Controls come and go with the running game, a build or a restart. When the focused one goes, focus stays in Cafe.
    Connections {
        target: shell.Window.window
        function onActiveFocusItemChanged() { Qt.callLater(shell.recoverFocus) }
    }
    // A hidden control keeps the focus, without a change to hear of.
    onRunningChanged: Qt.callLater(recoverFocus)
    onTasksByIdChanged: Qt.callLater(recoverFocus)
    onRestartNeededChanged: Qt.callLater(recoverFocus)
    function recoverFocus() {
        const window = shell.Window.window
        // A key binding that listens holds the focus itself.
        if (!visible || !window?.active || Preferences.capturing) return
        const item = window.activeFocusItem
        // A page's loader takes the focus of what it held.
        if (!item || item === window.contentItem || !item.visible || (inPage(item) && !item.activeFocusOnTab)) focusHome()
    }
    function focusIfEmpty() {
        if (!activeFocus || !visible) return
        if (running) focusResume()
        else focusHome()
    }

    // Library, a game's settings, Storage, Settings, Logs and Tasks. Older versions had their Mods page second, and a
    // restart into this one passes the number on.
    readonly property int libraryPage: 0
    readonly property int gamePage: 1
    readonly property int storagePage: 2
    readonly property int logsPage: 4
    readonly property int tasksPage: 5
    property alias page: nav.current
    property bool running: false
    property bool starting: false
    // The running or starting title was told to stop. Another may start after it.
    property bool stopping: false
    property string nextTitle
    readonly property string stopStatus: !stopping ? "" : nextTitle ? "Switching to " + nextTitle + "…" : "Stopping…"
    // Whether a starting title can still be stopped. One that Cafe was opened with cannot.
    property bool canCancel: false
    property string runningTitle
    property string runningId
    // A restart would replace the process under a running command or a starting title.
    readonly property bool restartNeeded: (Preferences.restartNeeded || NandStore.restartNeeded) && !NandStore.busy
    // Preparation can queue behind a build. Storage changes still need exclusive access.
    readonly property string addBlocked: running || starting ? "Stop " + runningName + " to add games or mods"
                                        : !canPrepare ? "You can add games when the current task finishes" : ""
    readonly property bool canPrepare: !NandStore.busy || NandStore.compiling
    readonly property bool canRequestPlay: canPrepare || (running && !NandStore.job)
    // Index once for all the Library covers. An active job takes precedence over a queued update.
    readonly property var tasksById: {
        const byId = {}
        for (const task of NandStore.tasks) {
            const id = task.titleId.toLowerCase()
            if (id && (!byId[id] || task.active)) byId[id] = task
        }
        return byId
    }
    function taskFor(id) { return tasksById[id.toLowerCase()] }
    function taskStatus(id) {
        const task = taskFor(id)
        const pending = id && NandStore.pendingPlay.toLowerCase() === id.toLowerCase()
        if (!task) return pending ? "Launch queued" : ""
        const status = task.active ? NandStore.progressTitle + (NandStore.progressIndeterminate ? "" : ", " + NandStore.progressPercent + "%") : "Queued"
        return pending ? status + " · Launch queued" : status
    }
    function warming(id) { return NandStore.preparingShaders && !!taskFor(id)?.active }
    signal launch(string titleId, string name)
    signal switchTitle(string titleId, string name)
    signal resume
    signal stop
    signal quit
    signal notice(string message)

    TitleLibrary { id: titles }
    // What the library has on a title. totalCount's signal follows every change of the list.
    function lookUp(id) { return titles.totalCount > 0 && id.length > 0 ? titles.find(id) : ({}) }
    readonly property var runningEntry: lookUp(runningId)
    readonly property string runningName: runningTitle || runningEntry.name || "the running game"
    readonly property bool selectedListed: !!lookUp(selectedId).titleId

    QtObject {
        id: nav
        property int current: {
            const page = Math.max(0, Math.min(shell.tasksPage, Preferences.restored.tab ?? 0))
            const title = Preferences.restored.title ?? ""
            const entry = page === shell.gamePage ? shell.lookUp(title) : {}
            return page === shell.gamePage && (!entry.titleId || entry.standalone) ? shell.libraryPage : page
        }
        onCurrentChanged: shell.savePlace()
    }
    // The title the Library selects when it opens, and the one it last selected.
    property string selectedId: Preferences.restored.title ?? ""
    function savePlace() { Preferences.setPlace(nav.current, selectedId) }
    // Opens the Library with this title selected.
    function showTitle(titleId) {
        selectedId = titleId
        if (nav.current === libraryPage) pages.item?.select(titleId)
        else nav.current = libraryPage
    }
    onSelectedIdChanged: savePlace()
    // A game can go while its settings are open, as when the storage is reset.
    onSelectedListedChanged: if (nav.current === gamePage && !selectedListed) {
        const focused = Window.window?.activeFocusItem
        nav.current = libraryPage
        if (focused && !Window.window.activeFocusItem?.visible) focusHome()
    }

    // Controller and keyboard navigation: up and down walk the sidebar and the page's rows, left and right the
    // controls of a row. Right enters the page, left from a row's first control and B step back to the sidebar, B
    // there closes the menu, and L and R change pages.
    function inPage(item) {
        for (let parent = item; parent; parent = parent.parent)
            if (parent === pages) return true
        return false
    }
    function focusTab() { sidebar.focusPage() }
    // Where work goes on: the selected title, or the sidebar.
    function focusHome() {
        if (nav.current === libraryPage ? !pages.item?.focusFirst() : nav.current !== gamePage || !pages.item?.focusPlay()) focusTab()
    }
    // The running game's Resume, wherever this page has it. The Library selects that game.
    function focusResume() {
        if (nav.current === libraryPage) pages.item?.select(runningId)
        if (showSession) pages.item?.pageHeader.session?.focusResume()
        else pages.item?.focusPlay()
    }
    // After a compile or an error: on Play when the page can start the title, on the setup guide's open step in
    // an empty library, else on the sidebar.
    function focusResult() {
        if (pages.item?.focusPlay?.()) return
        if (nav.current === libraryPage && !pages.item?.hasTitles) focusHome()
        else focusTab()
    }
    // The running game's own settings have Stop and Resume. The other pages show them under their name.
    readonly property bool showSession: running && !(nav.current === gamePage && selectedId === runningId)
    readonly property int dockHeight: visible && nav.current === libraryPage ? pages.item?.shownDockHeight ?? 0 : 0
    readonly property int contentX: visible ? sidebar.width : 0
    // Whether the page already says how the last command ended.
    function showsResult() {
        return visible && (nav.current === libraryPage && pages.item?.dockStatusMessage === NandStore.result
                           || nav.current === gamePage && !!pages.item?.showsSaveResult
                           || nav.current === storagePage && (NandStore.lastJob === "backup" && !NandStore.backupId
                                                                   || NandStore.lastJob === "tickets" && !!pages.item?.view))
    }
    function open(page) {
        nav.current = page
        focusTab()
    }
    function openLogs() { open(logsPage) }
    function openStorage() { open(storagePage) }
    function openGame(titleId) {
        selectedId = titleId
        nav.current = gamePage
        pages.item?.focusFirst()
    }
    function closeGame() {
        nav.current = libraryPage
        if (!pages.item?.focusSettings()) focusHome()
    }
    function enterPage() {
        if (pages.item?.focusFirst?.()) return
        const next = pages.item?.nextItemInFocusChain(true)
        if (next && inPage(next)) next.forceActiveFocus(Qt.TabFocusReason)
    }
    // The controls beside this one, with itself, in their order. What scrolls is in no row with what stays.
    function rowOf(item) {
        const scroller = item => {
            for (let parent = item.parent; parent; parent = parent.parent) if (parent instanceof Flickable) return parent
            return null
        }
        const middle = item => item.mapToItem(pages, 0, item.height / 2).y
        const spans = (item, y) => Math.abs(middle(item) - y) < item.height / 2
        const row = [item]
        for (const forward of [false, true]) {
            let next = item.nextItemInFocusChain(forward)
            while (next && !row.includes(next) && inPage(next) && scroller(next) === scroller(item) && (spans(next, middle(item)) || spans(item, middle(next)))) {
                if (forward) row.push(next)
                else row.unshift(next)
                next = next.nextItemInFocusChain(forward)
            }
        }
        return row
    }
    // To the control with the same place in the next row, or that row's last one.
    function step(forward) {
        const item = Window.window.activeFocusItem, row = rowOf(item)
        const next = row[forward ? row.length - 1 : 0].nextItemInFocusChain(forward)
        if (next && inPage(next) && !row.includes(next)) {
            const others = rowOf(next)
            others[Math.min(row.indexOf(item), others.length - 1)].forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
        } else if (!forward) focusTab()
        else for (let parent = item; parent; parent = parent.parent) if (parent.readOn) return parent.readOn()
    }
    function stepAside(forward) {
        const row = rowOf(Window.window.activeFocusItem)
        const next = row[row.indexOf(Window.window.activeFocusItem) + (forward ? 1 : -1)]
        if (next) next.forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
        else if (!forward) focusTab()
    }
    Keys.onPressed: event => {
        event.accepted = true
        const inside = inPage(Window.window.activeFocusItem)
        if (event.key === Qt.Key_Down && inside) step(true)
        else if (event.key === Qt.Key_Up && inside) step(false)
        else if (event.key === Qt.Key_Left && inside) stepAside(false)
        else if (event.key === Qt.Key_Right && inside) stepAside(true)
        else if (event.key === Qt.Key_PageUp) sidebar.pick(sidebar.currentRow - 1)
        else if (event.key === Qt.Key_PageDown) sidebar.pick(sidebar.currentRow + 1)
        else if (event.key === Qt.Key_Back || event.key === Qt.Key_Escape) {
            if (nav.current === gamePage && inside) closeGame()
            else if (inside) focusTab()
            else if (running) resume()
        } else event.accepted = false
    }

    Sidebar {
        id: sidebar
        width: shell.narrow ? 166 : 204
        height: parent.height
        current: nav.current
        showRestart: shell.restartNeeded && !shell.running && !shell.starting
        onPicked: page => nav.current = page
        onEntered: shell.enterPage()
        onQuit: shell.quit()
    }

    Loader {
        id: pages
        x: sidebar.width
        width: parent.width - sidebar.width
        height: parent.height
        sourceComponent: [library, gamePageView, storagePageView, settingsPageView, logsPageView, tasksPageView][nav.current]
        onLoaded: { item.opacity = 0; fade.restart() }
        NumberAnimation { id: fade; target: pages.item; property: "opacity"; to: 1; duration: 140 }
    }
    Connections {
        target: NandStore
        function onFinished() {
            if (NandStore.succeeded && ["rebuild", "import", "play"].includes(NandStore.lastJob)
                    && NandStore.rebuildingId.length > 0)
                ModStore.clearRebuildNeeded(NandStore.rebuildingId)
        }
    }
    // A download goes on while other pages are open, but not beside a game or a storage task.
    function showsMod(id) {
        return nav.current === gamePage && !!pages.item?.finding && ModCatalog.modsForTitle(selectedId).some(mod => mod.id === id)
    }
    readonly property bool modsWait: running || starting || NandStore.busy
    onModsWaitChanged: if (modsWait && ModCatalog.installing.length > 0) {
        ModCatalog.cancel()
        notice("Stopped the download of a mod")
    }
    Connections {
        target: ModCatalog
        function onDownloaded(folder, id) {
            ModStore.importMod(folder)
            // The Mods tab shows the status itself.
            const modsTab = nav.current === gamePage && pages.item?.section === 1 && !pages.item.finding
            if (!modsTab && !shell.showsMod(id)) shell.notice(ModStore.status)
        }
        function onFailed(message, id) { if (!shell.showsMod(id)) shell.notice("Could not install the mod. " + message) }
    }
    // A mod goes to the selected game unless it names another, and the settings of the game it changes open.
    function addMods(urls) {
        const added = []
        let skipped = 0
        for (const url of urls) {
            if (!ModStore.isModFolder(url)) skipped += 1
            else if (ModStore.importMod(url, selectedId)) added.push(ModStore.lastImported())
        }
        const ids = ModStore.modsForTitle("").filter(mod => added.includes(mod.id)).flatMap(mod => mod.titleIds)
        const id = ids.length === 0 || ids.includes(selectedId) ? selectedId : ids.find(id => lookUp(id).titleId) ?? ""
        if (id.length > 0 && lookUp(id).titleId && !lookUp(id).standalone) {
            openGame(id)
            pages.item.section = 1 // Mods
        } else notice(ModStore.succeeded ? ModStore.status + ", for a game that is not in the library" : ModStore.status)
        if (skipped > 0) notice("Skipped folders that are not mods")
    }
    DropArea {
        id: dropArea
        anchors.fill: parent
        onDropped: drop => {
            if (!drop.hasUrls || drop.urls.length === 0) return
            if (shell.addBlocked) {
                drop.accepted = false
                shell.notice(shell.addBlocked)
                return
            }
            const urls = []
            for (let i = 0; i < drop.urls.length; ++i) urls.push(drop.urls[i].toString())
            if (ModStore.isModFolder(urls[0])) {
                if (shell.modsWait) shell.notice("You can add mods when the current task finishes")
                else shell.addMods(urls)
                return
            }
            if (!NandStore.busy && !NandStore.exists && NandStore.isDump(urls[0])) {
                shell.openStorage()
                NandStore.setDumpPath(urls[0])
                return
            }
            if (NandStore.importBlocked) {
                shell.notice(NandStore.importBlocked)
                return
            }
            for (const url of urls) NandStore.importTitle(url)
            shell.open(shell.tasksPage)
        }
    }
    Rectangle {
        anchors.fill: parent
        visible: dropArea.containsDrag
        color: Theme.scrim
        z: 50
        Rectangle {
            anchors.centerIn: parent
            width: Math.min(360, parent.width - 2 * Theme.s6)
            height: 96
            radius: Theme.rTile
            color: Theme.raised
            border.color: shell.addBlocked ? Theme.hairlineStrong : Theme.accent
            border.width: 2
            Text {
                anchors.centerIn: parent
                width: parent.width - 2 * Theme.s4
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                maximumLineCount: 3
                elide: Text.ElideRight
                textFormat: Text.PlainText
                text: shell.addBlocked || "Drop game or mod folder"
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
            }
        }
    }
    Component {
        id: library
        Library {
            host: shell
            initialId: shell.selectedId
            // The page selects its first title before it reads initialId. A filter that matches nothing
            // keeps the last selection.
            onCurrentIdChanged: if (selectionReady && currentId.length > 0) shell.selectedId = currentId
            onSelectionReadyChanged: if (currentId.length > 0) shell.selectedId = currentId
            running: shell.running
            runningId: shell.runningId
            runningTitle: shell.runningTitle
            starting: shell.starting
            onLaunch: (id, name) => shell.launch(id, name)
            onSwitchTitle: (id, name) => shell.switchTitle(id, name)
            onResume: shell.resume()
            onStop: shell.stop()
            onOpenStorage: shell.openStorage()
            onOpenGame: id => shell.openGame(id)
        }
    }
    Component {
        id: gamePageView
        GameSettings {
            host: shell
            titleId: shell.selectedId
            entry: shell.lookUp(shell.selectedId)
            running: shell.running
            runningId: shell.runningId
            runningTitle: shell.runningTitle
            runningName: shell.runningName
            starting: shell.starting
            onLaunch: (id, name) => shell.launch(id, name)
            onSwitchTitle: (id, name) => shell.switchTitle(id, name)
            onResume: shell.resume()
            onStop: shell.stop()
            onBack: shell.closeGame()
        }
    }
    Component { id: tasksPageView; Tasks { host: shell } }
    Component { id: storagePageView; Nand { host: shell; running: shell.running || shell.starting } }
    Component { id: settingsPageView; Settings { host: shell; running: shell.running || shell.starting } }
    Component { id: logsPageView; Logs { host: shell; onNotice: message => shell.notice(message) } }
}
