#include "controllers.h"
#include "preferences.h"
#include <QHash>
#include <algorithm>
#include <bit>

namespace {
const CafeUiHost *host;
constexpr qint64 kPatience = 5000, kSetupPatience = 30000; // ms

const QStringList &tunings() {
    static const QStringList list{"deadzone", "trigger", "faces", "swapSticks", "invertLeftY", "invertRightY"};
    return list;
}

QStringList slotNames() {
    QStringList result;
    for (const char *output : Controllers::outputs) result << output << QString(output) + "2";
    return result;
}
} // namespace

void Controllers::setHost(const CafeUiHost *value) { host = value; }

Controllers::Controllers(QObject *parent) : QObject(parent), saved("cafe", "cafe") {
    timer.setInterval(16);
    connect(&timer, &QTimer::timeout, this, &Controllers::look);
    resend();
}

Controllers::~Controllers() { setWatching(false); }

void Controllers::send(const QString &key, const QString &value) {
    if (host->text) host->text(host->user, key.toUtf8().constData(), value.toUtf8().constData());
}

void Controllers::resend() {
    saved.beginGroup("joysticks");
    for (const QString &key : saved.childKeys()) send("pad.mapping", saved.value(key).toString());
    saved.endGroup();
    saved.beginGroup("controllers");
    for (const QString &key : saved.childKeys()) send("pad.profile." + key, saved.value(key).toString());
    saved.endGroup();
}

void Controllers::setWatching(bool value) {
    if (value == watching()) return;
    if (value) {
        timer.start();
        look();
    } else {
        cancel();
        endSetup();
        timer.stop();
        draining = false;
        updateCaptured();
    }
    emit watchingChanged();
}

int Controllers::index() const {
    for (int i = 0; i < entries.size(); ++i)
        if (entries[i].toMap()["id"].toUInt() == selected) return i;
    return -1;
}

QVariantMap Controllers::current() const { return entries.value(index()).toMap(); }

void Controllers::setIndex(int value) {
    if (value < 0 || value >= entries.size() || value == index()) return;
    cancel();
    selected = entries[value].toMap()["id"].toUInt();
    model.clear();
    look();
    emit listChanged();
}

void Controllers::look() {
    if (!host->controllers) return;
    const CafeUiController *found = nullptr;
    uint32_t count = 0;
    host->controllers(host->user, &found, &count);
    QVariantList next;
    QHash<QString, int> same;
    const CafeUiController *shown = nullptr, *ready = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &pad = found[i];
        QString name = QString::fromUtf8(pad.name);
        if (name.isEmpty()) name = "Controller";
        if (const int number = ++same[name]; number > 1) name += QString(" (%1)").arg(number);
        next << QVariantMap{{"id", pad.id},
                            {"name", name},
                            {"ready", pad.ready},
                            {"battery", pad.battery},
                            {"own", saved.contains(QString("joysticks/") + pad.guid)},
                            {"charging", pad.charging},
                            {"rumble", pad.rumble}};
        if (pad.id == selected) shown = &pad;
        if (pad.ready && !ready) ready = &pad;
    }
    if (!shown && count) shown = ready ? ready : found;
    const uint32_t id = shown ? shown->id : 0;
    if (id != selected) {
        cancel();
        selected = id;
    }
    if (next != entries) {
        entries = next;
        emit listChanged();
    } else if (!shown && model.isEmpty()) return;

    if (!progress.isEmpty()) stepSetup(stepped.elapsed() > kSetupPatience ? CAFE_UI_SETUP_END : CAFE_UI_SETUP_POLL);
    if (!shown) {
        model.clear();
        guid.clear();
        capture(0);
        return;
    }
    guid = shown->guid;
    std::array<QString, CAFE_UI_SOURCES> labels;
    for (size_t i = 0; i < labels.size(); ++i) labels[i] = QString::fromUtf8(shown->sources[i]);
    std::array<int, CAFE_UI_OUTPUTS> own;
    std::copy(std::begin(shown->defaults), std::end(shown->defaults), own.begin());
    const bool other = model != shown->model;
    if (other || labels != sources || own != defaults) {
        sources = labels;
        defaults = own;
        model = shown->model;
        if (other) load();
        refresh();
    }
    capture(shown->held);
    QVariantMap pressed;
    for (size_t i = 0; i < outputs.size(); ++i)
        if (shown->pressed >> i & 1) pressed[outputs[i]] = true;
    const QVariantMap now{{"leftX", shown->left_x},
                          {"leftY", shown->left_y},
                          {"rightX", shown->right_x},
                          {"rightY", shown->right_y},
                          {"leftTrigger", shown->left_trigger},
                          {"rightTrigger", shown->right_trigger},
                          {"pressed", pressed}};
    if (now != state) {
        state = now;
        emit liveChanged();
    }
}

// The button that chose the slot is still down at first, and the one it takes afterwards.
void Controllers::capture(uint32_t held) {
    if (draining && !held) draining = false;
    if (!slot.isEmpty()) {
        ignored &= held;
        for (uint32_t fresh = held & ~ignored; fresh; fresh &= fresh - 1) {
            const int source = std::countr_zero(fresh);
            if (sources[source].isEmpty()) continue; // Guide opens the menu
            bind(source);
            draining = true;
            setListening({});
            break;
        }
        if (!slot.isEmpty() && waited.elapsed() > kPatience) cancel();
    }
    updateCaptured();
}

