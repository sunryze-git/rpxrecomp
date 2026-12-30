import QtQuick
import Cafe.Ui

// How far the download of the system software is, with the storage that is created from it.
Column {
    id: progress
    readonly property real fraction: NandStore.downloadTotal > 0 ? NandStore.downloadSaved / NandStore.downloadTotal : 0
    spacing: Theme.s1

    Text {
        width: parent.width
        text: NandStore.canceling ? "Canceling…"
            : NandStore.job !== "download" ? "Creating the console storage"
            : NandStore.downloadFirmware ? "Decrypting the firmware"
            : NandStore.downloadTitle ? "Downloading " + NandStore.downloadTitle : "Starting the download"
        color: Theme.ink
        font.pixelSize: Theme.tTitle
        font.weight: Font.DemiBold
        elide: Text.ElideRight
        textFormat: Text.PlainText
    }
    Text {
        width: parent.width
        // An empty line keeps the bar in its place.
        text: NandStore.downloadTotal > 0 ? NandStore.downloadSaved + " of " + NandStore.downloadTotal + " titles" : " "
        color: Theme.muted
        font.pixelSize: Theme.tBody
        font.features: { "tnum": 1 }
    }
    Item { width: 1; height: Theme.s2 }
    Rectangle {
        width: parent.width
        height: 8
        radius: Math.min(4, Theme.rControl)
        color: Theme.hairlineStrong
        Accessible.role: Accessible.ProgressBar
        Accessible.name: "Download"
        Accessible.description: Math.round(100 * progress.fraction) + "%"
        Rectangle {
            width: parent.width * progress.fraction
            height: parent.height
            radius: parent.radius
            color: Theme.accent
        }
    }
}
