#include "discord.h"
#include "discord_icons.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalBlocker>
#include <QUuid>
#include <QtEndian>
#include <algorithm>

namespace {
QByteArray json(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

QString gameIcon(quint64 id) {
    if ((id >> 32) != 0x00050000 || !std::ranges::binary_search(discordIcons, quint32(id))) return {};
    return QStringLiteral(
               "https://raw.githubusercontent.com/gamalamzizz-dev/WiiUPresence-Icons/363f357397b7/icons/%1.png")
        .arg(QString::number(id, 16).rightJustified(16, '0').toUpper());
}
} // namespace

DiscordPresence::DiscordPresence() {
    browse();
    timer.setSingleShot(true);
    socket.setReadBufferSize(65544);
    connect(&timer, &QTimer::timeout, this, [this] {
        if (socket.state() == QLocalSocket::UnconnectedState) connectNext();
        else retry();
    });
    connect(&socket, &QLocalSocket::connected, this,
            [this] { send(0, json({{"v", 1}, {"client_id", applicationId}})); });
    connect(&socket, &QLocalSocket::readyRead, this, &DiscordPresence::receive);
    connect(&socket, &QLocalSocket::disconnected, this, &DiscordPresence::retry);
    connect(&socket, &QLocalSocket::errorOccurred, this, &DiscordPresence::retry);
}

DiscordPresence::~DiscordPresence() { setEnabled(false); }

void DiscordPresence::setEnabled(bool value) {
    if (value == on) return;
    on = false;
    retry();
    timer.stop();
    endpoint = 0;
    if (!value) return;
    on = true;
    connectNext();
}

void DiscordPresence::connectNext() {
#ifdef Q_OS_WIN
    // Discord listens on named pipes, which QLocalSocket finds by name.
    if (endpoint < 10) {
        timer.start(5000);
        socket.connectToServer("discord-ipc-" + QString::number(endpoint++));
        return;
    }
#else
    const QString root = qEnvironmentVariable("XDG_RUNTIME_DIR", QDir::tempPath());
    const QStringList folders = {root, root + "/app/com.discordapp.Discord", root + "/snap.discord"};
    while (endpoint < folders.size() * 10) {
        const int index = endpoint++;
        const QString path = folders[index / 10] + "/discord-ipc-" + QString::number(index % 10);
        if (!QFileInfo::exists(path)) continue;
        timer.start(5000);
        socket.connectToServer(path);
        return;
    }
#endif
    endpoint = 0;
    timer.start(10000);
}

void DiscordPresence::retry() {
    ready = false;
    input.clear();
    const QSignalBlocker blocker(socket);
    socket.abort();
    if (on) timer.start(0);
}

void DiscordPresence::browse() {
    game = 0;
    started = 0;
    details = "Browsing the library";
    if (ready) publish();
}

void DiscordPresence::play(const QString &title, quint64 titleId) {
    game = titleId;
    started = QDateTime::currentSecsSinceEpoch();
    details = title.isEmpty() ? "Playing a Wii U game" : title;
    if (details.size() < 2) details.prepend("Playing ");
    details.truncate(128);
    if (details.back().isHighSurrogate()) details.chop(1);
    if (ready) publish();
}

void DiscordPresence::publish() {
    const QString cafe = "https://raw.githubusercontent.com/sunryze-git/rpxrecomp/main/docs/discord/cafe.png";
    const QString image = gameIcon(game);
    QJsonObject assets{{"large_image", cafe}, {"large_text", "Cafe"}};
    if (!image.isEmpty()) {
        assets = {{"large_image", image}, {"large_text", details}, {"small_image", cafe}, {"small_text", "Cafe"}};
    }
    QJsonObject activity{{"name", "Cafe"}, {"details", details}, {"assets", assets}};
    if (started) activity["timestamps"] = QJsonObject{{"start", started}};
    QJsonObject args{{"pid", QCoreApplication::applicationPid()}, {"activity", activity}};
    send(
        1,
        json({{"cmd", "SET_ACTIVITY"}, {"args", args}, {"nonce", QUuid::createUuid().toString(QUuid::WithoutBraces)}}));
}

void DiscordPresence::send(quint32 opcode, const QByteArray &payload) {
    QByteArray frame(8, Qt::Uninitialized);
    qToLittleEndian(opcode, frame.data());
    qToLittleEndian(quint32(payload.size()), frame.data() + 4);
    socket.write(frame + payload);
}

void DiscordPresence::receive() {
    input += socket.readAll();
    while (input.size() >= 8) {
        const auto opcode = qFromLittleEndian<quint32>(input.constData());
        const auto length = qFromLittleEndian<quint32>(input.constData() + 4);
        if (length > 65536 || opcode == 2) return retry();
        if (input.size() < 8 + length) return;
        const QByteArray payload = input.mid(8, length);
        input.remove(0, 8 + length);
        if (opcode == 3) send(4, payload);
        if (opcode == 1 && !ready && QJsonDocument::fromJson(payload).object()["evt"] == "READY") {
            timer.stop();
            endpoint = 0;
            ready = true;
            publish();
        }
    }
}
