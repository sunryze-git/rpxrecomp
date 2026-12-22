import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Effects
import QtQuick.Dialogs
import Cafe.Ui

// A grid of title icons with a dock below it for the selected title.
Item {
    id: page
    signal launch(string titleId, string name)
    signal switchTitle(string titleId, string name)
    signal resume
    signal openNand
    signal openMods(string titleId)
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

    readonly property int gutter: width < 900 ? Theme.s5 : Theme.s6
    readonly property int inset: height < 540 ? Theme.s4 : Theme.s5
    readonly property real span: width - 2 * gutter
    readonly property int labelHeight: 28
    readonly property int shownDockHeight: dock.visible ? dockHeight : 0
    readonly property int dockHeight: height < 540 ? 72 : 88
    readonly property int filterBarHeight: Theme.controlHeight + Theme.s4 + (setupBanner.visible ? setupBanner.height + Theme.s4 : 0)
    readonly property real availableHeight: height - dockHeight - 2 * inset - filterBarHeight

    // Fit two rows at minimum size and keep icons at or below their native resolution.
    readonly property int columns: Math.max(1, Math.round((span + Theme.s4) / (128 + Theme.s4)))
    readonly property int tile: Math.min(128, Math.floor((span + Theme.s4) / columns) - Theme.s4,
                                         Math.max(112, Math.floor((availableHeight - Theme.s4) / 2) - labelHeight))
    readonly property real row: tile + labelHeight + Theme.s4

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
            titles.filter = ""
            row = find()
        }
        if (row < 0) return
        current = row
        revealCurrent()
    }

    Component.onCompleted: {
        select(initialId)
        selectionReady = true
        if (visibleCount > 0) scroller.forceActiveFocus()
        else if (setupScroll.visible) setupScroll.nextItemInFocusChain(true)?.forceActiveFocus(Qt.TabFocusReason)
    }

    TitleLibrary { id: titles }
    property int libraryRevision: 0
    Connections {
        target: titles
        function onModelReset() { page.libraryRevision += 1 }
        function onRowsInserted() { page.libraryRevision += 1 }
        function onRowsRemoved() { page.libraryRevision += 1 }
    }
    Connections {
        target: NandStore
        function onChanged() { page.libraryRevision += 1 }
    }
    readonly property bool hasTitles: titles.totalCount > 0
    readonly property int visibleCount: libraryRevision >= 0 ? titles.rowCount() : 0
    onVisibleCountChanged: if (current >= visibleCount) current = Math.max(0, visibleCount - 1)
    // libraryRevision: a filter or rescan can put another title at the same index.
    readonly property var currentTitle: libraryRevision < 0 ? ({}) : ({
        name: titles.data(titles.index(current, 0), TitleLibrary.NameRole) ?? "",
        code: titles.data(titles.index(current, 0), TitleLibrary.CodeRole) ?? "",
        detail: titles.data(titles.index(current, 0), TitleLibrary.DetailRole) ?? "",
        standalone: titles.data(titles.index(current, 0), TitleLibrary.StandaloneRole) ?? false,
        titleId: titles.data(titles.index(current, 0), TitleLibrary.IdRole) ?? "",
        state: titles.data(titles.index(current, 0), TitleLibrary.StateRole) ?? TitleLibrary.Ready
    })
    readonly property bool needsCompile: currentTitle.titleId.length > 0 && currentTitle.state !== TitleLibrary.Ready

    property int modRevision: 0
    Connections {
        target: ModStore
        function onChanged() { page.modRevision += 1 }
    }
    readonly property bool canManageMods: currentTitle.titleId.length > 0 && !currentTitle.standalone
    readonly property int currentModCount: modRevision >= 0 && canManageMods ? ModStore.titleModCount(currentTitle.titleId) : 0
    readonly property bool currentNeedsRebuild: modRevision >= 0 && canManageMods && ModStore.titleNeedsRebuild(currentTitle.titleId)
    readonly property var detailParts: {
        if (!currentTitle.detail) return []
        return currentTitle.detail.split(" · ").filter(part => part.length > 0)
    }
    readonly property string dockStatusMessage: {
        if (page.starting) return "Starting " + (page.runningTitle || page.currentTitle.name) + "…"
        if (NandStore.compiling)
            return NandStore.progressTitle + (NandStore.progressIndeterminate ? "" : ", " + NandStore.progressPercent + "%")
        if (NandStore.busy) return (NandStore.step || "Working") + "…"
        if (needsCompile && page.running) return "Stop the running title to compile this one"
        // How compiling it failed or was canceled, until the next command.
        if (["import", "play"].includes(NandStore.lastJob) && !NandStore.succeeded && NandStore.rebuildingId === page.currentTitle.titleId)
            return NandStore.result
        return ""
    }

    Column {
        anchors.centerIn: parent
        visible: !page.hasTitles && (page.running || page.starting)
        spacing: Theme.s2
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: page.running ? page.runningTitle || "A title is running"
                : page.runningTitle ? "Starting " + page.runningTitle + "…" : "Starting…"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: !page.starting
            text: "Open Cafe without a title to choose from your library."
            color: Theme.muted
            font.pixelSize: Theme.tBody
        }
    }

    ScrollPage {
        id: setupScroll
        anchors.fill: parent
        visible: !page.hasTitles && !page.running && !page.starting
        maxWidth: 760

        SetupGuide {
            running: page.running
            topPadding: Theme.s4
            bottomPadding: Theme.s4
        }
    }

    Item {
        id: filterBar
        visible: page.hasTitles
        x: page.gutter
        y: page.inset + (setupBanner.visible ? setupBanner.height + Theme.s4 : 0)
        width: page.span
        height: Theme.controlHeight

        CafeTextField {
            id: filterField
            width: Math.min(320, parent.width - countLabel.implicitWidth - addButton.width - Theme.s4 - (clearFilterButton.visible ? clearFilterButton.width + Theme.s2 : 0) - Theme.s4)
            placeholderText: "Filter titles…"
            Accessible.name: "Filter titles"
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
            Keys.onEscapePressed: event => {
                if (text.length > 0) {
                    titles.filter = ""
                    page.current = 0
                    event.accepted = true
                }
            }
        }
        CafeButton {
            id: clearFilterButton
            visible: titles.filter.length > 0
            x: filterField.width + Theme.s2
            text: "Clear"
            quiet: true
            onClicked: {
                titles.filter = ""
                page.current = 0
                filterField.forceActiveFocus()
            }
        }
        ControlLabel {
            id: countLabel
            anchors.right: addButton.left
            anchors.rightMargin: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            text: page.visibleCount === titles.totalCount
                ? titles.totalCount + (titles.totalCount === 1 ? " title" : " titles")
                : page.visibleCount + " of " + titles.totalCount
            color: Theme.muted
            font.pixelSize: Theme.tBody
            font.features: { "tnum": 1 }
        }
        CafeButton {
            id: addButton
            anchors.right: parent.right
            text: "Add game…"
            enabled: !page.running && !page.starting && !NandStore.busy && NandStore.importBlocked.length === 0
            onClicked: gameChooser.open()
        }
    }
    FolderDialog {
        id: gameChooser
        title: "Choose a decrypted game, update or DLC folder"
        onAccepted: NandStore.importTitle(selectedFolder.toString())
    }

    // A system build that was stopped, failed or was made for an older Cafe. Games do not wait for it.
    Rectangle {
        id: setupBanner
        readonly property int unbuilt: NandStore.systemTotal - NandStore.systemBuilt - NandStore.systemOutdated
        visible: page.hasTitles && !page.running && !page.starting && !NandStore.busy && !Preferences.setupDismissed
                 && NandStore.systemBuilt < NandStore.systemTotal && NandStore.systemBuilt + NandStore.systemOutdated > 0
        x: page.gutter
        y: page.inset
        width: page.span
        height: Math.max(56, bannerText.implicitHeight + 2 * Theme.s3)
        radius: Theme.rControl
        color: Theme.surfaceSubtle
        border.color: Theme.hairline
        Text {
            id: bannerText
            x: Theme.s4
            width: bannerActions.x - 2 * Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            text: "Optional system apps: " + NandStore.systemBuilt + " of " + NandStore.systemTotal + " ready"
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
                readonly property bool blocked: NandStore.buildBlocked.length > 0
                text: blocked ? "Open NAND" : setupBanner.unbuilt > 0 ? "Resume building apps" : "Rebuild apps"
                onClicked: blocked ? page.openNand() : NandStore.build()
            }
        }
    }

    Column {
        anchors.centerIn: parent
        visible: page.hasTitles && page.visibleCount === 0
        spacing: Theme.s3
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "No matching titles"
            color: Theme.muted
            font.pixelSize: Theme.tLabel
        }
        CafeButton {
            anchors.horizontalCenter: parent.horizontalCenter
            text: "Clear filter"
            onClicked: {
                titles.filter = ""
                page.current = 0
                scroller.forceActiveFocus()
            }
        }
    }

    Flickable {
        id: scroller
        visible: page.visibleCount > 0
        x: page.gutter - 6
        y: page.inset + page.filterBarHeight - 6
        width: page.width - x
        height: page.availableHeight + 12
        contentWidth: width
        contentHeight: grid.height + 12
        onActiveFocusChanged: if (activeFocus) page.revealCurrent()
        onHeightChanged: Qt.callLater(page.revealCurrent)
        onWidthChanged: Qt.callLater(page.revealCurrent)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: CafeScrollBar { rightPadding: Theme.s1 }
        activeFocusOnTab: page.visibleCount > 0
        Keys.onLeftPressed: page.move(-1)
        Keys.onRightPressed: page.move(1)
        Keys.onUpPressed: event => {
            event.accepted = page.current >= page.columns
            if (event.accepted) page.move(-page.columns)
        }
        Keys.onDownPressed: event => {
            const rowStart = page.current - page.current % page.columns
            event.accepted = rowStart + page.columns < titles.rowCount()
            if (event.accepted) page.move(page.columns)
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
            x: 6
            y: 6
            columns: page.columns
            columnSpacing: Math.floor((page.span - columns * page.tile) / Math.max(1, columns - 1))
            rowSpacing: Theme.s4

            Repeater {
                model: titles
                delegate: Item {
                    id: cell
                    required property string name
                    required property string icon
                    required property string titleId
                    required property int index
                    width: page.tile
                    height: page.tile + page.labelHeight
                    Accessible.role: Accessible.ListItem
                    Accessible.name: cell.name
                    Accessible.selected: page.current === cell.index

                    Rectangle {
                        id: art
                        width: page.tile
                        height: page.tile
                        radius: Theme.rTile
                        color: Theme.raised
                        border.color: page.current === cell.index ? "transparent" : Theme.hairline
                        Text {
                            anchors.centerIn: parent
                            visible: !cell.icon
                            text: cell.name.charAt(0).toUpperCase()
                            font.pixelSize: page.tile / 2
                            font.weight: Font.Medium
                            color: Theme.muted
                        }
                        Image {
                            id: iconImage
                            anchors.fill: parent
                            anchors.margins: 1
                            source: cell.icon
                            sourceSize: Qt.size(page.tile * 2, page.tile * 2)
                            smooth: true
                            mipmap: true
                            layer.enabled: true
                            layer.effect: MultiEffect {
                                maskEnabled: true
                                maskSource: ShaderEffectSource {
                                    sourceItem: Rectangle { width: art.width - 2; height: art.height - 2; radius: art.radius - 1 }
                                    textureSize: Qt.size(2 * (art.width - 2), 2 * (art.height - 2))
                                    smooth: true
                                }
                                maskThresholdMin: 0.5
                                maskSpreadAtMin: 1
                                brightness: hover.hovered ? 0.06 : 0
                            }
                        }
                        FocusRing {
                            visible: page.current === cell.index
                            opacity: scroller.activeFocus ? 1 : 0.35
                        }
                    }
                    Text {
                        y: page.tile + 8
                        width: page.tile
                        text: cell.name
                        color: page.current === cell.index ? Theme.ink : Theme.muted
                        font.pixelSize: Theme.tBody
                        font.weight: Font.Medium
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

    function play() {
        if (canResume) resume()
        else if (running && !starting && !NandStore.busy && !needsCompile && currentTitle.titleId) switchTitle(currentTitle.titleId, currentTitle.name)
        else if (!running && !starting && !NandStore.busy && currentTitle.titleId) launch(currentTitle.titleId, currentTitle.name)
    }

    function focusPlay() {
        if (!dock.visible || !playButton.enabled) return false
        playButton.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    function move(step) {
        const next = Math.max(0, Math.min(titles.rowCount() - 1, current + step))
        current = next
        revealCurrent()
    }

    function revealCurrent() {
        const top = Math.floor(current / columns) * row
        const bottom = top + tile + labelHeight + 12
        scroller.cancelFlick()
        if (top < scroller.contentY) scroller.contentY = top
        else if (bottom > scroller.contentY + scroller.height) scroller.contentY = bottom - scroller.height
    }

    Item {
        id: dock
        visible: page.visibleCount > 0
        width: parent.width
        height: page.dockHeight
        anchors.bottom: parent.bottom

        Rectangle { width: parent.width; height: 1; color: Theme.hairline }

        Column {
            x: page.gutter
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            readonly property real maxCopyWidth: Math.max(0, dock.width - 2 * page.gutter - dockActions.width - Theme.s4)
            Text {
                width: parent.maxCopyWidth
                elide: Text.ElideRight
                text: page.currentTitle.name
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
            }
            Text {
                visible: page.dockStatusMessage.length > 0
                width: parent.maxCopyWidth
                elide: Text.ElideRight
                text: page.dockStatusMessage
                color: Theme.muted
                font.pixelSize: Theme.tBody
            }
            Row {
                visible: page.dockStatusMessage.length === 0 && (page.detailParts.length > 0 || page.currentNeedsRebuild || page.needsCompile)
                width: parent.maxCopyWidth
                spacing: Theme.s2
                clip: true
                ControlLabel {
                    visible: page.currentTitle.code.length > 0
                    anchors.verticalCenter: parent.verticalCenter
                    text: page.currentTitle.code
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    font.features: { "tnum": 1 }
                }
                Repeater {
                    model: page.detailParts.filter(part => part !== page.currentTitle.code)
                    delegate: Rectangle {
                        required property string modelData
                        anchors.verticalCenter: parent.verticalCenter
                        height: 20
                        width: metaTag.implicitWidth + Theme.s2 * 2
                        radius: Math.min(Theme.rSmall, 5)
                        color: Theme.raised2
                        border.color: Theme.hairline
                        ControlLabel {
                            id: metaTag
                            anchors.centerIn: parent
                            text: parent.modelData
                            color: Theme.muted
                            font.pixelSize: 12
                            font.features: { "tnum": 1 }
                        }
                    }
                }
                Rectangle {
                    visible: page.currentNeedsRebuild || page.needsCompile
                    anchors.verticalCenter: parent.verticalCenter
                    height: 20
                    width: rebuildTag.implicitWidth + Theme.s2 * 2
                    radius: Math.min(Theme.rSmall, 5)
                    color: Theme.accentSoft
                    border.color: Theme.accentBorder
                    ControlLabel {
                        id: rebuildTag
                        anchors.centerIn: parent
                        text: page.currentTitle.state === TitleLibrary.NotCompiled ? "Not compiled yet"
                            : page.currentTitle.state === TitleLibrary.Outdated ? "Outdated build" : "Rebuild required"
                        color: Theme.accent
                        font.pixelSize: 12
                    }
                }
            }
        }
        Row {
            id: dockActions
            anchors.right: parent.right
            anchors.rightMargin: page.gutter
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            CafeButton {
                id: modsButton
                text: page.currentModCount > 0 ? "Mods (" + page.currentModCount + ")" : "Mods"
                enabled: page.canManageMods
                Accessible.name: page.currentNeedsRebuild ? text + ", rebuild required" : text
                onClicked: page.openMods(page.currentTitle.titleId)
                contentItem: Row {
                    spacing: Theme.s2
                    Rectangle {
                        visible: page.currentNeedsRebuild
                        anchors.verticalCenter: parent.verticalCenter
                        width: 7
                        height: 7
                        radius: 3.5
                        color: Theme.accent
                        Accessible.ignored: true
                    }
                    ControlLabel {
                        anchors.verticalCenter: parent.verticalCenter
                        text: modsButton.text
                        color: !modsButton.enabled ? Theme.muted : Theme.ink
                        opacity: modsButton.enabled ? 1 : 0.7
                        font.pixelSize: Theme.tLabel
                        font.weight: Font.Medium
                        font.features: { "tnum": 1 }
                    }
                }
            }
            CafeButton {
                id: optionsButton
                text: "Options"
                enabled: page.currentTitle.titleId.length > 0 && !page.currentTitle.standalone
                onClicked: options.open()
            }
            CafeButton {
                id: playButton
                text: page.canResume ? "Resume" : page.starting ? "Starting…" : page.running ? "Switch" : "Play"
                // The bar has the main Resume.
                primary: !page.canResume
                enabled: page.canResume || (!page.starting && !NandStore.busy && page.currentTitle.titleId.length > 0 && !(page.running && page.needsCompile))
                leftPadding: Theme.s6
                rightPadding: Theme.s6
                onClicked: page.play()
            }
        }
    }

    // What else can be done with the selected title. Up and down move, B or Escape closes.
    component Option: CafeButton {
        width: Math.max(implicitWidth, 220)
        quiet: true
        alignment: Text.AlignLeft
        onClicked: options.close()
    }
    Popup {
        id: options
        property bool saves: false
        parent: optionsButton
        x: optionsButton.width - width
        y: -height - Theme.s2
        padding: Theme.s1
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        onAboutToShow: saves = NandStore.hasSaves(page.currentTitle.titleId)
        onOpened: (backupOption.enabled ? backupOption : folderOption).forceActiveFocus(Qt.TabFocusReason)
        onClosed: optionsButton.forceActiveFocus(Qt.TabFocusReason)
        background: Rectangle {
            color: Theme.raised2
            radius: Theme.rControl
            border.color: Theme.hairlineStrong
        }
        contentItem: Column {
            function move(step) {
                const items = []
                for (const item of children)
                    if (item.enabled && item.visible) items.push(item)
                const next = items[Math.max(0, Math.min(items.length - 1, items.findIndex(item => item.activeFocus) + step))]
                next?.forceActiveFocus(step > 0 ? Qt.TabFocusReason : Qt.BacktabFocusReason)
            }
            Keys.onUpPressed: move(-1)
            Keys.onDownPressed: move(1)
            Keys.onPressed: event => {
                if (event.key !== Qt.Key_Back) return
                event.accepted = true
                options.close()
            }
            Option {
                id: backupOption
                text: "Back up saves"
                enabled: options.saves && !page.running && !NandStore.busy
                onClicked: NandStore.backupSaves(page.currentTitle.titleId, page.currentTitle.name)
            }
            Option {
                text: "Open save folder"
                enabled: options.saves
                onClicked: NandStore.showSaves(page.currentTitle.titleId)
            }
            Option {
                id: folderOption
                text: "Open title folder"
                onClicked: NandStore.showTitle(page.currentTitle.titleId)
            }
        }
    }
}
