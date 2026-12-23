import QtQuick
import Cafe.Ui

// The running game with Stop and Resume, under the name of every page that is not about that game.
Rectangle {
    id: bar
    // The Shell.
    required property var shell
    // With the running game selected in the Library, this stands in for the dock.
    readonly property bool withSettings: shell.page === shell.libraryPage && shell.selectedId === shell.runningId
                                         && shell.selectedListed && !shell.runningEntry.standalone
    implicitHeight: 52
    radius: Theme.rControl
    color: Theme.raised2
    border.color: Theme.hairline

    function focusResume() { resumeButton.forceActiveFocus(Qt.TabFocusReason) }
    function focusSettings() {
        if (!settingsButton.visible) return false
        settingsButton.forceActiveFocus(Qt.TabFocusReason)
        return true
    }

    TitleCover {
        id: cover
        x: Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        width: 36
        radius: Math.min(Theme.rSmall + 2, 9)
        icon: bar.shell.runningEntry.icon ?? ""
        name: name.text
    }
    Column {
        x: cover.x + cover.width + Theme.s3
        width: Math.max(0, actions.x - x - Theme.s3)
        anchors.verticalCenter: parent.verticalCenter
        spacing: 1
        Text {
            id: name
            width: parent.width
            text: bar.shell.runningTitle || (bar.shell.runningEntry.name ?? "") || "Running game"
            textFormat: Text.PlainText
            color: Theme.ink
            font.pixelSize: Theme.tLabel
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }
        Text {
            width: parent.width
            text: bar.shell.stopStatus || "Running"
            textFormat: Text.PlainText
            color: Theme.muted
            font.pixelSize: Theme.tSmall
            elide: Text.ElideRight
        }
    }
    Row {
        id: actions
        anchors.right: parent.right
        anchors.rightMargin: Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        // Room for a focus ring between the buttons.
        spacing: Theme.s2
        CafeButton {
            id: settingsButton
            visible: bar.withSettings
            symbol: "settings"
            text: "Game settings"
            padButton: "Y"
            quiet: true
            KeyNavigation.right: stopButton
            onClicked: bar.shell.openGame(bar.shell.runningId)
        }
        CafeButton {
            id: stopButton
            symbol: "stop"
            text: "Stop game"
            quiet: true
            danger: true
            enabled: !bar.shell.stopping
            KeyNavigation.left: settingsButton.visible ? settingsButton : null
            KeyNavigation.right: resumeButton
            onClicked: bar.shell.stop()
        }
        CafeButton {
            id: resumeButton
            symbol: "play"
            text: "Resume"
            primary: true
            enabled: !bar.shell.stopping
            KeyNavigation.left: stopButton
            onClicked: bar.shell.resume()
        }
    }
}
