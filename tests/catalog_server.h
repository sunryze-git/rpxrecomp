// A catalog of mods on this machine, for the tests.
#pragma once
#include <QCryptographicHash>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <cassert>

const QString catalog_game = "0005000012340000", commit = QString(40, 'c');

// Answers each request with the bytes of its path, or 404.
struct Server : QTcpServer {
    QHash<QString, QByteArray> files;
    QStringList requests;
    int status = 200;
    bool packed = false; // Whether a request allowed a compressed answer.
    bool silent = false; // Sends the headers and half of the file, and the rest on release().
    QList<std::pair<QPointer<QTcpSocket>, QByteArray>> held;

    Server() {
        assert(listen(QHostAddress::LocalHost));
        connect(this, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *socket = nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                const QByteArray request = socket->peek(65536);
                if (!request.contains("\r\n\r\n")) return;
                socket->readAll();
                packed |= !request.toLower().contains("accept-encoding: identity");
                const QString path = QUrl::fromPercentEncoding(request.split(' ')[1]);
                requests << path;
                const QByteArray body = files.value(path);
                const int code = files.contains(path) ? status : 404;
                socket->write("HTTP/1.1 " + QByteArray::number(code) +
                              " x\r\nLocation: /elsewhere\r\nConnection: close\r\nContent-Length: " +
                              QByteArray::number(body.size()) + "\r\n\r\n" + body.first(body.size() / 2));
                held << std::pair{socket, body.sliced(body.size() / 2)};
                if (!silent) release();
            });
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        });
    }
    void release() {
        silent = false;
        for (const auto &[socket, rest] : std::exchange(held, {})) {
            if (!socket) continue;
            socket->write(rest);
            socket->disconnectFromHost();
        }
    }
    QString url() const { return "http://127.0.0.1:" + QString::number(serverPort()) + "/"; }
};

inline QByteArray manifest(const QString &id, const QString &version, const QByteArray &more = {},
                           const QString &game = catalog_game) {
    return QString("[mod]\nid = \"%1\"\nversion = \"%2\"\ntitle_ids = [\"%3\"]\n").arg(id, version, game).toUtf8() +
           more;
}

using Files = QMap<QString, QByteArray>;
inline QJsonObject listed(const QString &id, const QString &version, const Files &files,
                          const QString &game = catalog_game) {
    QJsonArray list;
    for (const auto &[path, data] : files.asKeyValueRange())
        list << QJsonObject{{"path", path},
                            {"size", data.size()},
                            {"sha256", QString(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex())}};
    return {{"id", id},
            {"version", version},
            {"name", "Mod " + id},
            {"title_ids", QJsonArray{game}},
            {"files", list},
            {"source", "https://example.com/"},
            {"summary", "Words"},
            {"changes", QJsonArray{"hud"}}};
}

inline QByteArray index(const QJsonArray &mods) {
    return QJsonDocument(QJsonObject{{"format", 1}, {"commit", commit}, {"mods", mods}}).toJson();
}
