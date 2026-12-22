import QtQuick
import Cafe.Ui

Rectangle {
    id: panel
    property var stats: ({})
    property string titleId
    readonly property bool ready: !!stats.frames
    readonly property var show: Preferences.values
    readonly property bool empty: !(show.overlayFps || show.overlayFrameTime || show.overlayLows
                                    || show.overlayGraph || show.overlayGpu || show.overlayDetails)
    readonly property int contentWidth: 312
    width: contentWidth + 24
    height: body.height + 20
    radius: Theme.rSmall
    color: Qt.alpha(Theme.bg, 0.91)
    border.color: Theme.hairlineStrong

    function value(key, digits = 1, unit = "") {
        return ready && stats[key] !== undefined ? stats[key].toFixed(digits) + unit : "–"
    }

    component Label: Text {
        color: Theme.muted
        font.pixelSize: 13
        textFormat: Text.PlainText
    }
    component NumberText: Label {
        color: Theme.ink
        font.family: "monospace"
        fontSizeMode: Text.HorizontalFit
        minimumPixelSize: 10
    }
    component Pair: Row {
        required property string leftLabel
        required property string first
        property string rightLabel
        property string second
        width: panel.contentWidth
        Label { width: 76; text: parent.leftLabel }
        NumberText { width: 72; horizontalAlignment: Text.AlignRight; text: parent.first }
        Label { width: 92; leftPadding: 16; text: parent.rightLabel }
        NumberText { width: 72; horizontalAlignment: Text.AlignRight; text: parent.second }
    }

    Column {
        id: body
        x: 12
        y: 10
        spacing: 4
        Item {
            width: panel.contentWidth
            height: 26
            visible: panel.show.overlayFps || panel.show.overlayFrameTime
            NumberText {
                visible: panel.show.overlayFps
                font.pixelSize: 19
                font.bold: true
                color: Theme.accentText
                text: panel.ready ? panel.value("fps") + " FPS" : "Waiting for frames"
            }
            Label {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                visible: panel.ready && panel.show.overlayFrameTime
                text: panel.value("average") + " ms avg    " + panel.value("longest") + " ms max"
            }
        }
        Pair {
            visible: panel.show.overlayLows
            leftLabel: "1% low"; first: panel.value("low", 1, " FPS")
            rightLabel: "99th pct"; second: panel.value("p99", 1, " ms")
        }
        Pair {
            visible: panel.show.overlayGpu
            leftLabel: "GPU time"; first: panel.value("gpu", 1, " ms")
        }
        Item {
            width: panel.contentWidth
            height: 60
            visible: panel.show.overlayGraph
            Canvas {
                id: graph
                width: 240
                height: parent.height
                property var samples: panel.stats.history || []
                onSamplesChanged: requestPaint()
                onPaint: {
                    const ctx = getContext("2d")
                    ctx.clearRect(0, 0, width, height)
                    const step = samples.length ? width / panel.stats.capacity : 0
                    for (let i = 0; i < samples.length; ++i) {
                        const ms = samples[i]
                        const h = Math.min(height, Math.max(1, Math.round(ms * height / 50)))
                        ctx.fillStyle = ms > 50 ? Theme.danger : Theme.accent
                        ctx.fillRect(width - (samples.length - i) * step, height - h, step, h)
                    }
                    ctx.fillStyle = Theme.hairlineStrong
                    for (const y of [20, 40]) ctx.fillRect(0, y, width, 1)
                }
            }
            Label { x: 250; y: 20 - height / 2; text: "33.3 ms" }
            Label { x: 250; y: 40 - height / 2; text: "16.7 ms" }
        }
        Column {
            visible: panel.show.overlayDetails
            spacing: body.spacing
            Label { text: "Per frame"; color: Theme.accentText; topPadding: 3 }
            Pair {
                leftLabel: "Draw calls"; first: panel.value("draws", 0)
                rightLabel: "Submits"; second: panel.value("submits")
            }
            Pair {
                leftLabel: "Swap CPU"; first: panel.value("cpu", 1, " ms")
                rightLabel: "Draw wall"; second: panel.value("drawTime", 1, " ms")
            }
            Pair {
                leftLabel: "Queue wait"; first: panel.value("wait", 1, " ms")
                rightLabel: "Read wait"; second: panel.value("readback", 1, " ms")
            }
            Pair {
                leftLabel: "Upload"; first: panel.value("upload", 2, " MiB")
                rightLabel: "Readback"; second: panel.value("download", 2, " MiB")
            }
            Item {
                width: panel.contentWidth
                height: sampleLabel.implicitHeight + 3
                Label {
                    id: sampleLabel
                    y: 3
                    color: Theme.accentText
                    text: "Last sample"
                }
                NumberText {
                    y: 3
                    anchors.right: parent.right
                    visible: panel.ready
                    color: Theme.muted
                    text: panel.stats.frames + (panel.stats.frames === 1 ? " frame" : " frames")
                }
            }
            Pair {
                leftLabel: "Pipelines"; first: panel.value("pipelines", 0)
                rightLabel: "Cached"; second: panel.value("cached", 0)
            }
            Pair {
                leftLabel: "New stages"; first: panel.value("stages", 0)
                rightLabel: "Deferred"; second: panel.value("deferred", 0)
            }
            Rectangle { width: panel.contentWidth; height: 1; color: Theme.hairlineStrong }
            Item {
                width: panel.contentWidth
                height: output.height
                NumberText { text: panel.titleId.toUpperCase() || "GX2"; color: Theme.muted }
                Label {
                    id: output
                    anchors.right: parent.right
                    text: panel.stats.width ? "Output  " + panel.stats.width + " × " + panel.stats.height : ""
                }
            }
        }
    }
}
