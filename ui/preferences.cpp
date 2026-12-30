#include "preferences.h"
#include "latinkey.h"
#include <QFontMetricsF>
#include <QKeySequence>
#include <QRegularExpression>
#include <algorithm>
#include <vector>

namespace {
const CafeUiHost *host;
bool restrict_guest_threads = true;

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

            {"rendererMode", "graphics", 1, 0, 1, "graphics.rendererMode"},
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

            {"volume", "audio", 1.0, 0, 1},
            {"volumeTv", "audio", 1.0, 0, 1, "volume.tv"},
            {"volumeGamepad", "audio", 1.0, 0, 1, "volume.gamepad"},
            {"muteAll", "audio", false},
            {"muteWhileMenu", "audio", false},
            {"muteInBackground", "audio", false},
            {"audioLatency", "audio", 1, 0, 2, "audio.latency"},
            {"resampler", "audio", 0, 0, 2, "audio.resampler"},
            {"routing", "audio", 0, 0, 2, "audio.routing"},
            {"outputDevice", "audio", QString(), 0, 0, nullptr, "RECOMP_AUDIO_OUTPUT", nullptr, true},

            // Up to motion, these stand in for what a controller has no setting of its own for (controllers.h).
            {"deadzone", "controls", 0.1, 0, 0.5, "pad.deadzone"},
            {"trigger", "controls", 0.5, 0.1, 0.9, "pad.trigger"},
            {"faces", "controls", 0, 0, 1, "pad.faces"},
            {"swapSticks", "controls", false, 0, 0, "pad.swapSticks"},
            {"invertLeftY", "controls", false, 0, 0, "pad.invertLeftY"},
            {"invertRightY", "controls", false, 0, 0, "pad.invertRightY"},
            {"motion", "controls", 0, 0, 3, "pad.motion"},
            {"stylus", "controls", true, 0, 0, "stylus"},

            {"mode", "appearance", 0, 0, 1},
            {"accent", "appearance", QString("#316ee8")},
            {"corners", "appearance", 1, 0, 2},
            {"libraryList", "appearance", false},
            {"pauseWhileMenu", "appearance", true},
            {"showMenuHint", "appearance", true},

            {"discordEnabled", "discord", false},

            {"consoleAddress", "console", QString()},
            {"dumpPath", "console", QString()},
            {"firmwarePath", "console", QString()},

            {"syncShaders", "engine", false, 0, 0, nullptr, "RECOMP_LATTE_SYNC_SHADERS", "1", true},
            {"prepareShaders", "engine", true},
            {"gpuDetile", "engine", true, 0, 0, nullptr, "RECOMP_VK_GPU_DETILE", "0", true},
            {"safeMode", "engine", false, 0, 0, nullptr, "RECOMP_VK_DISABLE_OPTIONAL", "1", true},
            {"fastShaderMath", "graphics", false, 0, 0, nullptr, "RECOMP_LATTE_FAST_MATH", "1", true},
            {"exactMultiplyAdd", "graphics", false, 0, 0, nullptr, "RECOMP_LATTE_EXACT_MULADD", "1", true},
            {"network", "engine", false, 0, 0, nullptr, "RECOMP_NETWORK", "1", true},
            {"isolation", "engine", true, 0, 0, nullptr, "RECOMP_ISOLATION", "0", true},
            {"asyncTrace", "engine", false, 0, 0, nullptr, "RECOMP_TRACE_ASYNC", "1", true},

