import QtQuick
import QtQuick.Controls.Basic
import Cafe.Ui

Column {
    id: page
    property bool running: false
    property bool confirming: false
    readonly property var values: Preferences.values
    width: parent ? parent.width : 0

    Text {
        width: parent.width
        topPadding: Theme.s2
        bottomPadding: Theme.s2
        text: "These changes need a restart, except under Debug. Keep the rendering defaults unless you see graphics issues or crashes."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "Rendering"; topPadding: Theme.s3 }
    SettingRow {
        title: "Compatibility mode"
        detail: "Disable optional Vulkan features"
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
        title: "GPU texture conversion"
        detail: "Convert large textures on the GPU when possible. Turn off to use the CPU."
        CafeSwitch {
            label: "GPU texture conversion"
            checked: values.gpuDetile
            onToggled: Preferences.set("gpuDetile", checked)
        }
    }

    SettingGroup { text: "Speed" }
    SettingRow {
        title: "Fast shader math"
        detail: "Multiply in shaders with PC rules instead of the console's, where 0 times anything is 0. Saves a little GPU time, but can break effects in some games."
        CafeSwitch {
            label: "Fast shader math"
            checked: values.fastShaderMath
            onToggled: Preferences.set("fastShaderMath", checked)
        }
    }

    SettingGroup { text: "Installed titles" }
    SettingRow {
        title: "Allow fake-signed titles"
        detail: "Accept invalid ticket and title metadata signatures from homebrew installers."
        CafeSwitch {
            label: "Allow fake-signed titles"
            checked: values.allowFakesigned
            onToggled: Preferences.set("allowFakesigned", checked)
        }
    }

    SettingGroup { text: "Network" }
    SettingRow {
        title: "Internet access"
        detail: "Let titles connect through this computer's network"
        CafeSwitch {
            label: "Internet access"
            checked: values.network
            onToggled: Preferences.set("network", checked)
        }
    }

    SettingGroup { text: "Diagnostics" }
    SettingRow {
        title: "Async import tracing"
        detail: "Save frame timings and GPU activity for the whole run, plus about 256 MiB of compressed calls and returns."
        CafeSwitch {
            label: "Async import tracing"
            checked: values.asyncTrace
            onToggled: Preferences.set("asyncTrace", checked)
        }
    }
    RestartRow { running: page.running }
    ResetRow { group: "engine" }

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
        title: "Application ID"
        detail: "Use the public application ID from the Discord Developer Portal."
        TextField {
            width: 210
            height: Theme.controlHeight
            Accessible.name: "Discord application ID"
            color: Theme.ink
            font.pixelSize: Theme.tBody
            background: Rectangle {
                color: Theme.raised2
                radius: Theme.rSmall
                border.color: parent.activeFocus ? Theme.accent : Theme.controlEdge
            }
            text: values.discordId
            validator: RegularExpressionValidator { regularExpression: /[0-9]{0,20}/ }
            onTextEdited: Preferences.set("discordId", text)
        }
    }
    SettingRow {
        title: "Share activity"
        detail: "Show library browsing, the launched title and elapsed play time on Discord."
        CafeSwitch {
            label: "Share activity"
            enabled: values.discordId.length >= 17 || checked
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
                visible: page.confirming
                text: "Cancel"
                onClicked: page.confirming = false
            }
            CafeButton {
                text: page.confirming ? "Clear cache" : "Clear…"
                danger: true
                enabled: !page.running && !ShaderCache.custom
                onClicked: {
                    if (!page.confirming) { page.confirming = true; return }
                    page.confirming = false
                    ShaderCache.clear()
                }
            }
        }
    }
}
