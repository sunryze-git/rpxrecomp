#include "controllers.h"
#include "display_controls.h"
#include "latinkey.h"
#include "preferences.h"
#include <QMap>
#include <QTemporaryDir>
#include <algorithm>
#include <cassert>
#include <cstring>

int main() {
    QTemporaryDir config;
    if (!config.isValid() || !qputenv("XDG_CONFIG_HOME", config.path().toUtf8())) return 1;
    struct State {
        double volume = -1, paused = -1, scaling = -1, latency = -1, resampler = -1, routing = -1, saturation = -1;
        int restarts = 0;
        QString restoring;
    } state;
    CafeUiHost host{};
    host.user = &state;
    host.setting = [](void *user, const char *name, double value) {
        auto &s = *static_cast<State *>(user);
        if (!std::strcmp(name, "volume")) s.volume = value;
        else if (!std::strcmp(name, "paused")) s.paused = value;
        else if (!std::strcmp(name, "scaling")) s.scaling = value;
        else if (!std::strcmp(name, "audio.latency")) s.latency = value;
        else if (!std::strcmp(name, "audio.resampler")) s.resampler = value;
        else if (!std::strcmp(name, "audio.routing")) s.routing = value;
        else if (!std::strcmp(name, "saturation")) s.saturation = value;
    };
    // A restart that works never returns, so this stub stands for one that failed. It records the
    // request the next start would have read.
    host.restart = [](void *user) {
        auto &s = *static_cast<State *>(user);
        ++s.restarts;
        QSettings saved("cafe", "cafe");
        s.restoring = saved.value("restore/tab").toString() + "|" + saved.value("restore/title").toString();
    };
    Preferences::setHost(&host);
    // A new user starts with Light and blue, and still has them after the first save.
    for (int start = 0; start < 2; ++start) {
        Preferences prefs;
        assert(prefs.integer("mode") == 0 && prefs.values()["accent"].toString() == "#316ee8");
        prefs.set("volume", 0.25);
    }
    // The themes were all dark. Each becomes Dark with its color, once, and the other settings stay. The default
    // theme was never saved.
    const char *accents[] = {"#5bb4e0", "#e2b04a", "#7ccf8e", "#b9a2f2", "#7fb4d8"};
    for (int theme = 0; theme <= 5; ++theme) {
        {
            QSettings saved("cafe", "cafe");
            saved.clear();
            saved.setValue("audio/volume", 0.25);
            saved.setValue("appearance/corners", 2);
            saved.setValue("appearance/blur", true);
            saved.setValue("appearance/transparentMenu", false);
            if (theme < 5) saved.setValue("appearance/theme", theme);
        }
        {
            Preferences prefs;
            assert(prefs.integer("mode") == 1 && prefs.values()["accent"].toString() == accents[std::min(theme, 4)]);
            assert(prefs.values()["volume"].toDouble() == 0.25 && prefs.integer("corners") == 2);
            prefs.set("mode", 0);
            prefs.set("accent", "#168663");
        }
        Preferences prefs;
        assert(prefs.integer("mode") == 0 && prefs.values()["accent"].toString() == "#168663");
        for (const char *gone : {"theme", "transparentMenu", "blur"})
            assert(!QSettings("cafe", "cafe").contains(QString("appearance/") + gone));
    }
    {
        QSettings saved("cafe", "cafe");
        saved.setValue("appearance/accent", "nonsense");
    }
    {
        Preferences prefs;
        assert(prefs.values()["accent"].toString() == "#316ee8");
    }
    QSettings("cafe", "cafe").clear();
    {
        QSettings saved("cafe", "cafe");
        saved.setValue("keyboard/bind.a", int(Qt::Key_F3));
        saved.setValue("keyboard/bind.b", int(Qt::Key_F11));
        saved.setValue("display/sharp", true);
    }
    {
        Preferences prefs;
        // Sharp scaling from before the filter choice is Nearest; the default is Bilinear.
        assert(prefs.integer("scaling") == 0 && state.scaling == 0);
        assert(!QSettings("cafe", "cafe").contains("display/sharp"));
        prefs.reset("display");
        assert(prefs.integer("scaling") == 1 && state.scaling == 1);
        prefs.set("scaling", 9);
        assert(prefs.integer("scaling") == 4 && state.scaling == 4);
        // The picture effects start neutral and reach the host.
        assert(!prefs.integer("antialiasing") && prefs.values()["sharpening"].toDouble() == 0);
        assert(prefs.values()["brightness"].toDouble() == 1 && prefs.values()["contrast"].toDouble() == 1);
        assert(state.saturation == 1);
        prefs.set("saturation", 3);
        assert(state.saturation == 2);
        assert(prefs.integer("motion") == 0);
        prefs.set("motion", 2);
        assert(!prefs.integer("bind.a") && !prefs.integer("bind.b"));
        prefs.reset("keyboard");
        for (int key : {Qt::Key_F3, Qt::Key_F11, Qt::Key_Escape}) {
            assert(!prefs.bind("a", key));
            assert(prefs.integer("bind.a") == Qt::Key_Z);
        }
        assert(prefs.bind("a", Qt::Key_X));
        assert(prefs.integer("bind.a") == Qt::Key_X && prefs.integer("bind.b") == Qt::Key_Z);
        assert(!prefs.integer("discordEnabled"));
        prefs.set("discordEnabled", true);
        assert(state.volume == 1 && !prefs.integer("muteAll"));
        assert(prefs.integer("showMenuHint") && prefs.integer("pauseWhileMenu"));
        assert(state.paused == 0);
        prefs.set("muteAll", true);
        assert(state.volume == 0);
        prefs.set("volume", 0.5);
        assert(state.volume == 0);
        prefs.set("muteWhileMenu", true);
        prefs.setMenuOpen(true);
        assert(state.paused == 1);
        prefs.set("pauseWhileMenu", false);
        assert(state.paused == 0);
        prefs.setMenuOpen(false);
        assert(state.volume == 0 && state.paused == 0);
        prefs.set("showMenuHint", false);
        assert(!prefs.restartNeeded());
        // Hints follow the last input: a controller's key, then the keyboard or mouse again.
        int notified = 0;
        QObject::connect(&prefs, &Preferences::changed, [&notified] { ++notified; });
        assert(!prefs.controllerInput());
        prefs.notePointer(true);
        assert(prefs.pointerInput());
        prefs.notePointer(false);
        assert(!prefs.pointerInput());
        prefs.noteInput(true);
        prefs.noteInput(true);
        assert(prefs.controllerInput() && notified == 1);
        prefs.noteInput(false);
        assert(!prefs.controllerInput() && notified == 2 && !prefs.restartNeeded());
        // Only what is a color becomes the accent, and neither choice waits for a restart.
        prefs.set("accent", "#C83E76");
        assert(prefs.values()["accent"].toString() == "#c83e76");
        for (const char *wrong : {"", "#12345", "#12345g", "blue", "#123456789"}) prefs.set("accent", wrong);
        assert(prefs.values()["accent"].toString() == "#c83e76");
        prefs.set("mode", 0);
        assert(prefs.integer("mode") == 0 && prefs.values()["accent"].toString() == "#c83e76");
        prefs.set("mode", 9);
        assert(prefs.integer("mode") == 1 && !prefs.restartNeeded());
    }

    // A restart keeps the place for the next start only.
    {
        Preferences prefs;
        assert(prefs.restored().isEmpty());
        prefs.setPlace(2, "0005000010101234");
        prefs.restart();
        assert(state.restarts == 1 && state.restoring == "2|0005000010101234");
        // The restart failed, so the request is gone and a later start restores nothing.
        assert(QSettings("cafe", "cafe").childGroups().indexOf("restore") < 0);
        prefs.setPlace(1, "");
        prefs.restart();
        assert(state.restarts == 2 && state.restoring == "1|");
    }
    {
        QSettings saved("cafe", "cafe");
        saved.setValue("restore/tab", 2);
        saved.setValue("restore/title", "0005000010101234");
    }
    {
        Preferences prefs;
        const QVariantMap restored = prefs.restored();
        assert(restored["tab"].typeId() == QMetaType::Int && restored["tab"].toInt() == 2);
        assert(restored["title"].toString() == "0005000010101234");
        assert(QSettings("cafe", "cafe").childGroups().indexOf("restore") < 0);
    }
    {
        Preferences prefs;
        assert(prefs.restored().isEmpty());
    }

    state = {};
    Preferences prefs;
    assert(prefs.integer("motion") == 2);
    // The controllers without settings of their own keep what older versions saved for all of them.
    prefs.set("deadzone", 0.25);
    prefs.reset("controls");
    assert(prefs.integer("motion") == 0);
    assert(prefs.values()["deadzone"].toDouble() == 0.25 && Preferences::initial("deadzone").toDouble() == 0.1);
    // The interface and the host name the GamePad's buttons alike.
    for (size_t i = 0; i < Controllers::outputs.size(); ++i)
        assert(!std::strcmp(Controllers::outputs[i], display::pad::kOutputs[i].id));
    assert(prefs.integer("discordEnabled"));
    assert(state.volume == 0 && prefs.integer("muteAll"));
    assert(!prefs.integer("showMenuHint") && !prefs.integer("pauseWhileMenu"));
    assert(state.paused == 0);
    prefs.reset("appearance");
    assert(prefs.integer("showMenuHint") && prefs.integer("pauseWhileMenu"));
    assert(state.volume == 0 && state.paused == 0);
    prefs.setMenuOpen(true);
    assert(state.paused == 1);
    prefs.set("muteAll", false);
    assert(state.volume == 0);
    prefs.set("muteInBackground", true);
    prefs.setAppActive(false);
    prefs.setMenuOpen(false);
    assert(state.volume == 0 && state.paused == 0);
    prefs.setAppActive(true);
    assert(state.volume == 0.5);
    prefs.set("muteAll", true);
    prefs.reset("audio");
    assert(state.volume == 1 && !prefs.integer("muteAll"));

    // Output: the host hears each choice live and keeps it in range; the device waits for a restart
    // and reaches the next start as the variable RECOMP_AUDIO_OUTPUT.
    assert(state.latency == 1 && state.resampler == 0 && state.routing == 0);
    assert(prefs.values()["outputDevice"].toString().isEmpty());
    prefs.set("audioLatency", 0);
    prefs.set("resampler", 2);
    prefs.set("routing", 2);
    assert(state.latency == 0 && state.resampler == 2 && state.routing == 2);
    prefs.set("audioLatency", 7);
    prefs.set("resampler", 9);
    prefs.set("routing", 5);
    assert(state.latency == 2 && state.resampler == 2 && state.routing == 2);
    prefs.set("resampler", -3);
    assert(state.resampler == 0);
    assert(!prefs.restartNeeded());
    prefs.set("outputDevice", "Headphones");
    assert(prefs.restartNeeded() && Preferences::saved("outputDevice").toString() == "Headphones");
    static QByteArray device;
    Preferences::exportEnvironment([](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_AUDIO_OUTPUT")) device = value;
    });
    assert(device == "Headphones");
    prefs.reset("audio");
    assert(state.latency == 1 && state.resampler == 0 && state.routing == 0 && !prefs.restartNeeded());
    device.clear();
    Preferences::exportEnvironment(
        [](const char *name, const char *) { assert(std::strcmp(name, "RECOMP_AUDIO_OUTPUT")); });

    // Graphics: the scale goes to the host and stays in range; vsync waits for a restart.
    double scale = 0;
    host.user = &scale;
    host.setting = [](void *user, const char *name, double value) {
        if (!std::strcmp(name, "graphics.scale")) *static_cast<double *>(user) = value;
    };
    assert(prefs.values()["resolutionScale"].toDouble() == 1 && !prefs.integer("vsync") &&
           !prefs.integer("performanceOverlay"));
    prefs.set("resolutionScale", 8);
    assert(scale == 4 && prefs.values()["resolutionScale"].toDouble() == 4);
    static double anisotropy = 0, renderer_mode = -1;
    host.setting = [](void *user, const char *name, double value) {
        if (!std::strcmp(name, "graphics.scale")) *static_cast<double *>(user) = value;
        else if (!std::strcmp(name, "graphics.anisotropy")) anisotropy = value;
        else if (!std::strcmp(name, "graphics.rendererMode")) renderer_mode = value;
    };
    // Performance is the default; Accurate applies live in both directions without needing a restart.
    assert(prefs.integer("rendererMode") == 1);
    prefs.set("rendererMode", 0);
    assert(renderer_mode == 0 && prefs.integer("rendererMode") == 0 && !prefs.restartNeeded());
    prefs.set("rendererMode", 1);
    assert(renderer_mode == 1 && prefs.integer("rendererMode") == 1 && !prefs.restartNeeded());
    prefs.set("rendererMode", 0);
    prefs.reset("graphics");
    assert(renderer_mode == 1 && prefs.integer("rendererMode") == 1 && !prefs.restartNeeded());
    assert(prefs.integer("anisotropy") == 1);
    prefs.set("anisotropy", 32);
    assert(anisotropy == 16 && prefs.integer("anisotropy") == 16);
    // The overlay shows what it always has until the user picks otherwise.
    for (const char *shown : {"overlayFps", "overlayFrameTime", "overlayGraph", "overlayDetails"})
        assert(prefs.integer(shown));
    for (const char *hidden : {"overlayLows", "overlayGpu", "overlayCorner"}) assert(!prefs.integer(hidden));
    prefs.set("overlayCorner", 9);
    assert(prefs.integer("overlayCorner") == 3);
    prefs.set("overlayCorner", -2);
    assert(prefs.integer("overlayCorner") == 0);
    prefs.set("overlayLows", true);
    prefs.set("overlayFps", false);
    prefs.set("overlayCorner", 2);
    assert(prefs.integer("overlayLows") && !prefs.integer("overlayFps") && prefs.integer("overlayCorner") == 2);
    prefs.set("performanceOverlay", true);
    assert(!prefs.restartNeeded());
    prefs.set("vsync", true);
    assert(prefs.restartNeeded() && Preferences::saved("vsync").toBool());
    prefs.reset("graphics");
    assert(scale == 1 && anisotropy == 1 && !prefs.integer("performanceOverlay") && !prefs.restartNeeded());
    assert(prefs.integer("overlayFps") && !prefs.integer("overlayLows") && !prefs.integer("overlayCorner"));
    assert(!Preferences::saved("vsync").toBool() && !Preferences::saved("missing").isValid());

    // The debug views are off at first, go to the host at once and need no restart.
    static double debug[4];
    host.setting = [](void *, const char *name, double value) {
        const char *keys[] = {"graphics.wireframe", "graphics.maskDraws", "graphics.maskFirst", "graphics.maskLast"};
        for (unsigned i = 0; i < 4; ++i)
            if (!std::strcmp(name, keys[i])) debug[i] = value;
    };
    assert(!prefs.integer("wireframe") && !prefs.integer("maskDraws") && !prefs.integer("maskFirst") &&
           !prefs.integer("maskLast"));
    prefs.set("wireframe", true);
    prefs.set("maskDraws", true);
    prefs.set("maskFirst", 12);
    prefs.set("maskLast", 1000000);
    assert(debug[0] == 1 && debug[1] == 1 && debug[2] == 12 && debug[3] == 100000 && !prefs.restartNeeded());
    prefs.reset("debug");
    assert(!debug[0] && !debug[1] && !debug[2] && !debug[3] && !prefs.integer("wireframe"));

    assert(!prefs.integer("asyncTrace"));
    prefs.set("asyncTrace", true);
    assert(prefs.restartNeeded() && Preferences::saved("asyncTrace").toBool());
    static bool trace = false;
    Preferences::exportEnvironment([](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_TRACE_ASYNC")) trace = !std::strcmp(value, "1");
    });
    assert(trace);
    // Games are offline until the user turns the network on, which the host then hears about.
    assert(!prefs.integer("network"));
    static bool online = false;
    const auto network = [](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_NETWORK")) online = !std::strcmp(value, "1");
    };
    Preferences::exportEnvironment(network);
    assert(!online);
    prefs.set("network", true);
    Preferences::exportEnvironment(network);
    assert(online);
    qunsetenv("RECOMP_ISOLATION");
    // Only the user turns isolation off, and restoring other settings leaves the choice alone.
    static bool isolated = true;
    const auto isolation = [](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_ISOLATION")) isolated = std::strcmp(value, "0");
    };
    Preferences::exportEnvironment(isolation);
    assert(isolated && Preferences::isolates());
    prefs.set("isolation", false);
    prefs.reset("engine");
    Preferences::exportEnvironment(isolation);
    assert(!isolated && !Preferences::isolates());
    // A variable that was set by hand before Cafe started wins.
    qputenv("RECOMP_ISOLATION", "1");
    Preferences::exportEnvironment(isolation);
    assert(Preferences::isolates());
    qunsetenv("RECOMP_ISOLATION");
    prefs.set("isolation", true);
    // Restoring the rendering defaults changes nothing else that is saved with them.
    prefs.set("safeMode", true);
    prefs.reset("engine");
    assert(!Preferences::saved("safeMode").toBool() && Preferences::saved("network").toBool() &&
           Preferences::saved("asyncTrace").toBool());
    prefs.set("network", false);
    prefs.set("asyncTrace", false);
    assert(!prefs.restartNeeded());

    assert(!prefs.integer("fastShaderMath"));
    prefs.set("fastShaderMath", true);
    assert(prefs.restartNeeded());
    static bool fast = false;
    Preferences::exportEnvironment([](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_LATTE_FAST_MATH")) fast = !std::strcmp(value, "1");
    });
    assert(fast);
    prefs.reset("graphics");
    assert(!prefs.integer("fastShaderMath") && !prefs.restartNeeded());

    assert(!prefs.integer("exactMultiplyAdd"));
    prefs.set("exactMultiplyAdd", true);
    assert(prefs.restartNeeded());
    static bool exact = false;
    Preferences::exportEnvironment([](const char *name, const char *value) {
        if (!std::strcmp(name, "RECOMP_LATTE_EXACT_MULADD")) exact = !std::strcmp(value, "1");
    });
    assert(exact);
    prefs.reset("graphics");
    assert(!prefs.integer("exactMultiplyAdd") && !prefs.restartNeeded());

    Preferences::exportEnvironment([](const char *name, const char *) {
        assert(std::strcmp(name, "RECOMP_TRACE_ASYNC"));
        assert(std::strcmp(name, "RECOMP_LATTE_FAST_MATH"));
        assert(std::strcmp(name, "RECOMP_LATTE_EXACT_MULADD"));
    });

    // A library launch selects its own shader settings and output device.
    // The Vulkan device and guest thread restrictions last for the entire run.
    host.launch = [](void *, uint64_t) {};
    for (const char *name : {"fastShaderMath", "exactMultiplyAdd"}) prefs.set(name, true);
    prefs.set("outputDevice", "Headphones");
    assert(Preferences::outputDevice() == "Headphones");
    assert(!prefs.restartNeeded());
    for (const char *name : {"vsync", "safeMode", "isolation", "network", "asyncTrace", "gpuDetile", "syncShaders"}) {
        const bool saved = prefs.integer(name);
        prefs.set(name, !saved);
        assert(prefs.restartNeeded());
        prefs.set(name, saved);
        assert(!prefs.restartNeeded());
    }

    // Shader preparation ignores Cafe's own exports and keeps explicit overrides.
    prefs.set("asyncTrace", true);
    const auto set = [](const char *name, const char *value) {
        if (!qEnvironmentVariableIsSet(name)) qputenv(name, value);
    };
    for (const char *name : {"RECOMP_TRACE_ASYNC", "RECOMP_LATTE_FAST_MATH", "RECOMP_LATTE_EXACT_MULADD"})
        qunsetenv(name);
    qputenv("RECOMP_AUDIO_OUTPUT", "By hand");
    Preferences::exportEnvironment(set);
    assert(qgetenv("RECOMP_LATTE_FAST_MATH") == "1" && qgetenv("RECOMP_AUDIO_OUTPUT") == "By hand");
    const auto game = Preferences::gameEnvironment();
    for (const char *name : {"RECOMP_TRACE_ASYNC", "RECOMP_LATTE_FAST_MATH", "RECOMP_LATTE_EXACT_MULADD"})
        assert(!game.contains(name));
    assert(game.value("RECOMP_AUDIO_OUTPUT") == "By hand" && Preferences::outputDevice() == "By hand");
    for (const char *name :
         {"RECOMP_TRACE_ASYNC", "RECOMP_LATTE_FAST_MATH", "RECOMP_LATTE_EXACT_MULADD", "RECOMP_AUDIO_OUTPUT"})
        qunsetenv(name);
    for (const char *group : {"graphics", "audio"}) prefs.reset(group);
    prefs.set("asyncTrace", false);
    assert(!prefs.restartNeeded());
    host.launch = nullptr;

    assert(prefs.values()["dumpPath"].toString().isEmpty() && prefs.values()["firmwarePath"].toString().isEmpty());
    prefs.set("dumpPath", "/tmp/wiiu-dump");
    prefs.set("firmwarePath", "/tmp/fw-body.bin");
    assert(Preferences::saved("dumpPath").toString() == "/tmp/wiiu-dump");
    assert(Preferences::saved("firmwarePath").toString() == "/tmp/fw-body.bin");
    assert(!prefs.restartNeeded());

    // ZL and ZR have keys, but not one that a binding saved before they had holds.
    for (const bool taken : {false, true}) {
        QSettings("cafe", "cafe").clear();
        if (taken) QSettings("cafe", "cafe").setValue("keyboard/bind.a", int(Qt::Key_E));
        for (int start = 0; start < 2; ++start) {
            Preferences prefs;
            assert(prefs.integer("bind.a") == (taken ? Qt::Key_E : Qt::Key_Z));
            assert(prefs.integer("bind.zl") == (taken ? 0 : Qt::Key_E) && prefs.integer("bind.zr") == Qt::Key_R);
        }
    }
    {
        // No two buttons start with the same key.
        Preferences prefs;
        prefs.reset("keyboard");
        QList<int> keys;
        const QVariantMap values = prefs.values();
        for (auto it = values.begin(); it != values.end(); ++it)
            if (it.key().startsWith("bind.")) {
                assert(it->toInt() && !keys.contains(it->toInt()));
                keys << it->toInt();
            }
        assert(keys.size() == 15);
        // Letters of other alphabets bind as the key they are on. A Latin one stays, wherever it is.
        const auto binds = [&](int key, quint32 scan, int expected) {
            return prefs.bind("a", key, scan + kScanOffset) && prefs.integer("bind.a") == expected;
        };
        assert(binds(0x0424, 30, Qt::Key_A)); // Russian
        assert(binds(';', 16, Qt::Key_Q));    // Greek
        assert(binds(';', 39, Qt::Key_Semicolon));
        assert(binds(Qt::Key_Y, 44, Qt::Key_Y)); // German
        assert(binds(Qt::Key_Udiaeresis, 26, Qt::Key_Udiaeresis));
        assert(binds(Qt::Key_Left, 105, Qt::Key_Left));
        prefs.reset("keyboard");
    }
    {
        // Older versions saved a letter of another alphabet as it is, here the Russian one on E. It keeps its
        // button, also now that ZL has E.
        constexpr int kRussian = 0x0423;
        constexpr quint32 kScanE = 18 + kScanOffset;
        QSettings("cafe", "cafe").clear();
        QSettings("cafe", "cafe").setValue("keyboard/bind.a", kRussian);
        static display::KeyBindings bindings;
        host.setting = [](void *, const char *name, double value) {
            if (QByteArrayView(name).startsWith("bind.")) bindings.set(name + 5, int(value));
        };
        Preferences prefs;
        const int latin = latinKey(kRussian, kScanE);
        assert(latin == Qt::Key_E && bindings.buttons(kRussian, latin) == display::pad::kA);
        assert(bindings.buttons(Qt::Key_E, Qt::Key_E) == display::pad::kZL); // with a Latin layout
        // Another button can take it over, and no key is left on two buttons.
        assert(prefs.bind("b", kRussian, kScanE));
        assert(bindings.buttons(kRussian, latin) == display::pad::kB && prefs.integer("bind.a") == Qt::Key_X);
        assert(prefs.integer("bind.zl") == Qt::Key_E);
    }
    {
        // A game's own values. Without any, the host and the environment get the shared ones.
        QSettings("cafe", "cafe").clear();
        const QString game = "0005000010101d00", other = "0005000010101e00";
        static QMap<QString, double> sent;
        host.setting = [](void *, const char *name, double value) { sent[name] = value; };
        Preferences::exportEnvironment([](const char *, const char *) {});
        {
            Preferences prefs;
            const auto before = sent;
            prefs.setStartedTitle(game);
            prefs.setRunningTitle(game);
            assert(sent == before && prefs.games().isEmpty() && prefs.runningOwn().isEmpty());
            assert(!QSettings("cafe", "cafe").childGroups().contains("games"));
            // What applies at once follows the running title, also when that changes by itself.
            prefs.setFor(game, "rendererMode", 0);
            prefs.setFor(game.toUpper(), "resolutionScale", 9);
            prefs.setFor(game, "gamepad", 2);
            prefs.setFor(other, "motion", 3);
            assert(sent["graphics.rendererMode"] == 0 && sent["graphics.scale"] == 4 && sent["gamepad"] == 2 &&
                   sent["pad.motion"] == 0);
            prefs.setRunningTitle(other);
            assert(sent["graphics.rendererMode"] == 1 && sent["graphics.scale"] == 1 && sent["gamepad"] == 1 &&
                   sent["pad.motion"] == 3);
            prefs.setRunningTitle({});
            assert(sent == before);
            // Changing the shared value does not reach a game with its own, also after a new runtime asks for all.
            prefs.setRunningTitle(game);
            prefs.set("rendererMode", 0);
            prefs.set("rendererMode", 1);
            prefs.resend();
            assert(sent["graphics.rendererMode"] == 0 && prefs.integer("rendererMode") == 1);
            // Closing the GamePad's window hides it for this game only.
            prefs.setEffective("gamepad", 1);
            assert(sent["gamepad"] == 0 && prefs.integer("gamepad") == 0 && prefs.effective("gamepad") == 1);
            prefs.setRunningTitle(other);
            prefs.setEffective("gamepad", 2);
            assert(prefs.integer("gamepad") == 2 && !prefs.games()[other].toMap().contains("gamepad"));
            // Launch overrides never mutate the environment or leak to the next game.
            prefs.set("safeMode", true);
            prefs.setFor(game, "safeMode", false);
            assert(!prefs.games()[game].toMap().contains("safeMode"));
            assert(!Preferences::shaderEnvironment(game));
            prefs.set("safeMode", false);
            prefs.setFor(game, "exactMultiplyAdd", true);
            Preferences::applyGameSettings(game.toUpper());
            assert(sent["graphics.exactMultiplyAdd"] == 1 && sent["graphics.fastShaderMath"] == 0);
            assert(!qEnvironmentVariableIsSet("RECOMP_LATTE_EXACT_MULADD"));
            Preferences::applyGameSettings(other);
            assert(sent["graphics.exactMultiplyAdd"] == 0);
            qputenv("RECOMP_LATTE_EXACT_MULADD", "0");
            Preferences::applyGameSettings(game);
            assert(sent["graphics.exactMultiplyAdd"] == 0);
            qunsetenv("RECOMP_LATTE_EXACT_MULADD");
            Preferences::applyGameSettings(game);
            Preferences::applyGameSettings({});
            assert(sent["graphics.exactMultiplyAdd"] == 0);
            prefs.set("network", true);
            const auto shaders = Preferences::shaderEnvironment(game.toUpper());
            assert(shaders && shaders->value("RECOMP_LATTE_EXACT_MULADD") == "1" &&
                   !shaders->contains("RECOMP_VK_DISABLE_OPTIONAL"));
            assert(shaders->value("RECOMP_NETWORK") == "0");
            prefs.set("network", false);
            prefs.set("prepareShaders", false);
            assert(!Preferences::shaderEnvironment(game));
            prefs.set("prepareShaders", true);
            // A bug report has what was sent, also once the title has ended or while another's ID is not known yet.
            prefs.setRunningTitle(game);
            prefs.setRunningTitle({});
            const int mode = prefs.lastSent()["rendererMode"].toInt();
            prefs.set("rendererMode", 1 - mode);
            prefs.set("resolutionScale", 2);
            assert(prefs.lastSent()["rendererMode"] == mode && prefs.lastSent()["resolutionScale"] == 4);
            prefs.set("rendererMode", 1);
            prefs.set("resolutionScale", 1);
            prefs.setRunningTitle(other);
            assert(prefs.lastSent()["rendererMode"] == 1 && prefs.lastSent()["resolutionScale"] == 1 &&
                   prefs.lastSent()["motion"] == 3);
            assert(prefs.runningOwn() == QVariantMap({{"exactMultiplyAdd", true}, {"motion", 3}}));
            // Only what a game can have, and only for a game.
            prefs.setFor(game, "volume", 0.1);
            prefs.setFor("../audio", "motion", 1);
            prefs.setFor({}, "motion", 1);
            assert(!prefs.games()[game].toMap().contains("volume") && prefs.games().size() == 2);
        }
        {
            Preferences prefs;
            const QVariantMap kept{
                {"rendererMode", 0}, {"resolutionScale", 4.0}, {"gamepad", 1}, {"exactMultiplyAdd", true}};
            assert(prefs.games()[game].toMap() == kept && prefs.games()[other].toMap() == QVariantMap({{"motion", 3}}));
            prefs.setRunningTitle(game);
            // Shared again, one at a time and then all. Restoring shared defaults leaves a game's alone.
            prefs.set("resolutionScale", 2);
            prefs.reset("graphics");
            assert(prefs.values()["resolutionScale"] == 1 && sent["graphics.scale"] == 4 &&
                   sent["graphics.rendererMode"] == 0);
            prefs.shareFor(game, "rendererMode");
            assert(sent["graphics.rendererMode"] == 1 && sent["graphics.scale"] == 4);
            prefs.shareFor(game);
            assert(sent["graphics.scale"] == 1 && prefs.games().keys() == QStringList(other));
        }
        assert(QSettings("cafe", "cafe").allKeys().filter("games/") == QStringList("games/" + other + "/motion"));
    }
}
