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
        text: "Rendering changes take effect when you restart Cafe. Keep the defaults unless you see graphics issues or crashes."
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
    SettingRow {
        visible: Preferences.restartNeeded
        title: "Restart to apply"
        detail: page.running ? "Stop the current title before restarting" : "Cafe will reopen in the library"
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
