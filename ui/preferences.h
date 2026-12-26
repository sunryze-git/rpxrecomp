// The user's preferences, kept in ~/.config/cafe and applied to the host as they change.
#pragma once
#include "cafe_ui.h"
#include <QFont>
#include <QMap>
#include <QObject>
#include <QProcessEnvironment>
#include <QQmlEngine>
#include <QSettings>
#include <QVariantMap>
#include <optional>

class Preferences : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    // Every setting by its name: display (gamepad, arrangement, swapScreens, gamepadSize, scaling, antialiasing,
    // sharpening, brightness, contrast, saturation, fullscreen),
    // graphics (rendererMode, resolutionScale, anisotropy, vsync, performanceOverlay and the overlay* items it shows: Fps,
    // FrameTime, Lows, Graph, Gpu, Details, and Corner as 0 to 3 from the top left clockwise), audio, controls,
    // keyboard ("bind.a" and so on, a Qt::Key), appearance, engine and debug.
    Q_PROPERTY(QVariantMap values READ values NOTIFY changed)
    // The values that single games have of their own (rendererMode, resolutionScale, safeMode, exactMultiplyAdd,
    // fastShaderMath, gamepad and motion), by title ID in hex. What a game has none for follows values.
    Q_PROPERTY(QVariantMap games READ games NOTIFY changed)
    // Those that apply to the running title.
    Q_PROPERTY(QVariantMap runningOwn READ runningOwn NOTIFY changed)
    // The title that runs, and the one its process was started with, or empty. They differ once a title has started
    // another. What is read at start stays that of the first.
    Q_PROPERTY(QString runningTitle READ runningTitle WRITE setRunningTitle NOTIFY changed)
    Q_PROPERTY(QString startedTitle READ startedTitle WRITE setStartedTitle NOTIFY changed)
    // Whether the menu covers the guest. The menu can pause or mute it.
    Q_PROPERTY(bool menuOpen READ menuOpen WRITE setMenuOpen NOTIFY changed)
    // Whether any of the application's windows has the focus.
    Q_PROPERTY(bool appActive READ appActive WRITE setAppActive NOTIFY changed)
    // A key is being captured for a binding, so Escape belongs to that.
    Q_PROPERTY(bool capturing READ capturing WRITE setCapturing NOTIFY changed)
    // A setting read only at start differs from the one this run started with, so it waits for a restart. With
    // gamesApart, those that only a game reads do not.
    Q_PROPERTY(bool restartNeeded READ restartNeeded NOTIFY changed)
    // Each game runs in a process of its own, which reads the settings when it starts.
    Q_PROPERTY(bool gamesApart READ gamesApart CONSTANT)
    // Whether a game that starts now is isolated: a variable set by hand wins.
    Q_PROPERTY(bool isolates READ isolates NOTIFY changed)
    // Why this system cannot isolate games, or empty.
    Q_PROPERTY(QString isolationProblem READ isolationProblem CONSTANT)
    // The last key or click in the main window came from a controller, so hints name its buttons.
    Q_PROPERTY(bool controllerInput READ controllerInput NOTIFY changed)
    // The mouse was used last, so the focus needs no marker.
    Q_PROPERTY(bool pointerInput READ pointerInput NOTIFY pointerInputChanged)
    // Where the last run was restarted from: tab and title (the selected title ID).
    // Read once at start, so a normal start restores nothing.
    Q_PROPERTY(QVariantMap restored READ restored CONSTANT)
    // The library's note about an unfinished system build was put off until the next start.
    Q_PROPERTY(bool setupDismissed MEMBER setup_dismissed NOTIFY changed)

public:
    explicit Preferences(QObject *parent = nullptr);
    static void setHost(const CafeUiHost *host);
    // The environment variables the saved engine settings stand for, read before anything else starts. In the
    // process of a title (CAFE_SESSION_TITLE), its own values come first.
    static void exportEnvironment(void (*set)(const char *name, const char *value));
    // This process's environment for a game's, without what exportEnvironment added: the settings may have
    // changed since, and the game adds its own. Variables set by hand stay.
    static QProcessEnvironment gameEnvironment();
    // The environment to prepare a game's shaders in (id in hex), with the settings it will run with, or nothing
    // when they are not to be prepared.
    static std::optional<QProcessEnvironment> shaderEnvironment(const QString &id);
    // A setting as saved, for what is read before the interface loads.
    static QVariant saved(const QString &name);
    // Its default.
    static QVariant initial(const QString &name);
    // The height of a font's capitals. QML's FontMetrics has it from Qt 6.9 only.
    Q_INVOKABLE static double capHeight(const QFont &font);

    QVariantMap values() const { return current; }
    bool menuOpen() const { return menu_open; }
    bool appActive() const { return app_active; }
    bool capturing() const { return capture; }
    bool restartNeeded() const;
    bool gamesApart() const;
    QString isolationProblem() const;
    static bool isolates();
    bool controllerInput() const { return controller_input; }
    bool pointerInput() const { return pointer_input; }
    QVariantMap restored() const { return restored_place; }
    void setMenuOpen(bool value);
    void setAppActive(bool value);
    void setCapturing(bool value);
    void noteInput(bool controller);
    void notePointer(bool used);

    int integer(const QString &key) const { return current.value(key).toInt(); }
    QVariantMap games() const;
    QVariantMap runningOwn() const;
    QString runningTitle() const { return running_title; }
    QString startedTitle() const { return started_title; }
    void setRunningTitle(const QString &id);
    void setStartedTitle(const QString &id);
    // What applies now: the running title's own value, or else the shared one.
    QVariant effective(const QString &key) const;
    // What the last title to run was sent, also after it ended.
    Q_INVOKABLE QVariantMap lastSent() const { return sent; }
    // Gives a game its own value, also when that equals the shared one.
    Q_INVOKABLE void setFor(const QString &id, const QString &key, const QVariant &value);
    // Goes back to the shared value, or to all of them without a key.
    Q_INVOKABLE void shareFor(const QString &id, const QString &key = {});
    // Changes the running title's own value if it has one, or else the shared one.
    void setEffective(const QString &key, const QVariant &value);
    Q_INVOKABLE void set(const QString &key, const QVariant &value);
    // Puts every setting of a group (display, graphics, audio, controls, keyboard, appearance, engine) back.
    Q_INVOKABLE void reset(const QString &group);
    // Binds a key to a keyboard button. A key another button holds goes to this one's old key.
    // With the key's scan code, a letter of another alphabet becomes the Latin one on that key, unless a button
    // holds it as it is.
    Q_INVOKABLE bool bind(const QString &button, int key, quint32 scan = 0);
    Q_INVOKABLE QString keyName(int key) const;
    // Tells the host every setting again, as when a new runtime starts.
    void resend();
    // Remembers the tab and selected title that a restart returns to.
    Q_INVOKABLE void setPlace(int tab, const QString &title);
    Q_INVOKABLE void restart();

signals:
    void changed();
    void pointerInputChanged();

private:
    void send(const QString &name);
    void sendVolume();
    void sendPaused();
    QSettings settings;
    QVariantMap current, started, sent, restored_place;
    QMap<QString, QVariantMap> own;
    QString running_title, started_title;
    int place_tab = 0;
    QString place_title;
    bool menu_open = false, app_active = true, capture = false, controller_input = false, pointer_input = false, setup_dismissed = false;
};
