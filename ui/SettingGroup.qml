import QtQuick

// A heading over a run of setting rows.
Text {
    color: Theme.ink
    font.pixelSize: Theme.tTitle
    font.weight: Font.DemiBold
    topPadding: Theme.s6
    bottomPadding: Theme.s2
    Accessible.role: Accessible.Heading
}
