#include "preferences.h"
#include <QKeySequence>
#include <QDir>
#include <QFileInfo>
#include <algorithm>
#include <vector>

namespace {
const CafeUiHost *host;

// A setting: where it is kept (group/name), its default and range, the host key it is sent under (none
// when the interface handles it alone), the environment variable a non-default value sets for the
// next start (to env_value, or to the setting's own text when that is null), and whether it is read
// only at start.
struct Entry {
    const char *name, *group;
    QVariant fallback;
    double min = 0, max = 0;
    const char *host_key = nullptr, *env = nullptr, *env_value = nullptr;
    bool at_start = false;
};

const std::vector<Entry> &entries() {
    static const std::vector<Entry> list = [] {
        std::vector<Entry> result = {
            {"gamepad", "display", 0, 0, 2},
            {"arrangement", "display", 0, 0, 2, "arrangement"},
            {"swapScreens", "display", false, 0, 0, "swapScreens"},
            {"gamepadSize", "display", 1.0, 0.4, 1, "gamepadSize"},
            {"scaling", "display", 1, 0, 4, "scaling"},
            {"antialiasing", "display", 0, 0, 1, "antialiasing"},
            {"sharpening", "display", 0.0, 0, 1, "sharpening"},
            {"brightness", "display", 1.0, 0.5, 1.5, "brightness"},
            {"contrast", "display", 1.0, 0.5, 1.5, "contrast"},
            {"saturation", "display", 1.0, 0, 2, "saturation"},
            {"fullscreen", "display", false},

            {"resolutionScale", "graphics", 1.0, 0.5, 4, "graphics.scale"},
            {"anisotropy", "graphics", 1, 1, 16, "graphics.anisotropy"},
            {"vsync", "graphics", false, 0, 0, nullptr, nullptr, nullptr, true},
            {"performanceOverlay", "graphics", false},
            {"overlayFps", "graphics", true},
            {"overlayFrameTime", "graphics", true},
            {"overlayLows", "graphics", false},
            {"overlayGraph", "graphics", true},
            {"overlayGpu", "graphics", false},
            {"overlayDetails", "graphics", true},
            {"overlayCorner", "graphics", 0, 0, 3},
            {"fastCubeMaps", "graphics", false, 0, 0, "graphics.fastCubeMaps"},

            {"volume", "audio", 1.0, 0, 1},
            {"volumeTv", "audio", 1.0, 0, 1, "volume.tv"},
            {"volumeGamepad", "audio", 1.0, 0, 1, "volume.gamepad"},
            {"muteAll", "audio", false},
            {"muteWhileMenu", "audio", false},
            {"muteInBackground", "audio", false},
            {"audioLatency", "audio", 1, 0, 2, "audio.latency"},
            {"resampler", "audio", 0, 0, 1, "audio.resampler"},
            {"routing", "audio", 0, 0, 2, "audio.routing"},
            {"outputDevice", "audio", QString(), 0, 0, nullptr, "RECOMP_AUDIO_OUTPUT", nullptr, true},

            {"deadzone", "controls", 0.1, 0, 0.5, "pad.deadzone"},
            {"trigger", "controls", 0.5, 0.1, 0.9, "pad.trigger"},
            {"faces", "controls", 0, 0, 1, "pad.faces"},
            {"swapSticks", "controls", false, 0, 0, "pad.swapSticks"},
            {"invertLeftY", "controls", false, 0, 0, "pad.invertLeftY"},
            {"invertRightY", "controls", false, 0, 0, "pad.invertRightY"},
            {"motion", "controls", 0, 0, 3, "pad.motion"},
            {"stylus", "controls", true, 0, 0, "stylus"},
            {"adapter", "controls", QString()},
            {"barista", "controls", 0, 0, 2, "barista"},

            {"theme", "appearance", 0, 0, 3},
            {"corners", "appearance", 1, 0, 2},
            {"transparentMenu", "appearance", true},
            {"blur", "appearance", 1.0, 0.3, 1},
            {"pauseWhileMenu", "appearance", true},
            {"showMenuHint", "appearance", true},

            {"discordEnabled", "discord", false},
            {"discordId", "discord", QString()},

            {"consoleAddress", "console", QString()},

            {"syncShaders", "engine", false, 0, 0, nullptr, "RECOMP_LATTE_SYNC_SHADERS", "1", true},
            {"gpuDetile", "engine", true, 0, 0, nullptr, "RECOMP_VK_GPU_DETILE", "0", true},
            {"safeMode", "engine", false, 0, 0, nullptr, "RECOMP_VK_DISABLE_OPTIONAL", "1", true},
            {"fastShaderMath", "graphics", false, 0, 0, nullptr, "RECOMP_LATTE_FAST_MATH", "1", true},
            {"allowFakesigned", "engine", true, 0, 0, nullptr, "RECOMP_ALLOW_FAKESIGNED", "0", true},
            {"network", "engine", true, 0, 0, nullptr, "RECOMP_NETWORK", "0", true},
            {"asyncTrace", "engine", false, 0, 0, nullptr, "RECOMP_TRACE_ASYNC", "1", true},

            {"wireframe", "debug", false, 0, 0, "graphics.wireframe"},
            {"maskDraws", "debug", false, 0, 0, "graphics.maskDraws"},
            {"maskFirst", "debug", 0, 0, 100000, "graphics.maskFirst"},
            {"maskLast", "debug", 0, 0, 100000, "graphics.maskLast"},
        };
        // The keyboard's defaults are the host's (kKeyBindings in display_controls.h).
        const struct { const char *name; int key; } keys[] = {
            {"bind.a", Qt::Key_Z}, {"bind.b", Qt::Key_X}, {"bind.x", Qt::Key_A}, {"bind.y", Qt::Key_S},
            {"bind.up", Qt::Key_Up}, {"bind.down", Qt::Key_Down}, {"bind.left", Qt::Key_Left},
            {"bind.right", Qt::Key_Right}, {"bind.l", Qt::Key_Q}, {"bind.r", Qt::Key_W}, {"bind.zl", 0},
            {"bind.zr", 0}, {"bind.plus", Qt::Key_Return}, {"bind.minus", Qt::Key_Backspace},
            {"bind.home", Qt::Key_H},
        };
        for (const auto &key : keys) result.push_back({key.name, "keyboard", key.key, 0, Qt::Key_unknown, key.name});
        return result;
    }();
    return list;
}

const Entry *find(const QString &name) {
    for (const Entry &entry : entries())
        if (name == entry.name) return &entry;
    return nullptr;
}

QString path(const Entry &entry) { return QString("%1/%2").arg(entry.group, entry.name); }

bool reservedKey(int key) {
    return key == Qt::Key_Escape || key == Qt::Key_F3 || key == Qt::Key_F11;
}

QVariant normalized(const Entry &entry, const QVariant &value) {
    if (QString(entry.group) == "keyboard" && reservedKey(value.toInt())) return 0;
    switch (entry.fallback.typeId()) {
    case QMetaType::Bool: return value.toBool();
    case QMetaType::QString: return value.toString();
    case QMetaType::Int: return std::clamp(value.toInt(), int(entry.min), int(entry.max));
    default: return std::clamp(value.toDouble(), entry.min, entry.max);
    }
}
} // namespace

