import QtQuick
import Cafe.Ui

Column {
    id: page
    property bool running: false
    property bool confirming: false
    property bool preparingShaders: NandStore.preparingShaders
    function endClear() {
        confirming = false
        clearButton.forceActiveFocus(Qt.TabFocusReason)
    }
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0
    // Games fill the cache in their own process.
    Component.onCompleted: ShaderCache.refresh()
    onRunningChanged: ShaderCache.refresh()
    onPreparingShadersChanged: {
        if (preparingShaders) confirming = false
        else ShaderCache.refresh()
    }

    Text {
        width: parent.width
        topPadding: Theme.s2
        bottomPadding: Theme.s2
        text: (Preferences.gamesApart ? "These changes apply the next time a game starts" : "These changes need a restart")
            + ", except under Debug. Keep the rendering defaults unless you see graphics issues or crashes."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "Rendering"; topPadding: Theme.s3 }
    SettingRow {
        title: "Compatibility mode"
        detail: "Turn on if games crash or show broken graphics." + GameOptionList.note("safeMode")
        CafeSwitch {
            label: "Compatibility mode"
            checked: values.safeMode
            onToggled: Preferences.set("safeMode", checked)
        }
    }
    SettingRow {
        title: "Wait for shaders"
        detail: "Pause drawing while shaders compile. This can cause stuttering."
        CafeSwitch {
            label: "Wait for shaders"
            checked: values.syncShaders
            onToggled: Preferences.set("syncShaders", checked)
        }
    }
    SettingRow {
        title: "Prepare shaders"
        detail: "Compile a game's shaders together with its code. Compiling takes longer, and the first run stutters less."
        CafeSwitch {
            label: "Prepare shaders"
            checked: values.prepareShaders
            onToggled: Preferences.set("prepareShaders", checked)
        }
    }
    SettingRow {
        title: "GPU texture conversion"
        detail: "Convert large textures on the GPU when possible. Turn off to use the CPU."
        CafeSwitch {
            label: "GPU texture conversion"
            checked: values.gpuDetile
            onToggled: Preferences.set("gpuDetile", checked)
        }
    }
    ResetRow { group: "engine" }

    SettingGroup { text: "Network" }
    SettingRow {
        title: "Internet access for games"
        detail: Preferences.isolates ? "Let games connect through this computer's network" : "Off, because games run without isolation"
        enabled: Preferences.isolates
        CafeSwitch {
            label: "Internet access for games"
            checked: values.network && Preferences.isolates
            onToggled: Preferences.set("network", checked)
        }
    }

    SettingGroup { text: "Isolation" }
    SettingRow {
        title: "Run games without isolation"
        detail: (Preferences.isolationProblem ? "Cafe cannot isolate games here: " + Preferences.isolationProblem + ". Without isolation, a harmful game or mod can reach your files and other programs."
              : Preferences.isolates ? "Games and mods are isolated from your files and other programs."
              : "Games are not isolated. A harmful game or mod can reach your files and other programs.")
            + (Preferences.isolates === values.isolation ? "" : " RECOMP_ISOLATION overrides this setting.")
        CafeSwitch {
            label: "Run games without isolation"
            checked: !values.isolation
            onToggled: Preferences.set("isolation", !checked)
        }
    }

    SettingGroup { text: "Diagnostics" }
    SettingRow {
        title: "Record traces"
        detail: "For bug reports. Every run saves its frame timings, GPU activity and about 256 MiB of calls in a trace folder beside the crash reports."
        CafeSwitch {
            label: "Record traces"
            checked: values.asyncTrace
            onToggled: Preferences.set("asyncTrace", checked)
        }
    }
    RestartRow { running: page.running }

    SettingGroup { text: "Debug" }
    SettingRow {
        title: "Wireframe"
        detail: "Draw triangles as lines. Takes effect at once."
        CafeSwitch {
            label: "Wireframe"
            checked: values.wireframe
            onToggled: Preferences.set("wireframe", checked)
        }
    }
    SettingRow {
        title: "Draw without color"
        detail: "Leave out the color of the draws numbered below, in every frame. They still run, so depth and later passes keep working."
        CafeSwitch {
            label: "Draw without color"
            checked: values.maskDraws
            onToggled: Preferences.set("maskDraws", checked)
        }
    }
    SettingRow {
        title: "First draw"
        detail: "Counted from 0 in each frame. RECOMP_LATTE_FRAME_STATS=1 shows how many a frame has."
        NumberField {
            label: "First draw"
            value: values.maskFirst
            onEdited: value => Preferences.set("maskFirst", value)
        }
    }
    SettingRow {
        title: "Last draw"
        detail: "The last draw to leave without color"
        NumberField {
            label: "Last draw"
            value: values.maskLast
            onEdited: value => Preferences.set("maskLast", value)
        }
    }
    ResetRow { group: "debug" }

    SettingGroup { text: "Discord Rich Presence" }
    SettingRow {
        title: "Share activity"
        detail: "Show library browsing, the game you play and elapsed play time on Discord."
        CafeSwitch {
            label: "Share activity"
            checked: values.discordEnabled
            onToggled: Preferences.set("discordEnabled", checked)
        }
    }

    SettingGroup { text: "Shader cache" }
    SettingRow {
        title: "Compiled shaders"
        detail: ShaderCache.custom ? "Custom cache folder set by RECOMP_LATTE_CACHE_DIR"
              : page.confirming ? "Games may stutter while shaders rebuild."
              : ShaderCache.size
        Row {
            spacing: Theme.s2
            CafeButton {
                id: confirmButton
                visible: page.confirming
                text: "Clear cache"
                danger: true
                enabled: clearButton.enabled
                KeyNavigation.right: keepButton
                onClicked: {
                    page.endClear()
                    ShaderCache.clear()
                }
            }
            // It takes the place and the focus of the button that asked, so that pressing twice changes nothing.
            CafeButton {
                id: keepButton
                visible: page.confirming
                width: Math.max(implicitWidth, clearButton.implicitWidth)
                text: "Cancel"
                KeyNavigation.left: confirmButton
                onClicked: page.endClear()
            }
            CafeButton {
                id: clearButton
                visible: !page.confirming
                text: "Clear…"
                danger: true
                enabled: !page.running && !NandStore.preparingShaders && !ShaderCache.custom
                onClicked: {
                    page.confirming = true
                    keepButton.forceActiveFocus(Qt.TabFocusReason)
                }
            }
        }
    }
}
