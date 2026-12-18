import QtQuick
import QtQuick.Dialogs
import Cafe.Ui

ScrollPage {
    id: page
    property bool running: false
    property string filterTitleId: ""
    property string confirmingId: ""
    readonly property bool locked: running || NandStore.busy
    maxWidth: 760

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

    property int revision: 0
    Connections {
        target: ModStore
        function onChanged() { page.revision += 1 }
    }
    readonly property var items: revision >= 0 ? ModStore.modsForTitle(filterTitleId) : []
    readonly property string targetId: {
        if (revision < 0) return ""
        if (filterTitleId) return ModStore.titleNeedsRebuild(filterTitleId) ? filterTitleId : ""
        for (const id of ModStore.titlesNeedingRebuild())
            if (id && filters.ids.includes(id)) return id
        return ""
    }
    onFilterTitleIdChanged: confirmingId = ""

    SettingGroup { text: "Mods"; topPadding: Theme.s4 }
    SettingRow {
        title: "Title"
        Picker {
            label: "Title"
            model: page.filters.names
            currentIndex: page.filters.ids.indexOf(page.filterTitleId)
            onActivated: index => page.filterTitleId = page.filters.ids[index]
        }
    }
    SettingRow {
        title: "Add a mod"
        detail: ModStore.status || "Choose a mod folder (mod.toml) or Cemu graphic pack (rules.txt), or drop it on the window"
        Row {
            spacing: Theme.s2
            CafeButton {
                text: "Add mod…"
                enabled: !page.locked
                onClicked: chooser.open()
            }
            CafeButton { text: "Open folder"; onClicked: ModStore.openModsFolder() }
        }
    }
    FolderDialog {
        id: chooser
        title: "Choose a mod folder or Cemu graphic pack"
        onAccepted: ModStore.importMod(selectedFolder.toString(), page.filterTitleId)
    }
    SettingRow {
        id: rebuild
        readonly property bool active: NandStore.job === "rebuild"
        readonly property bool finished: NandStore.lastJob === "rebuild"
        readonly property bool restart: finished && NandStore.succeeded && NandStore.staleBuild && !NandStore.busy
        readonly property string targetName: page.titleName(page.targetId)
        visible: active || finished || page.targetId.length > 0
        title: "Code mods"
        detail: {
            if (active) return "Recompiling " + page.titleName(NandStore.rebuildingId) + "…"
            if (restart || !page.targetId) return NandStore.result
            const action = "Rebuild " + targetName + " to apply changes to hooks and patches."
            if (NandStore.importBlocked) return action + " " + NandStore.importBlocked
            return finished && !NandStore.succeeded ? action + " " + NandStore.result : action
        }
        CafeButton {
            visible: rebuild.active || rebuild.restart || page.targetId.length > 0
            text: rebuild.active ? "Cancel" : rebuild.restart ? "Restart" : "Rebuild"
            primary: !rebuild.active
            enabled: rebuild.active || (!page.locked && (rebuild.restart || !NandStore.importBlocked))
            onClicked: {
                if (rebuild.active) NandStore.cancel()
                else if (rebuild.restart) Preferences.restart()
                else NandStore.rebuildTitle(page.targetId, rebuild.targetName)
            }
        }
    }

    SettingGroup { text: "Installed mods" }
    Text {
        visible: page.items.length === 0
        width: parent.width
        topPadding: Theme.s4
        text: (page.filterTitleId ? "No mods for this title yet." : "No mods installed yet.")
            + " Choose Add mod… or drop a mod folder or Cemu graphic pack on the window."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }
    Repeater {
        // Keep the focused switch alive when toggling refreshes the list.
        model: page.items.length
        delegate: SettingRow {
            id: entry
            required property int index
            readonly property var mod: page.items[index]
            readonly property bool confirming: page.confirmingId === mod.id
            title: mod.name
            detail: {
                const parts = [mod.summary]
                if (mod.requiresRebuild) parts.push("Requires rebuild")
                if (!page.filterTitleId) parts.push(mod.titleIds.map(id => page.titleName(id)).join(", "))
                return parts.join(" · ")
            }
            Row {
                spacing: Theme.s2
                CafeButton {
                    text: "Folder"
                    quiet: true
                    onClicked: ModStore.openModFolder(entry.mod.id)
                }
                CafeButton {
                    visible: entry.confirming
                    enabled: !page.locked
                    text: "Cancel"
                    onClicked: {
                        page.confirmingId = ""
                        removeButton.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
                CafeButton {
                    id: removeButton
                    text: entry.confirming ? "Remove" : "Remove…"
                    danger: true
                    enabled: !page.locked
                    onClicked: {
                        if (!entry.confirming) { page.confirmingId = entry.mod.id; return }
                        page.confirmingId = ""
                        ModStore.removeMod(entry.mod.id)
                    }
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
                        if (!ModStore.setEnabled(entry.mod.id, checked))
                            checked = entry.mod.enabled
                    }
                }
            }
        }
    }
    Text {
        visible: ModStore.warnings.length > 0
        width: parent.width
        topPadding: Theme.s4
        text: "Skipped invalid mod manifests:\n" + ModStore.warnings.join("\n")
        textFormat: Text.PlainText
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
    }
}
