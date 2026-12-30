import QtQuick
import Cafe.Ui

// A heading, what it means and the buttons that answer it.
CafeDialog {
    id: dialog
    property alias heading: title.text
    property alias body: message.text
    default property alias buttons: actions.data
    contentItem: Column {
        spacing: Theme.s4
        Keys.onBackPressed: dialog.close()
        DialogHeading {
            id: title
            textFormat: Text.PlainText
        }
        BodyText { id: message }
        DialogButtons { id: actions }
    }
}
