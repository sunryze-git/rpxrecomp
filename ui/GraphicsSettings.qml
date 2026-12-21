import QtQuick
import Cafe.Ui

Column {
    id: page
    property bool running: false
    readonly property var values: Preferences.values
    readonly property var scales: [0.5, 1, 1.5, 2, 3, 4]
    readonly property var anisotropy: [1, 2, 4, 8, 16]
    width: parent ? parent.width : 0

    SettingGroup { text: "Rendering"; topPadding: Theme.s2 }
    SettingRow {
        title: "Renderer mode"
        detail: "Performance is the default and enables tighter feedback copies, fast cube maps and frame-ahead sync. Accurate matches the console."
        Segmented {
            label: "Renderer mode"
            model: ["Accurate", "Performance"]
            currentIndex: values.rendererMode
            onActivated: index => Preferences.set("rendererMode", index)
        }
    }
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
        title: "Anisotropic filtering"
        detail: "Keeps textures sharp on floors and walls seen at an angle"
        Segmented {
            label: "Anisotropic filtering"
            model: ["Off", "2×", "4×", "8×", "16×"]
            currentIndex: Math.min(4, Math.max(0, Math.floor(Math.log2(values.anisotropy))))
            onActivated: index => Preferences.set("anisotropy", anisotropy[index])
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
        detail: "Press F3 to show it over the game. Choose what it shows below."
        CafeSwitch {
            label: "Performance overlay"
            checked: values.performanceOverlay
            onToggled: Preferences.set("performanceOverlay", checked)
        }
    }
    SettingRow {
        title: "FPS"
        detail: "Show how many frames the game draws each second"
        CafeSwitch {
            label: "FPS"
            checked: values.overlayFps
            onToggled: Preferences.set("overlayFps", checked)
        }
    }
    SettingRow {
        title: "Frame time"
        detail: "Show the average and longest time between frames"
        CafeSwitch {
            label: "Frame time"
            checked: values.overlayFrameTime
            onToggled: Preferences.set("overlayFrameTime", checked)
        }
    }
    SettingRow {
        title: "1% low"
        detail: "Show the 99th percentile frame time of the last 120 frames, and the frame rate it equals"
        CafeSwitch {
            label: "1% low"
            checked: values.overlayLows
            onToggled: Preferences.set("overlayLows", checked)
        }
    }
    SettingRow {
        title: "Frame time graph"
        detail: "Draw the time of each of the last 120 frames"
        CafeSwitch {
            label: "Frame time graph"
            checked: values.overlayGraph
            onToggled: Preferences.set("overlayGraph", checked)
        }
    }
    SettingRow {
        title: "GPU time"
        detail: "Show how long the graphics card spends on each frame. Not every graphics card reports it."
        CafeSwitch {
            label: "GPU time"
            checked: values.overlayGpu
            onToggled: Preferences.set("overlayGpu", checked)
        }
    }
    SettingRow {
        title: "Details"
        detail: "Show draw calls, transfers, shader and pipeline activity and the output size"
        CafeSwitch {
            label: "Details"
            checked: values.overlayDetails
            onToggled: Preferences.set("overlayDetails", checked)
        }
    }
    SettingRow {
        title: "Overlay position"
        Segmented {
            label: "Overlay position"
            model: ["Top left", "Top right", "Bottom right", "Bottom left"]
            currentIndex: values.overlayCorner
            onActivated: index => Preferences.set("overlayCorner", index)
        }
    }

    SettingGroup { text: "Accuracy" }
    SettingRow {
        title: "Exact multiply-add"
        detail: "Round multiply-adds and dot products in shaders like the console, to the last bit. Takes 3 to 4 times the GPU time in tested games. Needs a restart."
        CafeSwitch {
            label: "Exact multiply-add"
            checked: values.exactMultiplyAdd
            onToggled: Preferences.set("exactMultiplyAdd", checked)
        }
    }

    SettingGroup { text: "Hacks (may break games)" }
    SettingRow {
        title: "Fast cube maps"
        detail: "Copy cube maps that games draw face by face on the GPU. Shortens loading stutters but can show stale reflections. Always on in Performance mode."
        CafeSwitch {
            label: "Fast cube maps"
            checked: values.fastCubeMaps
            onToggled: Preferences.set("fastCubeMaps", checked)
        }
    }
    SettingRow {
        title: "Fast shader math"
        detail: "Multiply in shaders with PC rules instead of the console's, where 0 times anything is 0. Saves a little GPU time, but can break effects in some games. Needs a restart."
        CafeSwitch {
            label: "Fast shader math"
            checked: values.fastShaderMath
            onToggled: Preferences.set("fastShaderMath", checked)
        }
    }

    ResetRow { group: "graphics" }
}
