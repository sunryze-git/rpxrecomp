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
        QSettings saved("cafe", "cafe");
        saved.setValue("keyboard/bind.a", int(Qt::Key_F3));
        saved.setValue("keyboard/bind.b", int(Qt::Key_F11));
    }
    {
        Preferences prefs;
        assert(!prefs.integer("bind.a") && !prefs.integer("bind.b"));
        prefs.reset("keyboard");
        for (int key : {Qt::Key_F3, Qt::Key_F11, Qt::Key_Escape}) {
            assert(!prefs.bind("a", key));
            assert(prefs.integer("bind.a") == Qt::Key_Z);
        }
        assert(prefs.bind("a", Qt::Key_X));
        assert(prefs.integer("bind.a") == Qt::Key_X && prefs.integer("bind.b") == Qt::Key_Z);
        assert(!prefs.integer("discordEnabled") && prefs.values()["discordId"].toString().isEmpty());
        prefs.set("discordId", "1234567890123456789");
        prefs.set("discordEnabled", true);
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
    assert(prefs.integer("discordEnabled") && prefs.values()["discordId"].toString() == "1234567890123456789");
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

    // Engine settings reach the next start through the environment.
    static QByteArray scale;
    const auto capture = [](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_LATTE_RENDER_SCALE")) scale = value;
    };
    Preferences::exportEnvironment(capture);
    assert(scale.isEmpty());
    prefs.set("renderScale", 0.5);
    assert(prefs.restartNeeded());
    Preferences::exportEnvironment(capture);
    assert(scale == "0.5");
}
