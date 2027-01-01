import QtQuick
import Cafe.Ui

// A heading, what it means and the buttons that answer it.
CafeDialog {
    id: dialog
    property alias heading: title.text
    property alias headingLines: title.maximumLineCount
    property alias body: message.text
    property alias bodyLines: message.maximumLineCount
    default property alias buttons: actions.data
    contentItem: Column {
        spacing: Theme.s4
        Keys.onBackPressed: dialog.close()
        DialogHeading {
            id: title
            elide: Text.ElideRight
            textFormat: Text.PlainText
        }
        BodyText {
            id: message
            elide: Text.ElideRight
        }
        DialogButtons { id: actions }
    }
}