            {"wireframe", "debug", false, 0, 0, "graphics.wireframe"},
            {"maskDraws", "debug", false, 0, 0, "graphics.maskDraws"},
            {"maskFirst", "debug", 0, 0, 100000, "graphics.maskFirst"},
            {"maskLast", "debug", 0, 0, 100000, "graphics.maskLast"},
        };
        // The keyboard's defaults are the host's (kKeyBindings in display_controls.h).
        const struct {
            const char *name;
            int key;
        } keys[] = {
            {"bind.a", Qt::Key_Z},         {"bind.b", Qt::Key_X},
            {"bind.x", Qt::Key_A},         {"bind.y", Qt::Key_S},
            {"bind.up", Qt::Key_Up},       {"bind.down", Qt::Key_Down},
            {"bind.left", Qt::Key_Left},   {"bind.right", Qt::Key_Right},
            {"bind.l", Qt::Key_Q},         {"bind.r", Qt::Key_W},
            {"bind.zl", Qt::Key_E},        {"bind.zr", Qt::Key_R},
            {"bind.plus", Qt::Key_Return}, {"bind.minus", Qt::Key_Backspace},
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

// The settings that a game can have its own value for.
bool perGame(const QString &name) {
    static const QStringList names{"rendererMode",   "resolutionScale", "exactMultiplyAdd",
                                   "fastShaderMath", "gamepad",         "motion"};
    return names.contains(name);
}

// Where a game's own values are kept, or empty for what is no title ID.
QString gameGroup(const QString &id) {
    static const QRegularExpression title(QRegularExpression::anchoredPattern("[0-9a-f]{16}"));
    return title.match(id).hasMatch() ? "games/" + id : QString();
}

// The variables exportEnvironment set, which leaves out those set by hand.
QStringList &exported() {
    static QStringList names;
    return names;
}

QString path(const Entry &entry) { return QString("%1/%2").arg(entry.group, entry.name); }

bool reservedKey(int key) { return key == Qt::Key_Escape || key == Qt::Key_F3 || key == Qt::Key_F11; }

// A color as six hex digits after a #, or empty if the text is not one.
QString color(const QString &text) {
    static const QRegularExpression digits("^#?([0-9a-fA-F]{6})$");
    const auto match = digits.match(text.trimmed());
    return match.hasMatch() ? "#" + match.captured(1).toLower() : QString();
}

QVariant normalized(const Entry &entry, const QVariant &value) {
    if (entry.name == QLatin1String("accent")) {
        const QString valid = color(value.toString());
        return valid.isEmpty() ? entry.fallback : valid;
    }
    if (QString(entry.group) == "keyboard" && reservedKey(value.toInt())) return 0;
    switch (entry.fallback.typeId()) {
    case QMetaType::Bool: return value.toBool();
    case QMetaType::QString: return value.toString();
    case QMetaType::Int: return std::clamp(value.toInt(), int(entry.min), int(entry.max));
    default: return std::clamp(value.toDouble(), entry.min, entry.max);
    }
}

// A setting as saved: the value the game of this group has of its own, or else the shared one.
QVariant savedFor(const QString &game, const Entry &entry) {
    const QSettings settings("cafe", "cafe");
    if (const QString key = game + "/" + entry.name; !game.isEmpty() && perGame(entry.name) && settings.contains(key))
        return normalized(entry, settings.value(key));
    return normalized(entry, settings.value(path(entry), entry.fallback));
}

// What a variable is set to for a value that is not the default.
QByteArray variable(const Entry &entry, const QVariant &value) {
    return entry.env_value ? QByteArray(entry.env_value) : value.toString().toUtf8();
}
} // namespace

void Preferences::setHost(const CafeUiHost *value) { host = value; }

Preferences::Preferences(QObject *parent) : QObject(parent), settings("cafe", "cafe") {
    // Sharp scaling became the Nearest filter.
    if (settings.contains("display/sharp")) {
        if (!settings.contains("display/scaling"))
            settings.setValue("display/scaling", settings.value("display/sharp").toBool() ? 0 : 1);
        settings.remove("display/sharp");
    }
    // The Discord application ID became built in.
    settings.remove("discord/discordId");
    // The five themes, all dark, became a mode and an accent color. Older versions saved only what was changed,
    // so settings without a theme had the default one. The mode is saved here, so this happens once and a new
    // user's first setting is not taken for an older version's.
    if (!settings.contains("appearance/mode")) {
        constexpr const char *accents[] = {"#5bb4e0", "#e2b04a", "#7ccf8e", "#b9a2f2", "#7fb4d8"};
        const bool existing = !settings.allKeys().isEmpty();
        const int theme = std::clamp(settings.value("appearance/theme", 4).toInt(), 0, 4);
        if (existing && !settings.contains("appearance/accent")) settings.setValue("appearance/accent", accents[theme]);
        settings.setValue("appearance/mode", existing ? 1 : 0);
    }
    // ZL and ZR once had no keys. One that a saved binding holds stays there.
    for (const char *late : {"bind.zl", "bind.zr"}) {
        const Entry &entry = *find(late);
        if (settings.contains(path(entry))) continue;
        for (const Entry &other : entries())
            if (QString(other.group) == entry.group && settings.value(path(other)).toInt() == entry.fallback.toInt())
                settings.setValue(path(entry), 0);
    }
    for (const char *gone : {"theme", "transparentMenu", "blur"}) settings.remove(QString("appearance/") + gone);
    for (const Entry &entry : entries())
        current[entry.name] = normalized(entry, settings.value(path(entry), entry.fallback));
    started = current;
    settings.beginGroup("games");
    for (const QString &id : settings.childGroups()) {
        if (gameGroup(id).isEmpty()) continue;
        for (const Entry &entry : entries())
            if (const QString key = id + "/" + entry.name; perGame(entry.name) && settings.contains(key))
                own[id][entry.name] = normalized(entry, settings.value(key));
    }
    settings.endGroup();
    if (settings.childGroups().contains("restore")) {
        // QSettings reads every value back as text.
        restored_place["tab"] = settings.value("restore/tab").toInt();
        restored_place["title"] = settings.value("restore/title").toString();
        settings.remove("restore");
        settings.sync();
    }
    resend();
}

