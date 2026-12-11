import QtQuick

Item {
    Column {
        y: Theme.s5
        width: Math.min(parent.width - 2 * Theme.s6, 760)
        x: Math.max(Theme.s6, (parent.width - width) / 2)

        SettingRow {
            title: "Location"
            detail: "~/.local/share/rpxrecomp/nand"
            CafeButton { text: "Show in files" }
        }
        SettingRow {
            title: "Status"
            detail: "Healthy, last verified 4 minutes ago"
            CafeButton { text: "Verify" }
        }
        SettingRow {
            title: "Titles"
            detail: "17 of 28 built from your dump"
            progress: 17 / 28
            CafeButton { text: "Build the rest" }
        }
        SettingRow {
            title: "Saves"
            detail: "Copy every save to a folder you choose"
            CafeButton { text: "Back up" }
        }
        SettingRow {
            title: "Reset"
            detail: "Erase the NAND and start again from your dump"
            CafeButton { text: "Reset…"; danger: true }
        }
    }
}
