#include "catalog_server.h"
#include "modcatalog.h"
#include "modstore.h"
#include "qt_write.h"
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDirIterator>
#include <QFile>
#include <QTemporaryDir>
#include <cassert>
#include <csignal>
#ifdef __linux__
#include <sys/resource.h>
#endif

namespace {
const QString &game = catalog_game;

template<class Condition>
void until(Condition condition) {
    for (QDeadlineTimer limit(10'000); !condition();) {
        assert(!limit.hasExpired());
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 50);
    }
}

Files tree(const QString &folder) {
    Files files;
    QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QFile file(it.next());
        assert(file.open(QIODevice::ReadOnly));
        files[QDir(folder).relativeFilePath(file.fileName())] = file.readAll();
    }
    return files;
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir scratch;
    assert(scratch.isValid());
    const QString root = scratch.filePath("mods");
    qputenv("RECOMP_NAND", scratch.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", scratch.filePath("config").toUtf8());
    qputenv("RECOMP_MODS_DIR", root.toUtf8());
    qputenv("CAFE_PACKAGE_ROOT", scratch.path().toUtf8());
    qputenv("CAFE_BUILD_ROOT", scratch.path().toUtf8());
    ModStore store;
    Server server;
    ModCatalog catalog;
    catalog.setSource(server.url() + "index.json", server.url());
    QObject::connect(&catalog, &ModCatalog::downloaded, &store,
                     [&](const QString &folder) { store.importMod(folder); });

    const auto serve = [&](const QString &id, const Files &files) {
        for (const auto &[path, data] : files.asKeyValueRange())
            server.files["/" + commit + "/mods/" + id + "/" + path] = data;
    };
    const auto load = [&](const QByteArray &data) {
        server.files["/index.json"] = data;
        catalog.load();
        until([&] { return !catalog.loading(); });
        return catalog.loadError();
    };
    const auto install = [&](const QString &id) {
        catalog.install(id, root);
        until([&] { return catalog.installing().isEmpty(); });
        // Nothing is left of a download, however it ended.
        assert(QDir(root).entryList({".*"}, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
        return catalog.error();
    };

    // Nothing connects before someone asks.
    for (int n = 0; n < 5; ++n) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    assert(server.requests.isEmpty() && !catalog.loaded() && catalog.modsForTitle(game).isEmpty());

    Files files{{"mod.toml", manifest("a-mod", "1.0.0")},
                {"content/a #1%.txt", "odd name"},
                {"content/empty", ""},
                {"content/big", QByteArray(3'000'000, 'x')}};
    for (int n = 0; n < 20; ++n) files[QString("content/many/%1").arg(n)] = QByteArray::number(n);
    serve("a-mod", files);
    assert(load(index({listed("a-mod", "1.0.0", files)})).isEmpty() && catalog.loaded());
    assert(server.requests == QStringList{"/index.json"});
    const auto shown = catalog.modsForTitle(game.toUpper());
    assert(shown.size() == 1 && shown[0].toMap()["name"] == "Mod a-mod" && shown[0].toMap()["files"] == files.size());
    assert(catalog.modsForTitle("0005000012340001").isEmpty());
    assert(install("a-mod").isEmpty() && store.succeeded() && catalog.received() == catalog.total());
    assert(tree(root + "/a-mod") == files);

    // An update replaces it.
    files["mod.toml"] = manifest("a-mod", "1.1.0");
    files.remove("content/many/3");
    serve("a-mod", files);
    assert(load(index({listed("a-mod", "1.1.0", files)})).isEmpty() && install("a-mod").isEmpty());
    Files installed = tree(root + "/a-mod");
    assert(installed.remove("mod.toml.previous") && installed == files);

    // From here on nothing may change what is installed.
    const Files before = tree(root);
    const auto unchanged = [&] { return tree(root) == before; };
    const auto refuses = [&](const Files &told, const Files &sent, const QString &message,
                             const QString &version = "2.0.0") {
        serve("a-mod", sent);
        assert(load(index({listed("a-mod", version, told)})).isEmpty() && catalog.modsForTitle(game).size() == 1);
        const QString error = install("a-mod");
        if (!error.contains(message)) qFatal("%s", qPrintable(error));
        assert(unchanged());
    };
    Files next = files;
    next["mod.toml"] = manifest("a-mod", "2.0.0");
    Files other = next;
    other["content/big"][5] = 'y';
    refuses(next, other, "content/big is not the file");
    other["content/big"] = next["content/big"] + "more";
    refuses(next, other, "content/big is not the file");
    other["content/big"] = "less";
    refuses(next, other, "content/big is not the file");
    refuses(next, next, "not the one that the list describes", "2.0.1");
    other = {{"mod.toml", manifest("b-mod", "2.0.0")}};
    refuses(other, other, "not the one that the list describes");
    other = {{"mod.toml", "[mod]\nid = A\n"}};
    refuses(other, other, "not the one that the list describes");
    other = {{"mod.toml", manifest("a-mod", "2.0.0", "plugin = \"p\"\n")}, {"p", "code"}};
    refuses(other, other, "native code");
    other = {{"mod.toml", manifest("a-mod", "2.0.0", "code_hooks = [02001000]\n")}};
    refuses(other, other, "native code");
    other = {{"mod.toml", manifest("a-mod", "2.0.0")}, {"a", "file"}, {"a/b", "in it"}};
    refuses(other, other, "Could not save a/b");
    server.files.remove("/" + commit + "/mods/a-mod/content/empty");
    refuses(next, {}, "not available");
    serve("a-mod", next);

    // A manifest for other games than the list says.
    other = next;
    other["mod.toml"] = QByteArray(next["mod.toml"]).replace(game.toUtf8(), "0005000099999999");
    refuses(other, other, "not the one that the list describes");
#ifdef __linux__
    // A disk without room, which a limit on the size of a file stands for. The last few bytes fail only on closing.
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit before_limit;
    assert(!getrlimit(RLIMIT_FSIZE, &before_limit));
    for (const rlim_t room : {rlim_t(1'000'000), rlim_t(next["content/big"].size() - 1)}) {
        const rlimit small{room, before_limit.rlim_max};
        assert(!setrlimit(RLIMIT_FSIZE, &small));
        refuses(next, next, "Is the disk full?");
    }
    assert(!setrlimit(RLIMIT_FSIZE, &before_limit));
#endif
    serve("a-mod", next);

    // The file is shorter than the list says, but its hash is right.
    QJsonObject longer = listed("a-mod", "2.0.0", next);
    QJsonArray sizes = longer["files"].toArray();
    QJsonObject first = sizes[0].toObject();
    first["size"] = first["size"].toInt() + 1;
    sizes[0] = first;
    longer["files"] = sizes;
    assert(load(index({longer})).isEmpty());
    assert(install("a-mod").contains("not the file that the list describes") && unchanged());

    // A list that names a mod twice offers the first, and installs what it offers.
    assert(load(index({listed("a-mod", "2.0.0", next), listed("a-mod", "3.0.0", next, "0005000012340001")})).isEmpty());
    assert(catalog.skipped() == 1 && catalog.modsForTitle("0005000012340001").isEmpty() &&
           catalog.modsForTitle(game).size() == 1);

    // Whatever a signal's receiver does, one download at a time ends cleanly.
    assert(load(index({listed("a-mod", "2.0.0", next)})).isEmpty());
    for (const auto signal : {&ModCatalog::changed, &ModCatalog::progressed}) {
        const auto link = QObject::connect(&catalog, signal, &catalog, [&] { catalog.cancel(); });
        assert(install("a-mod").isEmpty() && unchanged());
        QObject::disconnect(link);
    }
    {
        int again = 0;
        const auto link =
            QObject::connect(&catalog, &ModCatalog::failed, &catalog, [&](const QString &, const QString &id) {
                if (++again < 3) catalog.install(id, root);
            });
        server.status = 500;
        assert(install("a-mod").contains("not available") && again == 3 && unchanged());
        server.status = 200;
        QObject::disconnect(link);
    }
    {
        ModCatalog nested;
        nested.setSource(server.url() + "index.json", server.url());
        nested.load();
        until([&] { return nested.loaded(); });
        int times = 0;
        QObject::connect(&nested, &ModCatalog::downloaded, &nested, [&](const QString &, const QString &id) {
            ++times;
            nested.load();
            nested.install(id, root);
            nested.cancel();
        });
        nested.install("a-mod", root);
        until([&] { return nested.installing().isEmpty(); });
        assert(times == 1 && !nested.loading() && unchanged());
    }

    {
        // The next download, started while the last one is handed over, goes on.
        serve("b-mod", {{"mod.toml", manifest("b-mod", "1.0.0")}});
        ModCatalog queue;
        queue.setSource(server.url() + "index.json", server.url());
        assert(load(index({listed("a-mod", "2.0.0", next),
                           listed("b-mod", "1.0.0", {{"mod.toml", manifest("b-mod", "1.0.0")}})}))
                   .isEmpty());
        queue.load();
        until([&] { return queue.loaded(); });
        QStringList got;
        QObject::connect(&queue, &ModCatalog::downloaded, &queue, [&](const QString &folder, const QString &id) {
            got << id;
            if (id != "a-mod") return;
            queue.cancel();
            queue.install("b-mod", root);
            assert(QFile::exists(folder + "/mod.toml"));
        });
        queue.install("a-mod", root);
        until([&] { return queue.installing().isEmpty(); });
        assert((got == QStringList{"a-mod", "b-mod"}) && queue.error().isEmpty() && unchanged());
    }

    // The server fails after the list was loaded.
    assert(load(index({listed("a-mod", "2.0.0", next)})).isEmpty());
    for (const auto &[status, message] : {std::pair{429, "busy"}, {500, "not available"}, {302, "not available"}}) {
        server.status = status;
        assert(install("a-mod").contains(message) && catalog.failedId() == "a-mod" && unchanged());
        assert(load(server.files["/index.json"]).contains(message) && catalog.modsForTitle(game).size() == 1);
    }
    // The page of an error does not end. An empty file would end, and the download with it.
    Files without_empty = next;
    without_empty.remove("content/empty");
    server.status = 200;
    assert(load(index({listed("a-mod", "2.0.0", without_empty)})).isEmpty());
    server.silent = true;
    server.status = 500;
    assert(install("a-mod").contains("not available") && unchanged());
    assert(load(server.files["/index.json"]).contains("not available"));
    server.release();
    server.status = 200;
    assert(load(index({listed("a-mod", "2.0.0", next)})).isEmpty());
    // The page of an error is longer than the file.
    server.files["/" + commit + "/mods/a-mod/content/empty"] = "Too many requests";
    server.status = 429;
    assert(install("a-mod").contains("busy") && unchanged());
    server.status = 200;
    serve("a-mod", next);
    assert(!server.requests.contains("/elsewhere") && !server.packed);
    // A failed download does not hide that the list is an old one, nor the other way around.
    const QByteArray list = server.files["/index.json"];
    assert(load("no list").contains("damaged") && catalog.error().isEmpty());
    server.status = 500;
    assert(install("a-mod").contains("not available") && catalog.loadError().contains("damaged"));
    server.status = 200;
    assert(load(list).isEmpty());

    // Cancel, and closing Cafe, halfway.
    server.silent = true;
    catalog.install("a-mod", root);
    until([&] { return catalog.received() > 0; });
    catalog.load(); // Waits for its turn.
    catalog.install("a-mod", root);
    assert(!catalog.loading() && catalog.installing() == "a-mod");
    catalog.cancel();
    assert(catalog.installing().isEmpty() && catalog.error().isEmpty() && unchanged());
    server.silent = false;
    {
        ModCatalog closing;
        closing.setSource(server.url() + "index.json", server.url());
        closing.load();
        until([&] { return closing.loaded(); });
        server.silent = true;
        closing.install("a-mod", root);
        until([&] { return closing.received() > 0; });
    }
    assert(unchanged());
    {
        ModCatalog closing;
        closing.setSource(server.url() + "index.json", server.url());
        closing.load();
    }
    server.silent = false;

    // Lists that cannot be used keep the last good one.
    assert(load("no list").contains("damaged") && load("{}").contains("damaged") &&
           load("{\"format\": 1, \"mods\": []}").contains("damaged"));
    assert(load("{\"format\": 2}").contains("newer version of Cafe"));
    assert(load(QByteArray(20'000'001, ' ')).contains("too large"));
    assert(catalog.modsForTitle(game).size() == 1);

    // Mods that break a rule are left out of the list.
    const auto good = listed("a-mod", "2.0.0", {{"mod.toml", "text"}});
    const auto changed = [&](const QString &key, const QJsonValue &value) {
        auto mod = good;
        mod[key] = value;
        return mod;
    };
    QJsonArray bad{changed("id", "../a"),
                   changed("id", "A"),
                   changed("id", "-a"),
                   changed("id", "a\n"),
                   changed("version", "1.0"),
                   changed("version", "1.02.0"),
                   changed("title_ids", QJsonArray{"000500001234000A"}),
                   changed("title_ids", QJsonArray{game, 5}),
                   listed("a-mod", "2.0.0", {{"MOD.toml", "text"}}),
                   changed("version", 1),
                   changed("files", QJsonArray{}),
                   listed("a-mod", "2.0.0", {{"other", "text"}}),
                   3};
    for (const QString path : {"../a", "/a", "a/../b", "a//b", "a/", "", ".", "a\\b", "C:a", "a\nb", "a.", "a /b", "a?",
                               "MOD.toml", "CON", "a/nul.txt"})
        bad << listed("a-mod", "2.0.0", {{"mod.toml", "text"}, {path, "text"}});
    for (const auto &[key, value] :
         {std::pair<QString, QJsonValue>{"size", -1}, {"size", 100'000'001}, {"size", "5"}, {"sha256", "ab"}}) {
        auto file = good["files"][0].toObject();
        file[key] = value;
        bad << changed("files", QJsonArray{file});
    }
    Files many;
    for (int n = 0; n < 2'000; ++n) many[QString::number(n)] = "";
    many["mod.toml"] = "";
    bad << listed("a-mod", "2.0.0", many);
    for (const auto &mod : bad) {
        assert(load(index({mod})).isEmpty() && catalog.skipped() == 1);
        if (!catalog.modsForTitle(game).isEmpty())
            qFatal("%s", QJsonDocument(mod.toObject()).toJson().left(400).constData());
    }
    assert(load(index({good, bad[0], bad[1]})).isEmpty() && catalog.skipped() == 2 &&
           catalog.modsForTitle(game).size() == 1);
    many.remove("0");
    assert(load(index({listed("a-mod", "2.0.0", many)})).isEmpty() && catalog.modsForTitle(game).size() == 1 &&
           !catalog.skipped());
    // A source that is no web page is not offered.
    assert(load(index({changed("source", "file:///etc")})).isEmpty() &&
           catalog.modsForTitle(game)[0].toMap()["source"] == "");

    // What does not work here says so.
    const auto only = [&](const QJsonObject &mod) {
        assert(load(index({mod})).isEmpty() && catalog.modsForTitle(game).size() == 1);
        return catalog.modsForTitle(game)[0].toMap();
    };
    const QString ours(64, 'a'), theirs(64, 'b');
    assert(!only(changed("programs", QJsonArray{theirs}))["otherVersion"].toBool()); // The game was never compiled.
    const QString bundle = scratch.path() + "/bundles/" + game;
    write(bundle + "/game.so", "");
    write(bundle + "/game.sources", ours.toUtf8() + "  /game.rpx\n");
    assert(only(changed("programs", QJsonArray{theirs}))["otherVersion"].toBool());
    assert(!only(changed("programs", QJsonArray{theirs, ours}))["otherVersion"].toBool() &&
           !only(good)["otherVersion"].toBool());
    for (const auto &[own, older] : {std::pair<QString, bool>{"v1.9.0", true},
                                     {"1.9.9-3-gabc", true},
                                     {"v1.10.0", false},
                                     {"v2.0.0", false},
                                     {"74017ac6", false},
                                     {"unknown", false}}) {
        app.setApplicationVersion(own);
        assert(only(changed("min_cafe", "1.10.0"))["needsCafe"].toBool() == older && !only(good)["needsCafe"].toBool());
    }

    // Without a connection.
    server.close();
    catalog.load();
    until([&] { return !catalog.loading(); });
    assert(catalog.loadError() == "Check your internet connection" && unchanged());
    std::puts("modcatalog: ok");
}
