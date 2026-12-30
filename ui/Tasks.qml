import QtQuick
import Cafe.Ui

Item {
    id: page
    required property var host
    property alias pageHeader: header
    readonly property var activeTask: NandStore.tasks.find(task => task.active) ?? null
    readonly property bool downloading: page.activeTask?.kind === "download"
    readonly property var waiting: NandStore.tasks.filter(task => !task.active)
    readonly property string pendingName: page.host.taskFor(NandStore.pendingPlay)?.name
        || page.host.lookUp(NandStore.pendingPlay).name || NandStore.pendingPlay

    PageHeader { id: header; text: "Tasks"; shell: page.host }
    ScrollPage {
        y: header.height
        width: parent.width
        height: parent.height - y

        Notice {
            text: !NandStore.tasks.length && !NandStore.pendingPlay ? "No games or system apps are being prepared."
                : !page.activeTask && page.host.running ? "Preparation resumes when the game stops." : ""
        }
        SettingRow {
            visible: !!NandStore.pendingPlay
            title: page.pendingName
            detail: "Launch queued"
            CafeButton {
                text: "Cancel launch"
                Accessible.description: "Keep preparing " + page.pendingName
                onClicked: NandStore.cancelLaunch()
            }
        }
        Column {
            visible: page.downloading
            width: parent.width
            spacing: Theme.s4
            SettingGroup {
                width: parent.width
                topPadding: 0
                text: "System software"
            }
            DownloadProgress { width: parent.width }
            CafeButton {
                text: "Cancel"
                enabled: !NandStore.canceling
                Accessible.description: "System software"
                onClicked: NandStore.cancel()
            }
        }
        Column {
            visible: !!page.activeTask && !page.downloading
            width: parent.width
            spacing: Theme.s2
            SettingGroup {
                width: parent.width
                topPadding: NandStore.pendingPlay ? Theme.s5 : 0
                text: page.activeTask?.name || NandStore.progressTitle
                textFormat: Text.PlainText
                elide: Text.ElideRight
            }
            Text {
                width: parent.width
                text: (NandStore.progressStep || NandStore.progressTitle)
                    + (NandStore.progressIndeterminate ? "" : " · " + NandStore.progressPercent + "%")
                textFormat: Text.PlainText
                color: Theme.ink
                font.pixelSize: Theme.tLabel
                wrapMode: Text.Wrap
            }
            Rectangle {
                visible: !NandStore.progressIndeterminate
                width: parent.width
                height: 8
                radius: height / 2
                color: Theme.hairlineStrong
                Accessible.role: Accessible.ProgressBar
                Accessible.name: NandStore.progressTitle
                Accessible.description: NandStore.progressPercent + "%"
                Rectangle {
                    width: parent.width * NandStore.progressPercent / 100
                    height: parent.height
                    radius: parent.radius
                    color: Theme.accent
                }
            }
            Text {
                width: parent.width
                text: NandStore.canceling ? "Canceling…" : [NandStore.progressDetail,
                    NandStore.progressEta === "Estimating..." ? "Estimating time remaining…" : NandStore.progressEta + " remaining"
                ].filter(Boolean).join(" · ")
                textFormat: Text.PlainText
                color: Theme.muted
                font.pixelSize: Theme.tBody
                wrapMode: Text.Wrap
            }
            Flow {
                width: parent.width
                spacing: Theme.s2
                CafeButton {
                    visible: NandStore.preparingShaders && !!page.activeTask?.titleId
                    enabled: !NandStore.canceling && !page.host.starting && !page.host.stopping
                    text: "Play now"
                    primary: true
                    onClicked: {
                        const task = page.activeTask
                        if (page.host.running) page.host.switchTitle(task.titleId, task.name)
                        else page.host.launch(task.titleId, task.name)
                    }
                }
                CafeButton {
                    text: "Show progress"
                    onClicked: NandStore.showProgress()
                }
                CafeButton {
                    text: "Cancel"
                    enabled: !NandStore.canceling
                    Accessible.description: page.activeTask?.name ?? ""
                    onClicked: NandStore.cancelTask(page.activeTask.key)
                }
            }
        }
        SettingGroup {
            visible: page.waiting.length > 0
            text: "Queue (" + page.waiting.length + ")"
        }
        Repeater {
            model: page.waiting
            delegate: SettingRow {
                id: row
                required property var modelData
                title: modelData.name || modelData.titleId
                detail: ({ import: "Import", update: "Update", rebuild: "Rebuild", play: "Prepare game", build: "Build system apps" })[modelData.kind]
                Row {
                    spacing: Theme.s2
                    CafeButton {
                        text: "Prioritize"
                        Accessible.description: row.title
                        onClicked: NandStore.prioritize(row.modelData.key)
                    }
                    CafeButton {
                        text: "Cancel"
                        Accessible.description: row.title
                        onClicked: NandStore.cancelTask(row.modelData.key)
                    }
                }
            }
        }
    }
}
