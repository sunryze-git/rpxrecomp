// The user's preferences, kept in ~/.config/cafe and applied to the host as they change.
#pragma once
#include "cafe_ui.h"
#include <QObject>
#include <QQmlEngine>
#include <QSettings>

class Preferences : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY changed)
    Q_PROPERTY(bool muteWhileMenu READ muteWhileMenu WRITE setMuteWhileMenu NOTIFY changed)
    // Where the GamePad screen is: 0 in the window, 1 hidden, 2 in a window of its own.
    Q_PROPERTY(int gamepad READ gamepad WRITE setGamepad NOTIFY changed)
    Q_PROPERTY(int arrangement READ arrangement WRITE setArrangement NOTIFY changed)
    Q_PROPERTY(int corners READ corners WRITE setCorners NOTIFY changed)
    Q_PROPERTY(int theme READ theme WRITE setTheme NOTIFY changed)
    Q_PROPERTY(double blur READ blur WRITE setBlur NOTIFY changed)
    // Whether the menu covers the guest. The menu can mute it.
    Q_PROPERTY(bool menuOpen READ menuOpen WRITE setMenuOpen NOTIFY changed)

public:
    explicit Preferences(QObject *parent = nullptr);
    static void setHost(const CafeUiHost *host);

    double volume() const { return volume_; }
    bool muteWhileMenu() const { return mute_while_menu; }
    int gamepad() const { return gamepad_; }
    int arrangement() const { return arrangement_; }
    int corners() const { return corners_; }
    int theme() const { return theme_; }
    double blur() const { return blur_; }
    bool menuOpen() const { return menu_open; }
    void setVolume(double value);
    void setMuteWhileMenu(bool value);
    void setGamepad(int value);
    void setArrangement(int value);
    void setCorners(int value);
    void setTheme(int value);
    void setBlur(double value);
    void setMenuOpen(bool value);

signals:
    void changed();

private:
    void apply();
    template<class T> void store(const char *key, T value);
    QSettings settings;
    double volume_, blur_;
    bool mute_while_menu, menu_open = false;
    int gamepad_, arrangement_, corners_, theme_;
};