void Preferences::setHost(const CafeUiHost *value) { host = value; }

Preferences::Preferences(QObject *parent) : QObject(parent), settings("cafe", "cafe") {
    // Sharp scaling became the Nearest filter.
    if (settings.contains("display/sharp")) {
        if (!settings.contains("display/scaling")) settings.setValue("display/scaling", settings.value("display/sharp").toBool() ? 0 : 1);
        settings.remove("display/sharp");
    }
    // The physical GamePad switch became a choice of connection.
    if (const QVariant pad = settings.value("controls/barista"); pad.toString() == "true" || pad.toString() == "false")
        settings.setValue("controls/barista", pad.toBool() ? 1 : 0);
    for (const Entry &entry : entries()) current[entry.name] = normalized(entry, settings.value(path(entry), entry.fallback));
    started = current;
    resend();
}

void Preferences::resend() {
    for (const Entry &entry : entries()) send(entry.name);
}

QVariant Preferences::saved(const QString &name) {
    const Entry *entry = find(name);
    return entry ? normalized(*entry, QSettings("cafe", "cafe").value(path(*entry), entry->fallback)) : QVariant();
}

void Preferences::exportEnvironment(void (*set)(const char *, const char *)) {
    for (const Entry &entry : entries())
        if (entry.env && saved(entry.name) != entry.fallback)
            set(entry.env, entry.env_value ? entry.env_value : saved(entry.name).toString().toUtf8().constData());
}

int Preferences::gamepadStatus() const {
    return host && host->gamepad_status ? host->gamepad_status(host->user) : 0;
}

QVariantList Preferences::adapters() const {
    QVariantList list;
    const QDir net("/sys/class/net");
    for (const QString &name : net.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        if (!QFileInfo::exists(net.filePath(name + "/wireless"))) continue;
        list.push_back(QVariantMap{{"name", name},
                                   {"driver", QFileInfo(net.filePath(name + "/device/driver")).symLinkTarget().section('/', -1)}});
    }
    return list;
}

