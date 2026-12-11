#include "preferences.h"
#include <algorithm>

namespace {
const CafeUiHost *host;
}

void Preferences::setHost(const CafeUiHost *value) { host = value; }

Preferences::Preferences(QObject *parent)
    : QObject(parent), settings("cafe", "cafe"),
      volume_(std::clamp(settings.value("audio/volume", 1.0).toDouble(), 0.0, 1.0)),
      blur_(std::clamp(settings.value("appearance/blur", 1.0).toDouble(), 0.3, 1.0)),
      mute_while_menu(settings.value("audio/muteWhileMenu", false).toBool()),
      gamepad_(std::clamp(settings.value("display/gamepad", 0).toInt(), 0, 2)),
      arrangement_(std::clamp(settings.value("display/arrangement", 0).toInt(), 0, 2)),
      corners_(std::clamp(settings.value("appearance/corners", 1).toInt(), 0, 2)),
      theme_(std::clamp(settings.value("appearance/theme", 0).toInt(), 0, 3)) {
    apply();
}

void Preferences::apply() {
    host->setting(host->user, "volume", mute_while_menu && menu_open ? 0.0 : volume_);
    // In window, hidden, separate window.
    constexpr double placement[] = {1, 0, 2};
    host->setting(host->user, "gamepad", placement[gamepad_]);
    host->setting(host->user, "arrangement", arrangement_);
}

template<class T> void Preferences::store(const char *key, T value) {
    settings.setValue(key, value);
    apply();
    emit changed();
}

void Preferences::setVolume(double value) {
    value = std::clamp(value, 0.0, 1.0);
    if (value != volume_) store("audio/volume", volume_ = value);
}

void Preferences::setMuteWhileMenu(bool value) {
    if (value != mute_while_menu) store("audio/muteWhileMenu", mute_while_menu = value);
}

void Preferences::setGamepad(int value) {
    if (value != gamepad_) store("display/gamepad", gamepad_ = value);
}

void Preferences::setArrangement(int value) {
    if (value != arrangement_) store("display/arrangement", arrangement_ = value);
}

void Preferences::setCorners(int value) {
    if (value != corners_) store("appearance/corners", corners_ = value);
}

void Preferences::setTheme(int value) {
    if (value != theme_) store("appearance/theme", theme_ = value);
}

void Preferences::setBlur(double value) {
    value = std::clamp(value, 0.3, 1.0);
    if (value != blur_) store("appearance/blur", blur_ = value);
}

void Preferences::setMenuOpen(bool value) {
    if (value == menu_open) return;
    menu_open = value;
    apply();
    emit changed();
}
