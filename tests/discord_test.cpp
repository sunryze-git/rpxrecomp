#include "discord.h"
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QTemporaryDir>
#include <QtCore/qtestsupport_core.h>
#include <QtEndian>
#include <cassert>

static QJsonObject readFrame(QLocalSocket *peer, quint32 opcode) {
    assert(QTest::qWaitFor([&] { return peer->bytesAvailable() >= 8; }, 2000));
    const auto header = peer->read(8);
    assert(qFromLittleEndian<quint32>(header.data()) == opcode);
    const auto length = qFromLittleEndian<quint32>(header.data() + 4);
    assert(QTest::qWaitFor([&] { return peer->bytesAvailable() >= length; }, 2000));
    return QJsonDocument::fromJson(peer->read(length)).object();
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    assert(dir.isValid() && qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8()));
    QLocalServer server;
    assert(server.listen(dir.filePath("discord-ipc-1")));
    DiscordPresence presence;
    assert(!presence.enabled() && !server.hasPendingConnections());
    const QString id = DiscordPresence::applicationId;
    presence.setEnabled(true);
    auto accept = [&] {
        assert(QTest::qWaitFor([&] { return server.hasPendingConnections(); }, 2000));
        auto *peer = server.nextPendingConnection();
        const auto hello = readFrame(peer, 0);
        assert(hello["client_id"] == id && hello["v"].toInt() == 1);
        const auto ready = QByteArray::fromHex("01000000 0f000000") + R"({"evt":"READY"})";
        peer->write(ready.left(3));
        peer->flush();
        app.processEvents();
        peer->write(ready.mid(3));
        return peer;
    };
    auto *peer = accept();
    auto activity = [&] {
        const auto command = readFrame(peer, 1);
        assert(command["cmd"] == "SET_ACTIVITY" && !command["nonce"].toString().isEmpty());
        const auto args = command["args"].toObject();
        assert(args["pid"].toInteger() == app.applicationPid());
        return args["activity"].toObject();
    };
    assert(activity()["details"] == "Browsing the library");
    peer->write(QByteArray::fromHex("03000000 02000000") + "{}");
    readFrame(peer, 4);
    presence.play("Test 🎮");
    const auto playing = activity();
    assert(playing["details"] == "Test 🎮" && playing["timestamps"].toObject()["start"].toInteger() > 0);
    peer->abort();
    peer = accept();
    assert(activity() == playing);
    presence.play({});
    assert(activity()["details"] == "Playing a Wii U title");
    // Back in the library, the title and its time go.
    presence.browse();
    const auto browsing = activity();
    assert(browsing["details"] == "Browsing the library" && !browsing.contains("timestamps"));
    presence.setEnabled(false);
    assert(QTest::qWaitFor([&] { return peer->state() == QLocalSocket::UnconnectedState; }, 2000));
}
