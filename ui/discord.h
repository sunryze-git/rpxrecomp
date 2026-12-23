#pragma once
#include <QLocalSocket>
#include <QTimer>

class DiscordPresence : public QObject {
public:
    DiscordPresence();
    ~DiscordPresence() override;
    // Cafe's public application ID in the Discord Developer Portal.
    static constexpr const char *applicationId = "1581158702587580500";
    bool enabled() const { return on; }
    void setEnabled(bool value);
    void browse();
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
    QString details;
    qint64 started = 0;
    int endpoint = 0;
    bool on = false, ready = false;
};
