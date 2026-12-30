import QtQuick
import Cafe.Ui

// Where a page below another one stands: a button back to that one, and this page's name. It takes the place of the
// PageHeader's name, so its parent is that header's line.
Item {
    id: crumb
    required property real gutter
    property string from
    property string text
    // Where Down goes from the button, if not to the next control.
    property Item below
    readonly property alias button: backButton
    signal back

    width: parent.width
    height: parent.height
    CafeButton {
        id: backButton
        // The label, not the hover fill, stands at the page's margin.
        x: crumb.gutter - leftPadding - 3
        anchors.verticalCenter: parent.verticalCenter
        symbol: "back"
        width: Math.min(implicitWidth, crumb.width / 2)
        text: crumb.from
        quiet: true
        link: true
        KeyNavigation.down: crumb.below
        onClicked: crumb.back()
    }
    ControlLabel {
        id: slash
        // Clear of the focus outline, which is outside the button.
        x: backButton.x + backButton.width + Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        text: "/"
        color: Theme.muted
        font.pixelSize: Theme.tLabel
        Accessible.ignored: true
    }
    ControlLabel {
        x: slash.x + slash.width + Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        text: crumb.text
        color: Theme.ink
        font.pixelSize: Theme.tBody
        font.weight: Font.Medium
        Accessible.role: Accessible.Heading
    }
}
