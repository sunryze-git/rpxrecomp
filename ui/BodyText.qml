import QtQuick
import Cafe.Ui

// A muted paragraph as wide as what holds it.
Text {
    width: parent.width
    color: Theme.muted
    font.pixelSize: Theme.tBody
    wrapMode: Text.Wrap
    textFormat: Text.PlainText
}