void Preferences::resend() {
    for (const Entry &entry : entries()) send(entry.name);
}

QVariant Preferences::saved(const QString &name) {
    const Entry *entry = find(name);
    return entry ? normalized(*entry, QSettings("cafe", "cafe").value(path(*entry), entry->fallback)) : QVariant();
}

QVariant Preferences::initial(const QString &name) {
    const Entry *entry = find(name);
    return entry ? entry->fallback : QVariant();
}

double Preferences::capHeight(const QFont &font) { return QFontMetricsF(font).capHeight(); }

void Preferences::exportEnvironment(void (*set)(const char *, const char *)) {
    exported().clear();
    restrict_guest_threads = qEnvironmentVariableIsSet("RECOMP_ISOLATION") ? qgetenv("RECOMP_ISOLATION") != "0"
                                                                           : saved("isolation").toBool();
    for (const Entry &entry : entries()) {
        if (!entry.env) continue;
        const QVariant value = savedFor({}, entry);
        if (value == entry.fallback) continue;
        if (!qEnvironmentVariableIsSet(entry.env)) exported() << entry.env;
        set(entry.env, variable(entry, value).constData());
    }
}

void Preferences::applyGameSettings(const QString &id) {
    const auto env = gameEnvironment();
    const QString game = gameGroup(id.toLower());
    for (const char *name : {"fastShaderMath", "exactMultiplyAdd"}) {
        const Entry &entry = *find(name);
        const bool value = env.contains(entry.env) ? env.value(entry.env) == "1" : savedFor(game, entry).toBool();
        host->setting(host->user, (QByteArray("graphics.") + name).constData(), value);
    }
}

QByteArray Preferences::outputDevice() {
    return gameEnvironment().value("RECOMP_AUDIO_OUTPUT", saved("outputDevice").toString()).toUtf8();
}

QProcessEnvironment Preferences::gameEnvironment() {
    auto env = QProcessEnvironment::systemEnvironment();
    for (const QString &name : exported()) env.remove(name);
    return env;
}

std::optional<QProcessEnvironment> Preferences::shaderEnvironment(const QString &id) {
    if (!saved("prepareShaders").toBool()) return {};
    auto env = gameEnvironment();
    const QString game = gameGroup(id.toLower());
    for (const Entry &entry : entries()) {
        if (!entry.env || env.contains(entry.env)) continue;
        if (const QVariant value = savedFor(game, entry); value != entry.fallback)
            env.insert(entry.env, QString::fromUtf8(variable(entry, value)));
    }
    // Compatibility mode turns off what the prepared shaders need.
    if (env.value("RECOMP_VK_DISABLE_OPTIONAL") == "1") return {};
    // Only a running game needs the network.
    env.insert("RECOMP_NETWORK", "0");
    return env;
}

void Preferences::sendVolume() {
    const bool muted = current["muteAll"].toBool() || (current["muteWhileMenu"].toBool() && menu_open) ||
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
    const Entry *entry = find(name);
    if (!running_title.isEmpty() && entry && !entry->at_start) sent[name] = effective(name);
    if (name == "gamepad") {
        // In window, hidden, separate window.
        constexpr double placement[] = {1, 0, 2};
        return host->setting(host->user, "gamepad", placement[std::clamp(effective(name).toInt(), 0, 2)]);
    }
    if (entry && entry->host_key) host->setting(host->user, entry->host_key, effective(name).toDouble());
}