void Controllers::updateCaptured() { captured = draining || !slot.isEmpty(); }

void Controllers::setListening(const QString &value) {
    if (value == slot) return;
    slot = value;
    updateCaptured();
    emit listeningChanged();
}

void Controllers::listen(const QString &value) {
    if (model.isEmpty() || !slotNames().contains(value)) return;
    ignored = ~0u;
    waited.start();
    setListening(value);
}

void Controllers::cancel() {
    if (slot.isEmpty()) return;
    draining = true;
    setListening({});
}

int Controllers::source(const QString &value) const {
    if (const auto own = profile.constFind(value); own != profile.constEnd()) return own->toInt();
    const auto output = std::ranges::find(outputs, value, [](const char *name) { return QString(name); });
    return output == outputs.end() ? kNone : defaults[output - outputs.begin()];
}

void Controllers::bind(int taken) {
    const int previous = source(slot);
    if (previous == taken) {
        profile[slot] = kNone;
    } else {
        for (const QString &other : slotNames())
            if (other != slot && source(other) == taken) profile[other] = previous;
        profile[slot] = taken;
    }
    store();
}

void Controllers::set(const QString &name, const QVariant &value) {
    if (model.isEmpty() || (name != "rumble" && !tunings().contains(name))) return;
    if (tuning[name].toDouble() == value.toDouble()) return;
    profile[name] = value.toDouble();
    if (name == "faces") {
        // The other layout replaces what the face buttons were bound to. The host knows its defaults.
        for (const char *face : {"a", "b", "x", "y"}) profile.remove(face);
        store();
        look();
        reconcile();
    }
    store();
}

// A button that a slot has by default leaves the slot it was bound to, which goes back to its own default.
void Controllers::reconcile() {
    const QStringList names = slotNames();
    for (bool again = true; again;) {
        again = false;
        for (const QString &bound : names) {
            const int taken = source(bound);
            if (!profile.contains(bound) || taken < 0) continue;
            if (!std::ranges::any_of(
                    names, [&](const QString &other) { return !profile.contains(other) && source(other) == taken; }))
                continue;
            profile.remove(bound);
            again = true;
        }
    }
}

void Controllers::reset() {
    if (model.isEmpty()) return;
    // Every value, since what older versions kept for all controllers stands in for those left out.
    profile = {{"rumble", 1}};
    for (const QString &name : tunings()) profile[name] = Preferences::initial(name).toDouble();
    store();
}

void Controllers::load() {
    profile.clear();
    for (const QString &entry : saved.value("controllers/" + model).toString().split(';', Qt::SkipEmptyParts)) {
        const QStringList parts = entry.split('=');
        bool number = false;
        const double value = parts.value(1).toDouble(&number);
        if (number) profile[parts[0]] = value;
    }
}

void Controllers::store() {
    QStringList entries;
    for (auto it = profile.cbegin(); it != profile.cend(); ++it)
        entries << it.key() + "=" + QString::number(it->toDouble());
    const QString text = entries.join(';');
    saved.setValue("controllers/" + model, text);
    send("pad.profile." + model, text);
    refresh();
}

void Controllers::refresh() {
    tuning = {{"rumble", profile.value("rumble", 1)}};
    for (const QString &name : tunings())
        tuning[name] = profile.contains(name) ? profile[name] : Preferences::saved(name);
    names.clear();
    for (const QString &name : slotNames()) {
        const int value = source(name);
        names[name] = value >= 0 && value < CAFE_UI_SOURCES ? sources[value] : QString();
    }
    emit settingsChanged();
}

void Controllers::testRumble() {
    if (host->test_rumble) host->test_rumble(host->user, selected);
}

void Controllers::beginSetup() {
    cancel();
    stepSetup(CAFE_UI_SETUP_BEGIN);
}

void Controllers::endSetup() {
    if (!progress.isEmpty()) stepSetup(CAFE_UI_SETUP_END);
}

void Controllers::stepSetup(CafeUiSetupAction action) {
    if (!host->controller_setup) return;
    CafeUiSetup now{};
    const bool runs = host->controller_setup(host->user, action, selected, &now);
    QVariantMap next;
    if (runs && now.step < now.count)
        next = {{"step", now.step}, {"count", now.count}, {"input", QString::fromUtf8(now.input)}};
    if (runs && now.step >= now.count) {
        const QByteArray mapping = now.mapping;
        if (!mapping.isEmpty()) {
            saved.setValue("joysticks/" + guid, QString::fromUtf8(mapping));
            send("pad.mapping", QString::fromUtf8(mapping));
        }
        host->controller_setup(host->user, CAFE_UI_SETUP_END, selected, &now);
        // The last stick may still be held.
        draining = true;
    }
    if (next == progress) return;
    progress = next;
    stepped.start();
    updateCaptured();
    emit setupChanged();
}
