import QtQuick

// A heading over a run of setting rows.
Text {
    color: Theme.accent
    font.pixelSize: Theme.tTitle
    font.weight: Font.DemiBold
    topPadding: Theme.s5
    bottomPadding: Theme.s1
    Accessible.role: Accessible.Heading
}
