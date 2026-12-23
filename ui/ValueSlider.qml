import QtQuick

// A slider with its value written beside it.
Row {
    id: control
    property string label
    property real from: 0
    property real to: 1
    property real value: 0
    // How far an arrow key moves it. The mouse reaches everything between.
    property real step: 0.05
    // How the value reads, by default as a percentage.
    property var format: v => Math.round(v * 100) + "%"
    signal moved(real value)
    spacing: Theme.s3

    CafeSlider {
        label: control.label
        from: control.from
        to: control.to
        stepSize: control.step
        value: control.value
        onMoved: control.moved(value)
    }
    ControlLabel {
        anchors.verticalCenter: parent.verticalCenter
        width: 48
        horizontalAlignment: Text.AlignRight
        text: control.format(control.value)
        color: Theme.muted
        font.pixelSize: Theme.tBody
        font.features: { "tnum": 1 }
    }
}
