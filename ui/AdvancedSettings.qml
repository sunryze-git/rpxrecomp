import QtQuick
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
        text: "These apply the next time Cafe starts. Leave them as they are unless a title draws wrongly or crashes."
        color: Theme.muted
        font.pixelSize: Theme.tBody
        wrapMode: Text.WordWrap
    }

    SettingGroup { text: "Rendering"; topPadding: Theme.s3 }
    SettingRow {
        title: "Compatibility mode"
        detail: "Skip the GPU's optional Vulkan features. Try it if a title crashes or draws wrongly."
        CafeSwitch {
            label: "Compatibility mode"
            checked: values.safeMode
            onToggled: Preferences.set("safeMode", checked)
        }
    }
    SettingRow {
        title: "Wait for shaders"
        detail: "Hold each draw until its shader is built. Nothing is missing meanwhile, but new effects stutter."
        CafeSwitch {
            label: "Wait for shaders"
            checked: values.syncShaders
            onToggled: Preferences.set("syncShaders", checked)
        }
    }
    SettingRow {
        title: "GPU texture decoding"
        detail: "Untile large textures on the GPU. Off does it on the CPU."
        CafeSwitch {
            label: "GPU texture decoding"
            checked: values.gpuDetile
            onToggled: Preferences.set("gpuDetile", checked)
        }
    }
    SettingRow {
        visible: Preferences.restartNeeded
        title: "Restart to apply"
        detail: page.running ? "Stop the running title first" : "Cafe starts over at the library"
        CafeButton {
            text: "Restart now"
            primary: true
            enabled: !page.running
            onClicked: Preferences.restart()
        }
    }
    ResetRow { group: "engine" }

    SettingGroup { text: "Shader cache" }
    SettingRow {
        title: "Compiled shaders"
        detail: ShaderCache.custom ? "Kept in the folder RECOMP_LATTE_CACHE_DIR names"
              : page.confirming ? "Titles rebuild their shaders the next time they run, which stutters at first."
              : ShaderCache.size
        Row {
            spacing: Theme.s2
            CafeButton {
                visible: page.confirming
                text: "Cancel"
                onClicked: page.confirming = false
            }
            CafeButton {
                text: page.confirming ? "Clear" : "Clear…"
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
