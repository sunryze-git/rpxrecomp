import QtQuick
import Cafe.Ui

Column {
    id: page
    property bool running: false
    readonly property var values: Preferences.values
    readonly property var scales: [0.5, 1, 1.5, 2, 3, 4]
    width: parent ? parent.width : 0

    SettingGroup { text: "Rendering"; topPadding: Theme.s2 }
    SettingRow {
        title: "Internal resolution"
        detail: "Higher values look sharper and need a faster GPU"
        Segmented {
            label: "Internal resolution"
            model: ["0.5×", "1×", "1.5×", "2×", "3×", "4×"]
            currentIndex: Math.max(0, scales.indexOf(values.resolutionScale))
            onActivated: index => Preferences.set("resolutionScale", scales[index])
        }
    }
    SettingRow {
        title: "Vsync"
        detail: "Wait for the display before showing each frame. Off lowers latency."
        CafeSwitch {
            label: "Vsync"
            checked: values.vsync
            onToggled: Preferences.set("vsync", checked)
        }
    }
    RestartRow { running: page.running }

    SettingGroup { text: "Overlay" }
    SettingRow {
        title: "Performance overlay"
        detail: "Press F3 to show frame times, draw calls, transfers and shader activity."
        CafeSwitch {
            label: "Performance overlay"
            checked: values.performanceOverlay
            onToggled: Preferences.set("performanceOverlay", checked)
        }
    }

    ResetRow { group: "graphics" }
}
