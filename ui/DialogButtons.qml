import QtQuick
import Cafe.Ui

// A dialog's buttons, the first one rightmost. Left and Right move between those that can be pressed.
Row {
    width: parent.width
    spacing: Theme.s2
    layoutDirection: Qt.RightToLeft
    function step(by, reason) {
        let i = 0
        while (i < children.length && !children[i].activeFocus) ++i
        for (i += by; i >= 0 && i < children.length; i += by)
            if (children[i].visible && children[i].enabled) return children[i].forceActiveFocus(reason)
    }
    Keys.onLeftPressed: step(1, Qt.BacktabFocusReason)
    Keys.onRightPressed: step(-1, Qt.TabFocusReason)
}
