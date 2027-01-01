#include "cemurules.h"
#include "modstore.h"
#include "nandstore.h"
#include "qt_write.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QUrl>
#include <cassert>

namespace {
QByteArray read(const QString &path) {
    QFile file(path);
    assert(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

QVariantMap findMod(const ModStore &store, const QString &title, const QString &id) {
    for (const auto &item : store.modsForTitle(title))
        if (item.toMap()["id"] == id) return item.toMap();
    return {};
}

QStringList enabledMods(const ModStore &store, const QString &title) {
    QStringList ids;
    for (const auto &item : store.modsForTitle(title)) {
        const auto mod = item.toMap();
        if (mod["enabled"].toBool()) ids << mod["id"].toString();
    }
    return ids;
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir scratch;
    assert(scratch.isValid());
    qputenv("RECOMP_NAND", scratch.path().toUtf8());
    qputenv("CAFE_BUILD_ROOT", scratch.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", (scratch.path() + "/config").toUtf8());
    qunsetenv("RECOMP_MODS_DIR");
    ModStore store;
    assert(store.modsDir() == scratch.path() + "/mods");
    const QString root = scratch.path() + "/custom";
    qputenv("RECOMP_MODS_DIR", root.toUtf8());
    store.refresh();
    assert(store.modsDir() == root && !store.count());
    // Given mod folders, such as a catalog's, this only checks that Cafe imports each of them.
    if (argc > 1) {
        for (const QString &mod : app.arguments().mid(1))
            if (!store.importMod(mod)) qFatal("%s: %s", qPrintable(mod), qPrintable(store.status()));
        assert(store.count() == argc - 1);
        return 0;
    }

    const QString game = "000500001234abcd", other = "0005000012340000";
    const QString native = scratch.path() + "/Native";
    const QByteArray manifest =
        "# keep\n[mod] # settings\nname = \"Example\"\n\n  enabled  = false # keep\n"
        "title_ids = [\"000500001234ABCD\", \"0005000012340000\"]\npriority = -2\n"
        "refresh_hz = 120\nplugin = \"plugin.so\"\npatches = [\"patches.txt\"]\n"
        "code_hooks = [\"02001000\"]\n[data_patches]\n0x1000 = u8:255\n[extra]\nenabled = false\n";
    write(native + "/mod.toml", manifest);
    write(native + "/plugin.so", "elf");
    write(native + "/patches.txt", "[p]\nmoduleMatches=0\n");
    write(native + "/content/a/b", "one");
    write(native + "/content/c", "two");
    assert(QFile::link(native + "/content/c", native + "/link"));
    const QString url = QUrl::fromLocalFile(native).toString();
    assert(store.isModFolder(url) && !store.isModFolder(scratch.path()));
    assert(!store.importMod(scratch.path()) && !store.succeeded() && !store.status().isEmpty());
    assert(store.importMod(url) && store.succeeded() && store.titlesNeedingRebuild().isEmpty());
    assert(!QFileInfo::exists(root + "/Native/link"));
    assert(store.importMod(native) && QFileInfo::exists(root + "/Native-2/content/a/b"));
    assert(store.removeMod("Native-2") && !store.titleNeedsRebuild(game));
    write(root + "/plain/mod.toml", "[mod]\r\ntitle_ids = [\"000500001234abcd\"]\r\n");
    write(root + "/bad/mod.toml", "[mod]\nenabled = broken\n");
    store.refresh();
    assert(store.count() == 2 && store.warnings().size() == 1 && store.modsForTitle("").size() == 2);
    assert(store.modsForTitle(game.toUpper()).size() == 2 && enabledMods(store, game) == QStringList{"plain"});
    assert(store.modsForTitle(other).size() == 1 && store.modsForTitle("1234abcd").isEmpty());
    const auto info = store.modsForTitle(other).first().toMap();
    const QString elf = info["pluginHash"].toString();
    assert(info["id"] == "Native" && info["name"] == "Example" && info["dir"] == root + "/Native");
    assert(!info["enabled"].toBool() && info["priority"] == -2 && info["refreshHz"] == 120);
    assert((info["titleIds"].toStringList() == QStringList{game, other}));
    assert(info["contentFiles"] == 2 && info["dataPatchCount"] == 1 && info["codePatchCount"] == 1);
    assert(info["codeHookCount"] == 1 && info["hasPlugin"].toBool() && info["requiresRebuild"].toBool());
    assert(info["summary"].toString().contains("120 Hz") && info["summary"].toString().contains("2 content files"));
    assert(findMod(store, game, "plain")["summary"] == "No runtime or code changes");
    assert(store.setEnabled("plain", false) && store.titlesNeedingRebuild().isEmpty());
    assert(read(root + "/plain/mod.toml") == "[mod]\r\nenabled = false\r\ntitle_ids = [\"000500001234abcd\"]\r\n");
    assert(store.setEnabled("Native", true, elf) && enabledMods(store, game) == QStringList{"Native"});
    assert(read(root + "/Native/mod.toml") == QByteArray(manifest).replace("false # keep", "true # keep"));
    assert(store.titleNeedsRebuild(game.toUpper()) && store.titleNeedsRebuild(other));
    store.clearRebuildNeeded(game.toUpper());
    assert(store.titlesNeedingRebuild() == QStringList{other});
    // Undoing the change undoes the need.
    assert(store.setEnabled("Native", false) && store.titleNeedsRebuild(game) && !store.titleNeedsRebuild(other));
    assert(store.setEnabled("Native", true, elf) && !store.titleNeedsRebuild(game) && store.titleNeedsRebuild(other));
    store.clearRebuildNeeded("");
    assert(store.setEnabled("Native", false) && store.titleNeedsRebuild(game));
    // A restart of Cafe remembers it, and that a build ended it.
    assert(ModStore().titleNeedsRebuild(game) && ModStore().titlesNeedingRebuild() == (QStringList{other, game}));
    // Without the mods folder nothing is known of what the titles need, and a mod is not added to it.
    {
        assert(QFile::rename(root, root + "-away"));
        write(root, "a file");
        ModStore unread;
        assert(unread.folderProblem().startsWith("The mods folder " + root + " cannot be read because") &&
               unread.warnings().isEmpty());
        assert(!unread.titleNeedsRebuild(game) && unread.titlesNeedingRebuild().isEmpty());
        assert(!unread.importMod(native) && unread.status() == unread.folderProblem());
        assert(QFile::remove(root) && QFile::rename(root + "-away", root));
        unread.refresh();
        assert(unread.folderProblem().isEmpty() && unread.titleNeedsRebuild(game));
    }
    // Another open Cafe sees it when it looks again, before a game starts, and keeps what this one recorded.
    {
        ModStore second;
        store.clearRebuildNeeded("");
        assert(store.setEnabled("Native", true, elf) && second.titleNeedsRebuild(game));
        second.refresh();
        assert(second.titleNeedsRebuild(game) && enabledMods(second, game) == QStringList{"Native"});
        store.clearRebuildNeeded("");
        assert(second.setEnabled("Native", false) && second.titleNeedsRebuild(game) &&
               ModStore().titleNeedsRebuild(game));
        store.refresh();
        assert(store.titleNeedsRebuild(game) && enabledMods(store, game).isEmpty());
    }
    store.clearRebuildNeeded(game);
    assert(!ModStore().titleNeedsRebuild(game) && ModStore().titleNeedsRebuild(other));
    store.clearRebuildNeeded("");
    assert(ModStore().titlesNeedingRebuild().isEmpty());
    assert(read(root + "/Native/mod.toml") == manifest);
    assert(!store.importMod(root + "/bad") && !store.succeeded());
    assert(!store.removeMod("../Native") && !store.setEnabled("unknown", true));
    assert(QFile::link(native, root + "/outside"));
    store.refresh();
    assert(!store.removeMod("outside") && store.status().startsWith("Example is a link"));
    assert(!store.setEnabled("outside", true) && store.status().startsWith("Example is a link"));
    store.clearStatus();
    assert(store.status().isEmpty());
    assert(read(native + "/mod.toml") == manifest);
    write(scratch.path() + "/mod.toml", manifest);
    assert(!store.importMod(scratch.path()));

    store.clearRebuildNeeded("");
    const QString pack = scratch.path() + "/Pack";
    write(pack + "/rules.txt", "[Definition]\nname = Frame rate\ntitleIds = 0x000500001234ABCD, 0005000012340000\n"
                               "[Preset]\nname = Ignored\n");
    write(pack + "/shader_vs.txt", "shader");
    assert(store.isModFolder(pack) && !store.importMod(pack) && store.status().contains("shader", Qt::CaseInsensitive));
    write(pack + "/patches.txt", "patch");
    write(pack + "/patch_extra.asm", "other patch");
    write(pack + "/content/data", "payload");
    assert(store.importMod(pack) && store.titleNeedsRebuild(game) && store.titleNeedsRebuild(other));
    // The same name with other code is another mod.
    store.clearRebuildNeeded("");
    assert(store.removeMod("Pack") && store.titleNeedsRebuild(game));
    write(pack + "/patches.txt", "changed");
    assert(store.importMod(pack) && store.titleNeedsRebuild(game) && store.removeMod("Pack"));
    write(pack + "/patches.txt", "patch");
    assert(store.importMod(pack) && !store.titleNeedsRebuild(game));
    const auto imported = findMod(store, other, "Pack");
    assert(imported["name"] == "Frame rate" && imported["codePatchCount"] == 2 && imported["contentFiles"] == 1);
    assert(read(root + "/Pack/patch_extra.asm") == "other patch" && read(root + "/Pack/patches.txt") == "patch");
    assert(!QFileInfo::exists(root + "/Pack/shader_vs.txt") && findMod(store, game, "Pack")["leftOut"] == "shaders");
    store.clearRebuildNeeded("");
    assert(store.removeMod("Pack") && !QFileInfo::exists(root + "/Pack") && store.titleNeedsRebuild(game));
    const QString fallback = scratch.path() + "/Fallback";
    write(fallback + "/rules.txt", "[Definition]\ntitleIds = \n");
    write(fallback + "/content/data", "payload");
    assert(!store.importMod(fallback, "bad"));
    store.clearRebuildNeeded("");
    assert(store.importMod(fallback, game.toUpper()) && !store.titleNeedsRebuild(game));
    assert(enabledMods(store, game) == QStringList{"Fallback"});
    const auto content = findMod(store, game, "Fallback");
    assert(content["name"] == "Fallback" && content["titleIds"].toStringList() == QStringList{game});
    assert(!content["requiresRebuild"].toBool() && content["contentFiles"] == 1);
    assert(read(root + "/Fallback/content/data") == "payload");

    const QString hooks = scratch.path() + "/Hooks";
    write(hooks + "/mod.toml", "[mod]\ntitle_ids = [\"000500001234abcd\"]\n[code_hooks]\n02001000 = entry\n");
    assert(store.importMod(hooks) && store.titleNeedsRebuild(game));
    assert(findMod(store, game, "Hooks")["requiresRebuild"].toBool());
    store.clearRebuildNeeded("");
    assert(store.removeMod("Hooks") && store.titleNeedsRebuild(game));

    // A mod that names no game would never apply.
    const QString lost = scratch.path() + "/Lost";
    write(lost + "/mod.toml", "[mod]\nname = \"Lost\"\n");
    assert(!store.importMod(lost, game) && store.status().contains("title_ids") && !QFileInfo::exists(root + "/Lost"));
    write(root + "/Lost/mod.toml", "[mod]\nname = \"Lost\"\n");
    store.refresh();
    assert(store.warnings().filter("Lost/mod.toml: no title_ids").size() == 1);

    // Native mod referencing a symlinked patch file is rejected at import time.
    const QString symMod = scratch.path() + "/SymPatch";
    write(symMod + "/mod.toml", "[mod]\ntitle_ids = [\"000500001234abcd\"]\npatches = [\"p.txt\"]\n");
    write(scratch.path() + "/real_patch.txt", "[p]\nmoduleMatches=0\n");
    assert(QFile::link(scratch.path() + "/real_patch.txt", symMod + "/p.txt"));
    assert(!store.importMod(symMod) && !store.succeeded() && store.status().contains("symbolic link"));

    // The presets of a Cemu pack become options, and the chosen ones give the patches their values.
    const QString rate = scratch.path() + "/Rate";
    const auto pack_rules = [&](const QByteArray &rest) {
        write(rate + "/rules.txt",
              "\xEF\xBB\xBF[Definition]\r\nname = Rate ; comment\r\ntitleIds = 000500001234abcd\r\nversion = 6\r\n" +
                  rest);
    };
    pack_rules(
        "[Default]\n$fps:int = 60\n$mode = 0\n$aspect = 16/9\n$unused = 1\n"
        "[Preset]\nname = Normal\ncategory = Mode\n$mode = 0\n"
        "[Preset]\nName = Advanced\ncategory = Mode\n$mode = 1\n"
        "[Preset]\nname = 30 FPS\ncategory = \"Limit #1\"\ncondition = $mode == 0\n$fps = 30\n"
        "[Preset]\nname = 60 FPS\ncategory = \"Limit #1\"\ncondition = $mode == 0\nDefault = 1\n$fps = 60\n"
        "[Preset]\nname = 0x78 FPS\ncategory = \"Limit #1\"\ncondition = ($mode + 1) * 2 == 4\n$half = 0x3C\n$fps = $half * 2\n$unused = 2\n"
        "[Control]\nvsyncFrequency = ($fps > 60) * $fps\n[TextureRedefine]\nwidth = 1\n");
    write(rate + "/patch_rate.asm",
          "[p]\nmoduleMatches=0\n$own = 1\n0x1000 = .float $fps*$aspect ; not $unused\n0x1004 = .int $own\n");
    store.clearRebuildNeeded("");
    assert(!store.importMod(rate) && store.status().contains("$half") && !QFileInfo::exists(root + "/Rate"));
    write(rate + "/rules.txt", read(rate + "/rules.txt").replace("$half = 0x3C\n$fps = $half * 2", "$fps = 0x3C * 2"));
    assert(store.importMod(rate) && store.titleNeedsRebuild(game));
    const auto option = [&](int i) { return findMod(store, game, "Rate")["options"].toList().value(i).toMap(); };
    const auto manifest_of = [&] { return read(root + "/Rate/mod.toml"); };
    assert(findMod(store, game, "Rate")["options"].toList().size() == 2 &&
           findMod(store, game, "Rate")["leftOut"] == "texture rules");
    assert(option(0)["name"] == "Mode" &&
           option(0)["choices"].toStringList() == (QStringList{"Normal (default)", "Advanced"}));
    assert(option(1)["name"] == "Limit #1" &&
           option(1)["choices"].toStringList() == (QStringList{"30 FPS", "60 FPS (default)"}));
    assert(option(0)["current"] == 0 && option(1)["current"] == 1 && !option(1)["changed"].toBool());
    assert(manifest_of().endsWith("[presets]\n$aspect = 1.7777777777777777\n$fps = 60\n") &&
           !manifest_of().contains("refresh_hz"));
    // Another value asks for a compile, and going back does not.
    store.clearRebuildNeeded("");
    assert(store.choose("Rate", 1, option(1)["ids"].toList()[0].toInt()) && store.status().isEmpty() &&
           store.titleNeedsRebuild(game));
    assert(option(1)["current"] == 0 && option(1)["changed"].toBool() && manifest_of().contains("\n$fps = 30\n"));
    assert(store.choose("Rate", 1, 3) && !store.titleNeedsRebuild(game) && !option(1)["changed"].toBool());
    // One choice can hide another. The refresh rate follows, and what the user wrote stays.
    write(root + "/Rate/mod.toml", manifest_of()
                                       .replace("enabled = true", "enabled = true # mine\r\npriority = 4")
                                       .replace("$fps = 60", "$fps = 60 # rate\n# keep"));
    assert(store.choose("Rate", 0, 1) && option(1)["choices"].toStringList() == QStringList{"0x78 FPS (default)"});
    assert(manifest_of().contains("$fps = 120 # rate\n# keep\n") && findMod(store, game, "Rate")["refreshHz"] == 120);
    assert(findMod(store, game, "Rate")["priority"] == 4 && manifest_of().contains("# mine\r\n"));
    assert(ModStore().titleNeedsRebuild(game) &&
           findMod(ModStore(), game, "Rate")["options"] == findMod(store, game, "Rate")["options"]);
    // Without a refresh rate its line goes, but not what the user wrote behind it.
    write(root + "/Rate/mod.toml", manifest_of().replace("refresh_hz = 120", "refresh_hz = 120 # my display"));
    assert(store.choose("Rate", 0, 0) && !manifest_of().contains("refresh_hz") &&
           manifest_of().contains("\n# my display\n"));
    assert(store.choose("Rate", 0, 1) && manifest_of().contains("refresh_hz = 120\n") &&
           manifest_of().contains("\n# my display\n"));
    // A preset that is hidden or of another option makes place for the default.
    assert(store.choose("Rate", 1, 2) && manifest_of().contains("$fps = 120 #") && store.choose("Rate", 1, 0) &&
           option(1)["current"] == 0);
    assert(!store.choose("Rate", 2, 0) && !store.status().isEmpty() && !store.choose("none", 0, 0));
    assert(store.choose("Rate") && !store.titleNeedsRebuild(game) && option(0)["current"] == 0 &&
           option(1)["current"] == 1);
    assert(findMod(store, game, "Rate")["refreshHz"] == 0 && manifest_of().count("[presets]") == 1 &&
           manifest_of().count("$fps") == 1);
    // Off, it can be changed too, and asks for a compile only once it is on.
    assert(store.setEnabled("Rate", false));
    store.clearRebuildNeeded("");
    assert(store.choose("Rate", 1, 2) && !store.titleNeedsRebuild(game) && store.setEnabled("Rate", true) &&
           store.titleNeedsRebuild(game));
    // Choices that somebody broke by hand fall back to the defaults.
    write(root + "/Rate/mod.toml", manifest_of().replace("presets = [", "presets = [x, 99999999999, 7, "));
    store.refresh();
    assert(option(0)["current"] == 0 && option(1)["current"] == 1 && store.removeMod("Rate"));
    write(rate + "/patch_rate.asm", "[p]\nmoduleMatches=0\n0x1000 = .float $fps\n");
    // A pack that Cafe cannot read is refused with the reason, and leaves nothing behind.
    const QByteArray head = "[Default]\n$fps = 60\n[Preset]\nname = A\ncategory = C\n";
    for (const auto &[text, reason] : std::initializer_list<std::pair<QByteArray, QString>>{
             {head + "$fps = $gone\n", "$gone"},
             {head + "$fps = $fps\n", "$fps = $fps"},
             {head + "$fps = 1/0\n", "1/0"},
             {head + "$fps = (1\n", "(1"},
             {head + "$fps = 1 2\n", "1 2"},
             {head + "$fps =\n", "$fps"},
             {head + "$other = 1\n", "[Default]"},
             {head + "$f-s = 1\n", "$f-s"},
             {head + "condition = $gone\n", "$gone"},
             {head + "condition = $fps ==\n", "condition"},
             {head + "$fps = " + QByteArray(1000, '(') + "1" + QByteArray(1000, ')') + "\n", "Cannot work out"},
             {head + "$fps = 0x8000000000000000\n", "0x8"},
             {head + "[Control]\nvsyncFrequency = $fps * 100\n", "vsyncFrequency"},
             {"", "$fps"}}) {
        pack_rules(text);
        const int count = store.count();
        assert(!store.importMod(rate) && store.status().contains(reason) && store.count() == count);
        assert(QDir(root).entryList({"Rate*", ".import-*"}, QDir::Dirs | QDir::Hidden).isEmpty());
    }
    // As in Cemu: a preset without a name is skipped, conditions count in whole numbers, a leading zero is
    // hexadecimal, and presets that hide each other come to an end.
    pack_rules(
        "[Default]\n$fps = 010 + -0x02\n$a = 0\n$b = 0\n[Preset]\ncategory = C\n$fps = 1\n"
        "[Preset]\nname = One\ncategory = A\ncondition = $b == 0\n$a = 1.9\n[Preset]\nname = Two\ncategory = A\n$a = 0\n"
        "[Preset]\nname = One\ncategory = B\ncondition = $a == 1\n$b = 1\n[Preset]\nname = Two\ncategory = B\n$b = 0\n");
    assert(store.importMod(rate) && manifest_of().contains("$fps = 14\n") &&
           findMod(store, game, "Rate")["options"].toList().size() == 2);
    assert(store.removeMod("Rate"));
    // A category that is hidden as a whole keeps its choice, but what is visible goes first.
    pack_rules("[Default]\n$fps = 1\n$m = 0\n[Preset]\nname = X\ncategory = Hidden\ncondition = $m == 1\n$fps = 2\n"
               "[Preset]\nname = Y\ncategory = Shown\n$fps = 3\n[Preset]\nname = Z\ncategory = Shown\n$m = 0\n");
    assert(store.importMod(rate) && manifest_of().contains("$fps = 3\n") &&
           option(0)["choices"].toStringList().isEmpty());
    assert(store.choose("Rate", 1, 2) && manifest_of().contains("$fps = 2\n") && store.removeMod("Rate"));
    // What is visible follows the values in the end: X counts at first and hides Seen, until it is hidden itself.
    pack_rules(
        "[Default]\n$fps = 0\n$m = 0\n[Preset]\nname = X\ncategory = Hidden\ncondition = $m == 1\n$fps = 1\n"
        "[Preset]\nname = Y\ncategory = Shown\n$fps = 2\n[Preset]\nname = Seen\ncategory = Last\ncondition = $fps == 2\n");
    assert(store.importMod(rate) && manifest_of().contains("$fps = 2\n") &&
           option(2)["choices"].toStringList() == QStringList{"Seen (default)"});
    assert(store.removeMod("Rate"));
    // A choice that only seems hidden until the others settle stays.
    pack_rules("[Default]\n$fps = 30\n$x = 0\n[Preset]\nname = X\ncategory = Hidden\ncondition = $x == 5\n$x = 1\n"
               "[Preset]\nname = Y\ncategory = Shown\n$x = 2\n[Preset]\nname = 30\ncategory = Limit\n$fps = 30\n"
               "[Preset]\nname = 60\ncategory = Limit\ncondition = $x == 2\n$fps = 60\n");
    assert(store.importMod(rate) && store.choose("Rate", 2, 3) && manifest_of().contains("$fps = 60\n") &&
           option(2)["current"] == 1);
    assert(store.removeMod("Rate"));
    // Conditions that never settle are refused.
    pack_rules("[Default]\n$fps = 0\n[Preset]\nname = A\ncategory = C\ncondition = $fps == 1\n$fps = 0\n"
               "[Preset]\nname = B\ncategory = C\ncondition = $fps == 0\n$fps = 1\n");
    assert(!store.importMod(rate) && store.status().contains("contradict"));
    // Read back, a saved choice comes to the same result, whatever the conditions. The rules are the same in each run.
    QRandomGenerator random(1);
    const auto below = [&](int n) { return random.bounded(n); };
    const auto variable = [&] { return QString("$%1").arg(QChar('a' + below(3))); };
    int read_back = 0;
    for (int round = 0; round < 5000; ++round) {
        QString text = "[Default]\n$a = 0\n$b = 0\n$c = 0\n";
        for (int i = below(6) + 3; i > 0; --i) {
            text +=
                QString("[Preset]\nname = %1\ncategory = %2\ndefault = %3\n").arg(i).arg(below(4)).arg(below(4) / 3);
            if (below(2))
                text += "condition = " + variable() + QStringList{" == ", " != ", " < ", " > "}[below(4)] +
                        QString::number(below(3)) + "\n";
            text += variable() + " = " + QString::number(below(3)) + "\n" + variable() + " = " +
                    QString::number(below(3)) + "\n";
        }
        CemuRules rules;
        CemuRules::Choice first, second;
        QList<int> wanted;
        if (!rules.read(text.toUtf8()).isEmpty()) continue; // Its conditions never settle.
        for (const auto &category : rules.categories) wanted << category.presets[below(category.presets.size())];
        if (!rules.choose(wanted, first).isEmpty()) continue;
        assert(rules.choose(first.chosen, second).isEmpty() && first.chosen == second.chosen &&
               first.standard == second.standard);
        assert(first.visible == second.visible && first.values == second.values);
        ++read_back;
    }
    assert(read_back > 4000);
    // A pack can have values and nothing to choose.
    pack_rules("[Default]\n$fps = 75\n");
    assert(store.importMod(rate) && findMod(store, game, "Rate")["options"].toList().isEmpty() &&
           !store.choose("Rate"));
    assert(manifest_of().contains("$fps = 75\n") && store.removeMod("Rate"));
    // Older packs have one list, without conditions and defaults.
    pack_rules(
        "[Default]\n$gone = 1\n[Preset]\nname = A\ncondition = $gone\n$fps = 30\n[Preset]\nname = B\ndefault = 1\n$fps = 90\n");
    write(rate + "/rules.txt", read(rate + "/rules.txt").replace("version = 6", "version = 4"));
    assert(store.importMod(rate) && option(0)["name"] == "Preset" &&
           option(0)["choices"].toStringList() == (QStringList{"A", "B (default)"}));
    assert(manifest_of().contains("$fps = 90\n") && store.removeMod("Rate"));
    // One that leaves a group of the patch without a value cannot be chosen, whatever other groups have. What a string
    // or a comment holds is no variable.
    write(rate + "/rules.txt", read(rate + "/rules.txt").replace("$fps = 30", "$other = 30"));
    write(
        rate + "/patch_rate.asm",
        "[p]\nmoduleMatches=0\n0x1000 = .string \"\\\"$cash#\", $fps ; $gone\n[other]\nmoduleMatches=1\n$fps = 1\n0x1000 = .int $fps\n");
    assert(store.importMod(rate));
    const QByteArray before = manifest_of();
    assert(before.contains("$fps = 90\n") && !store.choose("Rate", 0, 0) && store.status().contains("$fps"));
    assert(manifest_of() == before && option(0)["current"] == 1 && store.removeMod("Rate"));

    // A mod with an ID replaces the installed one, whatever its folder is called, and stays off or on.
    const auto release = [&](const QString &folder, const QByteArray &version, const QByteArray &extra) {
        const QString path = scratch.path() + "/" + folder;
        write(path + "/mod.toml", "[mod]\nid = \"high-fps\"\nname = \"High FPS\"\nversion = \"" + version +
                                      "\"\ntitle_ids = [\"000500001234abcd\"]\n" + extra);
        return path;
    };
    const QString first = release("first", "1.0.0", "[settings]\nhz = 60\n"),
                  second = release("second", "1.1.0", "[settings]\nhz = 120\n");
    write(first + "/content/old", "old");
    write(second + "/content/new", "new");
    const int others = store.count();
    store.clearRebuildNeeded("");
    assert(store.importMod(first) && store.lastImported() == "high-fps" && store.count() == others + 1);
    assert(findMod(store, game, "high-fps")["version"] == "1.0.0" && !store.titleNeedsRebuild(game));
    const QString installed = root + "/high-fps";
    write(installed + "/mod.toml", read(installed + "/mod.toml").replace("hz = 60", "hz = 90"));
    assert(store.setEnabled("high-fps", false));
    const QByteArray mine = read(installed + "/mod.toml");
    assert(store.importMod(second) && store.count() == others + 1 && store.lastImported() == "high-fps");
    assert(store.status().startsWith("Replaced High FPS 1.0.0 with 1.1.0") &&
           store.status().contains("mod.toml.previous"));
    assert(!findMod(store, game, "high-fps")["enabled"].toBool() &&
           findMod(store, game, "high-fps")["version"] == "1.1.0");
    assert(!QFileInfo::exists(installed + "/content/old") && read(installed + "/content/new") == "new");
    assert(read(installed + "/mod.toml.previous") == mine && mine.contains("hz = 90"));
    // The same copy again keeps what was kept.
    assert(store.importMod(second) && read(installed + "/mod.toml.previous") == mine);
    // An older version can come back. Code that comes or goes needs a rebuild, while the mod is on.
    assert(store.importMod(first) && findMod(store, game, "high-fps")["version"] == "1.0.0");
    const QString code = release("code", "1.2.0", "code_hooks = [\"02001000\"]\n");
    assert(store.importMod(code) && !store.titleNeedsRebuild(game));
    assert(store.importMod(first) && store.setEnabled("high-fps", true));
    store.clearRebuildNeeded("");
    assert(store.importMod(code) && store.titleNeedsRebuild(game));
    store.clearRebuildNeeded("");
    assert(store.importMod(first) && store.titleNeedsRebuild(game));
#ifdef __linux__
    // It takes one step, so nothing can stop between two.
    NandStore::move = [](const QString &, const QString &) { return false; };
    assert(store.importMod(first) && read(installed + "/content/old") == "old");
    NandStore::move = [](const QString &from, const QString &to) { return QDir().rename(from, to); };
#endif
    // The old copy survives a replacement that fails at either move.
    const auto move = NandStore::move;
    const auto exchange = NandStore::exchange;
    NandStore::exchange = [](const QString &, const QString &) { return false; };
    const QByteArray kept = read(installed + "/mod.toml");
    for (int fail : {1, 2}) {
        int moves = 0;
        NandStore::move = [&](const QString &from, const QString &to) { return ++moves != fail && move(from, to); };
        assert(!store.importMod(second) && !store.succeeded() && read(installed + "/mod.toml") == kept);
        assert(read(installed + "/content/old") == "old" &&
               QDir(root).entryList({".import-*"}, QDir::Dirs | QDir::Hidden).isEmpty());
    }
    // If it cannot go back either, it stays where the message says.
    int moves = 0;
    NandStore::move = [&](const QString &from, const QString &to) { return ++moves < 2 && move(from, to); };
    assert(!store.importMod(second) && !QFileInfo::exists(installed));
    NandStore::move = move;
    NandStore::exchange = exchange;
    const QString left = store.status().section(" is in ", 1);
    assert(read(left + "/mod.toml") == kept && QDir().rename(left, installed));
    // Which of two copies, or a copy outside the mods folder, to replace is for the user to say.
    write(root + "/copy/mod.toml", kept);
    store.refresh();
    assert(!store.importMod(second) && store.status().startsWith("Two copies of High FPS"));
    assert(store.removeMod("copy") && store.removeMod("high-fps") && QFile::link(first, root + "/linked"));
    store.refresh();
    assert(!store.importMod(second) && store.status().startsWith("High FPS is a link"));
    assert(QFile::remove(root + "/linked"));

    // Native code that was not here before is off until the user turns it on. A mod that was on stays on.
    const auto plugin = [&](const QByteArray &version, const QByteArray &code) {
        const QString path = release("native", version, "plugin = \"p.so\"\ncode_hooks = [\"02001000\"]\n");
        write(path + "/p.so", code);
        return path;
    };
    const auto on = [&] { return findMod(store, game, "high-fps")["enabled"].toBool(); };
    store.clearRebuildNeeded("");
    assert(store.importMod(plugin("3.0.0", "one")) && !on() && store.status().contains("native code") &&
           !store.titleNeedsRebuild(game));
    const auto agreed = [&] { return findMod(store, game, "high-fps")["pluginHash"].toString(); };
    assert(!store.setEnabled("high-fps", true) && !on() && store.setEnabled("high-fps", true, agreed()));
    store.refresh();
    assert(on() && store.importMod(plugin("3.0.1", "one")) && on() && !store.status().contains("native code"));
    store.clearRebuildNeeded("");
    assert(store.importMod(plugin("3.0.2", "two")) && !on() && store.status().contains("native code") &&
           store.titleNeedsRebuild(game));
    assert(store.importMod(plugin("3.0.3", "three")) && !on() && !store.status().contains("native code"));
    // Neither does one whose plugin is the same but loads another library, wherever that is.
    for (const char *helper : {"/lib/helper.so", "/content/helper.so"}) {
        assert(store.setEnabled("high-fps", true, agreed()));
        const QString path = plugin("3.0.3", "three");
        write(path + helper, helper);
        assert(store.importMod(path) && !on() && store.status().contains("native code"));
        assert(store.setEnabled("high-fps", true, agreed()) && store.importMod(path) && on());
    }
    assert(QDir(scratch.path() + "/native/lib").removeRecursively() &&
           QDir(scratch.path() + "/native/content").removeRecursively());
    assert(store.importMod(plugin("3.0.3", "three")) && !on());
    // Nor one that brings the backup's name, which only Cafe uses.
    {
        assert(store.removeMod("high-fps") && store.importMod(plugin("3.0.3", "three")) &&
               store.setEnabled("high-fps", true, agreed()));
        const QString path = plugin("3.0.3", "three");
        write(path + "/mod.toml", read(installed + "/mod.toml"));
        write(path + "/mod.toml.previous", "library");
        assert(store.importMod(path) && !QFileInfo::exists(installed + "/mod.toml.previous"));
        assert(store.setEnabled("high-fps", false) && QFile::remove(path + "/mod.toml.previous"));
    }
    // A plugin cannot hide in the manifest, which updates may change.
    const QString odd = scratch.path() + "/odd";
    for (const char *name : {"mod.toml", "./mod.toml", "MOD.TOML"}) {
        write(odd + "/mod.toml",
              QByteArray("[mod]\nid = \"odd\"\ntitle_ids = [\"000500001234abcd\"]\nplugin = \"") + name + "\"\n");
        assert(!store.importMod(odd) && store.status().contains("plugin") && !QFileInfo::exists(root + "/odd"));
    }
    // Only the switch of [mod] counts, whatever other sections look like.
    write(odd + "/mod.toml",
          "[mod]\nid = \"odd\"\ntitle_ids = [\"000500001234abcd\"]\nplugin = \"p.so\"\n[x \"#\"]\nenabled = yes\n");
    write(odd + "/p.so", "code");
    assert(store.importMod(odd) && !findMod(store, game, "odd")["enabled"].toBool());
    assert(read(root + "/odd/mod.toml").contains("enabled = yes") && store.removeMod("odd"));
    // Agreeing to one copy does not turn on another that a second Cafe put in its place.
    {
        const QString shown = agreed();
        ModStore second;
        assert(second.importMod(plugin("3.0.4", "four")) && !store.setEnabled("high-fps", true, shown));
        assert(!on() && store.status().contains("native code") && store.setEnabled("high-fps", true, agreed()) && on());
    }
    assert(store.removeMod("high-fps"));
    // Nor does a switch from before the mod had any.
    assert(store.importMod(first) && store.setEnabled("high-fps", false));
    {
        ModStore second;
        assert(second.importMod(plugin("3.0.5", "five")) && !store.setEnabled("high-fps", true) && !on());
    }
    assert(store.removeMod("high-fps"));

    // A mod for other programs says so once the game was compiled.
    const QByteArray ours(64, 'a'), theirs(64, 'b');
    assert(store.importMod(release("other", "2.0.0", "programs = [\"" + theirs + "\"]\n")));
    qputenv("CAFE_PACKAGE_ROOT", scratch.path().toUtf8());
    assert(!findMod(store, game, "high-fps")["otherVersion"].toBool());
    write(scratch.path() + "/bundles/" + game + "/another.sources", theirs + "  /game.rpx\n");
    write(scratch.path() + "/bundles/" + game + "/game.so", "");
    write(scratch.path() + "/bundles/" + game + "/game.sources", ours + "  /game.rpx\n" + theirs + "  /library.rpl\n");
    assert(findMod(store, game, "high-fps")["otherVersion"].toBool());
    assert(store.importMod(release("both", "2.0.1", "programs = [\"" + theirs + "\", \"" + ours + "\"]\n")));
    assert(!findMod(store, game, "high-fps")["otherVersion"].toBool());
    // Its code is not compiled in, so it asks for no rebuild until it is made for this version too.
    assert(store.removeMod("high-fps"));
    store.clearRebuildNeeded("");
    const QByteArray hook = "code_hooks = [\"02001000\"]\nprograms = [\"";
    assert(store.importMod(release("hook", "2.1.0", hook + theirs + "\"]\n")) && !store.titleNeedsRebuild(game));
    assert(store.importMod(release("hook", "2.1.1", hook + ours + "\"]\n")) && store.titleNeedsRebuild(game));
}
