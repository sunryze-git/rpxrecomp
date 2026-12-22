import QtQuick
import Cafe.Ui

// The manager: a top bar with the sections, and the current section below it.
Item {
    id: shell
    readonly property bool narrow: width < 900
    readonly property int gutter: narrow ? Theme.s5 : Theme.s6
    // The panel becomes visible on the first frame of its fade-in.
    onVisibleChanged: if (visible && running) resumeButton.forceActiveFocus(Qt.TabFocusReason)
    // It stays visible when the menu opens again while it fades out.
    onActiveFocusChanged: if (activeFocus) Qt.callLater(focusIfEmpty)
    function focusIfEmpty() {
        if (!activeFocus || !visible) return
        if (running) resumeButton.forceActiveFocus(Qt.TabFocusReason)
        else focusTab()
    }

    property alias page: nav.current
    property string modFilterTitleId: ""
    property bool running: false
    property bool starting: false
    property string runningTitle
    property string runningId
    // A restart would replace the process under a running command or a starting title.
    readonly property bool restartNeeded: (Preferences.restartNeeded || NandStore.restartNeeded) && !NandStore.busy
    readonly property bool backgroundBuild: NandStore.compiling && NandStore.progressHidden
    signal launch(string titleId, string name)
    signal switchTitle(string titleId, string name)
    signal resume
    signal stop
    signal quit
    signal notice(string message)

    QtObject {
        id: nav
        property int current: Preferences.restored.tab ?? 0
        onCurrentChanged: shell.savePlace()
    }
    // The title the Library selects when it opens, and the one it last selected.
    property string selectedId: Preferences.restored.title ?? ""
    function savePlace() { Preferences.setPlace(nav.current, selectedId) }
    // Opens the Library with this title selected.
    function showTitle(titleId) {
        selectedId = titleId
        if (nav.current === 0) pages.item?.select(titleId)
        else nav.current = 0
    }
    onSelectedIdChanged: savePlace()

    // Controller and keyboard navigation: up and down walk the page's controls, B steps back to the
    // tabs and then closes the menu, and L and R change tabs.
    function inPage(item) {
        for (let parent = item; parent; parent = parent.parent)
            if (parent === pages) return true
        return false
    }
    function focusTab() { tabItems.itemAt(nav.current).forceActiveFocus(Qt.BacktabFocusReason) }
    // After a compile: on Play when the Library can start the title, else on the tab.
    function focusResult() {
        if (nav.current !== 0 || !pages.item?.focusPlay()) focusTab()
    }
    readonly property int dockHeight: visible && nav.current === 0 ? pages.item?.shownDockHeight ?? 0 : 0
    // Whether the Library already says how the last command ended.
    function showsResult() { return visible && nav.current === 0 && pages.item?.dockStatusMessage === NandStore.result }
    function openLogs() {
        nav.current = 4
        focusTab()
    }
    function openNand() {
        nav.current = 2
        focusTab()
    }
    function step(forward) {
        const current = Window.window.activeFocusItem
        const entering = !(current && inPage(current))
        // A page that is one control, like the log, takes the focus itself.
        if (entering && forward && pages.item?.activeFocusOnTab) {
            pages.item.forceActiveFocus(Qt.TabFocusReason)
            return
        }
        const from = entering ? pages.item : current
        const next = from?.nextItemInFocusChain(forward)
        if (next && inPage(next)) next.forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
        else if (!forward) focusTab()
    }
    function switchTab(by) {
        nav.current = Math.max(0, Math.min(tabItems.count - 1, nav.current + by))
        focusTab()
    }
    Keys.onPressed: event => {
        event.accepted = true
        if (event.key === Qt.Key_Down) step(true)
        else if (event.key === Qt.Key_Up) step(false)
        else if (event.key === Qt.Key_PageUp) switchTab(-1)
        else if (event.key === Qt.Key_PageDown) switchTab(1)
        else if (event.key === Qt.Key_Back) {
            const current = Window.window.activeFocusItem
            if (current && inPage(current)) focusTab()
            else if (running) resume()
        } else event.accepted = false
    }

    Item {
        id: bar
        width: parent.width
        height: shell.height < 600 ? 60 : 68

        ControlLabel {
            id: brand
            x: shell.gutter
            anchors.verticalCenter: parent.verticalCenter
            text: "Cafe"
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
        }

        Rectangle {
            id: brandDivider
            x: brand.x + brand.width + (shell.narrow ? Theme.s3 : Theme.s4)
            anchors.verticalCenter: parent.verticalCenter
            width: 1
            height: 20
            color: Theme.hairlineStrong
        }

        Row {
            id: tabs
            readonly property int tabPad: shell.narrow ? Theme.s3 : Theme.s4
            x: brandDivider.x + brandDivider.width + (shell.narrow ? Theme.s2 : Theme.s3)
            height: parent.height
            Repeater {
                id: tabItems
                model: ["Library", "Mods", "NAND", "Settings", "Logs"]
                delegate: Item {
                    id: tab
                    required property string modelData
                    required property int index
                    readonly property bool selected: nav.current === index
                    width: label.implicitWidth + 2 * tabs.tabPad
                    height: tabs.height
                    // Selection changes before focus moves to the new tab.
                    activeFocusOnTab: selected || activeFocus
                    Keys.onReturnPressed: shell.step(true)
                    Keys.onEnterPressed: shell.step(true)
                    Keys.onSpacePressed: shell.step(true)
                    Keys.onDownPressed: shell.step(true)
                    Keys.onLeftPressed: shell.switchTab(-1)
                    Keys.onRightPressed: {
                        if (index + 1 < tabItems.count) shell.switchTab(1)
                        else (shell.running ? resumeButton : progressButton.visible ? progressButton : restartButton.visible ? restartButton : quitButton).forceActiveFocus(Qt.TabFocusReason)
                    }
                    Accessible.role: Accessible.PageTab
                    Accessible.name: modelData
                    Accessible.selected: selected
                    Accessible.onPressAction: nav.current = index

                    ControlLabel {
                        id: label
                        anchors.centerIn: parent
                        text: tab.modelData
                        color: tab.selected || hover.hovered ? Theme.ink : Theme.muted
                        font.pixelSize: Theme.tLabel
                        font.weight: tab.selected ? Font.DemiBold : Font.Medium
                    }
                    Rectangle {
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - Theme.s2
                        height: 34
                        radius: Theme.rControl
                        color: hover.hovered ? Theme.hovered : "transparent"
                        z: -1
                        FocusRing { visible: tab.activeFocus }
                    }
                    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
                    TapHandler { onTapped: { nav.current = tab.index; tab.forceActiveFocus() } }
                }
            }
        }

        Rectangle {
            readonly property Item target: tabItems.count > nav.current ? tabItems.itemAt(nav.current) : null
            y: bar.height - 2
            height: 2
            radius: 1
            color: Theme.accent
            // Keep the underline quiet while the concentric FocusRing marks the same tab.
            opacity: target && target.activeFocus && !Preferences.pointerInput ? 0.35 : 1
            x: target ? tabs.x + target.x + tabs.tabPad : 0
            width: target ? target.width - 2 * tabs.tabPad : 0
            Behavior on x { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
            Behavior on width { NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }
            Behavior on opacity { NumberAnimation { duration: 140 } }
        }

        Row {
            anchors.right: actions.left
            anchors.rightMargin: Theme.s4
            height: parent.height
            spacing: Theme.s2
            visible: !shell.backgroundBuild && statusText.width >= Math.min(64, statusText.implicitWidth)
            Rectangle {
                visible: !shell.running
                anchors.verticalCenter: parent.verticalCenter
                width: 8
                height: 8
                radius: 4
                Accessible.ignored: true
                color: shell.restartNeeded ? Theme.accent
                     : NandStore.complete ? Theme.good : Theme.danger
            }
            ControlLabel {
                id: statusText
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(0, Math.min(implicitWidth, actions.x - tabs.x - tabs.width - 3 * Theme.s4))
                elide: Text.ElideRight
                text: shell.running ? shell.runningTitle || "Running"
                    : shell.restartNeeded ? NandStore.restartNeeded ? "Cafe was updated" : "Restart to apply settings"
                    : NandStore.complete ? "Storage ready" : NandStore.exists ? "Storage incomplete" : "Not set up"
                color: Theme.muted
                font.pixelSize: Theme.tBody
            }
        }
        Row {
            id: actions
            anchors.right: parent.right
            anchors.rightMargin: shell.gutter
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2

            CafeButton {
                id: resumeButton
                Keys.onLeftPressed: shell.focusTab()
                KeyNavigation.right: stopButton
                visible: shell.running
                text: "Resume"
                primary: true
                onClicked: shell.resume()
            }
            CafeButton {
                id: stopButton
                visible: shell.running
                KeyNavigation.right: quitButton
                text: shell.narrow ? "Stop" : "Stop game"
                Accessible.name: "Stop game"
                danger: true
                quiet: true
                onClicked: shell.stop()
            }
            CafeButton {
                id: progressButton
                visible: shell.backgroundBuild && !shell.running
                Keys.onLeftPressed: shell.focusTab()
                KeyNavigation.right: restartButton.visible ? restartButton : quitButton
                text: NandStore.progressIndeterminate ? "Compiling…" : "Compiling " + NandStore.progressPercent + "%"
                onClicked: NandStore.showProgress()
            }
            CafeButton {
                id: restartButton
                visible: shell.restartNeeded && !shell.running && !shell.starting
                Keys.onLeftPressed: {
                    if (progressButton.visible) progressButton.forceActiveFocus(Qt.BacktabFocusReason)
                    else shell.focusTab()
                }
                KeyNavigation.right: quitButton
                text: "Restart"
                primary: true
                onClicked: Preferences.restart()
            }
            Item {
                visible: shell.running
                width: 2 * Theme.s2 + 1
                height: parent.height
                Rectangle {
                    anchors.centerIn: parent
                    width: 1
                    height: 20
                    color: Theme.hairlineStrong
                }
            }
            CafeButton {
                id: quitButton
                Keys.onLeftPressed: {
                    if (shell.running) stopButton.forceActiveFocus(Qt.BacktabFocusReason)
                    else if (restartButton.visible) restartButton.forceActiveFocus(Qt.BacktabFocusReason)
                    else if (progressButton.visible) progressButton.forceActiveFocus(Qt.BacktabFocusReason)
                    else shell.focusTab()
                }
                text: shell.narrow ? "Quit" : "Quit Cafe"
                Accessible.name: "Quit Cafe"
                quiet: true
                subtle: true
                onClicked: shell.quit()
            }
        }

        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Theme.hairline
        }
    }

    Loader {
        id: pages
        y: bar.height
        width: parent.width
        height: parent.height - bar.height
        sourceComponent: [library, modsPage, nandPage, settingsPage, logsPage][nav.current]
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
    DropArea {
        id: dropArea
        anchors.fill: parent
        enabled: !shell.running && !shell.starting && !NandStore.busy
        onDropped: drop => {
            if (!drop.hasUrls || drop.urls.length === 0) return
            const urls = []
            for (let i = 0; i < drop.urls.length; ++i) urls.push(drop.urls[i].toString())
            const mod = ModStore.isModFolder(urls[0])
            nav.current = mod ? 1 : 2
            shell.focusTab()
            if (mod) {
                let imported = 0
                for (const url of urls) {
                    if (!ModStore.isModFolder(url)) continue
                    ModStore.importMod(url, shell.modFilterTitleId)
                    imported += 1
                }
                if (imported < urls.length) shell.notice("Skipped non-mod folders")
            } else {
                NandStore.importTitle(urls[0])
                if (urls.length > 1) shell.notice("Importing first folder (1 game at a time)")
            }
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
            color: Theme.surfaceSubtle
            border.color: Theme.accent
            border.width: 2
            Text {
                anchors.centerIn: parent
                text: "Drop game or mod folder"
                color: Theme.ink
                font.pixelSize: Theme.tLabel
                font.weight: Font.DemiBold
            }
        }
    }
    Component {
        id: library
        Library {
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
            onOpenNand: shell.openNand()
            onOpenMods: id => {
                shell.modFilterTitleId = id
                nav.current = 1
                shell.focusTab()
            }
        }
    }
    Component {
        id: modsPage
        Mods {
            running: shell.running || shell.starting
            filterTitleId: shell.modFilterTitleId
            onFilterTitleIdChanged: shell.modFilterTitleId = filterTitleId
        }
    }
    Component { id: nandPage; Nand { running: shell.running || shell.starting } }
    Component { id: settingsPage; Settings { running: shell.running || shell.starting } }
    Component { id: logsPage; Logs { onNotice: message => shell.notice(message) } }
}