void Preferences::set(const QString &key, const QVariant &value) {
    const Entry *entry = find(key);
    if (!entry) return;
    if (key == "accent" && color(value.toString()).isEmpty()) return;
    const QVariant next = normalized(*entry, value);
    if (next == current[key]) return;
    current[key] = next;
    settings.setValue(path(*entry), next);
    send(key);
    emit changed();
}

QVariantMap Preferences::games() const {
    QVariantMap all;
    for (const auto &[id, values] : own.asKeyValueRange()) all[id] = values;
    return all;
}

QVariantMap Preferences::runningOwn() const {
    QVariantMap values;
    for (const Entry &entry : entries()) {
        const QVariantMap game = own.value(entry.at_start ? started_title : running_title);
        if (const auto found = game.find(entry.name); found != game.end()) values[entry.name] = *found;
    }
    return values;
}

QVariant Preferences::effective(const QString &key) const { return runningOwn().value(key, current.value(key)); }

void Preferences::setRunningTitle(const QString &id) {
    if (id.toLower() == running_title) return;
    running_title = id.toLower();
    for (const Entry &entry : entries())
        if (perGame(entry.name)) send(entry.name);
    emit changed();
}

void Preferences::setStartedTitle(const QString &id) {
    if (id.toLower() == started_title) return;
    started_title = id.toLower();
    emit changed();
}

void Preferences::setFor(const QString &title, const QString &key, const QVariant &value) {
    const QString id = title.toLower(), group = gameGroup(id);
    const Entry *entry = find(key);
    if (!entry || !perGame(key) || group.isEmpty()) return;
    const QVariant next = normalized(*entry, value);
    if (own.value(id).value(key) == next) return;
    own[id][key] = next;
    settings.setValue(group + "/" + key, next);
    send(key);
    emit changed();
}

void Preferences::shareFor(const QString &title, const QString &key) {
    const QString id = title.toLower();
    const QStringList keys = key.isEmpty() ? own.value(id).keys() : QStringList(key);
    for (const QString &name : keys) {
        if (!own.value(id).contains(name)) continue;
        own[id].remove(name);
        settings.remove(gameGroup(id) + "/" + name);
        send(name);
    }
    if (own.value(id).isEmpty()) own.remove(id);
    emit changed();
}

void Preferences::setEffective(const QString &key, const QVariant &value) {
    if (own.value(running_title).contains(key)) setFor(running_title, key, value);
    else set(key, value);
}

void Preferences::reset(const QString &group) {
    // Saved with the group, but not shown with it. The controllers' are in controllers.h.
    static const QStringList apart{"network", "isolation",  "asyncTrace",  "deadzone",    "trigger",
                                   "faces",   "swapSticks", "invertLeftY", "invertRightY"};
    for (const Entry &entry : entries())
        if (group == entry.group && !apart.contains(entry.name)) set(entry.name, entry.fallback);
}

bool Preferences::bind(const QString &button, int key, quint32 scan) {
    // A key that a button holds as it is stays that key, as in a game.
    const bool held = std::ranges::any_of(entries(), [&](const Entry &entry) {
        return QString(entry.group) == "keyboard" && current[entry.name].toInt() == key;
    });
    if (!held) key = latinKey(key, scan);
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
        if (!entry.at_start || current[entry.name] == started[entry.name]) return false;
        return !host->launch || (!perGame(entry.name) && QString(entry.name) != "outputDevice");
    });
}

bool Preferences::isolates() { return restrict_guest_threads; }

QString Preferences::isolationProblem() const { return QString::fromUtf8(host->isolation_problem); }

void Preferences::setPlace(int tab, const QString &title) {
    place_tab = tab;
    place_title = title;
}

void Preferences::restart() {
    settings.setValue("restore/tab", place_tab);
    settings.setValue("restore/title", place_title);
    settings.sync();
    host->restart(host->user);
    // restart returned, so it failed. Remove the request so that a later start doesn't act on it.
    settings.remove("restore");
    settings.sync();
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

void Preferences::noteInput(bool controller) {
    if (controller == controller_input) return;
    controller_input = controller;
    emit changed();
}

void Preferences::notePointer(bool used) {
    if (used == pointer_input) return;
    pointer_input = used;
    emit pointerInputChanged();
}
