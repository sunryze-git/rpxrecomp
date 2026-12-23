import QtQuick
import Cafe.Ui

// Asks for each button and stick of a controller that Cafe does not know.
CafeDialog {
    id: dialog
    readonly property var progress: Controllers.setup
    readonly property var prompts: ({
        a: "Press the bottom face button", b: "Press the right face button", x: "Press the left face button",
        y: "Press the top face button", dpup: "Press up on the D-pad", dpdown: "Press down on the D-pad",
        dpleft: "Press left on the D-pad", dpright: "Press right on the D-pad",
        leftshoulder: "Press the left shoulder button", rightshoulder: "Press the right shoulder button",
        lefttrigger: "Pull the left trigger", righttrigger: "Pull the right trigger",
        back: "Press Select, Back or Minus", start: "Press Start or Plus",
        leftstick: "Press the left stick in", rightstick: "Press the right stick in",
        leftx: "Push the left stick to the right", lefty: "Push the left stick down",
        rightx: "Push the right stick to the right", righty: "Push the right stick down"
    })
    // The last prompt stays while the dialog fades out.
    property string prompt
    closePolicy: CafeDialog.CloseOnEscape
    onProgressChanged: {
        if (progress.input) prompt = prompts[progress.input]
        if (progress.count && !opened) open()
        else if (!progress.count) close()
    }
    onOpened: skip.forceActiveFocus(Qt.TabFocusReason)
    onClosed: Controllers.endSetup()

    contentItem: Column {
        spacing: Theme.s4
        Text {
            width: parent.width
            text: dialog.prompt
            color: Theme.ink
            font.pixelSize: Theme.tTitle
            font.weight: Font.DemiBold
            wrapMode: Text.Wrap
        }
        Text {
            width: parent.width
            text: "Step " + Math.min((dialog.progress.step ?? 0) + 1, dialog.progress.count ?? 20) + " of " + (dialog.progress.count ?? 20)
                  + ". If this controller does not have it, choose Skip or press a button you already used."
            color: Theme.muted
            font.pixelSize: Theme.tBody
            wrapMode: Text.Wrap
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            CafeButton {
                text: "Cancel"
                KeyNavigation.right: previous.enabled ? previous : skip
                Keys.onBackPressed: dialog.close()
                onClicked: dialog.close()
            }
            CafeButton {
                id: previous
                text: "Previous"
                enabled: (dialog.progress.step ?? 0) > 0
                KeyNavigation.right: skip
                Keys.onBackPressed: dialog.close()
                onClicked: Controllers.backSetup()
            }
            CafeButton {
                id: skip
                text: "Skip"
                Keys.onBackPressed: dialog.close()
                onClicked: Controllers.skipSetup()
            }
        }
    }
}
