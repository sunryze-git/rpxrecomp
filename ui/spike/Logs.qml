import QtQuick
import QtQuick.Controls.Basic

ListView {
    id: log
    leftMargin: Theme.s6
    rightMargin: Theme.s6
    topMargin: Theme.s5
    bottomMargin: Theme.s5
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    ScrollBar.vertical: CafeScrollBar {}
    model: [
        { time: "12:04:01", text: "root: started", error: false },
        { time: "12:04:02", text: "mcp: launching 00050010/10041000", error: false },
        { time: "12:04:03", text: "gx2: pipeline cache loaded, 412 entries", error: false },
        { time: "12:04:03", text: "audio: 48000 Hz, 2 channels", error: false },
        { time: "12:04:04", text: "fs: mounted /vol/save", error: false },
        { time: "12:04:09", text: "gx2: 3 new shaders compiled in the background", error: false },
        { time: "12:07:41", text: "iosu: FPD request failed, no network account", error: true },
    ]
    delegate: Row {
        required property var modelData
        height: 26
        spacing: Theme.s4
        Text {
            text: parent.modelData.time
            width: 72
            color: Theme.muted
            opacity: 0.75
            font.family: "monospace"
            font.pixelSize: Theme.tBody
        }
        Text {
            text: parent.modelData.text
            width: log.width - log.leftMargin - log.rightMargin - 72 - Theme.s4
            color: parent.modelData.error ? Theme.danger : Theme.ink
            font.family: "monospace"
            font.pixelSize: Theme.tBody
            elide: Text.ElideRight
        }
    }
}
