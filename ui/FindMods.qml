import QtQuick
import Cafe.Ui

// The catalog's mods for one title. Opening this page is what connects Cafe to the internet.
Column {
    id: page
    property string titleId
    property string name
    property bool running: false
    property string runningName
    readonly property bool locked: running || NandStore.busy
    width: parent ? parent.width : 0

    // Both lists follow their store's signals.
    property int revision: 0
    Connections {
        target: ModStore
        function onChanged() { page.revision += 1 }
    }
    // The mod whose button started the download, for the focus after it.
    property string asked
    Connections {
        target: ModCatalog
        function onChanged() {
            page.revision += 1
            if (ModCatalog.installing.length === 0) Qt.callLater(page.keepFocus)
        }
    }
    readonly property var items: revision >= 0 ? ModCatalog.modsForTitle(titleId) : []
    readonly property var installed: revision >= 0 ? ModStore.modsForTitle("") : []
    readonly property bool needsRebuild: revision >= 0 && ModStore.titleNeedsRebuild(titleId)
    Component.onCompleted: ModCatalog.load()

    function newer(version, than) {
        const a = version.split(".").map(Number), b = than.split(".").map(Number)
        for (let i = 0; i < 3; ++i) if (a[i] !== b[i]) return a[i] > b[i]
        return false
    }
    // No control on the page is left for the focus.
    signal focusLost()
    // A button that has done its work is hidden, and may still hold the focus.
    function keepFocus() {
        const id = asked
        asked = ""
        const item = Window.window?.activeFocusItem
        if (item?.activeFocusOnTab && item.visible && item.enabled) return
        let from = item
        while (from && from !== page && from.mod === undefined) from = from.parent
        if (!from && id.length === 0) return
        const row = rows.itemAt(items.findIndex(mod => mod.id === (id || from.mod?.id))) ?? rows.itemAt(0)
        if (row) row.focusDetails()
        else focusLost()
    }

    Item {
        width: parent.width
        height: 58
        visible: ModCatalog.loadError.length === 0
        ControlLabel {
            width: parent.width
            anchors.verticalCenter: parent.verticalCenter
            text: !ModCatalog.loaded ? "Loading the list of mods…"
                : page.items.length === 0 ? "No mods for " + page.name + " yet"
                : page.items.length + (page.items.length === 1 ? " mod" : " mods") + " for " + page.name
                  + ". A person checked each one before it was listed."
            color: Theme.muted
            font.pixelSize: Theme.tBody
            elide: Text.ElideRight
        }
    }
    Item {
        width: parent.width
        height: Math.max(tryAgain.height, problem.implicitHeight) + 2 * Theme.s4
        visible: ModCatalog.loadError.length > 0
        Column {
            id: problem
            anchors.left: parent.left
            anchors.right: tryAgain.left
            anchors.rightMargin: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            spacing: 3
            Text {
                width: parent.width
                text: ModCatalog.loading ? "Loading the list of mods…" : "Could not load the list of mods"
                color: Theme.ink
                font.pixelSize: Theme.tLabel
                font.weight: Font.Medium
                wrapMode: Text.Wrap
                Accessible.role: Accessible.AlertMessage
            }
            Text {
                width: parent.width
                text: ModCatalog.loadError + (ModCatalog.loaded ? ". This is the list from before." : ". Your installed mods still work.")
                textFormat: Text.PlainText
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
            }
        }
        CafeButton {
            id: tryAgain
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: "Try again"
            enabled: ModCatalog.installing.length === 0
            onClicked: ModCatalog.load()
        }
    }

    Notice {
        text: page.running ? "Stop " + page.runningName + " to install mods."
            : NandStore.busy ? "You can install mods when the current task finishes." : ""
    }
    Notice {
        text: page.items.some(mod => mod.id === ModCatalog.failedId) ? ModCatalog.error + "."
            : ModStore.status.length > 0 && !ModStore.succeeded ? ModStore.status + "." : ""
    }
    Notice { text: page.needsRebuild ? page.name + " needs compiling again before its mods apply. Go back to its Mods to compile it." : "" }

    // The download of a mod for another game has no row here.
    Item {
        width: parent.width
        height: stopOther.height + 2 * Theme.s4
        visible: ModCatalog.installing.length > 0 && !page.items.some(mod => mod.id === ModCatalog.installing)
        ControlLabel {
            anchors.left: parent.left
            anchors.right: stopOther.left
            anchors.rightMargin: Theme.s4
            anchors.verticalCenter: parent.verticalCenter
            text: "A mod for another game is downloading. You can install one here after it."
            color: Theme.ink
            font.pixelSize: Theme.tBody
            elide: Text.ElideRight
        }
        CafeButton {
            id: stopOther
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            text: "Cancel"
            Accessible.name: "Cancel the download of the other mod"
            onClicked: ModCatalog.cancel()
        }
    }

    Repeater {
        id: rows
        model: page.items.length
        delegate: Item {
            id: entry
            required property int index
            readonly property var mod: page.items[index] ?? ({ id: "", name: "", version: "", changes: [], summary: "", source: "" })
            readonly property var own: page.installed.find(item => item.package === mod.id)
            readonly property bool downloading: ModCatalog.installing === mod.id && mod.id.length > 0
            readonly property bool update: !!own && (!own.version || page.newer(mod.version, own.version))
            property bool open: false
            function focusDetails() { details.forceActiveFocus(Qt.TabFocusReason) }
            width: parent ? parent.width : 0
            height: Math.max(copy.implicitHeight, details.height) + (facts.visible ? facts.height + Theme.s3 : 0) + 2 * Theme.s4

            Column {
                id: copy
                y: Theme.s4
                anchors.left: parent.left
                anchors.right: buttons.left
                anchors.rightMargin: Theme.s4
                spacing: 3
                Text {
                    width: parent.width
                    text: entry.mod.name
                    textFormat: Text.PlainText
                    color: Theme.ink
                    font.pixelSize: Theme.tLabel
                    font.weight: Font.Medium
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    text: entry.downloading ? "Downloading, " + page.sizeText(ModCatalog.received) + " of " + page.sizeText(ModCatalog.total)
                        : entry.mod.otherVersion ? "Made for another version of this game"
                        : entry.mod.needsCafe ? "Needs Cafe " + entry.mod.minCafe + " or newer"
                        : entry.mod.summary + (entry.update ? (entry.mod.summary.endsWith(".") ? " " : ". ") + "Version " + entry.mod.version
                                               + (entry.own.version ? ", you have " + entry.own.version : "") : "")
                    textFormat: Text.PlainText
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    font.features: { "tnum": 1 }
                    wrapMode: Text.Wrap
                    maximumLineCount: 3
                    elide: Text.ElideRight
                }
                Rectangle {
                    visible: entry.downloading
                    width: parent.width
                    height: 4
                    radius: 2
                    color: Theme.hairline
                    Accessible.role: Accessible.ProgressBar
                    Accessible.name: "Download of " + entry.mod.name
                    Rectangle {
                        width: parent.width * (ModCatalog.total > 0 ? Math.min(1, ModCatalog.received / ModCatalog.total) : 0)
                        height: parent.height
                        radius: 2
                        color: Theme.accent
                    }
                }
            }
            Row {
                id: buttons
                y: Theme.s4
                anchors.right: parent.right
                spacing: Theme.s2
                CafeButton {
                    id: details
                    text: entry.open ? "Hide details" : "Details"
                    Accessible.name: text + " of " + entry.mod.name
                    quiet: true
                    subtle: true
                    onClicked: entry.open = !entry.open
                }
                CafeButton {
                    id: action
                    visible: entry.downloading || !entry.own || entry.update
                    text: entry.downloading ? "Cancel" : entry.update ? "Update" : "Install"
                    Accessible.name: text + " " + entry.mod.name
                    enabled: entry.downloading || !page.locked && ModCatalog.installing.length === 0 && !ModCatalog.loading
                             && !entry.mod.otherVersion && !entry.mod.needsCafe
                    onClicked: {
                        if (entry.downloading) {
                            ModCatalog.cancel()
                            return
                        }
                        ModStore.clearStatus()
                        page.asked = entry.mod.id
                        ModCatalog.install(entry.mod.id, ModStore.modsDir)
                    }
                }
                ControlLabel {
                    visible: !action.visible
                    height: details.height
                    leftPadding: Theme.s2
                    text: "Installed"
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                }
            }
            Rectangle {
                id: facts
                visible: entry.open
                y: Theme.s4 + Math.max(copy.implicitHeight, details.height) + Theme.s3
                width: parent.width
                height: grid.height + 2 * Theme.s3
                radius: Theme.rSmall
                color: Theme.raised2
                Column {
                    id: grid
                    x: Theme.s4
                    y: Theme.s3
                    width: parent.width - 2 * Theme.s4
                    spacing: Theme.s1
                    Repeater {
                        model: entry.open ? [["By", entry.mod.author], ["Changes", entry.mod.changes.join(", ")], ["Version", entry.mod.version],
                            ["Download", page.sizeText(entry.mod.size) + ", " + entry.mod.files + (entry.mod.files === 1 ? " file" : " files")],
                            ["License", entry.mod.license]] : []
                        delegate: Row {
                            required property var modelData
                            Text {
                                width: 90
                                text: modelData[0]
                                color: Theme.muted
                                font.pixelSize: Theme.tBody
                            }
                            Text {
                                width: grid.width - 90
                                text: modelData[1]
                                textFormat: Text.PlainText
                                color: Theme.ink
                                font.pixelSize: Theme.tBody
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                    CafeButton {
                        visible: entry.mod.source.length > 0
                        // The label stands in line with the text above.
                        x: -leftPadding
                        width: Math.min(implicitWidth, parent.width + leftPadding)
                        text: entry.mod.source.replace("https://", "")
                        Accessible.name: "Open " + entry.mod.source + " in the browser"
                        alignment: Text.AlignLeft
                        quiet: true
                        link: true
                        onClicked: Qt.openUrlExternally(entry.mod.source)
                    }
                }
            }
            Rectangle {
                anchors.bottom: parent.bottom
                width: parent.width
                height: 1
                color: Theme.hairline
            }
        }
    }
    Text {
        visible: ModCatalog.skipped > 0 && ModCatalog.loadError.length === 0
        width: parent.width
        topPadding: Theme.s4
        text: ModCatalog.skipped + (ModCatalog.skipped === 1 ? " mod in the list is" : " mods in the list are")
              + " damaged and not shown. The list is for all games."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
    }
    function sizeText(bytes) { return Qt.locale().formattedDataSize(bytes, 1, Locale.DataSizeSIFormat) }
}
