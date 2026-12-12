// From the repo root in scripts/shell.sh:
// out=$(mktemp -d)
// "$(pkg-config --variable=libexecdir Qt6Core)/moc" $(pkg-config --cflags-only-I Qt6Qml) ui/preferences.h -o "$out/moc.cpp"
// flags=$(pkg-config --cflags --libs Qt6Gui Qt6Qml vulkan)
// c++ -std=c++20 -Iui tests/preferences_test.cpp ui/preferences.cpp "$out/moc.cpp" $flags -o "$out/test" && "$out/test"
#include "preferences.h"
#include <QTemporaryDir>
#include <cassert>
#include <cstring>

int main() {
    QTemporaryDir config;
    if (!config.isValid() || !qputenv("XDG_CONFIG_HOME", config.path().toUtf8())) return 1;
    double volume = -1;
    CafeUiHost host{};
    host.user = &volume;
    host.setting = [](void *user, const char *name, double value) {
        if (!std::strcmp(name, "volume")) *static_cast<double *>(user) = value;
    };
    Preferences::setHost(&host);
    {
        Preferences prefs;
        assert(volume == 1 && !prefs.integer("muteAll"));
        assert(prefs.integer("transparentMenu") && prefs.integer("showMenuHint"));
        prefs.set("muteAll", true);
        assert(volume == 0);
        prefs.set("volume", 0.5);
        assert(volume == 0);
        prefs.set("muteWhileMenu", true);
        prefs.setMenuOpen(true);
        prefs.setMenuOpen(false);
        assert(volume == 0);
        prefs.set("transparentMenu", false);
        prefs.set("showMenuHint", false);
        assert(!prefs.restartNeeded());
    }

    volume = -1;
    Preferences prefs;
    assert(volume == 0 && prefs.integer("muteAll"));
    assert(!prefs.integer("transparentMenu") && !prefs.integer("showMenuHint"));
    prefs.reset("appearance");
    assert(prefs.integer("transparentMenu") && prefs.integer("showMenuHint"));
    assert(volume == 0);
    prefs.setMenuOpen(true);
    prefs.set("muteAll", false);
    assert(volume == 0);
    prefs.set("muteInBackground", true);
    prefs.setAppActive(false);
    prefs.setMenuOpen(false);
    assert(volume == 0);
    prefs.setAppActive(true);
    assert(volume == 0.5);
    prefs.set("muteAll", true);
    prefs.reset("audio");
    assert(volume == 1 && !prefs.integer("muteAll"));
}
