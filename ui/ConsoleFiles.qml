import QtQuick
import QtQuick.Dialogs
import QtCore
import Cafe.Ui

// Below the Storage page: where the console's files come from, and new game tickets from a folder or the network.
Column {
    id: files
    // Nothing here can change now.
    property bool locked: false
    property bool network: false
    signal openNetwork
    signal closeNetwork
    width: parent ? parent.width : 0

    readonly property bool copying: NandStore.job === "tickets"
    readonly property string outcome: copying ? (NandStore.step || "Working") + "…" : NandStore.lastJob === "tickets" ? NandStore.result : ""
    function focusTickets() { networkButton.forceActiveFocus(Qt.TabFocusReason) }
    function focusNetwork() { (copyButton.enabled ? copyButton : cancelButton).forceActiveFocus(Qt.TabFocusReason) }

    Connections {
        target: NandStore
        function onFinished() { if (files.network && NandStore.lastJob === "tickets" && NandStore.succeeded) files.closeNetwork() }
    }

    SettingRow {
        visible: !files.network
        title: "Console dump"
        detail: [NandStore.dumpStatus, NandStore.hasDump || NandStore.dumpWrong ? NandStore.dumps : "",
                 NandStore.dumpChanged ? "Your storage was made from another dump. It uses this one after a reset." : ""].filter(Boolean).join("\n")
        Row {
            spacing: Theme.s2
            CafeButton {
                text: "Show in files"
                Accessible.name: "Show in files, console dump"
                quiet: true
                enabled: !files.locked
                onClicked: NandStore.showDumps()
            }
            CafeButton {
                text: "Recheck"
                quiet: true
                enabled: !files.locked
                onClicked: NandStore.recheck()
            }
            CafeButton {
                text: "Choose…"
                Accessible.name: "Choose console dump"
                enabled: !files.locked
                onClicked: dumpChooser.open()
            }
        }
    }
    SettingRow {
        visible: !files.network
        title: "Firmware"
        detail: [NandStore.firmwareStatus, NandStore.firmwareCopyDiffers ? "Cafe still keeps its copy of another firmware." : "",
                 NandStore.firmwareDownloaded ? "Decrypted from the download"
                 : NandStore.hasFirmware || NandStore.firmwareWrong ? NandStore.firmware : ""].filter(Boolean).join("\n")
        Row {
            spacing: Theme.s2
            CafeButton {
                text: "Replace copy"
                visible: NandStore.firmwareCopyDiffers
                enabled: !files.locked
                onClicked: NandStore.replaceFirmwareCopy()
            }
            CafeButton {
                text: "Choose file…"
                Accessible.name: "Choose firmware file"
                enabled: !files.locked
                onClicked: firmwareChooser.open()
            }
        }
    }
    SettingRow {
        visible: !files.network
        title: "Game tickets"
        detail: files.outcome || "Copy them again after you bought or installed something"
        Row {
            spacing: Theme.s2
            CafeButton {
                text: "Choose folder…"
                Accessible.name: "Choose folder with game tickets"
                enabled: !files.locked && NandStore.canVerify
                onClicked: ticketChooser.open()
            }
            CafeButton {
                id: networkButton
                text: "Copy over network…"
                onClicked: files.openNetwork()
            }
        }
    }

    Text {
        visible: files.network
        width: parent.width
        bottomPadding: Theme.s2
        text: "Cafe adds the game tickets to your console storage. Games, saves and settings stay. The Wii U has to run the console agent."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
    }
    SettingRow {
        visible: files.network
        title: "Console address"
        detail: "Leave this empty to search your network"
        CafeTextField {
            width: 170
            Accessible.name: "Console address"
            placeholderText: "Automatic"
            enabled: !files.locked
            text: Preferences.values.consoleAddress
            onTextEdited: Preferences.set("consoleAddress", text)
        }
    }
    Text {
        visible: files.network && text.length > 0
        width: parent.width
        topPadding: Theme.s4
        text: files.outcome || (NandStore.pullBlocked ? NandStore.pullBlocked + "." : "")
        textFormat: Text.PlainText
        color: !files.copying && files.outcome && !NandStore.succeeded ? Theme.danger : Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.Wrap
    }
    Item { visible: files.network; width: 1; height: Theme.s4 }
    Row {
        visible: files.network
        spacing: Theme.s2
        CafeButton {
            id: copyButton
            text: "Copy from Wii U"
            primary: true
            enabled: !files.locked && !NandStore.pullBlocked
            onClicked: {
                // It is disabled while it copies.
                cancelButton.forceActiveFocus(Qt.TabFocusReason)
                NandStore.pullTickets(Preferences.values.consoleAddress)
            }
        }
        CafeButton {
            id: cancelButton
            text: "Cancel"
            enabled: !NandStore.canceling
            onClicked: files.copying ? NandStore.cancel() : files.closeNetwork()
        }
    }

    FolderDialog {
        id: dumpChooser
        title: "Choose your Wii U console dump folder"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: NandStore.setDumpPath(selectedFolder.toString())
    }
    FileDialog {
        id: firmwareChooser
        title: "Choose the decrypted firmware body"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        nameFilters: ["Firmware body (fw-body.bin *.bin)", "All files (*)"]
        onAccepted: NandStore.setFirmwarePath(selectedFile.toString())
    }
    FolderDialog {
        id: ticketChooser
        title: "Choose the folder that contains system/rights"
        currentFolder: StandardPaths.writableLocation(StandardPaths.HomeLocation)
        onAccepted: NandStore.addTickets(selectedFolder.toString())
    }
}
