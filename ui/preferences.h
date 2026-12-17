// The user's preferences, kept in ~/.config/cafe and applied to the host as they change.
#pragma once
#include "cafe_ui.h"
#include <QObject>
#include <QQmlEngine>
#include <QSettings>
#include <QVariantList>
#include <QVariantMap>

class Preferences : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    // Every setting by its name: display (gamepad, arrangement, swapScreens, gamepadSize, scaling, antialiasing,
    // sharpening, brightness, contrast, saturation, fullscreen),
    // graphics (resolutionScale, anisotropy, vsync, performanceOverlay and the overlay* items it shows: Fps,
    // FrameTime, Lows, Graph, Gpu, Details, and Corner as 0 to 3 from the top left clockwise), audio, controls,
    // keyboard ("bind.a" and so on, a Qt::Key), appearance, engine and debug.
    Q_PROPERTY(QVariantMap values READ values NOTIFY changed)
    // Whether the menu covers the guest. The menu can pause or mute it.
    Q_PROPERTY(bool menuOpen READ menuOpen WRITE setMenuOpen NOTIFY changed)
    // Whether any of the application's windows has the focus.
    Q_PROPERTY(bool appActive READ appActive WRITE setAppActive NOTIFY changed)
    // A key is being captured for a binding, so Escape belongs to that.
    Q_PROPERTY(bool capturing READ capturing WRITE setCapturing NOTIFY changed)
    // A setting read only at start differs from the one this run started with, so it waits for a restart.
    Q_PROPERTY(bool restartNeeded READ restartNeeded NOTIFY changed)

public:
    explicit Preferences(QObject *parent = nullptr);
    static void setHost(const CafeUiHost *host);
    // The environment variables the saved engine settings stand for, read before anything else starts.
    static void exportEnvironment(void (*set)(const char *name, const char *value));
    // A setting as saved, for what is read before the interface loads.
    static QVariant saved(const QString &name);

    QVariantMap values() const { return current; }
    bool menuOpen() const { return menu_open; }
    bool appActive() const { return app_active; }
    bool capturing() const { return capture; }
    bool restartNeeded() const;
    void reload();
    void setMenuOpen(bool value);
    void setAppActive(bool value);
    void setCapturing(bool value);

    int integer(const QString &key) const { return current.value(key).toInt(); }
    Q_INVOKABLE void set(const QString &key, const QVariant &value);
    // Puts every setting of a group (display, graphics, audio, controls, keyboard, appearance, engine) back.
    Q_INVOKABLE void reset(const QString &group);
    // Binds a key to a keyboard button. A key another button holds goes to this one's old key.
    Q_INVOKABLE bool bind(const QString &button, int key);
    Q_INVOKABLE QString keyName(int key) const;
    // Tells the host every setting again, as when a new runtime starts.
    void resend();
    Q_INVOKABLE void restart();
    Q_INVOKABLE int gamepadStatus() const;
    // The wireless network interfaces, each as {name, driver}.
    Q_INVOKABLE QVariantList adapters() const;
    // Starts pairing a GamePad for that many seconds, or stops it with 0. False when the radio is not ready.
    Q_INVOKABLE bool pair(int seconds);
    // {state, code, secondsLeft, paired, message}; the states are those of CafeUiPairing.
    Q_INVOKABLE QVariantMap pairing() const;

signals:
    void changed();

private:
    void send(const QString &name);
    void sendVolume();
    void sendPaused();
    QSettings settings;
    QVariantMap current, started;
    bool menu_open = false, app_active = true, capture = false;
};
