// Command-line access to the same console services as the desktop frontend.
#include "consolestore.h"
#include "modstore.h"
#include "nandstore.h"
#include "shadercache.h"
#include "titlecatalog.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <cstdio>

namespace {
constexpr char usage[] = "usage: rpxrecomp console status\n"
                         "       rpxrecomp console settings [key value]\n"
                         "       rpxrecomp console backup [title-id [label]]\n"
                         "       rpxrecomp console cache [clear]\n"
                         "       rpxrecomp console mods list [title-id]\n"
                         "       rpxrecomp console mods import <folder> [title-id]\n"
                         "       rpxrecomp console mods enable <mod-id> [--agree-plugin <hash>]\n"
                         "       rpxrecomp console mods disable | remove <mod-id>\n"
                         "       rpxrecomp console mods choose <mod-id> [option preset]\n";

int reply(const QJsonObject &result) {
    puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    return 0;
}

int fail(const QString &error) {
    std::fprintf(stderr, "%s\n", qPrintable(error));
    return 1;
}

bool titleId(const QString &id) {
    static const QRegularExpression valid(R"(^[0-9a-fA-F]{16}\z)");
    return valid.match(id).hasMatch();
}

int titles(bool json) {
    const QString nand = NandStore::location();
    QJsonArray games;
    for (const auto &game : catalog::games(nand)) {
        if (!json) {
            puts(qPrintable(game.id));
            continue;
        }
        const auto info = catalog::metadata(game.directory + "/meta");
        const auto extra = catalog::extras(nand, game.id.toULongLong(nullptr, 16));
        games.append(QJsonObject{{"id", game.id},
                                 {"name", info.name},
                                 {"code", info.code},
                                 {"update", extra.update},
                                 {"version", int(extra.version)},
                                 {"dlc", extra.dlc}});
    }
    return json ? reply({{"games", games}}) : 0;
}

int mods(const QStringList &args) {
    ModStore store;
    const QString action = args.value(0), id = args.value(1);
    if (action == "list" && (args.size() == 1 || (args.size() == 2 && titleId(id)))) {
        return reply({{"mods", QJsonArray::fromVariantList(store.modsForTitle(id))},
                      {"warnings", QJsonArray::fromStringList(store.warnings())},
                      {"rebuild", QJsonArray::fromStringList(store.titlesNeedingRebuild())}});
    }
    if (id.isEmpty()) return fail(usage);
    if (action == "import" && (args.size() == 2 || (args.size() == 3 && titleId(args[2])))) {
        if (!store.importMod(id, args.value(2))) return fail(store.status());
        return reply({{"id", store.lastImported()}, {"message", store.status()}});
    }
    if (action == "enable" && (args.size() == 2 || (args.size() == 4 && args[2] == "--agree-plugin"))) {
        if (!store.setEnabled(id, true, args.value(3))) return fail(store.status());
    } else if (action == "disable" && args.size() == 2) {
        if (!store.setEnabled(id, false)) return fail(store.status());
    } else if (action == "remove" && args.size() == 2) {
        if (!store.removeMod(id)) return fail(store.status());
    } else if (action == "choose" && (args.size() == 2 || args.size() == 4)) {
        bool validOption, validPreset;
        const int option = args.value(2).toInt(&validOption), preset = args.value(3).toInt(&validPreset);
        if (args.size() == 4 && (!validOption || !validPreset || option < 0 || preset < 0)) return fail(usage);
        if (!(args.size() == 2 ? store.choose(id) : store.choose(id, option, preset))) return fail(store.status());
    } else return fail(usage);
    return reply({{"id", id}, {"message", store.status()}});
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments().mid(1);
    if (args == QStringList{"--help"} || args == QStringList{"-h"}) {
        std::fputs(usage, stdout);
        return 0;
    }
    const QString action = args.value(0);
    if (action == "titles" && (args.size() == 1 || (args.size() == 2 && args[1] == "--json")))
        return titles(args.size() == 2);
    if (action == "mods") return mods(args.mid(1));
    if (action == "settings" && (args.size() == 1 || args.size() == 3)) {
        ConsoleStore store;
        if (!store.exists()) return fail("Create the console storage first");
        if (args.size() == 3) {
            bool valid;
            const int value = args[2].toInt(&valid);
            if (!valid) return fail("Expected an integer setting value");
            if (!store.set(args[1], value)) return fail(store.problem());
        }
        return reply(QJsonObject::fromVariantMap(store.values()));
    }
    if (action == "cache" && (args.size() == 1 || (args.size() == 2 && args[1] == "clear"))) {
        ShaderCache cache;
        if (args.size() == 1) cache.refresh();
        else if (!cache.clear())
            return fail(cache.custom() ? "A custom cache is left alone" : "Could not clear the cache");
        return reply({{"custom", cache.custom()}, {"defaultBytes", cache.bytes()}});
    }
    if (args == QStringList{"status"}) {
        NandStore storage(nullptr, false);
        QJsonArray apps;
        for (const auto &title : NandStore::systemTitles(storage.dumpsPath()))
            apps.append(QJsonObject{{"id", title.id},
                                    {"name", title.name},
                                    {"label", title.label},
                                    {"installed", title.installed},
                                    {"buildable", title.buildable}});
        return reply({{"path", storage.path()},
                      {"initialized", storage.exists()},
                      {"complete", storage.complete()},
                      {"problem", storage.nandProblem()},
                      {"firmware", storage.hasFirmware()},
                      {"systemTitles", apps}});
    }
    if (action == "backup" && (args.size() == 1 || (args.size() <= 3 && titleId(args[1])))) {
        NandStore storage(nullptr, false);
        QObject::connect(&storage, &NandStore::finished, &app, &QCoreApplication::quit);
        storage.backupSaves(args.value(1).toLower(), args.value(2));
        if (storage.busy()) app.exec();
        if (!storage.succeeded()) return fail(storage.result());
        return reply({{"directory", storage.backupsPath()}, {"title", storage.backupId()}});
    }
    std::fputs(usage, stderr);
    return 2;
}
