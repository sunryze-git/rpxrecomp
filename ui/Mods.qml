import QtQuick
import QtQuick.Dialogs
import Cafe.Ui

// Mod manager workspace: title scope filter and actions at the top, contextual rebuild/status
// strips only when relevant, and scannable mod entries with structured capability tags.
ScrollPage {
    id: page
    property bool running: false
    property string filterTitleId: ""
    property string confirmingId: ""
    readonly property bool locked: running || NandStore.busy
    readonly property bool narrow: width < 760
    maxWidth: 840

    TitleLibrary { id: titles }
    readonly property var filters: {
        const ids = [""]
        const names = ["All titles"]
        for (let i = 0; i < titles.rowCount(); ++i) {
            const index = titles.index(i, 0)
            if (titles.data(index, TitleLibrary.StandaloneRole)) continue
            const id = titles.data(index, TitleLibrary.IdRole)
            ids.push(id)
            names.push(titles.data(index, TitleLibrary.NameRole) || id)
        }
        if (!ids.includes(filterTitleId)) {
            ids.push(filterTitleId)
            names.push(filterTitleId)
        }
        return { ids, names }
    }
    function titleName(id) {
        return filters.names[filters.ids.indexOf(id)] ?? id
    }
    function cleanWarning(line) {
        let text = line.replace(/^mods:\s*skipping\s+/i, "")
        if (ModStore.modsDir.length > 0) {
            const prefix = ModStore.modsDir + "/"
            if (text.startsWith(prefix)) text = text.slice(prefix.length)
        }
        return text
    }
    function capabilityTags(mod) {
        const tags = []
        if (mod.refreshHz > 0) tags.push({ label: mod.refreshHz + " Hz", accent: false })
        if (mod.codePatchCount > 0)
            tags.push({ label: mod.codePatchCount + (mod.codePatchCount === 1 ? " code patch" : " code patches"), accent: false })
        if (mod.codeHookCount > 0)
            tags.push({ label: mod.codeHookCount + (mod.codeHookCount === 1 ? " code hook" : " code hooks"), accent: false })
        if (mod.contentFiles > 0)
            tags.push({ label: mod.contentFiles + (mod.contentFiles === 1 ? " content file" : " content files"), accent: false })
        if (mod.dataPatchCount > 0)
            tags.push({ label: mod.dataPatchCount + (mod.dataPatchCount === 1 ? " data patch" : " data patches"), accent: false })
        if (mod.hasPlugin) tags.push({ label: "Plugin", accent: false })
        if (tags.length === 0) tags.push({ label: "No runtime or code changes", accent: false })
        if (mod.requiresRebuild) tags.push({ label: "Requires rebuild", accent: true })
        return tags
    }

    property int revision: 0
    Connections {
        target: ModStore
        function onChanged() { page.revision += 1 }
    }
    readonly property var items: revision >= 0 ? ModStore.modsForTitle(filterTitleId) : []
    readonly property int enabledCount: {
        let count = 0
        for (const item of items) if (item.enabled) count += 1
        return count
    }
    readonly property string targetId: {
        if (revision < 0) return ""
        if (filterTitleId) return ModStore.titleNeedsRebuild(filterTitleId) ? filterTitleId : ""
        for (const id of ModStore.titlesNeedingRebuild())
            if (id && filters.ids.includes(id)) return id
        return ""
    }
    onFilterTitleIdChanged: confirmingId = ""
    Keys.onPressed: event => {
        if (page.confirmingId.length > 0 && (event.key === Qt.Key_Escape || event.key === Qt.Key_Back)) {
            page.confirmingId = ""
            event.accepted = true
        }
    }

    // Top workspace toolbar: title filter + live count on the left, add/folder actions on the right.
    Item {
        id: toolbar
        width: parent.width
        implicitHeight: Math.max(filterCluster.implicitHeight, toolbarActions.implicitHeight) + Theme.s5 + Theme.s4

        Row {
            id: filterCluster
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.topMargin: Theme.s5
            spacing: Theme.s3

            Picker {
                id: titlePicker
                width: page.narrow ? 200 : 240
                label: "Filter mods by title"
                model: page.filters.names
                currentIndex: page.filters.ids.indexOf(page.filterTitleId)
                onActivated: index => page.filterTitleId = page.filters.ids[index]
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: page.items.length > 0 && toolbar.width - titlePicker.width - toolbarActions.width >= 120
                text: page.enabledCount + " of " + page.items.length + " active"
                color: Theme.muted
                font.pixelSize: Theme.tBody
                font.features: { "tnum": 1 }
            }
        }

        Row {
            id: toolbarActions
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.topMargin: Theme.s5
            spacing: Theme.s2

            CafeButton {
                text: "Open folder"
                quiet: true
                subtle: true
                onClicked: ModStore.openModsFolder()
            }
            CafeButton {
                text: "Add mod…"
                primary: page.items.length === 0
                enabled: !page.locked
                onClicked: chooser.open()
            }
        }

        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Theme.hairline
        }
    }

    FolderDialog {
        id: chooser
        title: "Choose a mod folder or Cemu graphic pack"
        onAccepted: ModStore.importMod(selectedFolder.toString(), page.filterTitleId)
    }

    property bool rebuildDoneSeen: NandStore.lastJob === "rebuild" && NandStore.succeeded && !NandStore.staleBuild && !NandStore.busy
    Connections {
        target: NandStore
        function onFinished() {
            if (NandStore.lastJob === "rebuild") page.rebuildDoneSeen = false
        }
    }

    // Contextual rebuild banner: appears only while recompiling, waiting to rebuild, or needing restart.
    Item {
        id: rebuildWrap
        readonly property bool active: NandStore.job === "rebuild"
        readonly property bool finished: NandStore.lastJob === "rebuild"
        readonly property bool failed: finished && !NandStore.succeeded && !active
        readonly property bool restart: finished && NandStore.succeeded && NandStore.staleBuild && !NandStore.busy
        readonly property bool completed: finished && NandStore.succeeded && !restart && !active && page.targetId.length === 0 && !page.rebuildDoneSeen
        readonly property string targetName: page.titleName(page.targetId)
        visible: active || failed || restart || completed || page.targetId.length > 0
        width: parent.width
        implicitHeight: visible ? rebuildCard.implicitHeight + Theme.s4 : 0

        Rectangle {
            id: rebuildCard
            y: Theme.s4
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
                    text: rebuildWrap.active ? "Recompiling " + page.titleName(NandStore.rebuildingId) + "…"
                        : rebuildWrap.restart ? "Restart to load rebuilt title"
                        : rebuildWrap.failed ? "Rebuild failed"
                        : page.targetId ? "Rebuild needed for " + rebuildWrap.targetName
                        : "Rebuild complete"
                    color: Theme.ink
                    font.pixelSize: Theme.tLabel
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    text: {
                        if (rebuildWrap.active) return "Applying code hooks and patches"
                        if (rebuildWrap.restart || !page.targetId) return NandStore.result
                        const action = "Rebuild " + rebuildWrap.targetName + " to apply changes to hooks and patches"
                        if (NandStore.importBlocked) return action + ". " + NandStore.importBlocked
                        return rebuildWrap.failed ? action + ". " + NandStore.result : action
                    }
                    color: Theme.muted
                    font.pixelSize: Theme.tBody
                    wrapMode: Text.WordWrap
                    maximumLineCount: 3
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
                visible: rebuildWrap.active || rebuildWrap.restart || rebuildWrap.completed || page.targetId.length > 0
                text: rebuildWrap.active ? "Cancel" : rebuildWrap.restart ? "Restart" : rebuildWrap.completed ? "Dismiss" : "Rebuild"
                primary: !rebuildWrap.active && !rebuildWrap.completed
                quiet: rebuildWrap.completed
                enabled: rebuildWrap.active || rebuildWrap.completed || (!page.locked && (rebuildWrap.restart || !NandStore.importBlocked))
                onClicked: {
                    if (rebuildWrap.active) NandStore.cancel()
                    else if (rebuildWrap.restart) Preferences.restart()
                    else if (rebuildWrap.completed) page.rebuildDoneSeen = true
                    else NandStore.rebuildTitle(page.targetId, rebuildWrap.targetName)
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
            y: Theme.s3
            width: parent.width
            implicitHeight: statusText.implicitHeight + Theme.s3 * 2
            radius: Theme.rSmall
            color: ModStore.succeeded ? Theme.surfaceSubtle : Theme.dangerSoft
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
                color: ModStore.succeeded ? Theme.ink : Theme.danger
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
        }
    }

    // Empty state: quiet invitation to act.
    Item {
        visible: page.items.length === 0
        width: parent.width
        implicitHeight: visible ? emptyBox.implicitHeight + Theme.s6 * 2 : 0

        Column {
            id: emptyBox
            anchors.centerIn: parent
            width: Math.min(parent.width, 460)
            spacing: Theme.s2

            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                text: page.filterTitleId ? "No mods for " + page.titleName(page.filterTitleId) : "No mods installed"
                color: Theme.ink
                font.pixelSize: Theme.tTitle
                font.weight: Font.DemiBold
                wrapMode: Text.WordWrap
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                text: "Choose Add mod… above, or drop a mod folder (mod.toml) or Cemu graphic pack (rules.txt) onto this window."
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.WordWrap
            }
        }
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
                codeHookCount: 0, hasPlugin: false, requiresRebuild: false
            })
            readonly property bool confirming: page.confirmingId === mod.id
            readonly property var tags: page.capabilityTags(mod)
            readonly property string targetsText: !page.filterTitleId
                ? mod.titleIds.map(id => page.titleName(id)).join(", ") : ""

            width: parent ? parent.width : 0
            implicitHeight: Math.max(78, mainColumn.implicitHeight + Theme.s4 * 2, rowControls.height + Theme.s4 * 2)

            // Active state rail on the left edge.
            Rectangle {
                x: 0
                anchors.verticalCenter: parent.verticalCenter
                width: 3
                height: Math.max(28, mainColumn.implicitHeight - 4)
                radius: 1.5
                color: entry.mod.enabled ? Theme.accent : Theme.hairlineStrong
                opacity: entry.mod.enabled ? 1 : 0.45
                Behavior on color { ColorAnimation { duration: 140 } }
                Behavior on opacity { NumberAnimation { duration: 140 } }
            }

            Column {
                id: mainColumn
                anchors.left: parent.left
                anchors.leftMargin: Theme.s4
                anchors.right: rowControls.left
                anchors.rightMargin: Theme.s4
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s2 - 2

                Text {
                    width: parent.width
                    text: entry.mod.name
                    color: entry.mod.enabled ? Theme.ink : Theme.muted
                    font.pixelSize: Theme.tLabel
                    font.weight: entry.mod.enabled ? Font.Medium : Font.Normal
                    elide: Text.ElideRight
                }

                Text {
                    visible: entry.targetsText.length > 0
                    width: parent.width
                    text: entry.targetsText
                    color: Theme.muted
                    opacity: entry.mod.enabled ? 0.9 : 0.65
                    font.pixelSize: Theme.tSmall
                    elide: Text.ElideRight
                }

                Flow {
                    width: parent.width
                    spacing: Theme.s2 - 2
                    opacity: entry.mod.enabled ? 1 : 0.65

                    Repeater {
                        model: entry.tags
                        delegate: Rectangle {
                            required property var modelData
                            height: 22
                            width: tagLabel.implicitWidth + Theme.s2 * 2
                            radius: Math.min(Theme.rSmall, 5)
                            color: modelData.accent ? Theme.accentSoft : Theme.raised2
                            border.color: modelData.accent ? Theme.accentBorder : Theme.hairline

                            Text {
                                id: tagLabel
                                anchors.centerIn: parent
                                text: parent.modelData.label
                                color: parent.modelData.accent ? Theme.accent : Theme.muted
                                font.pixelSize: 12
                                font.weight: parent.modelData.accent ? Font.Medium : Font.Normal
                            }
                        }
                    }
                }
            }

            Row {
                id: rowControls
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s1

                CafeButton {
                    visible: !entry.confirming
                    text: "Folder"
                    quiet: true
                    subtle: true
                    leftPadding: Theme.s3
                    rightPadding: Theme.s3
                    onClicked: ModStore.openModFolder(entry.mod.id)
                }
                CafeButton {
                    visible: entry.confirming
                    enabled: !page.locked
                    text: "Cancel"
                    leftPadding: Theme.s3
                    rightPadding: Theme.s3
                    onClicked: {
                        page.confirmingId = ""
                        removeButton.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
                CafeButton {
                    id: removeButton
                    text: entry.confirming ? "Remove" : "Remove…"
                    quiet: !entry.confirming
                    subtle: !entry.confirming
                    danger: entry.confirming || hovered || down || activeFocus
                    leftPadding: Theme.s3
                    rightPadding: Theme.s3
                    enabled: !page.locked
                    onClicked: {
                        if (!entry.confirming) { page.confirmingId = entry.mod.id; return }
                        page.confirmingId = ""
                        ModStore.removeMod(entry.mod.id)
                    }
                }
                Item {
                    visible: !entry.confirming
                    width: Theme.s2
                    height: 1
                }
                CafeSwitch {
                    id: modToggle
                    visible: !entry.confirming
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
                        if (!ModStore.setEnabled(entry.mod.id, checked))
                            checked = entry.mod.enabled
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

    // Subtle drag-and-drop discoverability footer when mods are present.
    Text {
        visible: page.items.length > 0
        width: parent.width
        topPadding: Theme.s4
        text: "Drop a mod folder (mod.toml) or Cemu graphic pack (rules.txt) onto this window to add it"
        color: Theme.muted
        opacity: 0.72
        font.pixelSize: Theme.tSmall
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
                    text: "Skipped invalid mod manifests"
                    color: Theme.danger
                    font.pixelSize: Theme.tBody
                    font.weight: Font.DemiBold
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
