import QtQuick
import Cafe.Ui

// What belongs to one title: its options, its mods, its saves and its files.
Item {
    id: page
    property string titleId
    // TitleLibrary's entry for it, empty once the title is gone.
    property var entry: ({})
    property bool running: false
    property bool starting: false
    property string runningId
    property string runningTitle
    // How to name the running game in a sentence.
    property string runningName
    signal launch(string titleId, string name)
    signal switchTitle(string titleId, string name)
    signal resume
    signal stop
    signal back
    readonly property string name: entry.name ?? ""
    readonly property bool isRunning: running && runningId === titleId
    // count's signal follows every change of the mods.
    readonly property bool needsRebuild: ModStore.count >= 0 && ModStore.titleNeedsRebuild(titleId)
    readonly property bool compiled: entry.state === TitleLibrary.Ready && !needsRebuild
    readonly property bool canPlay: !host.stopping && (isRunning || !starting && !NandStore.busy && titleId.length > 0 && !(running && !compiled))
    readonly property int gutter: Theme.gutter(width)
    property int section: 0
    // Its Mods show the catalog's instead of the installed ones.
    property bool finding: false
    onTitleIdChanged: finding = false
    onSectionChanged: finding = false
    onFindingChanged: scroller.toTop()
    function closeFind() {
        finding = false
        part.item.focusFind()
    }
    Keys.onPressed: event => {
        event.accepted = finding && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)
        if (event.accepted) closeFind()
    }
    // Whether Save data says how the last command ended.
    readonly property bool showsSaveResult: section === 2 && NandStore.backupId === titleId && ["backup", "restore"].includes(NandStore.lastJob)

    function dateText(date) {
        const now = new Date()
        const time = ", " + Qt.formatTime(date, "HH:mm")
        const days = Math.round((new Date(now.getFullYear(), now.getMonth(), now.getDate()) - new Date(date.getFullYear(), date.getMonth(), date.getDate())) / 86400000)
        return (days === 0 ? "Today" : days === 1 ? "Yesterday"
              : Qt.formatDate(date, date.getFullYear() === now.getFullYear() ? "MMMM d" : "MMMM d, yyyy")) + time
    }
    function focusFirst() {
        (finding ? backButton : tabs).forceActiveFocus(Qt.TabFocusReason)
        return true
    }
    function focusPlay() {
        if (finding || !playButton.visible || !playButton.enabled) return false
        playButton.forceActiveFocus(Qt.TabFocusReason)
        return true
    }
    function play() {
        if (isRunning) resume()
        else if (running) switchTitle(titleId, name)
        else launch(titleId, name)
    }

    // The Shell.
    required property var host
    property alias pageHeader: header

    PageHeader {
        id: header
        shell: page.host
        CafeButton {
            parent: header.line
            id: backButton
            // The label, not the hover fill, stands at the page's margin.
            x: page.gutter - leftPadding - 3
            anchors.verticalCenter: parent.verticalCenter
            symbol: "back"
            width: Math.min(implicitWidth, page.width / 2)
            text: page.finding ? page.name : "Library"
            quiet: true
            link: true
            KeyNavigation.down: page.finding ? null : stopButton.visible ? stopButton : playButton
            onClicked: page.finding ? page.closeFind() : page.back()
        }
        ControlLabel {
            id: slash
            parent: header.line
            // Clear of the focus outline, which is outside the button.
            x: backButton.x + backButton.width + Theme.s2
            anchors.verticalCenter: parent.verticalCenter
            text: "/"
            color: Theme.muted
            font.pixelSize: Theme.tLabel
            Accessible.ignored: true
        }
        ControlLabel {
            parent: header.line
            x: slash.x + slash.width + Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            text: page.finding ? "Find mods" : "Game settings"
            color: Theme.ink
            font.pixelSize: Theme.tBody
            font.weight: Font.Medium
            Accessible.role: Accessible.Heading
        }
    }

    ScrollPage {
        id: scroller
        y: header.height
        width: parent.width
        height: parent.height - y

        Item {
            visible: !page.finding
            width: parent.width
            height: 76 + Theme.s4
            TitleCover {
                id: cover
                width: 76
                icon: page.entry.icon ?? ""
                name: page.name
            }
            Column {
                x: cover.width + Theme.s4
                width: Math.max(0, actions.x - x - Theme.s4)
                anchors.verticalCenter: cover.verticalCenter
                spacing: 3
                Text {
                    width: parent.width
                    text: page.name
                    textFormat: Text.PlainText
                    color: Theme.ink
                    font.pixelSize: Theme.tDisplay
                    font.weight: Font.DemiBold
                    font.letterSpacing: -0.6
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    text: page.host.stopStatus ? page.host.stopStatus
                        : page.isRunning ? "Running"
                        : page.starting ? "Starting " + page.runningName + "…"
                        : page.running ? (page.runningTitle || "Another game") + " is running"
                        : page.entry.state === TitleLibrary.NotCompiled ? "Not compiled yet"
                        : page.entry.state === TitleLibrary.Outdated ? "Needs compiling again"
                        : page.needsRebuild ? "Needs compiling again for its mods" : "Ready to play"
                    textFormat: Text.PlainText
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    elide: Text.ElideRight
                }
            }
            Row {
                id: actions
                anchors.right: parent.right
                anchors.verticalCenter: cover.verticalCenter
                spacing: Theme.s2
                CafeButton {
                    id: stopButton
                    visible: page.isRunning || (page.starting && (page.host.canCancel || page.host.stopping))
                    symbol: page.isRunning ? "stop" : ""
                    text: page.isRunning ? "Stop game" : "Cancel"
                    quiet: page.isRunning
                    danger: page.isRunning
                    enabled: !page.host.stopping
                    KeyNavigation.right: playButton
                    onClicked: page.stop()
                }
                CafeButton {
                    id: playButton
                    symbol: page.starting ? "" : "play"
                    text: page.isRunning ? "Resume" : page.starting ? "Starting…" : page.compiled || !page.entry.titleId ? "Play" : "Compile and play"
                    primary: !page.running || page.isRunning
                    KeyNavigation.left: stopButton.visible ? stopButton : null
                    enabled: page.canPlay
                    onClicked: page.play()
                }
            }
        }
        Tabs {
            id: tabs
            visible: !page.finding
            label: "Game settings section"
            model: ["Options", "Mods", "Save data", "Files"]
            currentIndex: page.section
            onActivated: index => page.section = index
        }
        Loader {
            id: part
            width: parent.width
            sourceComponent: page.finding ? findMods : [options, mods, saves, files][page.section]
        }
    }

    Component {
        id: options
        GameOptions {
            titleId: page.titleId
            isRunning: page.isRunning
            onShared: page.focusFirst()
        }
    }
    Component {
        id: mods
        Mods {
            titleId: page.titleId
            name: page.name
            running: page.running || page.starting
            runningName: page.runningName
            onFind: {
                page.finding = true
                backButton.forceActiveFocus(Qt.TabFocusReason)
            }
        }
    }
    Component {
        id: findMods
        FindMods {
            titleId: page.titleId
            name: page.name
            running: page.running || page.starting
            runningName: page.runningName
            onFocusLost: page.focusFirst()
        }
    }
    Component {
        id: saves
        Column {
            id: savePage
            // A backup, a stopped game and another title can all change the answer.
            readonly property bool present: {
                void [NandStore.busy, page.running]
                return NandStore.hasSaves(page.titleId)
            }
            readonly property bool ownRestore: NandStore.backupId === page.titleId
            readonly property bool restoreEnded: ownRestore && NandStore.lastJob === "restore" && !NandStore.busy
            readonly property bool canRestore: !page.running && !page.starting && !NandStore.busy
            readonly property string listed: page.titleId
            onListedChanged: NandStore.listBackups(listed)
            Component.onCompleted: NandStore.listBackups(listed)
            SettingRow {
                // The store keeps one outcome, which may be another game's.
                readonly property bool own: NandStore.backupId === page.titleId
                title: "Back up saves"
                detail: own && NandStore.job === "backup" ? (NandStore.step || "Working") + "…"
                      : own && NandStore.lastJob === "backup" && NandStore.result.length > 0 ? NandStore.result
                      : !savePage.present ? "This game has no saves yet"
                      : page.running ? "Stop " + page.runningName + " to back up saves" : "Copy this game's saves into a dated archive"
                CafeButton {
                    text: "Back up"
                    enabled: savePage.present && !page.running && !page.starting && !NandStore.busy
                    onClicked: NandStore.backupSaves(page.titleId, page.name)
                }
            }
            SettingRow {
                title: "Save folder"
                CafeButton {
                    text: "Show in files"
                    Accessible.name: "Show in files, save folder"
                    enabled: savePage.present
                    onClicked: NandStore.showSaves(page.titleId)
                }
            }
            SettingGroup { visible: NandStore.canVerify; text: "Backups" }
            Text {
                visible: text.length > 0
                width: parent.width
                topPadding: Theme.s1
                bottomPadding: Theme.s2
                text: !NandStore.canVerify ? ""
                    : savePage.ownRestore && NandStore.job === "restore" ? "Restoring…"
                    : (page.running || page.starting) && backupList.count > 0 ? "Stop " + page.runningName + " to restore a backup"
                    : NandStore.busy && backupList.count > 0 ? "You can restore a backup when the current task finishes"
                    : savePage.restoreEnded ? NandStore.result
                    : NandStore.backupsListed && backupList.count === 0 ? "No backups yet. Backups of this game appear here, and you can go back to any of them." : ""
                textFormat: Text.PlainText
                color: savePage.canRestore && savePage.restoreEnded && !NandStore.succeeded ? Theme.danger : Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
            }
            Repeater {
                id: backupList
                model: NandStore.backupList
                delegate: SettingRow {
                    id: backupRow
                    required property var modelData
                    title: page.dateText(modelData.date)
                    detail: modelData.size + (modelData.origin === "restore" ? ". Made before a restore"
                                              : modelData.origin === "all" ? ". From a backup of every game" : "")
                    CafeButton {
                        text: "Restore…"
                        Accessible.name: "Restore the backup from " + backupRow.title
                        enabled: savePage.canRestore
                        onClicked: restoreQuestion.ask(backupRow.modelData)
                    }
                }
            }
            CafeDialog {
                id: restoreQuestion
                property Item returnFocus
                property string file
                property string date
                property string changed
                function ask(backup) {
                    file = backup.file
                    date = page.dateText(backup.date)
                    const last = NandStore.savesChanged(page.titleId)
                    changed = isNaN(last) ? "" : page.dateText(last)
                    open()
                }
                onAboutToShow: returnFocus = page.Window.window.activeFocusItem
                onOpened: keepSaves.forceActiveFocus(Qt.TabFocusReason)
                onClosed: if (returnFocus) returnFocus.forceActiveFocus(Qt.TabFocusReason)
                contentItem: Column {
                    spacing: Theme.s4
                    Keys.onBackPressed: restoreQuestion.close()
                    Text {
                        width: parent.width
                        text: "Restore this backup?"
                        color: Theme.ink
                        font.pixelSize: Theme.tTitle
                        font.weight: Font.DemiBold
                        wrapMode: Text.Wrap
                    }
                    Text {
                        width: parent.width
                        text: (restoreQuestion.changed ? "This replaces all saves of " : "This brings back all saves of ") + page.name + ", for every user."
                        textFormat: Text.PlainText
                        color: Theme.ink
                        font.pixelSize: Theme.tLabel
                        font.weight: Font.DemiBold
                        wrapMode: Text.Wrap
                    }
                    Text {
                        width: parent.width
                        text: "Backup: " + restoreQuestion.date
                            + (restoreQuestion.changed ? "\nCurrent saves: " + restoreQuestion.changed
                                                         + "\n\nCafe backs up the current saves first, so you can go back." : "")
                        color: Theme.muted
                        font.pixelSize: Theme.tBody
                        wrapMode: Text.Wrap
                    }
                    Row {
                        width: parent.width
                        spacing: Theme.s2
                        layoutDirection: Qt.RightToLeft
                        CafeButton {
                            id: restoreButton
                            text: restoreQuestion.changed ? "Back up and restore" : "Restore"
                            danger: true
                            enabled: savePage.canRestore
                            KeyNavigation.left: keepSaves
                            onClicked: {
                                // The list is made again, and its buttons wait meanwhile.
                                restoreQuestion.returnFocus = tabs
                                restoreQuestion.close()
                                NandStore.restoreSaves(page.titleId, page.name, restoreQuestion.file)
                            }
                        }
                        CafeButton {
                            id: keepSaves
                            text: "Cancel"
                            primary: true
                            KeyNavigation.right: restoreButton
                            onClicked: restoreQuestion.close()
                        }
                    }
                }
            }
        }
    }
    Component {
        id: files
        Column {
            // The product code first, then what is installed on top of the game.
            readonly property var extras: (page.entry.detail ?? "").split(" · ").filter(part => part.length > 0 && part !== page.entry.code)
            SettingRow {
                title: "Installed"
                detail: ["Game"].concat(extras).join(", ")
                Text {
                    text: page.entry.code ?? ""
                    textFormat: Text.PlainText
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                }
            }
            SettingRow {
                title: "Game folder"
                CafeButton {
                    text: "Show in files"
                    Accessible.name: "Show in files, game folder"
                    onClicked: NandStore.showTitle(page.titleId)
                }
            }
        }
    }
}
