import QtQuick
import QtQuick.Window

// The label of a control, on one line and centered in its parent by anchors or by filling it. A font's line
// box has more room above the capitals than below the baseline, or less, so centering that box leaves labels
// off the middle, by a different amount for each font and size. This centers the capitals instead: the
// baseline depends only on the font and the parent, so labels side by side share it whatever they say.
Text {
    id: label
    // Several lines, and scripts without capitals, keep the line box.
    readonly property bool capitals: lineCount === 1 && /[0-9A-Za-z\u00c0-\u052f\u1e00-\u1fff]/.test(text)
    // On a whole pixel, so the edges stay sharp.
    readonly property real standAt: parent
        ? Math.round((parent.height + Preferences.capHeight(font)) / 2 * Screen.devicePixelRatio) / Screen.devicePixelRatio : 0

    verticalAlignment: Text.AlignVCenter
    transform: Translate { y: label.capitals ? label.standAt - label.y - label.baselineOffset : 0 }
}
