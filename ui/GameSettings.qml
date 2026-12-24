import QtQuick
import Cafe.Ui

// What belongs to one title: its mods, its saves and its files.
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

    function focusFirst() {
        tabs.forceActiveFocus(Qt.TabFocusReason)
        return true
    }
    function focusPlay() {
        if (!playButton.visible || !playButton.enabled) return false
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
            text: "Library"
            quiet: true
            link: true
            KeyNavigation.down: stopButton.visible ? stopButton : playButton
            onClicked: page.back()
        }
        ControlLabel {
            id: slash
            parent: header.line
            x: backButton.x + backButton.width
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
            text: "Game settings"
            color: Theme.ink
            font.pixelSize: Theme.tBody
            font.weight: Font.Medium
            Accessible.role: Accessible.Heading
        }
    }

    ScrollPage {
        y: header.height
        width: parent.width
        height: parent.height - y

        Item {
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
                        : page.entry.state === TitleLibrary.Outdated ? "Outdated build"
                        : page.needsRebuild ? "Rebuild needed for its mods" : "Ready to play"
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
                    text: page.isRunning ? "Resume" : page.starting ? "Starting…" : "Play"
                    primary: !page.running || page.isRunning
                    KeyNavigation.left: stopButton.visible ? stopButton : null
                    enabled: page.canPlay
                    onClicked: page.play()
                }
            }
        }
        Tabs {
            id: tabs
            label: "Game settings section"
            model: ["Mods", "Save data", "Files"]
            currentIndex: page.section
            onActivated: index => page.section = index
        }
        Loader {
            width: parent.width
            sourceComponent: [mods, saves, files][page.section]
        }
    }

    Component {
        id: mods
        Mods {
            titleId: page.titleId
            name: page.name
            running: page.running || page.starting
            runningName: page.runningName
        }
    }
    Component {
        id: saves
        Column {
            id: savePage
            // A backup, a stopped game and another title can all change the answer.
            readonly property bool present: page.titleId.length > 0 && !NandStore.busy && !page.running && NandStore.hasSaves(page.titleId)
                                            || page.running && NandStore.hasSaves(page.titleId)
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
