// The connected controllers and what the user set for each model of them, kept in ~/.config/cafe.
#pragma once
#include "cafe_ui.h"
#include <QElapsedTimer>
#include <QObject>
#include <QQmlEngine>
#include <QSettings>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <array>
#include <atomic>

class Controllers : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    // The settings page is up. The controllers are only looked at while it is.
    Q_PROPERTY(bool watching READ watching WRITE setWatching NOTIFY watchingChanged)
    // Each connected device: id, name, ready (its layout is known), own (the user gave it its layout), battery
    // (percent, or -1), charging, rumble.
    Q_PROPERTY(QVariantList list READ list NOTIFY listChanged)
    // The one shown: its place in the list, or -1 without any, and its entry.
    Q_PROPERTY(int index READ index WRITE setIndex NOTIFY listChanged)
    Q_PROPERTY(QVariantMap current READ current NOTIFY listChanged)
    // What it does now: leftX, leftY, rightX, rightY (-1 to 1, up and right positive), leftTrigger, rightTrigger, and
    // pressed, the GamePad's buttons that it presses in games.
    Q_PROPERTY(QVariantMap live READ live NOTIFY liveChanged)
    // Its settings: deadzone, trigger, faces, swapSticks, invertLeftY, invertRightY, rumble.
    Q_PROPERTY(QVariantMap settings READ settings NOTIFY settingsChanged)
    // The controller's name for the button in each slot: "a" and so on, and "a2" for the second one. Empty when unset.
    Q_PROPERTY(QVariantMap bindings READ bindings NOTIFY settingsChanged)
    // The slot that takes the next button pressed, or empty.
    Q_PROPERTY(QString listening READ listening NOTIFY listeningChanged)
    // While a controller's layout is asked for, which ends after a while without an answer: step, count and input
    // (SDL's name for what to press). Empty otherwise.
    Q_PROPERTY(QVariantMap setup READ setup NOTIFY setupChanged)

public:
    // The GamePad's buttons, in the host's order (kOutputs in pad_profile.h).
    static constexpr std::array<const char *, CAFE_UI_OUTPUTS> outputs{
        "a", "b",  "x",  "y",    "up",    "down", "left",   "right", "l",
        "r", "zl", "zr", "plus", "minus", "home", "stickl", "stickr"};

    explicit Controllers(QObject *parent = nullptr);
    ~Controllers();
    static void setHost(const CafeUiHost *host);
    // Any thread. The controllers' buttons are being captured, so the menu does not get them.
    static bool capturing() { return captured; }

    bool watching() const { return timer.isActive(); }
    void setWatching(bool value);
    QVariantList list() const { return entries; }
    int index() const;
    void setIndex(int value);
    QVariantMap current() const;
    QVariantMap live() const { return state; }
    QVariantMap settings() const { return tuning; }
    QVariantMap bindings() const { return names; }
    QString listening() const { return slot; }
    QVariantMap setup() const { return progress; }

    Q_INVOKABLE void set(const QString &name, const QVariant &value);
    // Puts everything about the shown controller back, for all of its model.
    Q_INVOKABLE void reset();
    // Takes the next button pressed on the shown controller. One that another slot has goes to this slot, which gives
    // its old one in return. Pressing the slot's own button clears it. After a few seconds without a press it stops.
    Q_INVOKABLE void listen(const QString &slot);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void testRumble();
    Q_INVOKABLE void beginSetup();
    Q_INVOKABLE void skipSetup() { stepSetup(CAFE_UI_SETUP_SKIP); }
    Q_INVOKABLE void backSetup() { stepSetup(CAFE_UI_SETUP_BACK); }
    Q_INVOKABLE void endSetup();
    // Tells the host everything again, as when a new runtime starts.
    void resend();

signals:
    void watchingChanged();
    void listChanged();
    void liveChanged();
    void settingsChanged();
    void listeningChanged();
    void setupChanged();

private:
    static constexpr int kNone = -1;
    void look();
    void capture(uint32_t held);
    void stepSetup(CafeUiSetupAction action);
    void bind(int source);
    int source(const QString &slot) const;
    void load();
    void store();
    void send(const QString &key, const QString &value);
    void reconcile();
    void refresh();
    void setListening(const QString &value);
    void updateCaptured();

    QSettings saved;
    QTimer timer;
    QVariantList entries;
    QVariantMap state, tuning, names, progress, profile;
    QString model, guid, slot;
    uint32_t selected = 0, ignored = 0;
    bool draining = false; // until the captured button is let go
    QElapsedTimer waited, stepped;
    std::array<int, CAFE_UI_OUTPUTS> defaults{};
    std::array<QString, CAFE_UI_SOURCES> sources;
    static inline std::atomic<bool> captured{false};
};
