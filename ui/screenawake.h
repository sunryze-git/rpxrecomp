// Keeps the desktop from dimming or locking the screen while a game is played, as not every desktop counts a
// controller as activity.
#pragma once
#ifdef _WIN32
#include <qt_windows.h>
#else
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <optional>
#endif

class ScreenAwake {
public:
#ifdef _WIN32
    void set(bool on) { SetThreadExecutionState(ES_CONTINUOUS | (on ? ES_DISPLAY_REQUIRED : 0)); }
#else
    void set(bool on) {
        if (on == wanted) return;
        wanted = on;
        update();
    }

private:
    static QDBusMessage call(const char *method) {
        return QDBusMessage::createMethodCall("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                              "org.freedesktop.ScreenSaver", method);
    }
    // The desktop also ends the request when Cafe goes.
    void update() {
        if (asking || wanted == cookie.has_value()) return;
        auto bus = QDBusConnection::sessionBus();
        if (!wanted) {
            bus.send(call("UnInhibit") << *cookie);
            cookie.reset();
            return;
        }
        asking = true;
        auto *reply =
            new QDBusPendingCallWatcher(bus.asyncCall(call("Inhibit") << "Cafe" << "A game is running"), &context);
        QObject::connect(reply, &QDBusPendingCallWatcher::finished, &context, [this, reply] {
            reply->deleteLater();
            asking = false;
            const QDBusPendingReply<uint> answer = *reply;
            if (answer.isError()) return; // no such service: the next game asks again
            cookie = answer.value();
            update();
        });
    }
    QObject context;
    bool wanted = false, asking = false;
    std::optional<uint> cookie;
#endif
};
