import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// One title's mods: how many are on, a compile when they need one, and a row for each with its options.
Column {
    id: page
    property string titleId
    property string name
    property bool running: false
    property string runningName
    property string confirmingId: ""
    // Whether a mod's options are folded, by its ID, once the user said so.
    property var folded: ({})
    signal find
    function focusFind() { findButton.forceActiveFocus(Qt.TabFocusReason) }
    readonly property bool locked: running || NandStore.busy
    width: parent ? parent.width : 0

    TitleLibrary { id: titles }
    function cleanWarning(line) {
        let text = line.replace(/^mods:\s*skipping\s+/i, "")
        if (ModStore.modsDir.length > 0) {
            const prefix = ModStore.modsDir + "/"
            if (text.startsWith(prefix)) text = text.slice(prefix.length)
        }
        return text.replace("/mod.toml: ", ": ")
    }
    // What a mod changes, and which other games it changes too.
    function summary(mod) {
        const count = (number, one) => number > 0 ? [number + " " + one + (number === 1 ? "" : one.endsWith("h") ? "es" : "s")] : []
        const parts = [].concat(mod.refreshHz > 0 ? [mod.refreshHz + " Hz"] : [], count(mod.codePatchCount, "code patch"),
                                count(mod.codeHookCount, "code hook"), count(mod.contentFiles, "content file"),
                                count(mod.dataPatchCount, "data patch"), mod.hasPlugin ? ["Plugin"] : [])
        const others = mod.titleIds.filter(id => id.toLowerCase() !== page.titleId.toLowerCase()).map(id => titles.find(id).name).filter(name => name)
        return (mod.otherVersion ? "Made for another version of this game, so it is not used. " : "")
            + (mod.version ? "Version " + mod.version + ". " : "")
            + (parts.length > 0 ? parts.join(", ") : "Changes nothing")
            + (mod.requiresRebuild ? ". A change needs compiling again" : "") + (others.length > 0 ? ". Also for " + others.join(", ") : "")
            + (mod.leftOut ? ". Cafe does not use its " + mod.leftOut : "")
    }

    property int revision: 0
    Connections {
        target: ModStore
        function onChanged() { page.revision += 1 }
    }
    readonly property var items: revision >= 0 && titleId.length > 0 ? ModStore.modsForTitle(titleId) : []
    readonly property int enabledCount: items.filter(item => item.enabled && !item.otherVersion).length
    readonly property bool needsRebuild: revision >= 0 && titleId.length > 0 && ModStore.titleNeedsRebuild(titleId)
    onTitleIdChanged: confirmingId = ""
    // How adding or removing a mod went is for this visit.
    Component.onDestruction: ModStore.clearStatus()
    Keys.onPressed: event => {
        if (page.confirmingId.length > 0 && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.confirmingId = ""
            event.accepted = true
        }
    }

    Item {
        width: parent.width
        height: 66
        ControlLabel {
            width: Math.max(0, tools.x - Theme.s3)
            anchors.verticalCenter: parent.verticalCenter
            text: page.items.length === 0 ? "No mods" : page.enabledCount + " of " + page.items.length + " enabled"
            color: Theme.muted
            font.pixelSize: Theme.tBody
            font.features: { "tnum": 1 }
            elide: Text.ElideRight
        }
        Row {
            id: tools
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            CafeButton {
                text: "Mods folder"
                quiet: true
                subtle: true
                Accessible.name: "Show the mods folder in files"
                KeyNavigation.right: addButton
                onClicked: ModStore.openModsFolder()
            }
            CafeButton {
                id: addButton
                symbol: "plus"
                text: "Add mod"
                enabled: !page.locked
                KeyNavigation.right: findButton
                onClicked: chooser.open()
            }
            CafeButton {
                id: findButton
                text: "Find mods"
                Accessible.name: "Find mods for " + page.name + " on the internet"
                onClicked: page.find()
            }
        }
    }

    Notice {
        text: page.running ? "Stop " + page.runningName + " to add or change mods."
            : NandStore.busy && NandStore.job !== "rebuild" ? "You can add or change mods when the current task finishes." : ""
    }

    CafeDialog {
        id: nativeQuestion
        property string modId
        property string modName
        property string pluginHash
        property Item asker
        function ask(mod, item) {
            modId = mod.id
            modName = mod.name
            pluginHash = mod.pluginHash
            asker = item
            open()
        }
        onOpened: nativeCancel.forceActiveFocus()
        onClosed: if (asker) asker.forceActiveFocus(Qt.TabFocusReason)
        contentItem: Column {
            spacing: Theme.s4
            Keys.onBackPressed: nativeQuestion.close()
            Text {
                width: parent.width
                text: "Turn on " + nativeQuestion.modName + "?"
                textFormat: Text.PlainText
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
            }
            Text {
                width: parent.width
                text: "This mod contains native code. " + (Preferences.isolates
                      ? "Isolation keeps it from your files, but it can change the saves and console settings of all games."
                      : "Games run without isolation, so it can read, change or delete your files.")
                      + " Turn it on only if you trust where it came from."
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
            }
            Row {
                width: parent.width
                spacing: Theme.s2
                layoutDirection: Qt.RightToLeft
                CafeButton {
                    id: nativeConfirm
                    text: "Turn on"
                    enabled: !page.locked
                    KeyNavigation.left: nativeCancel
                    onClicked: {
                        ModStore.setEnabled(nativeQuestion.modId, true, nativeQuestion.pluginHash)
                        nativeQuestion.close()
                    }
                }
                CafeButton {
                    id: nativeCancel
                    text: "Leave off"
                    KeyNavigation.right: nativeConfirm
                    onClicked: nativeQuestion.close()
                }
            }
        }
    }

    FolderDialog {
        id: chooser
        title: "Choose a mod folder or Cemu graphic pack"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: ModStore.importMod(selectedFolder.toString(), page.titleId)
    }

    property bool rebuildDoneSeen: NandStore.lastJob === "rebuild" && NandStore.succeeded && !NandStore.busy
    Connections {
        target: NandStore
        function onFinished() {
            if (NandStore.lastJob === "rebuild") page.rebuildDoneSeen = false
        }
    }

    // Contextual rebuild banner: appears only while recompiling or waiting to rebuild.
    Item {
        id: rebuildWrap
        readonly property bool active: NandStore.job === "rebuild" && mine
        readonly property bool mine: NandStore.rebuildingId.toLowerCase() === page.titleId.toLowerCase()
        readonly property bool finished: NandStore.lastJob === "rebuild" && mine
        readonly property bool failed: finished && !NandStore.succeeded && !active
        readonly property bool completed: finished && NandStore.succeeded && !active && !page.needsRebuild && !page.rebuildDoneSeen
        visible: active || failed || completed || page.needsRebuild
        width: parent.width
        implicitHeight: visible ? rebuildCard.implicitHeight + Theme.s4 : 0

        Rectangle {
            id: rebuildCard
            width: parent.width
            implicitHeight: Math.max(68, rebuildCopy.implicitHeight + Theme.s4 * 2, rebuildAction.height + Theme.s4 * 2)
            radius: Theme.rControl
            color: rebuildWrap.failed ? Theme.dangerSoft : Theme.accentSoft
            border.color: rebuildWrap.failed ? Theme.dangerBorder : Theme.accentBorder
            Accessible.role: Accessible.AlertMessage

            Column {
                id: rebuildCopy
                anchors.left: parent.left
                anchors.leftMargin: Theme.s4
                anchors.right: showProgress.visible ? showProgress.left : rebuildAction.left
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s1

                Text {
                    width: parent.width
                    text: rebuildWrap.active ? "Compiling " + page.name + "…"
                        : rebuildWrap.failed ? "Compiling failed"
                        : page.needsRebuild ? "Needs compiling again"
                        : "Ready to play"
                    textFormat: Text.PlainText
                    color: Theme.ink
                    font.pixelSize: Theme.tLabel
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    text: {
                        if (rebuildWrap.active) return NandStore.preparingShaders ? "Preparing shaders" : "Applying code hooks and patches"
                        if (!page.needsRebuild) return NandStore.result
                        const reason = NandStore.importBlocked ? NandStore.importBlocked + "." : rebuildWrap.failed ? NandStore.result : ""
                        return "You changed its mods, so Cafe has to compile " + page.name + " again before you can play. Undo the change to play it as before."
                            + (reason ? "\n" + reason : "")
                    }
                    textFormat: Text.PlainText
                    color: Theme.label
                    font.pixelSize: Theme.tBody
                    wrapMode: Text.WordWrap
                    maximumLineCount: 4
                    elide: Text.ElideRight
                }
            }

            CafeButton {
                id: showProgress
                anchors.right: rebuildAction.left
                anchors.rightMargin: Theme.s2
                anchors.verticalCenter: parent.verticalCenter
                visible: rebuildWrap.active && NandStore.progressHidden
                text: "Show progress"
                onClicked: NandStore.showProgress()
            }
            CafeButton {
                id: rebuildAction
                anchors.right: parent.right
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                visible: rebuildWrap.active || rebuildWrap.completed || page.needsRebuild
                text: rebuildWrap.active ? "Cancel" : rebuildWrap.completed ? "Dismiss" : "Compile"
                primary: !rebuildWrap.active && !rebuildWrap.completed
                quiet: rebuildWrap.completed
                enabled: rebuildWrap.active || rebuildWrap.completed || (!page.locked && !NandStore.importBlocked)
                onClicked: {
                    if (rebuildWrap.active) NandStore.cancel()
                    else if (rebuildWrap.completed) page.rebuildDoneSeen = true
                    else NandStore.rebuildTitle(page.titleId, page.name)
                }
            }
        }
    }

    // Contextual import / removal / error status strip (toggle state is already shown on the row).
    Item {
        readonly property bool toggleEcho: ModStore.succeeded
            && (ModStore.status.startsWith("Enabled ") || ModStore.status.startsWith("Disabled "))
        visible: ModStore.status.length > 0 && !toggleEcho
        width: parent.width
        implicitHeight: visible ? statusCard.implicitHeight + Theme.s3 : 0

        Rectangle {
            id: statusCard
            width: parent.width
            implicitHeight: statusText.implicitHeight + Theme.s3 * 2
            radius: Theme.rSmall
            color: ModStore.succeeded ? Theme.raised2 : Theme.dangerSoft
            border.color: ModStore.succeeded ? Theme.hairlineStrong : Theme.dangerBorder
            Accessible.role: Accessible.AlertMessage

            Text {
                id: statusText
                anchors.left: parent.left
                anchors.leftMargin: Theme.s4
                anchors.right: parent.right
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                text: ModStore.status
                textFormat: Text.PlainText
                color: ModStore.succeeded ? Theme.ink : Theme.danger
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
        }
    }

    Text {
        visible: page.items.length === 0 && !page.locked
        width: parent.width
        topPadding: Theme.s3
        text: "Find mods on the internet, or add a mod folder or a Cemu graphic pack. You can also drop one on this window."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    // Installed mod list.
    Repeater {
        // Keep the focused switch alive when toggling refreshes the list.
        model: page.items.length
        delegate: Item {
            id: entry
            required property int index
            readonly property var mod: page.items[index] ?? ({
                id: "", name: "", enabled: false, titleIds: [], refreshHz: 0,
                contentFiles: 0, dataPatchCount: 0, codePatchCount: 0,
                codeHookCount: 0, hasPlugin: false, requiresRebuild: false, options: [], leftOut: ""
            })
            readonly property bool confirming: page.confirmingId === mod.id
            function endRemove() {
                page.confirmingId = ""
                removeButton.forceActiveFocus(Qt.TabFocusReason)
            }
            Keys.onPressed: event => {
                event.accepted = confirming && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)
                if (event.accepted) endRemove()
            }
            width: parent ? parent.width : 0
            implicitHeight: head.height + (options.visible ? options.height + Theme.s3 : 0)

            readonly property bool foldable: mod.options.length > 4
            readonly property bool folded: foldable && (page.folded[mod.id] ?? true)
            readonly property int optionCount: mod.options.filter(option => option.choices.length > 0).length
            readonly property int changedCount: mod.options.filter(option => option.changed).length

            Item {
                id: head
                width: parent.width
                height: Math.max(70, copy.implicitHeight + 2 * Theme.s4)
            }
            Icon {
                id: symbol
                anchors.verticalCenter: head.verticalCenter
                name: "mods"
                size: 21
                color: Theme.muted
            }
            Column {
                id: copy
                anchors.left: symbol.right
                anchors.leftMargin: 14
                anchors.right: rowControls.left
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: head.verticalCenter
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
                    text: page.summary(entry.mod)
                    textFormat: Text.PlainText
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
            }

            Row {
                id: rowControls
                anchors.right: parent.right
                anchors.verticalCenter: head.verticalCenter
                spacing: Theme.s2

                CafeButton {
                    visible: !entry.confirming
                    text: "Folder"
                    Accessible.name: "Folder of " + entry.mod.name
                    quiet: true
                    subtle: true
                    onClicked: ModStore.openModFolder(entry.mod.id)
                }
                CafeButton {
                    id: confirmButton
                    visible: entry.confirming
                    text: "Remove"
                    Accessible.name: "Remove " + entry.mod.name
                    danger: true
                    enabled: !page.locked
                    KeyNavigation.right: keepButton
                    onClicked: {
                        page.confirmingId = ""
                        ModStore.removeMod(entry.mod.id)
                    }
                }
                // It takes the place and the focus of the button that asked, so that pressing twice changes nothing.
                CafeButton {
                    id: keepButton
                    visible: entry.confirming
                    width: Math.max(implicitWidth, removeButton.implicitWidth)
                    text: "Cancel"
                    KeyNavigation.left: confirmButton
                    onClicked: entry.endRemove()
                }
                CafeButton {
                    id: removeButton
                    visible: !entry.confirming
                    text: "Remove…"
                    Accessible.name: "Remove " + entry.mod.name
                    quiet: true
                    subtle: true
                    enabled: !page.locked
                    onClicked: {
                        page.confirmingId = entry.mod.id
                        keepButton.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
                Item {
                    width: Theme.s1
                    height: 1
                }
                CafeSwitch {
                    id: modToggle
                    anchors.verticalCenter: parent.verticalCenter
                    enabled: !page.locked
                    label: entry.mod.name
                    Binding {
                        target: modToggle
                        property: "checked"
                        value: entry.mod.enabled
                        restoreMode: Binding.RestoreBindingOrValue
                    }
                    onToggled: {
                        if (checked && entry.mod.hasPlugin) {
                            checked = entry.mod.enabled
                            nativeQuestion.ask(entry.mod, modToggle)
                            return
                        }
                        if (!ModStore.setEnabled(entry.mod.id, checked))
                            checked = entry.mod.enabled
                    }
                }
            }

            // A pack's presets, one line for each kind. They start folded if they are many.
            Column {
                id: options
                visible: entry.mod.options.length > 0
                anchors.top: head.bottom
                anchors.topMargin: -Theme.s2
                anchors.left: copy.left
                anchors.right: parent.right
                CafeButton {
                    visible: entry.foldable
                    x: -leftPadding
                    symbol: entry.folded ? "forward" : "down"
                    text: entry.optionCount + " options" + (entry.changedCount > 0 ? ", " + entry.changedCount + " changed" : "")
                    Accessible.name: (entry.folded ? "Show the options of " : "Hide the options of ") + entry.mod.name
                    quiet: true
                    subtle: true
                    onClicked: page.folded = Object.assign({}, page.folded, { [entry.mod.id]: !entry.folded })
                }
                Repeater {
                    // By number, so that a choice keeps the focus when it refreshes the list.
                    model: entry.folded ? 0 : entry.mod.options.length
                    delegate: Item {
                        id: option
                        required property int index
                        readonly property var value: entry.mod.options[index] ?? ({ name: "", choices: [], ids: [], current: -1 })
                        // Another choice can rule out all of its own.
                        visible: value.choices.length > 0
                        width: parent ? parent.width : 0
                        height: Theme.controlHeight + Theme.s2
                        ControlLabel {
                            anchors.verticalCenter: parent.verticalCenter
                            width: picker.x - Theme.s4
                            text: option.value.name
                            color: page.locked ? Theme.muted : Theme.label
                            font.pixelSize: Theme.tLabel
                            elide: Text.ElideRight
                        }
                        Picker {
                            id: picker
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(260, parent.width * 0.6)
                            enabled: !page.locked
                            label: option.value.name + " of " + entry.mod.name
                            model: option.value.choices
                            currentIndex: option.value.current
                            onActivated: index => ModStore.choose(entry.mod.id, option.index, option.value.ids[index])
                        }
                    }
                }
                CafeButton {
                    visible: !entry.folded && entry.changedCount > 0
                    x: -leftPadding
                    text: "Reset to defaults"
                    Accessible.name: "Reset the options of " + entry.mod.name + " to defaults"
                    quiet: true
                    subtle: true
                    enabled: !page.locked
                    onClicked: {
                        // It goes away with the last change.
                        modToggle.forceActiveFocus(Qt.TabFocusReason)
                        ModStore.choose(entry.mod.id)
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
        visible: page.items.length > 0 && !page.locked
        width: parent.width
        topPadding: Theme.s4
        text: "Changes apply the next time you start this game."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    // Styled invalid-manifest warning callout.
    Item {
        visible: ModStore.warnings.length > 0
        width: parent.width
        implicitHeight: visible ? warningCard.implicitHeight + Theme.s5 : 0

        Rectangle {
            id: warningCard
            y: Theme.s5
            width: parent.width
            implicitHeight: warningColumn.implicitHeight + Theme.s4 * 2
            radius: Theme.rControl
            color: Theme.dangerSoft
            border.color: Theme.dangerBorder

            Column {
                id: warningColumn
                anchors.left: parent.left
                anchors.leftMargin: Theme.s4
                anchors.right: parent.right
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s1

                Text {
                    width: parent.width
                    text: "Cafe skipped these folders in the mods folder. Fix the line named here, or remove the folder."
                    color: Theme.danger
                    font.pixelSize: Theme.tBody
                    font.weight: Font.DemiBold
                    wrapMode: Text.Wrap
                }
                Repeater {
                    model: ModStore.warnings
                    delegate: Text {
                        required property string modelData
                        width: warningColumn.width
                        text: page.cleanWarning(modelData)
                        textFormat: Text.PlainText
                        color: Theme.muted
                        font.family: "monospace"
                        font.pixelSize: Theme.tSmall
                        wrapMode: Text.Wrap
                    }
                }
            }
        }
    }
}