// CAFE_UI_FAKE_PAIRING=<state 1 to 6> stands in for the host, to look at the pairing panel without a GamePad.
bool Preferences::pair(int seconds) {
    if (qEnvironmentVariableIntValue("CAFE_UI_FAKE_PAIRING")) return seconds > 0;
    return host && host->gamepad_pair && host->gamepad_pair(host->user, seconds);
}

QVariantMap Preferences::pairing() const {
    CafeUiPairing status{};
    if (const int fake = qEnvironmentVariableIntValue("CAFE_UI_FAKE_PAIRING")) {
        status.state = fake;
        status.paired = fake == 3;
        if (fake == 2) { qstrcpy(status.code, "0123"); status.seconds_left = 437; }
        if (fake == 6) qstrcpy(status.message, "hostapd did not start");
    } else if (host && host->gamepad_pairing) {
        host->gamepad_pairing(host->user, &status);
    }
    return {{"state", status.state}, {"code", QString::fromLatin1(status.code)}, {"secondsLeft", status.seconds_left},
            {"paired", status.paired != 0}, {"message", QString::fromUtf8(status.message)}};
}

void Preferences::sendVolume() {
    const bool muted = current["muteAll"].toBool() ||
                       (current["muteWhileMenu"].toBool() && menu_open) ||
                       (current["muteInBackground"].toBool() && !app_active);
    host->setting(host->user, "volume", muted ? 0.0 : current["volume"].toDouble());
}

void Preferences::sendPaused() {
    const bool paused = current["pauseWhileMenu"].toBool() && menu_open;
    host->setting(host->user, "paused", paused ? 1.0 : 0.0);
}

void Preferences::send(const QString &name) {
    if (name == "volume" || name == "muteAll" || name == "muteWhileMenu" || name == "muteInBackground")
        return sendVolume();
    if (name == "pauseWhileMenu") return sendPaused();
    if (name == "gamepad") {
        // In window, hidden, separate window.
        constexpr double placement[] = {1, 0, 2};
        return host->setting(host->user, "gamepad", placement[std::clamp(current[name].toInt(), 0, 2)]);
    }
    if (name == "adapter") {
        if (host->gamepad_adapter) host->gamepad_adapter(host->user, current[name].toString().toUtf8().constData());
        return;
    }
    if (const Entry *entry = find(name); entry && entry->host_key)
        host->setting(host->user, entry->host_key, current[name].toDouble());
}

void Preferences::set(const QString &key, const QVariant &value) {
    const Entry *entry = find(key);
    if (!entry) return;
    const QVariant next = normalized(*entry, value);
    if (next == current[key]) return;
    current[key] = next;
    settings.setValue(path(*entry), next);
    send(key);
    emit changed();
}

void Preferences::reload() {
    settings.sync();
    for (const Entry &entry : entries()) {
        const QVariant next = normalized(entry, settings.value(path(entry), entry.fallback));
        if (current[entry.name] == next) continue;
        current[entry.name] = next;
        send(entry.name);
    }
    emit changed();
}

void Preferences::reset(const QString &group) {
    for (const Entry &entry : entries())
        if (group == entry.group) set(entry.name, entry.fallback);
}

bool Preferences::bind(const QString &button, int key) {
    const QString name = "bind." + button;
    if (!find(name) || reservedKey(key)) return false;
    if (key == Qt::Key_Enter) key = Qt::Key_Return;
    const QVariant previous = current[name];
    if (key) {
        for (const Entry &entry : entries())
            if (QString(entry.group) == "keyboard" && entry.name != name && current[entry.name].toInt() == key)
                set(entry.name, previous);
    }
    set(name, key);
    return true;
}

QString Preferences::keyName(int key) const {
    return key ? QKeySequence(key).toString(QKeySequence::NativeText) : QString("Not set");
}

bool Preferences::restartNeeded() const {
    return std::any_of(entries().begin(), entries().end(), [this](const Entry &entry) {
        return entry.at_start && current[entry.name] != started[entry.name];
    });
}

void Preferences::restart() {
    settings.sync();
    host->restart(host->user);
}

void Preferences::setMenuOpen(bool value) {
    if (value == menu_open) return;
    menu_open = value;
    sendVolume();
    sendPaused();
    emit changed();
}

void Preferences::setAppActive(bool value) {
    if (value == app_active) return;
    app_active = value;
    sendVolume();
    emit changed();
}

void Preferences::setCapturing(bool value) {
    if (value == capture) return;
    capture = value;
    emit changed();
}
