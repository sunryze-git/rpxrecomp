// What the UI knows about the host program's title, and the commands it gives it.
#pragma once
#include "cafe_ui.h"
#include "discord.h"
#include <QObject>
#include <QQmlEngine>

class Session : public QObject {
    Q_OBJECT
    QML_ELEMENT
    // The shown title's name and ID (hex), or the launched one's until its first frame.
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString titleId READ titleId NOTIFY titleChanged)
    Q_PROPERTY(bool hasLibrary READ hasLibrary CONSTANT)
    Q_PROPERTY(bool starting READ starting NOTIFY startingChanged)
    Q_PROPERTY(bool discordEnabled READ discordEnabled WRITE setDiscordEnabled)

public:
    static void setHost(const CafeUiHost *host);
    QString title() const;
    QString titleId() const;
    bool hasLibrary() const;
    bool starting() const { return waiting; }
    bool discordEnabled() const { return discord.enabled(); }
    void setDiscordEnabled(bool value) { discord.setEnabled(value); }

    // Starts the system on a title (id in hex); its name is shown while it runs.
    Q_INVOKABLE void launch(const QString &id, const QString &name);
    // The title's first frame is up.
    Q_INVOKABLE void started();
    // Asks the host which title the window shows, since the guest can switch titles by itself.
    Q_INVOKABLE void refresh();
    void returned(const QString &error);
    Q_INVOKABLE void stop();

signals:
    void launchRequested(const QString &id, const QString &name);
    void returnedToLibrary(const QString &error);
    void startingChanged();
    void titleChanged();

private:
    bool waiting = false;
    QString launched, shown_name;
    uint64_t shown = 0, launched_id = 0;
    DiscordPresence discord;
};
