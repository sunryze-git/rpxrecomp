// What the UI knows about the host program's title, and the commands it gives it.
#pragma once
#include "cafe_ui.h"
#include "discord.h"
#include <QObject>
#include <QQmlEngine>

class Session : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString title READ title NOTIFY startingChanged)
    Q_PROPERTY(bool hasLibrary READ hasLibrary CONSTANT)
    Q_PROPERTY(bool starting READ starting NOTIFY startingChanged)
    Q_PROPERTY(QString discordId READ discordId WRITE setDiscordId)

public:
    static void setHost(const CafeUiHost *host);
    QString title() const;
    bool hasLibrary() const;
    bool starting() const { return waiting; }
    QString discordId() const { return discord.clientId(); }
    void setDiscordId(const QString &id) { discord.setClientId(id); }

    // Starts the system on a title (id in hex); its name is shown while it runs.
    Q_INVOKABLE void launch(const QString &id, const QString &name);
    // The title's first frame is up.
    Q_INVOKABLE void started();
    // A guest is one process: stopping it restarts the application at the library.
    Q_INVOKABLE void stop();

signals:
    void startingChanged();

private:
    bool waiting = false;
    QString launched;
    DiscordPresence discord;
};
