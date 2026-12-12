#pragma once
#include <QLocalSocket>
#include <QTimer>

class DiscordPresence : public QObject {
public:
    DiscordPresence();
    ~DiscordPresence() override;
    QString clientId() const { return id; }
    void setClientId(const QString &value);
    void play(const QString &title);

private:
    void connectNext();
    void retry();
    void receive();
    void send(quint32 opcode, const QByteArray &payload);
    void publish();

    QLocalSocket socket;
    QTimer timer;
    QByteArray input;
    QString id, details = "Browsing the library";
    qint64 started = 0;
    int endpoint = 0;
    bool ready = false;
};
