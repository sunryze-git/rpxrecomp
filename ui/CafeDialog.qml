import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

// A question or message over the whole window.
Popup {
    parent: Overlay.overlay
    anchors.centerIn: parent
    width: Math.min(480, (parent?.width ?? 0) - 64)
    padding: Theme.s5
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    background: Rectangle { color: Theme.raised; radius: Theme.rTile; border.color: Theme.hairlineStrong }
    Overlay.modal: Rectangle { color: Theme.scrim }
}
