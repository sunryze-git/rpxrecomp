import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// The titles as a grid of covers or a list, over a strip with the selected one and what can be done with it.
Item {
    id: page
    // The Shell.
    required property var host
    property alias pageHeader: header
    signal launch(string titleId, string name)
    signal switchTitle(string titleId, string name)
    signal resume
    signal stop
    signal openStorage
    signal openGame(string titleId)
    property bool running: false
    property string runningId
    property string runningTitle
    readonly property bool canResume: running && runningId === currentTitle.titleId
    property bool starting: false
    property int current: 0
    // The title to select when the page opens. currentId follows the selection once selectionReady.
    property string initialId
    readonly property string currentId: currentTitle.titleId
    property bool selectionReady: false

    readonly property int gutter: Theme.gutter(width)
    readonly property bool narrow: gutter < 30
    // Two rows of covers with two-line names fit under a running game.
    readonly property bool tight: header.session !== null
    readonly property bool list: Preferences.values.libraryList
    readonly property real span: width - 2 * gutter
    readonly property int shownDockHeight: dock.visible ? dock.height : 0
    readonly property int gap: list ? 0 : narrow ? 20 : 28
    readonly property int columns: list ? 1 : Math.max(1, Math.floor((span + gap) / ((narrow ? 110 : 130) + gap)))
    readonly property int tile: Math.floor((span - (columns - 1) * gap) / columns)

    function select(titleId) {
        if (titleId.length === 0) return
        const find = () => {
            for (let i = 0; i < titles.rowCount(); ++i)
                if (titles.data(titles.index(i, 0), TitleLibrary.IdRole) === titleId) return i
            return -1
        }
        let row = find()
        if (row < 0 && titles.filter.length > 0) {
            // The filter hides it.
            clearSearch()
            row = find()
        }
        if (row < 0) return
        current = row
        revealCurrent()
    }

    // Y on a controller. Down from most covers goes to other games, not to the button.
    Keys.onMenuPressed: if (dockHasSettings) openGame(dockTitle.titleId)

    Component.onCompleted: {
        select(initialId)
        selectionReady = true
        focusFirst()
    }
    function focusFirst() {
        if (visibleCount > 0) scroller.forceActiveFocus()
        else if (setupScroll.visible) guide.focusStep() || setupScroll.nextItemInFocusChain(true)?.forceActiveFocus(Qt.TabFocusReason)
        else return false
        return true
    }

    property bool searching: false
    // Keeps the game that was found, or the one before a search that found none.
    function clearSearch() {
        const id = host.selectedId
        titles.filter = ""
        searching = false
        current = 0
        grid.forceLayout()
        select(id)
    }

    TitleLibrary { id: titles }
    property int libraryRevision: 0
    Connections {
        target: titles
        function onModelReset() { page.libraryRevision += 1 }
    }
    Connections {
        target: NandStore
        function onChanged() { page.libraryRevision += 1 }
    }
    readonly property bool hasTitles: titles.totalCount > 0
    readonly property int visibleCount: libraryRevision >= 0 ? titles.rowCount() : 0
    onVisibleCountChanged: {
        if (current >= visibleCount) current = Math.max(0, visibleCount - 1)
        // The last game went, and with it what had the focus.
        if (!hasTitles && selectionReady && Window.window?.activeFocusItem && !Window.window.activeFocusItem.visible) Qt.callLater(focusFirst)
    }
    // libraryRevision: a filter or rescan can put another title at the same index.
    readonly property var currentTitle: libraryRevision < 0 ? ({}) : ({
        name: titles.data(titles.index(current, 0), TitleLibrary.NameRole) ?? "",
        icon: titles.data(titles.index(current, 0), TitleLibrary.IconRole) ?? "",
        standalone: titles.data(titles.index(current, 0), TitleLibrary.StandaloneRole) ?? false,
        titleId: titles.data(titles.index(current, 0), TitleLibrary.IdRole) ?? "",
        state: titles.data(titles.index(current, 0), TitleLibrary.StateRole) ?? TitleLibrary.Ready
    })
    // The strip is about the title that starts, whichever is selected.
    readonly property var dockTitle: starting && host.runningEntry.titleId ? host.runningEntry : currentTitle
    readonly property bool dockHasSettings: dockTitle.titleId.length > 0 && !dockTitle.standalone

    property int modRevision: 0
    Connections {
        target: ModStore
        function onChanged() { page.modRevision += 1 }
    }
    readonly property bool hasSettings: currentTitle.titleId.length > 0 && !currentTitle.standalone
    readonly property bool currentNeedsRebuild: modRevision >= 0 && hasSettings && ModStore.titleNeedsRebuild(currentTitle.titleId)
    // What the strip says under the title: what Cafe is doing, else how the title stands.
    readonly property string dockStatusMessage: {
        if (host.stopping && !page.running) return host.stopStatus
        if (page.starting) return "Starting " + (page.runningTitle || page.currentTitle.name) + "…"
        const status = host.taskStatus(currentTitle.titleId)
        if (status) return status
        if (!host.canRequestPlay) return (NandStore.step || "Working") + "…"
        // How compiling it failed or was canceled, until the next command.
        if (["import", "play"].includes(NandStore.lastJob) && !NandStore.succeeded && NandStore.rebuildingId === page.currentTitle.titleId)
            return NandStore.result
        return ""
    }
    readonly property string titleStatus: currentTitle.state === TitleLibrary.NotCompiled ? "Not compiled yet"
        : currentTitle.state === TitleLibrary.Outdated ? "Needs compiling again"
        : currentNeedsRebuild ? "Needs compiling again for its mods" : "Ready to play"

    Column {
        anchors.centerIn: parent
        visible: !page.hasTitles && (page.running || page.starting)
        spacing: Theme.s2
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: page.running ? page.runningTitle || "A game is running"
                : page.runningTitle ? "Starting " + page.runningTitle + "…" : "Starting…"
            textFormat: Text.PlainText
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: !page.starting
            text: "Open Cafe on its own to choose from your library."
            color: Theme.muted
            font.pixelSize: Theme.tBody
        }
    }

    PageHeader {
        id: header
        text: setupScroll.visible ? guide.title : "Library"
        shell: page.host

        CafeTextField {
            id: searchField
            visible: page.searching
            width: Math.min(240, page.span - 330)
            placeholderText: "Search"
            Accessible.name: "Search library"
            text: titles.filter
            onTextEdited: {
                titles.filter = text
                page.current = 0
            }
            Keys.onDownPressed: event => {
                if (page.visibleCount > 0) {
                    scroller.forceActiveFocus(Qt.TabFocusReason)
                    event.accepted = true
                }
            }
            function enter() {
                if (!page.focusPlay() && page.visibleCount > 0) scroller.forceActiveFocus(Qt.TabFocusReason)
            }
            Keys.onReturnPressed: enter()
            Keys.onEnterPressed: enter()
            // Before the menu's shortcut takes it.
            Keys.onShortcutOverride: event => event.accepted = event.key === Qt.Key_Escape
            Keys.onPressed: event => {
                if (event.key !== Qt.Key_Escape && event.key !== Qt.Key_Back) return
                page.clearSearch()
                searchButton.forceActiveFocus(Qt.BacktabFocusReason)
                event.accepted = true
            }
        }
        Row {
            visible: page.hasTitles
            spacing: 2
            CafeButton {
                id: searchButton
                symbol: "search"
                quiet: true
                subtle: true
                chosen: page.searching
                Accessible.name: "Search"
                Accessible.checked: page.searching
                KeyNavigation.left: searchField
                KeyNavigation.right: gridButton
                onClicked: {
                    if (page.searching) page.clearSearch()
                    else {
                        page.searching = true
                        searchField.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
            }
            CafeButton {
                id: gridButton
                symbol: "library"
                quiet: true
                subtle: true
                chosen: !page.list
                Accessible.name: "Grid"
                Accessible.checked: chosen
                KeyNavigation.right: listButton
                onClicked: Preferences.set("libraryList", false)
            }
            CafeButton {
                id: listButton
                symbol: "list"
                quiet: true
                subtle: true
                chosen: page.list
                Accessible.name: "List"
                Accessible.checked: chosen
                KeyNavigation.right: addButton
                onClicked: Preferences.set("libraryList", true)
            }
        }
        CafeButton {
            id: addButton
            visible: page.hasTitles
            symbol: "plus"
            text: "Add game"
            // Dimmed while it cannot, but it takes a press to say why.
            readonly property string blocked: page.host.addBlocked || NandStore.importBlocked
            subtle: blocked.length > 0
            Accessible.description: blocked
            onClicked: blocked ? page.host.notice(blocked) : gameChooser.open()
        }
    }

    ScrollPage {
        id: setupScroll
        y: header.height
        width: parent.width
        height: parent.height - y
        visible: !page.hasTitles && !page.running && !page.starting
        maxWidth: 760

        SetupGuide {
            id: guide
            running: page.running
            onOpenLogs: page.host.openLogs()
        }
    }

    FolderDialog {
        id: gameChooser
        title: "Choose a decrypted game, update or DLC folder"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: NandStore.importTitle(selectedFolder.toString())
    }

    // Games that a Cafe update made outdated, else a system build that was stopped, failed or was made for an
    // older Cafe. Games do not wait for that one.
    Rectangle {
        id: setupBanner
        readonly property int games: titles.outdatedGames
        readonly property int unbuilt: NandStore.systemTotal - NandStore.systemBuilt - NandStore.systemOutdated
        visible: page.hasTitles && !page.running && !page.starting && !NandStore.busy && !Preferences.setupDismissed
                 && (games > 0 || NandStore.systemBuilt < NandStore.systemTotal && NandStore.systemBuilt + NandStore.systemOutdated > 0)
        x: page.gutter
        y: header.height
        width: page.span
        height: Math.max(56, bannerText.implicitHeight + 2 * Theme.s3)
        radius: Theme.rControl
        color: Theme.raised2
        border.color: Theme.hairline
        Text {
            id: bannerText
            x: Theme.s4
            width: bannerActions.x - 2 * Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            text: setupBanner.games > 0
                ? setupBanner.games + (setupBanner.games === 1 ? " game needs" : " games need") + " compiling again"
                  + (NandStore.playBlocked ? " before you can play. " + NandStore.playBlocked + "."
                     : setupBanner.games === 1 ? ". It compiles when you play it. Your saves stay."
                     : ". Each one compiles when you play it. Your saves stay.")
                : "Optional system apps: " + NandStore.systemBuilt + " of " + NandStore.systemTotal + " ready"
                + (NandStore.systemOutdated > 0 ? ", " + NandStore.systemOutdated + " to rebuild" : "")
                + (setupBanner.unbuilt > 0 ? ", " + setupBanner.unbuilt + " not built yet" : "") + ". Games run without them."
            color: Theme.ink
            font.pixelSize: Theme.tBody
            wrapMode: Text.WordWrap
        }
        Row {
            id: bannerActions
            anchors.right: parent.right
            anchors.rightMargin: Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            CafeButton {
                text: "Not now"
                quiet: true
                onClicked: {
                    Preferences.setupDismissed = true
                    scroller.forceActiveFocus()
                }
            }
            CafeButton {
                readonly property bool blocked: (setupBanner.games > 0 ? NandStore.playBlocked : NandStore.buildBlocked).length > 0
                visible: blocked || setupBanner.games === 0
                text: blocked ? "Open Storage" : setupBanner.unbuilt > 0 ? "Resume building apps" : "Rebuild apps"
                onClicked: blocked ? page.openStorage() : NandStore.build()
            }
        }
    }

    Column {
        anchors.centerIn: parent
        visible: page.hasTitles && page.visibleCount === 0
        spacing: Theme.s3
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "No games found"
            color: Theme.muted
            font.pixelSize: Theme.tLabel
        }
        CafeButton {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "Clear search"
            onClicked: {
                page.clearSearch()
                scroller.forceActiveFocus()
            }
        }
    }

    Flickable {
        id: scroller
        visible: page.visibleCount > 0
        // Room for the selection's outline, which stands outside the cover.
        readonly property int edge: 6
        y: header.height + (setupBanner.visible ? setupBanner.height + Theme.s4 : 0) - edge + (page.tight ? 0 : Theme.s1)
        width: page.width
        height: parent.height - y - page.shownDockHeight
        contentWidth: width
        // Hiding the dock leaves the end of the scrolling where it was, so selecting a title moves nothing.
        contentHeight: grid.height + edge + Theme.s5 + (dock.visible ? 0 : dock.height)
        onActiveFocusChanged: if (activeFocus) page.revealCurrent()
        onHeightChanged: Qt.callLater(page.revealCurrent)
        onWidthChanged: Qt.callLater(page.revealCurrent)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar { rightPadding: Theme.s1; bottomPadding: Theme.s2 }
        activeFocusOnTab: page.visibleCount > 0
        // The focus stays here while the selection moves, so moving says what is selected.
        Accessible.role: Accessible.List
        Accessible.name: "Games"
        Accessible.description: page.currentTitle.name
        Accessible.focusable: true
        Keys.onLeftPressed: event => {
            event.accepted = page.current % page.columns > 0
            if (event.accepted) page.move(-1)
        }
        Keys.onRightPressed: page.move(1)
        Keys.onUpPressed: event => {
            event.accepted = page.current >= page.columns
            if (event.accepted) page.move(-page.columns)
        }
        Keys.onDownPressed: event => {
            const rowStart = page.current - page.current % page.columns
            event.accepted = rowStart + page.columns < titles.rowCount()
            if (event.accepted) page.move(page.columns)
            else event.accepted = page.focusPlay()
        }
        Keys.onReturnPressed: page.play()
        Keys.onEnterPressed: page.play()
        Keys.onPressed: event => {
            if (event.key === Qt.Key_Home) page.move(-page.current)
            else if (event.key === Qt.Key_End) page.move(titles.rowCount())
            else return
            event.accepted = true
        }

        Grid {
            id: grid
            // What the covers leave over goes to both sides.
            x: page.gutter + Math.floor((page.span - page.columns * page.tile - (page.columns - 1) * page.gap) / 2)
            y: scroller.edge
            columns: page.columns
            columnSpacing: page.gap
            rowSpacing: page.list ? Theme.s1 : page.tight ? 16 : page.narrow ? 22 : 28

            Repeater {
                id: cells
                model: titles
                delegate: Item {
                    id: cell
                    required property string name
                    required property string icon
                    required property string titleId
                    required property int index
                    readonly property bool selected: page.current === index
                    readonly property var task: page.host.taskFor(titleId)
                    readonly property string taskLabel: !task ? "" : !task.active ? "Queued"
                        : NandStore.progressIndeterminate ? "Preparing" : NandStore.progressPercent + "%"
                    width: page.tile
                    height: page.list ? 46 : cover.height + caption.anchors.topMargin + caption.implicitHeight
                    Accessible.role: Accessible.ListItem
                    Accessible.name: cell.name
                    Accessible.description: page.host.taskStatus(cell.titleId)
                    Accessible.selected: selected
                    Accessible.onPressAction: { page.current = cell.index; page.play() }

                    Rectangle {
                        visible: page.list
                        anchors.fill: parent
                        radius: Theme.rControl
                        color: cell.selected ? Theme.accentSoft : hover.hovered ? Theme.hovered : "transparent"
                        FocusRing { gap: 0; visible: cell.selected && scroller.activeFocus }
                    }
                    TitleCover {
                        id: cover
                        x: page.list ? Theme.s2 : 0
                        y: page.list ? 7 : 0
                        width: page.list ? 32 : page.tile
                        radius: page.list ? Math.min(Theme.rSmall + 1, 8) : Theme.rTile
                        icon: cell.icon
                        name: cell.name
                        highlighted: hover.hovered && !page.list
                        Rectangle {
                            visible: !page.list && !!cell.task
                            anchors.right: parent.right
                            anchors.bottom: parent.bottom
                            anchors.margins: Theme.s2
                            width: badge.implicitWidth + Theme.s3
                            height: badge.implicitHeight + Theme.s1
                            radius: Theme.rSmall
                            color: Theme.raised
                            Text {
                                id: badge
                                anchors.centerIn: parent
                                text: cell.taskLabel
                                color: Theme.accentText
                                font.pixelSize: Theme.tSmall
                                font.weight: Font.DemiBold
                            }
                        }
                        // The selection, heavier while the keyboard or controller is on it.
                        Rectangle {
                            visible: cell.selected && !page.list
                            readonly property bool active: scroller.activeFocus && !Preferences.pointerInput
                            anchors.fill: parent
                            anchors.margins: -3 - border.width
                            radius: parent.radius > 0 ? parent.radius + 3 + border.width : 0
                            color: "transparent"
                            border.color: Theme.accent
                            border.width: active ? 3 : 2
                        }
                    }
                    Text {
                        id: caption
                        // Not an anchor for each layout: a switch between the two leaves a wrong height.
                        y: page.list ? cover.y + (cover.height - height) / 2 : cover.y + cover.height + anchors.topMargin
                        anchors.topMargin: page.tight ? Theme.s2 : 10
                        x: page.list ? cover.x + cover.width + Theme.s3 : 0
                        width: parent.width - x - (page.list ? Theme.s3 : 0)
                        text: page.list && cell.task ? cell.taskLabel + " · " + cell.name : cell.name
                        textFormat: Text.PlainText
                        color: cell.selected ? Theme.accentText : Theme.label
                        font.pixelSize: page.narrow ? Theme.tBody : Theme.tLabel
                        font.weight: cell.selected ? Font.DemiBold : Font.Medium
                        wrapMode: page.list ? Text.NoWrap : Text.Wrap
                        maximumLineCount: page.list ? 1 : 2
                        elide: Text.ElideRight
                    }
                    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                    TapHandler {
                        onTapped: { page.current = cell.index; scroller.forceActiveFocus() }
                        onDoubleTapped: { page.current = cell.index; page.play() }
                    }
                }
            }
        }
    }

    readonly property bool canPlay: !starting && !host.stopping && host.canRequestPlay && currentTitle.titleId.length > 0
    function play() {
        if (canResume) resume()
        else if (running && canPlay) switchTitle(currentTitle.titleId, currentTitle.name)
        else if (!running && canPlay) launch(currentTitle.titleId, currentTitle.name)
    }

    function focusPlay() {
        const button = cancelButton.visible ? cancelButton : playButton
        if (!dock.visible || !button.enabled) return false
        button.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    function focusSettings() {
        if (canResume) return header.session?.focusSettings() ?? false
        if (!dock.visible || !settingsButton.enabled) return false
        settingsButton.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    function move(step) {
        const next = Math.max(0, Math.min(titles.rowCount() - 1, current + step))
        current = next
        revealCurrent()
        scroller.Accessible.announce(currentTitle.name)
    }

    function revealCurrent() {
        const cell = cells.itemAt(current)
        if (!cell) return
        const top = cell.y
        // The whole row, whose tallest caption may be another title's.
        const start = current - current % columns
        let height = 0
        for (let i = start; i < Math.min(start + columns, cells.count); ++i) height = Math.max(height, cells.itemAt(i)?.height ?? 0)
        const bottom = cell.y + height + scroller.edge + Theme.s1
        const room = page.height - scroller.y - dock.height
        scroller.cancelFlick()
        if (top < scroller.contentY) scroller.contentY = top
        else if (bottom > scroller.contentY + room) scroller.contentY = bottom - room
    }

    Rectangle {
        id: dock
        // The strip has the running game.
        visible: page.visibleCount > 0 && !page.canResume
        width: parent.width
        height: 83
        anchors.bottom: parent.bottom
        color: Theme.bar

        Rectangle { width: parent.width; height: 1; color: Theme.hairline }

        TitleCover {
            id: dockCover
            x: page.gutter
            width: 43
            radius: Math.min(Theme.rControl, 10)
            anchors.verticalCenter: parent.verticalCenter
            icon: page.dockTitle.icon
            name: page.dockTitle.name
        }
        Column {
            x: dockCover.x + dockCover.width + Theme.s3
            width: Math.max(0, dockActions.x - x - Theme.s3)
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            Text {
                width: parent.width
                elide: Text.ElideRight
                text: page.dockTitle.name
                textFormat: Text.PlainText
                color: Theme.ink
                font.pixelSize: Theme.tNav
                font.weight: Font.DemiBold
            }
            Text {
                width: parent.width
                elide: Text.ElideRight
                text: page.dockStatusMessage || page.titleStatus
                textFormat: Text.PlainText
                color: Theme.muted
                font.pixelSize: Theme.tSmall
                font.features: { "tnum": 1 }
            }
        }
        Row {
            id: dockActions
            anchors.right: parent.right
            anchors.rightMargin: page.gutter
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            Keys.onUpPressed: scroller.forceActiveFocus(Qt.BacktabFocusReason)
            CafeButton {
                id: settingsButton
                symbol: "settings"
                text: "Game settings"
                padButton: "Y"
                quiet: true
                enabled: page.dockHasSettings
                KeyNavigation.right: cancelButton.visible ? cancelButton : playButton
                onClicked: page.openGame(page.dockTitle.titleId)
            }
            Item { width: Theme.s1; height: 1 }
            CafeButton {
                id: cancelButton
                visible: page.starting && (page.host.canCancel || page.host.stopping)
                text: "Cancel"
                enabled: page.host.canCancel
                KeyNavigation.left: settingsButton
                onClicked: page.stop()
            }
            // It stays where it was, so that pressing it twice does not cancel.
            CafeButton {
                id: playButton
                symbol: page.starting ? "" : "play"
                text: page.starting ? "Starting…" : page.host.warming(page.currentTitle.titleId) ? "Play now" : "Play"
                // Starting this one ends the running one, so Resume comes first.
                primary: !page.running
                enabled: page.canPlay
                KeyNavigation.left: cancelButton.visible ? cancelButton : settingsButton
                onClicked: page.play()
            }
        }
    }
}
