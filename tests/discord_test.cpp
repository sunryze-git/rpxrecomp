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
    const auto library = activity();
    assert(library["name"] == "Cafe" && library["details"] == "Browsing the library" &&
           !library.contains("timestamps"));
    const auto fallback = library["assets"].toObject();
    assert(fallback["large_image"] ==
               "https://raw.githubusercontent.com/sunryze-git/rpxrecomp/main/docs/discord/cafe.png" &&
           !fallback.contains("small_image"));
    peer->write(QByteArray::fromHex("03000000 02000000") + "{}");
    readFrame(peer, 4);
    presence.play("Test 🎮", 0x000500001010ec00);
    const auto playing = activity();
    assert(playing["details"] == "Test 🎮" && playing["timestamps"].toObject()["start"].toInteger() > 0);
    const auto assets = playing["assets"].toObject();
    assert(assets["large_image"].toString().endsWith("/icons/000500001010EC00.png") &&
           assets["large_text"] == "Test 🎮");
    assert(assets["small_image"] == fallback["large_image"] && assets["small_text"] == "Cafe");
    peer->abort();
    peer = accept();
    assert(activity() == playing);
    presence.play("Second game", 0x0005000010176900);
    assert(activity()["assets"].toObject()["large_image"].toString().endsWith("/icons/0005000010176900.png"));
    presence.play("Unlisted game", 0x0005000010ffffff);
    assert(activity()["assets"].toObject() == fallback);
    presence.play("Other title type", 0x0005000e1010ec00);
    assert(activity()["assets"].toObject() == fallback);
    presence.play({}, 0);
    assert(activity()["details"] == "Playing a Wii U game");
    // Back in the library, the title and its time go.
    presence.play("Test", 0x000500001010ec00);
    assert(activity()["assets"].toObject().contains("small_image"));
    presence.browse();
    const auto browsing = activity();
    assert(browsing == library);
    presence.setEnabled(false);
    assert(QTest::qWaitFor([&] { return peer->state() == QLocalSocket::UnconnectedState; }, 2000));
}
