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
    ChoiceRow {
        key: "rendererMode"
        title: "Renderer mode"
        detail: "Performance is faster and suits most games. Try Accurate if a game's graphics look wrong." + GameOptionList.note("rendererMode")
        model: ["Accurate", "Performance"]
    }
    SettingRow {
        title: "Internal resolution"
        detail: "Higher values look sharper and need a faster GPU." + GameOptionList.note("resolutionScale")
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
    SwitchRow {
        key: "vsync"
        title: "Vsync"
        detail: "Wait for the display before showing each frame. Off lowers latency. Needs a restart."
    }
    RestartRow { running: page.running }

    SettingGroup { text: "Overlay" }
    SwitchRow {
        id: overlayRow
        key: "performanceOverlay"
        title: "Performance overlay"
        detail: "Press F3 to show or hide it over the game"
    }
    // What the overlay shows matters only while it is on.
    Item {
        id: overlayOptions
        property real shown: values.performanceOverlay ? 1 : 0
        // F3 can hide the row that has the focus.
        onShownChanged: {
            if (shown > 0) return
            for (let item = Window.window?.activeFocusItem; item; item = item.parent)
                if (item === overlayOptions) return overlayRow.focusSwitch()
        }
        Behavior on shown { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
        width: parent.width
        height: Math.round(overlayRows.implicitHeight * shown)
        visible: shown > 0
        opacity: shown
        clip: true
        Column {
            id: overlayRows
            width: parent.width
            SwitchRow {
                key: "overlayFps"
                title: "FPS"
                detail: "Show how many frames the game draws each second"
            }
            SwitchRow {
                key: "overlayFrameTime"
                title: "Frame time"
                detail: "Show the average and longest time between frames"
            }
            SwitchRow {
                key: "overlayLows"
                title: "1% low"
                detail: "Show the 99th percentile frame time of the last 120 frames, and the frame rate it equals"
            }
            SwitchRow {
                key: "overlayGraph"
                title: "Frame time graph"
                detail: "Draw the time of each of the last 120 frames"
            }
            SwitchRow {
                key: "overlayGpu"
                title: "GPU time"
                detail: "Show how long the graphics card spends on each frame. Not every graphics card reports it."
            }
            SwitchRow {
                key: "overlayDetails"
                title: "Details"
                detail: "Show draw calls, transfers, shader and pipeline activity and the output size"
            }
            ChoiceRow {
                key: "overlayCorner"
                title: "Overlay position"
                model: ["Top left", "Top right", "Bottom right", "Bottom left"]
            }
        }
    }

    SettingGroup { text: "Accuracy" }
    SwitchRow {
        key: "exactMultiplyAdd"
        title: "Exact multiply-add"
        detail: "Round multiply-adds and dot products in shaders like the console, to the last bit. Takes 3 to 4 times the GPU time in tested games. Applies the next time a game starts." + GameOptionList.note("exactMultiplyAdd")
    }

    SettingGroup { text: "Hacks (may break games)" }
    SwitchRow {
        key: "fastShaderMath"
        title: "Fast shader math"
        detail: "Multiply in shaders with PC rules instead of the console's, where 0 times anything is 0. Saves a little GPU time, but can break effects in some games. Applies the next time a game starts." + GameOptionList.note("fastShaderMath")
    }

    ResetRow { group: "graphics" }
}
