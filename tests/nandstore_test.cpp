#include "nandstore.h"
#include "qt_write.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QLocale>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cassert>
#ifndef Q_OS_WIN
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {
// Whether a command takes a while to get its process group, as on a busy machine.
bool slow_group = false;
} // namespace

#ifndef Q_OS_WIN
// In the place of libc's.
extern "C" int setpgid(pid_t process, pid_t group) noexcept {
    if (slow_group) usleep(200'000);
    return int(syscall(SYS_setpgid, process, group));
}
#endif

namespace {
void writeExecutable(const QString &path, const QByteArray &data) {
    write(path, data);
    if (!QFile::setPermissions(path, QFile::permissions(path) | QFile::ExeUser))
        qFatal("cannot make %s executable", qPrintable(path));
}

void script(const QString &path, const QByteArray &text) { writeExecutable(path, "#!/bin/sh\n" + text); }

// The archives in the backups folder whose names start with label.
QStringList archives(const NandStore &store, const QString &label) {
    return QDir(store.backupsPath()).entryList({label + " *.tar.gz"}, QDir::Files);
}

QString listing(const QString &archive) {
    QProcess tar;
    tar.start("tar", {"-tzf", archive});
    assert(tar.waitForFinished() && tar.exitCode() == 0);
    return QString::fromUtf8(tar.readAll());
}

// The bundles the host reports.
struct Bundle {
    CafeUiBundleKind kind;
    QByteArray path, problem;
    uint64_t id = 0;
};
std::vector<Bundle> bundles;
void list_bundles(void *, const CafeUiBundle **list, uint32_t *count) {
    static std::vector<CafeUiBundle> found;
    found.clear();
    for (const Bundle &bundle : bundles)
        found.push_back({bundle.kind, bundle.id, bundle.path.constData(), bundle.problem.constData()});
    *list = found.data();
    *count = uint32_t(found.size());
}

// The start of a firmware file: these bytes, then the ARM program at `offset`.
QByteArray firmware(const QByteArray &magic, int offset) {
    QByteArray data(0x900, '\0');
    data.replace(0, magic.size(), magic);
    data.replace(offset, 6,
                 QByteArray("\x7f"
                            "ELF\x01\x02",
                            6));
    data[offset + 0x13] = 40;
    return data;
}

QByteArray contents(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// What nand.json records about a game and its update says whether their program files are still the added ones.
void added_program() {
    QTemporaryDir scratch;
    const QString nand = scratch.path() + "/nand", id = "00050000101a2b00";
    qputenv("RECOMP_NAND", nand.toUtf8());
    const QString game = "mlc/usr/title/00050000/101a2b00/code/", update = "mlc/usr/title/0005000e/101a2b00/code/";
    const auto entry = [](const QString &file, const QByteArray &data) {
        return QString("\"%1\":\"%2\"").arg(file, QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
    };
    const auto record = [&](const QStringList &entries) {
        write(nand + "/nand.json",
              "{\"layout\":2,\"seed\":{\"from\":\"/dump\",\"files\":{" + entries.join(',').toUtf8() + "}}}");
    };
    const QStringList added{entry(game + "game.rpx", "rpx"), entry(game + "extra.rpl", "rpl"),
                            entry("mlc/usr/title/00050000/101a2b00/content/a.bin", "a")};
    write(nand + "/" + game + "game.rpx", "rpx");
    write(nand + "/" + game + "extra.rpl", "rpl");
    NandStore store;
    const auto unchanged = [&] { return store.programAsAdded(id); };
    assert(!unchanged()); // no nand.json
    record({});
    assert(!unchanged()); // no record of the game
    record(added);
    assert(unchanged() && store.programAsAdded(id.toUpper()));
    write(nand + "/" + game + "game.rpx", "other");
    assert(!unchanged());
    write(nand + "/" + game + "game.rpx", "rpx");
    for (const QString &file : {game + "new.rpl", game + ".hidden", game + "deeper/new.rpl", update + "game.rpx"}) {
        write(nand + "/" + file, "rpx");
        assert(!unchanged()); // a file nobody recorded
        assert(QFile::remove(nand + "/" + file));
    }
    assert(unchanged());
    assert(QFile::remove(nand + "/" + game + "extra.rpl"));
    assert(!unchanged()); // a recorded file is gone
#ifndef Q_OS_WIN
    // What is not a plain file is not read.
    assert(mkfifo(QFile::encodeName(nand + "/" + game + "extra.rpl").constData(), 0600) == 0);
    assert(!unchanged());
    assert(QFile::remove(nand + "/" + game + "extra.rpl"));
#endif
    write(nand + "/" + game + "extra.rpl", "rpl");
    // An added update is recorded as the game is.
    write(nand + "/" + update + "game.rpx", "updated");
    record(added + QStringList{entry(update + "game.rpx", "updated")});
    assert(unchanged());
    assert(QFile::remove(nand + "/" + update + "game.rpx"));
    assert(!unchanged());
    write(nand + "/nand.json", "not JSON");
    assert(!unchanged());
}

// A game's shaders are prepared after its code, by a script in the place of Cafe. That never costs the game.
void shaders() {
    QTemporaryDir scratch;
    const QString base = scratch.path(), nand = base + "/nand", log = base + "/log", saved = base + "/saved",
                  id = "0005000010101d00";
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (base + "/repo").toUtf8());
    write(nand + "/nand.json", "{}");
    QDir().mkpath(nand + "/mlc/usr/title/00050000/10101d00");
    script(base + "/repo/target/release/rpxrecomp", "echo compiled >> '" + log.toUtf8() + "'\n");
    const QString program = std::exchange(NandStore::program, base + "/cafe");
    const auto cafe = [&](const QByteArray &text) {
        script(NandStore::program, "echo \"$@|$RECOMP_NAND|$SHADERS\" >> '" + log.toUtf8() +
                                       "'\necho 'read 2/4'\necho 'files 4, unreadable 0'\n" + text);
    };
    cafe("echo 'compile 1/4'\necho 'compile 4/4'\n");
    bundles = {{CAFE_UI_BUNDLE_IOSU, "/iosu/iosu.so", ""}, {CAFE_UI_BUNDLE_ROOT, "/root/app.so", ""}};
    QString asked;
    NandStore::shaderEnvironment = [&](const QString &title) {
        asked = title;
        QProcessEnvironment environment;
        environment.insert("PATH", qEnvironmentVariable("PATH"));
        environment.insert("SHADERS", "own");
        return std::optional(environment);
    };
    bool compiled = false;
    NandStore::isReady = [&](const QString &) { return compiled; };
    NandStore::onTitlesBuilt = [&] { compiled = QFile::exists(log); };

    NandStore store;
    QString message;
    QStringList launched, seen;
    bool done = false;
    QEventLoop waiting;
    QObject::connect(&store, &NandStore::finished, [&](const QString &text) {
        message = text;
        done = true;
        waiting.quit();
    });
    const auto wait_finished = [&] {
        if (!done) {
            QTimer limit;
            limit.setSingleShot(true);
            QObject::connect(&limit, &QTimer::timeout, &waiting, &QEventLoop::quit);
            limit.start(10000);
            waiting.exec();
        }
        assert(done);
        done = false;
    };
    QObject::connect(&store, &NandStore::launchReady, [&](const QString &title) { launched << title; });
    QObject::connect(&store, &NandStore::progressChanged, [&] {
        seen << store.progressStep() + "|" + store.progressDetail() + "|" + QString::number(store.progressPercent()) +
                    (store.preparingShaders() ? "|shaders" : "");
    });
    const auto ran = [&] {
        const QStringList lines = QString::fromUtf8(contents(log)).split('\n', Qt::SkipEmptyParts);
        QFile::remove(log);
        return lines;
    };
    const QString prepared = "--prepare-shaders " + QDir::cleanPath(QCoreApplication::applicationDirPath() + "/..") +
                             "/bundles/" + id + "|" + nand + "|own";
    store.rebuildTitle(id, "Kart");
    assert(store.progressStep() == "Part 1 of 2: the game" && !store.preparingShaders());
    wait_finished();
    assert(store.succeeded() && message == "Compiled Kart." && ran() == QStringList({"compiled", prepared}) &&
           asked == id);
    for (const char *step :
         {"Reading shaders, 2 of 4|5", "Preparing shaders, 1 of 4|32", "Preparing shaders, 4 of 4|99"})
        assert(seen.contains(QString("Part 2 of 2: shaders|") + step + "|shaders"));
    assert(!store.preparingShaders() && store.progressStep().isEmpty());

    // A driver that cannot use them, a crash and a Cafe that does not start leave a game that is ready.
    const auto play = [&] {
        launched.clear();
        store.play(id, "Kart");
        wait_finished();
        return store.succeeded() && message == "Kart is ready to play." && launched == QStringList(id);
    };
    for (const char *end :
         {"echo 'Shaders were not prepared: no fast linking' >&2\nexit 1\n", "exit 130\n", "kill -9 $$\n"}) {
        cafe(end);
        assert(play() && ran() == QStringList({"compiled", prepared}));
    }
    QFile::setPermissions(NandStore::program, QFile::ReadOwner | QFile::WriteOwner);
    assert(play() && ran() == QStringList("compiled"));
    // A build that fails has nothing to prepare.
    cafe({});
    script(base + "/repo/target/release/rpxrecomp", "exit 1\n");
    store.rebuildTitle(id, "Kart");
    wait_finished();
    assert(!store.succeeded() && ran().isEmpty());
    script(base + "/repo/target/release/rpxrecomp", "echo compiled >> '" + log.toUtf8() + "'\n");

    // Cancel lets the command save, and keeps the game. Play does not start it, nor does a title that waits.
    cafe("trap 'echo saved > " + saved.toUtf8() +
         "; exit 130' TERM\necho 'compile 1/4'\nwhile :; do sleep 0.02; done\n");
    const auto until_preparing = [&](NandStore &each) {
        for (QDeadlineTimer limit(10000);
             !each.progressDetail().startsWith("Preparing shaders, 1") && !limit.hasExpired();)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        assert(each.preparingShaders());
    };
    for (const bool held : {false, true}) {
        launched.clear();
        QFile::remove(log);
        QFile::remove(saved);
        store.play(id, "Kart", false, held);
        until_preparing(store);
        store.cancel();
        store.cancel(); // repeated cancel is safe
        assert(store.canceling());
        wait_finished();
        assert(contents(saved) == "saved\n" && launched.isEmpty() && !store.busy() && store.succeeded() == !held);
        assert(message == (held ? "Canceled. Kart is compiled, but it did not start."
                                : "Canceled. Kart is compiled, and its finished shaders are kept."));
    }
    // Play now waits for the writer to save before launching, without recompiling.
    ran();
    QFile::remove(saved);
    store.rebuildTitle(id, "Kart");
    until_preparing(store);
    store.play(id, "Kart");
    assert(launched.isEmpty() && store.pendingPlay() == id && store.canceling());
    wait_finished();
    assert(contents(saved) == "saved\n" && store.succeeded() && launched == QStringList(id));
    assert(store.tasks().isEmpty() && ran() == QStringList({"compiled", prepared}));
    // Closing Cafe also keeps the finished shaders.
    QFile::remove(saved);
    {
        NandStore closing;
        closing.rebuildTitle(id, "Kart");
        until_preparing(closing);
    }
    assert(contents(saved) == "saved\n");
    ran();

    // Not for the title that runs, and not when the user turned it off.
    cafe({});
    NandStore::isRunning = [&](const QString &title) { return title == id; };
    store.rebuildTitle(id, "Kart");
    assert(store.progressStep().isEmpty());
    wait_finished();
    assert(store.succeeded() && ran() == QStringList("compiled"));
    NandStore::isRunning = [](const QString &) { return false; };
    store.rebuildTitle(id, "Kart");
    wait_finished();
    assert(store.succeeded() && ran() == QStringList({"compiled", prepared}));
    NandStore::shaderEnvironment = [](const QString &) { return std::optional<QProcessEnvironment>(); };
    assert(play() && ran() == QStringList("compiled"));

    NandStore::shaderEnvironment = {};
    NandStore::isRunning = {};
    NandStore::isReady = {};
    NandStore::onTitlesBuilt = {};
    NandStore::program = program;
}

// A ticket for a title. Version 1 has an extension of `extra` bytes.
QByteArray ticket(uint64_t id, int extra = 0) {
    QByteArray data(0x2A4 + extra, '\0');
    for (int i = 0; i < 8; ++i) data[0x1DC + i] = char(id >> (56 - 8 * i));
    if (extra) data[0x1BC] = 1, data[0x2AB] = char(extra);
    return data;
}

// New tickets go to a storage that is in use, from a folder or straight from the console.
void tickets() {
    QTemporaryDir scratch;
    const QString base = scratch.path(), nand = base + "/nand", dumps = base + "/repo/build/dumps",
                  apps = nand + "/slc/rights/ticket/apps";
    for (const char *name : {"CAFE_DUMPS", "FW_BODY", "CAFE_PACKAGE_ROOT"}) qunsetenv(name);
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (base + "/repo").toUtf8());
    qputenv("XDG_CONFIG_HOME", (base + "/config").toUtf8());
    writeExecutable(base + "/agent", "#!/bin/sh\n");
    qputenv("CAFE_DEBUG", (base + "/agent").toUtf8());
    const QString log = base + "/log";
    const auto answer = [&](const QByteArray &text) {
        for (const char *tool : {"/repo/target/release/rpxrecomp", "/repo/scripts/setup.sh"})
            script(base + tool, "echo \"$*\" > '" + log.toUtf8() + "'\n" + text);
    };
    const QByteArray three = "echo 'rpx-progress: tickets 3'\n";
    answer(three);
    {
        NandStore store;
        store.addTickets(base);
        assert(!store.busy() && !QFile::exists(log)); // there is no storage yet
    }
    write(nand + "/nand.json", "{}");
    NandStore store;
    const auto wait = [&] {
        assert(store.busy() && store.job() == "tickets");
        QEventLoop waiting;
        const auto ended = QObject::connect(&store, &NandStore::finished, &waiting, &QEventLoop::quit);
        waiting.exec();
        QObject::disconnect(ended);
        assert(!store.busy() && store.lastJob() == "tickets");
        return store.result();
    };
    const auto copies = [&] { return QDir(dumps).entryList({".tickets-*"}, QDir::Dirs | QDir::Hidden).size(); };
    store.setSessionActive(true);
    store.addTickets(base);
    store.pullTickets({});
    assert(!store.busy());
    store.setSessionActive(false);
    store.addTickets(QUrl::fromLocalFile(base + "/my dump").toString());
    assert(wait() == "Added tickets for 3 games." && store.succeeded());
    assert(contents(log) == QString("nand tickets %1/my dump %2\n").arg(base, nand).toUtf8());
    answer("echo 'rpx-progress: tickets 1'\n");
    store.addTickets(base);
    assert(wait() == "Added tickets for 1 game.");
    // The count is not left from the last time.
    answer({});
    store.addTickets(base);
    assert(wait() == "Your console storage already has these tickets." && store.succeeded());
    answer("echo '/x: this folder has no game tickets'\nexit 1\n");
    store.addTickets(base);
    assert(wait() == "Could not add the tickets: this folder has no game tickets" && !store.succeeded());

    // A copy from the console goes to a folder of its own, which does not stay, however it ends.
    const QString chosen = store.dumpsPath();
    answer("[ -d \"$4\" ] || exit 1\necho x > \"$4/ticket\"\n" + three);
    store.pullTickets(" wiiu ");
    assert(copies() == 1 && wait() == "Added tickets for 3 games." && copies() == 0);
    static const QRegularExpression arguments(
        "^--pull --tickets --dumps (.*/build/dumps/\\.tickets-[0-9a-f]+) --nand (.*) --console wiiu\n$");
    const auto match = arguments.match(QString::fromUtf8(contents(log)));
    assert(match.hasMatch() && match.captured(2) == nand && store.dumpsPath() == chosen);
    answer("exit 1\n");
    store.pullTickets({});
    assert(wait().startsWith("Could not copy the tickets") && copies() == 0);
    answer("sleep 30\n");
    store.pullTickets({});
    store.cancel();
    assert(wait() == "Canceled" && copies() == 0);
    // Also if the script is gone since Cafe started.
    const QString script_file = base + "/repo/scripts/setup.sh";
    assert(QFile::rename(script_file, script_file + ".gone"));
    store.pullTickets({});
    if (store.busy()) wait();
    assert(store.result().startsWith("Could not copy the tickets") && copies() == 0);
    assert(QFile::rename(script_file + ".gone", script_file));

    // What the Storage page says about the rest.
    assert(store.systemDetail().isEmpty() && store.games() == 0 && store.lastBackup().isEmpty());
    const QString titles = nand + "/mlc/sys/title/00050010/";
    write(titles + "10041200/content/version.bin",
          QByteArray("VER\0\0\0\0\5\0\0\0\5\0\0\0\6E", 17) + QByteArray(983, '\0'));
    write(titles + "1004a200/code/mii.rpx", QByteArray(4000, 'x'));
    for (const char *game : {"00050000/10101d00", "00050000/10101e00", "0005000e/10101d00"})
        assert(QDir().mkpath(nand + "/mlc/usr/title/" + game));
    store.recheck();
    assert(store.systemDetail() ==
           "Version 5.5.6, Europe. 2 titles, " + QLocale().formattedDataSize(5000, 0, QLocale::DataSizeSIFormat));
    assert(store.games() == 2);
    write(titles + "10041200/content/version.bin", "VER");
    assert(store.systemDetail().startsWith("2 titles, "));
    // Only archives of every game's saves count, the newest by its name.
    const QDateTime now = QDateTime::currentDateTime(), last = now.addDays(-1);
    const auto archive = [&](const QString &label, const QDateTime &time) {
        write(store.backupsPath() + "/" + label + " " + time.toString("yyyy-MM-dd HH-mm-ss") + ".tar.gz", "x");
    };
    archive("Gambit", now);
    assert(store.lastBackup().isEmpty());
    archive("All saves", last);
    archive("All saves", QDateTime(QDate(2020, 12, 23), QTime(8, 2)));
    assert(store.lastBackup() == "yesterday, " + last.toString("HH:mm"));
    assert(QFile::remove(store.backupsPath() + "/All saves " + last.toString("yyyy-MM-dd HH-mm-ss") + ".tar.gz"));
    assert(store.lastBackup() == "December 23, 2020, 08:02");
    qunsetenv("CAFE_DEBUG");
}

// Setup from otp.bin and a folder with the settings and tickets. A script stands in for rpxrecomp.
void downloading() {
    QTemporaryDir scratch;
    const QString base = scratch.path(), nand = base + "/nand", tool = base + "/repo/target/release/rpxrecomp";
    const QString mine = base + "/my files", otp = base + "/otp.bin", made = base + "/repo/build/dumps/download-usa";
    for (const char *name : {"CAFE_DUMPS", "FW_BODY", "CAFE_PACKAGE_ROOT"}) qunsetenv(name);
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (base + "/repo").toUtf8());
    qputenv("CAFE_BUILD_ROOT", (base + "/build").toUtf8());
    qputenv("XDG_CONFIG_HOME", (base + "/config").toUtf8());
    write(base + "/repo/scripts/system-titles.txt", "mii:00050010/1004a?00::Mii Maker\n");
    write(base + "/firmware", firmware("", 0x604));
    // nus runs the file `nus`, and nand init copies what the storage needs.
    script(tool, "cd '" + base.toUtf8() + R"('
echo "$*" >> log
if [ "$1" = nus ]; then . ./nus; fi
mkdir -p "$5/slc" "$5/mlc" && cp -r "$4"/system/* "$5/slc" && echo '{}' > "$5/nand.json"
)");
    const QByteArray complete = R"(p() { echo "rpx-progress: nus $*"; }
p titles 3
for id in 000500101000400a 000500101004a100 0005001b10042400; do p title $id; p saved $id; done
p firmware
mkdir -p "$6/system/title/00050010/1000400a/code" "$6/storage_mlc01/sys/title/00050010/1004a100"
echo x > "$6/system/title/00050010/1000400a/code/root.rpx"
echo x > "$6/system/title/00050010/1000400a/code/coreinit.rpl"
[ "$8" = "$6" ] || cp -r "$8/system/config" "$8/system/rights" "$6/system"
cp firmware "$6/fw-body.bin"
exit 0
)";
    NandStore store;
    const auto run = [&](const QByteArray &nus) {
        write(base + "/nus", nus);
        QEventLoop waiting;
        const auto ended = QObject::connect(&store, &NandStore::finished, &waiting, &QEventLoop::quit);
        store.download();
        assert(store.busy() && store.job() == "download" && store.downloadState() == "running");
        const QVariantMap task = store.tasks().value(0).toMap();
        assert(store.tasks().size() == 1 && task["kind"] == "download" && task["active"].toBool());
        waiting.exec();
        QObject::disconnect(ended);
        assert(!store.busy() && store.tasks().isEmpty());
    };

    // The keys are only looked at, and a wrong or lost file is named.
    assert(!store.hasKeys() && store.keysStatus().isEmpty() && !store.hasSettings() &&
           store.settingsStatus().isEmpty());
    write(otp, QByteArray(512, 'k'));
    store.setKeysPath(QUrl::fromLocalFile(otp).toString());
    assert(store.keysPath() == otp && !store.hasKeys());
    assert(store.keysStatus() == "This is not otp.bin. It has 512 bytes, and otp.bin has 1024.");
    write(otp, QByteArray(1024, 'k'));
    store.recheck();
    assert(store.hasKeys() && store.keysStatus().isEmpty() && NandStore().keysPath() == otp);

    // The folder needs both parts. One game has two tickets here, and the update is no game.
    write(mine + "/system/config/system.xml", "<system/>");
    store.setDumpPath(mine);
    assert(!store.hasSettings() && store.settingsStatus() == "This folder has no system/rights.");
    write(mine + "/system/rights/ticket/apps/0000/00000000.tik",
          ticket(0x0005000010101d00, 0x14) + ticket(0x0005000e10101d00) + ticket(0x0005000010101e00, 0xAC));
    write(mine + "/system/rights/ticket/apps/0000/00000001.tik", ticket(0x0005000010101e00));
    write(mine + "/system/rights/ticket/apps/0000/00000002.tik", "cut off");
    store.setDumpPath(mine + "/system");
    assert(store.dumpsPath() == mine && store.hasSettings() && store.settingsStatus().isEmpty() &&
           store.ticketGames() == 2);
    assert(!store.hasDump());

    // The region comes from the settings, else from the only Menu, else from the player.
    assert(store.region().isEmpty() && !store.regionKnown());
    store.download();
    assert(!store.busy() && !QFile::exists(base + "/log"));
    const auto menu = [&](const char *low) { return mine + "/storage_mlc01/sys/title/00050010/" + low; };
    assert(QDir().mkpath(menu("10040200")));
    store.recheck();
    assert(store.region() == "eur" && store.regionKnown());
    assert(QDir().mkpath(menu("10040000")));
    store.recheck();
    assert(store.region().isEmpty());
    write(mine + "/system/config/sys_prod.xml",
          "<sys_prod><product_area type=\"unsignedInt\" length=\"4\">1</product_area></sys_prod>");
    store.recheck();
    assert(store.region() == "jpn" && store.regionKnown());
    store.setRegion("moon");
    assert(store.region() == "jpn");
    store.setRegion("usa");
    assert(store.region() == "usa" && !store.regionKnown());
    assert(QDir(mine + "/storage_mlc01").removeRecursively());

    // Wrong keys are told from other failures, but not once a title was opened with them.
    const QByteArray start = "p() { echo \"rpx-progress: nus $*\"; }\np titles 3\np title 000500101000400a\n";
    run(start + "p keys-rejected\necho 'x: damaged'\nexit 1\n");
    assert(store.downloadState() == "keys" && !store.succeeded() && store.downloadSaved() == 0);
    run(start +
        "p saved 000500101000400a\np title 000500101004a100\np keys-rejected\np failed 000500101004a100\nexit 1\n");
    assert(store.downloadState() == "missing" && store.downloadMissing() == QStringList("Mii Maker"));
    assert(store.downloadSaved() == 1 && store.downloadTotal() == 3);
    run(start + "echo 'error: no space left'\nexit 1\n");
    assert(store.downloadState() == "failed" && store.result().contains("no space left") &&
           store.downloadMissing().isEmpty());
    // The chosen folder is still the player's.
    assert(store.dumpsPath() == mine && !store.exists());

    // A folder that is gone by then ends the retry, so that the guide asks for another.
    assert(QDir().rename(mine, base + "/unplugged"));
    store.download();
    assert(!store.busy() && store.downloadState().isEmpty() && !store.hasSettings());
    assert(QDir().rename(base + "/unplugged", mine));
    store.recheck();
    store.setRegion("usa");

    // Canceling keeps what is saved, and the next run starts from there.
    write(base + "/nus", start + "p saved 000500101000400a\np title 000500101004a100\nsleep 30\n");
    store.download();
    for (QDeadlineTimer limit(10000); store.downloadTitle() != "Mii Maker" && !limit.hasExpired();)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    assert(store.downloadTitle() == "Mii Maker" && store.downloadSaved() == 1);
    store.cancel();
    for (QDeadlineTimer limit(10000); store.busy() && !limit.hasExpired();)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    assert(!store.busy() && store.downloadState() == "canceled" && store.downloadSaved() == 1);
    // Another choice forgets how it went.
    store.setKeysPath(otp);
    assert(store.downloadState().isEmpty() && store.downloadSaved() == 1);

    // A command that ends well without the files is no success.
    run("exit 0\n");
    assert(store.downloadState() == "failed" && !store.exists());
    store.setDumpPath(mine);
    store.setRegion("usa");

    // A whole one leads to a storage, from a dump of Cafe's own.
    run(complete);
    assert(store.succeeded() && store.complete() && store.result() == "Your console is ready." &&
           store.downloadState().isEmpty());
    assert(store.dumpsPath() == made && store.firmwarePath() == made + "/fw-body.bin" && store.hasFirmware());
    assert(contents(base + "/log")
               .contains(
                   ("nus system --otp " + otp + " --to " + made + " --settings " + mine + " --region usa\n").toUtf8()));
    assert(QDir(mine + "/system").entryList(QDir::Dirs | QDir::NoDotAndDotDot) == QStringList({"config", "rights"}));
    assert(NandStore().dumpsPath() == made);
    // There is nothing left to set up.
    store.download();
    assert(!store.busy());

    // An incomplete storage goes to a backup.
    assert(QFile::remove(nand + "/slc/config/system.xml"));
    write(nand + "/mlc/usr/save/kept", "save");
    store.recheck();
    assert(store.exists() && !store.complete());
    store.setRegion("usa");
    run(complete);
    assert(store.succeeded() && store.complete());
    const QStringList backups = QDir(base).entryList({"nand.backup *"}, QDir::Dirs);
    assert(backups.size() == 1 && contents(base + "/" + backups[0] + "/mlc/usr/save/kept") == "save");
    qunsetenv("CAFE_BUILD_ROOT");
}

// A game's newest version on the server, and installing it. nus.sh stands in for rpxrecomp nus.
void updating(NandStore &store, const QString &base, const QString &nand) {
    const QString id = "00050000abcdef00", keys = base + "/otp.bin", titles = nand + "/mlc/usr/title/",
                  log = base + "/nus.log";
    const auto app = [](const char *version) {
        return QByteArray("<app><title_version type=\"hexBinary\">") + version + "</title_version></app>";
    };
    const auto server = [&](const QByteArray &text) {
        write(base + "/nus.sh", "echo \"$*\" > '" + log.toUtf8() + "'\n" + text);
    };
    const auto wait = [&](auto ended) {
        for (QDeadlineTimer limit(10000); !ended() && !limit.hasExpired();)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        assert(ended());
    };
    const auto check = [&] {
        store.checkUpdate(id);
        assert(store.updates()[id].toMap()["state"] == "checking" && !store.busy());
        wait([&] { return store.updates()[id].toMap()["state"] != "checking"; });
        return store.updates()[id].toMap();
    };
    write(titles + "00050000/abcdef00/code/app.xml", app("0010"));
    assert(store.titleVersion(id) == 16 && store.updates().isEmpty());
    server("echo 64 349000001\nexit 0\n");
    QVariantMap found = check();
    assert(contents(log) == "nus newest 0005000eabcdef00\n");
    assert(found["state"] == "known" && found["version"] == 64 &&
           found["size"] == QLocale().formattedDataSize(349000001, 0, QLocale::DataSizeSIFormat));
    server("echo none\nexit 0\n");
    assert(check()["state"] == "none");
    server("echo '0005000eabcdef00: ccs.example: timed out' >&2\nexit 1\n");
    found = check();
    assert(found["state"] == "failed" && found["error"] == "Could not check for an update: timed out");
    server("echo nonsense\nexit 0\n");
    assert(check()["state"] == "failed");

    // Without the keys nothing starts.
    store.updateTitle(id, "Harbor");
    assert(!store.busy());
    write(keys, QByteArray(1024, 'k'));
    store.setKeysPath(keys);
    const QByteArray done =
        "mkdir -p '" + titles.toUtf8() + "0005000e/abcdef00/code'\necho '" + app("0040") + "' > '" + titles.toUtf8() +
        "0005000e/abcdef00/code/app.xml'\necho '{\"version\":1,\"id\":\"0005000eabcdef00\",\"name\":\"Harbor\",\"action\":\"replaced\",\"game\":\"" +
        id.toUtf8() + "\"}'\nexit 0\n";
    server(
        "echo 'rpx-progress: download 120 349' >&2\nsleep 0.3\necho 'rpx-progress: download 349 349' >&2\nsleep 0.3\n" +
        done);
    store.updateTitle(id, "Harbor");
    assert(store.job() == "import" && store.updateId() == id && store.progressTitle() == "Updating Harbor" &&
           store.progressIndeterminate());
    assert(store.tasks().size() == 1 && store.tasks()[0].toMap()["titleId"] == id);
    wait([&] { return store.progressDetail() == "Downloading the update, 120 of 349 MB"; });
    assert(store.progressPercent() == 34);
    wait([&] { return store.progressDetail() == "Installing the update"; });
    wait([&] { return !store.busy(); });
    assert(contents(log) == QString("nus update %1 --otp %2 --nand %3 --json\n").arg(id, keys, nand).toUtf8());
    assert(store.succeeded() &&
           store.result() == "Replaced the update for Harbor with this version. Harbor is ready to play.");
    assert(store.updateId() == id && store.rebuildingId() == id && store.titleVersion(id) == 64);

    server("echo '" + id.toUtf8() + ": no space left' >&2\nexit 1\n");
    store.updateTitle(id, "Harbor");
    wait([&] { return !store.busy(); });
    assert(!store.succeeded() && store.result() == "Could not update Harbor: no space left" && store.updateId() == id);

    // A stopped download leaves nothing. A build that waits for the same game does not take the update's place.
    server("mkdir \"" + nand.toUtf8() + "/.rpxrecomp-$$-0.partial\"\nexec sleep 30\n");
    const auto partial = [&] { return QDir(nand).entryList({".rpxrecomp-*"}, QDir::Dirs | QDir::Hidden).size(); };
    store.updateTitle(id, "Harbor");
    wait([&] { return partial() == 1; });
    store.rebuildTitle("0005000012345600", "Gambit");
    store.updateTitle("0005000012345600", "Gambit");
    assert(store.tasks().size() == 3 && store.tasks()[2].toMap()["kind"] == "update");
    store.cancelTask(store.tasks()[2].toMap()["key"].toInt());
    store.cancelTask(store.tasks()[1].toMap()["key"].toInt());
    store.cancel();
    wait([&] { return !store.busy(); });
    assert(partial() == 0 && store.result() == "Canceled. The installed version stays." &&
           store.titleVersion(id) == 64);

    // An import of the same game leaves a waiting update in the queue.
    const QByteArray imported = qgetenv("FAKE_ID");
    qputenv("FAKE_ID", id.toUtf8());
    server(done);
    assert(QFile::remove(log));
    store.importTitle(base + "/dump");
    store.updateTitle(id, "Harbor");
    assert(store.tasks().size() == 2);
    wait([&] { return !store.busy(); });
    assert(store.succeeded() && store.updateId() == id && contents(log).startsWith("nus update "));
    qputenv("FAKE_ID", imported);

    // A running title that starts this game does not have to wait for the update, which cannot run now.
    store.setSessionActive(true);
    store.updateTitle(id, "Harbor");
    store.play(id, "Harbor", false, true);
    wait([&] { return !store.tasks().isEmpty() && store.job().isEmpty(); });
    assert(store.succeeded() && store.lastJob() == "play" && store.tasks().size() == 1 &&
           store.tasks()[0].toMap()["kind"] == "update");
    store.cancelTask(store.tasks()[0].toMap()["key"].toInt());
    store.setSessionActive(false);

    // The file can be gone when the update's turn comes.
    assert(QFile::remove(keys));
    store.updateTitle(id, "Harbor");
    wait([&] { return !store.busy(); });
    assert(store.result() == "Could not update Harbor. This file is gone. Choose it again.");
    store.setKeysPath({});
    assert(QFile::remove(base + "/nus.sh"));
}

// The list of a game's backups, and restoring one. tests/nand_saves.rs checks what rpxrecomp does for both.
void restoring() {
    QTemporaryDir scratch;
    const QString base = scratch.path(), nand = base + "/nand", tool = base + "/repo/target/release/rpxrecomp",
                  id = "0005000010101d00";
    const QString save = nand + "/mlc/usr/save/00050000/10101d00/user/80000001/save.dat";
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (base + "/repo").toUtf8());
    write(nand + "/nand.json", "{}");
    write(save, "current");
    const QByteArray list = "if [ \"$2\" = backups ]; then [ \"$3 $4\" = '" + (base + "/backups " + id).toUtf8() +
                            "' ] && cat '" + base.toUtf8() + "/list'; exit; fi\n";
    script(tool, list);
    NandStore store;
    const auto listed = [&] {
        QEventLoop waiting;
        QObject::connect(&store, &NandStore::backupsChanged, &waiting, [&] {
            if (store.backupsListed()) waiting.quit();
        });
        store.listBackups(id);
        if (!store.backupsListed()) waiting.exec();
        QStringList rows;
        for (const QVariant &backup : store.backupList()) {
            const QVariantMap row = backup.toMap();
            rows << row["date"].toDateTime().toString("yyyy-MM-dd HH:mm:ss") + " " + row["origin"].toString() + " " +
                        row["size"].toString();
        }
        return rows;
    };
    // Without a backups folder there is nothing to read.
    assert(listed().isEmpty() && store.backupsListed());
    // The date is the one in the name, or else the file's. The newest comes first.
    const QStringList files{"Kart 2026-12-20 21-14-00.tar.gz", "All saves 2026-12-22 19-30-00.tar.gz",
                            "Kart before a restore 2026-12-23 20-51-07.tar.gz", "Kart 2026-12-23 08-02-00 (2).tar.gz",
                            "renamed.tar.gz"};
    for (const QString &file : files) write(base + "/backups/" + file, QByteArray(2048, 'x'));
    QFile renamed(base + "/backups/renamed.tar.gz");
    assert(renamed.open(QIODevice::ReadWrite) &&
           renamed.setFileTime(QDateTime({2026, 12, 21}, {1, 2, 3}), QFileDevice::FileModificationTime));
    renamed.close();
    write(base + "/list", ("game\t" + files[0] + "\nall\t" + files[1] + "\ngame\t" + files[2] + "\ngame\t" + files[3] +
                           "\ngame\t" + files[4] + "\n")
                              .toUtf8());
    store.listBackups({});
    const QString size = " " + QLocale().formattedDataSize(2048, 0);
    assert(listed() == QStringList({"2026-12-23 20:51:07 restore" + size, "2026-12-23 08:02:00 game" + size,
                                    "2026-12-22 19:30:00 all" + size, "2026-12-21 01:02:03 game" + size,
                                    "2026-12-20 21:14:00 game" + size}));
    // Another title starts with an empty list, which does not yet say that it has none.
    store.listBackups("0005000010101e00");
    assert(store.backupList().isEmpty() && !store.backupsListed());
    listed();

    assert(store.savesChanged(id) == QFileInfo(save).lastModified() &&
           !store.savesChanged("0005000010101e00").isValid());
    // rpxrecomp backs up the current saves itself, to the name that it gets.
    script(tool, list + "[ \"$1 $2 $4 $6\" = 'nand restore-save " + (id + " " + nand).toUtf8() +
                     "' ] && [ -f \"$3\" ] || exit 1\n"
                     "cp '" +
                     save.toUtf8() + "' \"$5\" && echo restored > '" + save.toUtf8() +
                     "' && printf 'game\\t%s\\n' \"${5##*/}\" >> '" + base.toUtf8() + "/list'\n");
    QEventLoop waiting;
    QObject::connect(&store, &NandStore::finished, &waiting, &QEventLoop::quit);
    store.restoreSaves(id, "Kart: Deluxe", files[0]);
    assert(store.busy() && store.job() == "restore" && store.backupId() == id);
    waiting.exec();
    assert(store.succeeded() && store.result() == "Restored. The saves from before are in a new backup.");
    const QStringList kept = archives(store, "Kart Deluxe before a restore");
    assert(kept.size() == 1);
    // The list follows by itself.
    for (QDeadlineTimer limit(10000); store.backupList().size() < 6 && !limit.hasExpired();)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    assert(store.backupList().size() == 6);
    assert(store.backupList()[0].toMap()["file"] == kept[0] && store.backupList()[0].toMap()["origin"] == "restore");

    script(tool, list + "echo \"$3: this backup is empty\"; exit 1\n");
    store.restoreSaves(id, "Kart", files[0]);
    waiting.exec();
    assert(!store.succeeded() &&
           store.result() == "Your saves are unchanged. Could not restore the backup: this backup is empty");
    // One that dies can have replaced the saves already.
    script(tool, list + "kill -9 $$\n");
    store.restoreSaves(id, "Kart", files[0]);
    waiting.exec();
    assert(!store.succeeded() &&
           store.result() ==
               "The restore was interrupted. This game has either its old saves or the restored ones, complete.");
    // A list that cannot be read again shows nothing old, and does not say that there are no backups.
    script(tool, "exit 1\n");
    store.listBackups(id);
    for (QDeadlineTimer limit(10000); store.backupsListed() && !limit.hasExpired();)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    assert(store.backupList().isEmpty() && !store.backupsListed());
    // Closing Cafe ends a restore and removes what it had written, but not another command's copies.
    const QString group = nand + "/mlc/usr/save/00050000/";
    script(tool, list + "mkdir -p '" + group.toUtf8() + "'.rpxrecomp-$$-0.partial '" + group.toUtf8() +
                     "'.rpxrecomp-1-0.partial\necho half > \"$5.partial\"\nsleep 30\n");
    const auto partial = [&] { return QDir(store.backupsPath()).entryList({"*.partial"}, QDir::Files).size(); };
    {
        NandStore closing;
        closing.restoreSaves(id, "Kart", files[0]);
        for (QDeadlineTimer limit(10000); !partial() && !limit.hasExpired();)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        assert(partial() == 1);
    }
    assert(partial() == 0);
    const QStringList copies = QDir(group).entryList({".rpxrecomp-*"}, QDir::Dirs | QDir::Hidden);
    assert(copies == QStringList(".rpxrecomp-1-0.partial"));
}

// Cafe with the real setup.sh, on a made-up dump and NAND in different states, with stand-ins for cargo and
// rpxrecomp (fake_rpxrecomp.sh). The host lists what they leave, as the real one does.
void system_apps() {
    QTemporaryDir scratch;
    const QString base = scratch.path(), nand = base + "/nand", dump = base + "/dump", log = base + "/log",
                  repo = base + "/repo", out = base + "/out";
    const auto real = [](const QString &path) {
        QFile file("../" + path);
        assert(file.open(QIODevice::ReadOnly));
        return file.readAll();
    };
    // Cafe builds beside its own program, here the test's. That stays as it is.
    const QByteArray beside = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/..").toUtf8();
    writeExecutable(repo + "/scripts/real.sh", real("scripts/setup.sh"));
    writeExecutable(repo + "/scripts/setup.sh", "#!/bin/sh\ncase \" $* \" in *\" --out " + beside +
                                                    " \"*) ;; *) echo 'setup: another output'; exit 1;; esac\n"
                                                    "exec '" +
                                                    repo.toUtf8() + "/scripts/real.sh' \"$@\" --out '" + out.toUtf8() +
                                                    "'\n");
    for (const char *header : {"recomp_abi.h", "ppc.h", "iosu_abi.h", "arm.h"})
        write(repo + "/runtime/" + header, real(QString("runtime/") + header));
    write(repo + "/scripts/system-titles.txt", real("scripts/system-titles.txt"));
    writeExecutable(repo + "/target/release/rpxrecomp", real("tests/fake_rpxrecomp.sh"));
    qputenv("FAKE_LOG", log.toUtf8());
    qputenv("FAKE_RUNTIME", (repo + "/runtime").toUtf8());
    qputenv("FAKE_FROM", beside);
    qputenv("FAKE_TO", out.toUtf8());
    writeExecutable(base + "/bin/cargo", "#!/bin/sh\n");
    const QByteArray path = qgetenv("PATH");
    qputenv("PATH", (base + "/bin:").toUtf8() + path);
    qputenv("RECOMP_IN_SHELL", "1");
    qunsetenv("CARGO_TARGET_DIR");
    qputenv("CAFE_DUMPS", dump.toUtf8());
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", repo.toUtf8());
    qputenv("FW_BODY", (base + "/fw.bin").toUtf8());
    write(base + "/fw.bin", firmware("", 0x604));

    const QString menu = "00050010/10040100", other = "00050010/10040200", settings = "00050010/10047100",
                  game = "0005000012345600";
    const auto lines = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts)
                                              : QStringList();
    };
    // Each build's folder and the title, or else the file, that it is made of.
    const auto built = [&] {
        QStringList names;
        for (QDirIterator each(out, {"*.sources"}, QDir::Files, QDirIterator::Subdirectories); each.hasNext();) {
            const QString file = each.next();
            names << QFileInfo(file).dir().dirName() + " " + lines(file)[0].mid(66).section("/code/", 0, 0);
        }
        return names;
    };
    QString message;
    QStringList launched;
    // The state of a console: the Menu it starts, the titles in its NAND and those in its dump.
    struct Console {
        NandStore store;
        QEventLoop waiting;
        void build() {
            store.build();
            if (store.busy()) waiting.exec();
        }
        QString unavailable() const { return store.property("systemUnavailable").toString(); }
    };
    const auto console = [&](const QString &configured, const QStringList &installed, const QStringList &dumped) {
        for (const QString &old : {nand, dump, out}) QDir(old).removeRecursively();
        QFile::remove(log);
        write(nand + "/nand.json", "{}");
        write(nand + "/slc/config/system.xml",
              configured.isEmpty() ? QByteArray("<system/>")
                                   : "<system><default_title_id type=\"hexBinary\" length=\"8\">" +
                                         QString(configured).remove('/').toUtf8() + "</default_title_id></system>");
        write(nand + "/mlc/usr/title/00050000/12345600/code/game.rpx", "rpx");
        write(dump + "/system/title/00050010/1000400a/code/root.rpx", "rpx");
        QDir().mkpath(dump + "/storage_mlc01/sys/title");
        for (const QString &title : installed) write(nand + "/mlc/sys/title/" + title + "/code/app.rpx", "rpx");
        for (const QString &title : dumped) write(dump + "/storage_mlc01/sys/title/" + title + "/code/app.rpx", "rpx");
        bundles.clear();
        launched.clear();
        auto made = std::make_unique<Console>();
        QObject::connect(&made->store, &NandStore::finished, [&message, console = made.get()](const QString &text) {
            message = text;
            console->waiting.quit();
        });
        QObject::connect(&made->store, &NandStore::launchReady,
                         [&](const QString &id, const QString &) { launched << id; });
        return made;
    };
    NandStore::onTitlesBuilt = [&] {
        bundles.clear();
        for (const QString &line : built()) {
            const QByteArray name = line.section(' ', 0, 0).toUtf8();
            const quint64 id = (line.section('/', -2, -2) + line.section('/', -1)).toULongLong(nullptr, 16);
            bundles.push_back({name == "iosu"   ? CAFE_UI_BUNDLE_IOSU
                               : name == "root" ? CAFE_UI_BUNDLE_ROOT
                                                : CAFE_UI_BUNDLE_TITLE,
                               "/b/" + name + "/x.so", "", name == "iosu" || name == "root" ? 0 : id});
            assert(name == "iosu" || name == "root" || id);
        }
    };
    const auto scan = NandStore::onTitlesBuilt;
    NandStore::isReady = [&](const QString &id) {
        return std::ranges::any_of(bundles, [&](const Bundle &bundle) {
            return bundle.id == id.toULongLong(nullptr, 16) && bundle.problem.isEmpty();
        });
    };
    const auto source = [&](const QString &name, const QString &title) {
        return name + " " + dump + "/storage_mlc01/sys/title/" + title;
    };

    { // Only in the dump: they are built, and setup.sh installs them.
        const auto it = console(menu, {}, {menu, settings});
        assert(it->store.systemTotal() == 2 && it->store.systemBuilt() == 0 && it->unavailable().isEmpty());
        it->build();
        assert(it->store.succeeded() && message == "System apps are ready." && it->store.systemBuilt() == 2);
        assert(built().size() == 4 && built().contains(source("menu", menu)) &&
               built().contains(source("set", settings)));
    }
    const auto stored = [&](const QString &name, const QString &title) {
        return name + " " + nand + "/mlc/sys/title/" + title;
    };
    { // With the dump gone, an outdated HOME Menu still counts and the Library can rebuild it.
        const QString home = "00050030/1001010a";
        const auto it = console(menu, {menu, settings, home}, {});
        assert(QDir(dump).removeRecursively());
        write(nand + "/slc/title/00050010/1000400a/code/root.rpx", "rpx");
        NandStore::onTitlesBuilt = [&] { bundles = {{CAFE_UI_BUNDLE_TITLE, "/b/hbm/hbm.so", "old"}}; };
        it->store.recheck();
        assert(!it->store.hasDump() && it->store.buildBlocked().isEmpty() && it->store.systemTotal() == 3);
        assert(it->store.systemOutdated() == 1 && it->store.staleName() == "HOME Menu" && it->unavailable().isEmpty());
        NandStore::onTitlesBuilt = scan;
        it->build();
        assert(it->store.succeeded() && it->store.systemBuilt() == 3 && built().size() == 5);
        assert(built().contains(stored("hbm", home)) && lines(log).filter("--slot hbm").size() == 1);
        assert(built().contains(stored("menu", menu)) && built().contains(stored("set", settings)));
    }
    { // The Menu only in the NAND, Settings in the dump.
        const auto it = console(menu, {menu}, {settings});
        assert(it->store.systemTotal() == 2 && it->unavailable().isEmpty());
        it->build();
        assert(it->store.succeeded() && built().size() == 4 && built().contains(source("set", settings)));
        assert(built().contains(stored("menu", menu)) && it->store.systemBuilt() == 2);
        // What was built from another dump still counts while it is installed.
        assert(QDir(dump + "/storage_mlc01/sys/title/00050010").removeRecursively());
        it->store.recheck();
        assert(it->store.systemBuilt() == 2 && it->store.systemTotal() == 2);
    }
    { // The extension can be in any letter case.
        const auto it = console(menu, {menu, settings}, {menu});
        for (const QString &code : {nand + "/mlc/sys/title/" + menu, nand + "/mlc/sys/title/" + settings,
                                    dump + "/storage_mlc01/sys/title/" + menu})
            assert(QFile::rename(code + "/code/app.rpx", code + "/code/APP.RPX"));
        it->store.recheck();
        assert(it->store.systemTotal() == 2 && it->unavailable().isEmpty());
        it->build();
        assert(it->store.succeeded() && built().size() == 4 && built().contains(source("menu", menu)) &&
               it->store.systemBuilt() == 2);
        assert(built().contains(stored("set", settings)));
    }
    { // Compile and play one installed app, without a dump or a rebuild of the other apps.
        const auto it = console(menu, {menu, settings}, {});
        assert(QDir(dump).removeRecursively());
        write(nand + "/slc/title/00050010/1000400a/code/root.rpx", "rpx");
        it->store.play("0005001010047100", "System Settings");
        if (it->store.busy()) it->waiting.exec();
        assert(it->store.succeeded() && launched == QStringList{"0005001010047100"});
        assert(built().size() == 3 && built().contains(stored("set", settings)));
        // An app missing in both places cannot launch. Name its recorded program.
        const QString file = "mlc/sys/title/00050030/1001010a/code/hbm.rpx";
        write(nand + "/nand.json", R"({"seed":{"files":{"mlc/sys/title/00050030/1001010a/code/hbm.rpx":"0"}}})");
        write(nand + "/mlc/sys/title/00050030/1001010a/code/app.xml", "<app/>");
        it->store.play("000500301001010a", "HOME Menu");
        assert(!it->store.busy() && !it->store.succeeded() && message.contains(file) && launched.size() == 1);
        assert(it->unavailable().contains(file));
        it->store.play("000500301001210a", "Internet Browser");
        assert(!it->store.busy() && !it->store.succeeded() &&
               message.contains("mlc/sys/title/00050030/1001210a/code/*.rpx"));
        assert(message.contains("dump") && launched.size() == 1);
    }
    { // The Menu the NAND starts is the one that counts, not another region's.
        const auto it = console(other, {other}, {menu});
        assert(it->store.systemTotal() == 1 && it->unavailable().isEmpty());
        it->build();
        assert(it->store.succeeded() && built().size() == 3 && built().contains(stored("menu", other)));
        const auto both = console(other, {menu, other}, {menu, other});
        assert(both->store.systemTotal() == 1);
        both->build();
        assert(both->store.succeeded() && built().size() == 3 && built().contains(source("menu", other)));
    }
    // The other apps are those of the Menu's region: Japan, America and Europe.
    for (const QString region : {"0", "1", "2"}) {
        const auto of = [&](QString title) { return title.replace('?', region); };
        const QString own = of("00050010/10040?00"), set = of("00050010/10047?00"), home = of("00050030/10010?0a");
        for (const QString &configured : {own, QString()}) {
            const auto it = console(configured, {}, {own, set, home});
            assert(it->store.systemTotal() == 3 && it->unavailable().isEmpty());
            it->build();
            assert(it->store.succeeded() && it->store.systemBuilt() == 3 && built().size() == 5);
            assert(built().contains(source("set", set)) && built().contains(source("hbm", home)));
        }
        // Without any Menu, it is the one in the dump.
        assert(console({}, {}, {home})->store.systemTotal() == 1);
        if (region != "1") assert(console(own, {own}, {settings})->store.systemTotal() == 1);
    }
    { // Without a configured Menu or one in the dump, the installed one gives the region, for setup.sh too.
        const QString own = "00050010/10047200";
        const auto it = console({}, {other}, {settings, own});
        it->build();
        assert(it->store.succeeded() && it->store.systemBuilt() == 2 && built().contains(source("set", own)));
    }
    { // With none configured, it is the first one with a program.
        const auto it = console({}, {}, {other});
        write(dump + "/storage_mlc01/sys/title/" + menu + "/code/app.xml", "<app/>");
        it->store.recheck();
        assert(it->store.systemTotal() == 1);
        it->build();
        assert(it->store.succeeded() && built().contains(source("menu", other)));
    }
    { // No apps anywhere: the system files that games need still build.
        const auto it = console(menu, {}, {});
        assert(it->store.systemTotal() == 0 && it->unavailable().isEmpty());
        it->build();
        assert(it->store.succeeded() && built().size() == 2 && !message.contains("apps are ready"));
    }
    { // A build that leaves one out is not well.
        const auto it = console(menu, {menu, settings}, {menu, settings});
        qputenv("FAKE_BREAK", "nothing");
        qputenv("FAKE_MATCH", "10047100");
        it->build();
        qunsetenv("FAKE_BREAK");
        assert(!it->store.succeeded() && message.contains("the build of set ended") && it->store.systemBuilt() == 1);
        it->build();
        assert(it->store.succeeded() && lines(log).filter("/bundles/menu").size() == 1 && it->store.systemBuilt() == 2);
    }
    for (const auto &[wanted, wrong] : {std::pair(menu, other), std::pair(other, menu)}) {
        // A usable build of another region's Menu, in the folder of the Menu, is not this one.
        const QString settings = wanted == menu ? "00050010/10047100" : "00050010/10047200";
        const auto it = console(wanted, {menu, other, settings}, {menu, other, settings});
        const auto id = [](const QString &title) { return QString(title).remove('/').toULongLong(nullptr, 16); };
        const std::vector<Bundle> others{{CAFE_UI_BUNDLE_IOSU, "/b/iosu/iosu.so", ""},
                                         {CAFE_UI_BUNDLE_ROOT, "/b/root/app.so", ""},
                                         {CAFE_UI_BUNDLE_TITLE, "/b/menu/men.so", "", id(wrong)},
                                         {CAFE_UI_BUNDLE_TITLE, "/b/set/set.so", "", id(settings)}};
        NandStore::onTitlesBuilt = [&] { bundles = others; };
        it->store.recheck();
        assert(it->store.systemTotal() == 2 && it->store.systemBuilt() == 1);
        // So it is the one part to build, and a build after which the host still has the wrong one is not well.
        it->build();
        assert(lines(log).filter("/bundles/").size() == 1 && built() == QStringList{source("menu", wanted)});
        assert(!it->store.succeeded() && message.contains("not built: Wii U Menu") && it->store.systemBuilt() == 1);
        // The right one counts from any folder, as the runtime finds titles by their IDs.
        bundles.push_back(
            {CAFE_UI_BUNDLE_TITLE, "/cache/" + QString(wanted).remove('/').toUtf8() + "/men.so", "", id(wanted)});
        NandStore::onTitlesBuilt = {};
        it->store.recheck();
        assert(it->store.systemBuilt() == 2);
        // The same for every other app, whatever its folder is called.
        bundles[3].id = id(wrong);
        it->store.recheck();
        assert(it->store.systemBuilt() == 1);
        it->build();
        assert(!it->store.succeeded() && message.contains("not built: System Settings.") &&
               built().contains(source("set", settings)));
        // Titles in folders named after the system files are not those.
        bundles = {{CAFE_UI_BUNDLE_TITLE, "/b/iosu/x.so", "", id(menu)},
                   {CAFE_UI_BUNDLE_TITLE, "/b/root/x.so", "", id(other)}};
        it->store.recheck();
        QFile::remove(log);
        NandStore::onTitlesBuilt = scan;
        it->store.build();
        it->waiting.exec();
        assert(lines(log).filter("iosu ").size() == 1 && lines(log).filter("root.rpx").size() == 1 &&
               it->store.succeeded());
    }
    { // Only hexadecimal digits make a region.
        const auto it = console({}, {"00050010/10040z00"}, {"00050010/10040-00", other});
        assert(it->store.systemTotal() == 1);
        it->build();
        assert(it->store.succeeded() && built().contains(source("menu", other)));
        const auto none = console({}, {"00050010/10040z00"}, {"00050010/10040-00"});
        assert(none->store.systemTotal() == 0 && none->unavailable().isEmpty());
    }
    for (const QStringList &dumped : {QStringList(), QStringList{settings}}) { // Games need none of them.
        const auto it = console(menu, {menu}, dumped);
        it->store.play(game, "Gambit");
        if (it->store.busy()) it->waiting.exec();
        assert(it->store.succeeded() && launched == QStringList{game} && built().size() == 3 &&
               built().filter("set ").isEmpty());
    }
    { // A failed verify stands until something that verifying checks is different. The folders are those that
      // src/nand.rs requires.
        const auto it = console(menu, {menu}, {menu});
        QStringList folders;
        const QString rust = QString::fromUtf8(real("src/nand.rs"));
        for (const auto &[list, volume] :
             {std::pair("const MLC_DIRECTORIES: ", "mlc/"), std::pair("const SLC_DIRECTORIES: ", "slc/")}) {
            const QString names = rust.section(list, 1).section("= [", 1).section("];", 0, 0);
            for (const QString &name : names.split('"').filter(QRegularExpression("^[a-z]"))) folders << volume + name;
        }
        folders << rust.section("const MII_DATABASE: &str = \"", 1).section('"', 0, 0);
        assert(folders.size() == 33 && folders.back() == "mlc/usr/save/00050010/1004a100/user/common/db" &&
               folders.contains("mlc/usr/save/system/no_delete/group") && folders.contains("slc/config"));
        for (const QString &folder : folders) QDir().mkpath(nand + "/" + folder);
        write(
            nand + "/nand.json",
            R"({"seed": {"files": {"mlc/usr/title/00050000/12345600/code/game.rpx": "0", "slc/proc/prefs/a.xml": "0"}}})");
        write(nand + "/slc/proc/prefs/a.xml", "a");
        writeExecutable(repo + "/target/release/rpxrecomp",
                        "#!/bin/sh\necho x >> '" + log.toUtf8() + "'\necho '1 problem'\nexit 1\n");
        NandStore verifier;
        QObject::connect(&verifier, &NandStore::finished, [&](const QString &) { it->waiting.quit(); });
        const QString failed = "Problems found: 1 problem";
        const auto verify = [&] {
            verifier.verify();
            it->waiting.exec();
            verifier.recheck();
            assert(verifier.result() == failed && !verifier.succeeded());
        };
        const auto changed = [&] {
            verifier.recheck();
            return verifier.result() != failed && verifier.result().contains("Verify it again") && !verifier.busy();
        };
        for (const QString &folder : folders) {
            assert(QDir().rename(nand + "/" + folder, base + "/gone"));
            verify();
            assert(QDir().rename(base + "/gone", nand + "/" + folder));
            if (!changed()) std::fprintf(stderr, "%s came back unnoticed\n", qPrintable(folder)), assert(false);
        }
        // Something in the way of the Mii folder went.
        const QString miis = nand + "/mlc/usr/save/00050010/1004a100";
        assert(QDir().rename(miis, base + "/gone"));
        write(miis, "a file");
        verify();
        assert(QFile::remove(miis) && changed() && QDir().rename(base + "/gone", miis));
        verify();
        write(nand + "/mlc/usr/title/00050000/12345600/code/game.rpx", "repaired");
        assert(changed());
        // What consoles write in normal use says nothing about the problem.
        verify();
        write(nand + "/mlc/usr/save/00050000/12345600/user/common/save.dat", "saved");
        write(nand + "/slc/proc/prefs/a.xml", "b");
        assert(!changed());
        QFile::remove(log);
        verifier.recheck();
        assert(!QFile::exists(log));
    }
    NandStore::onTitlesBuilt = {};
    NandStore::isReady = {};
    for (const char *name : {"FAKE_LOG", "FAKE_RUNTIME", "FAKE_FROM", "FAKE_TO", "FAKE_MATCH"}) qunsetenv(name);
    qputenv("PATH", path);
}

// A packaged Cafe takes its tools from the package, whatever a checkout offers, and writes only below the
// user's directories. A build that fails or is canceled can be tried again, also after the package moved.
void packaged() {
    QTemporaryDir scratch;
    const QString base = scratch.path() + "/a home", data = base + "/data/rpxrecomp",
                  build = base + "/cache/rpxrecomp/recomp";
    QString package = base + "/a package";
    const auto copy = [&](const QString &from, const QString &to) {
        QFile file("../" + from);
        assert(file.open(QIODevice::ReadOnly));
        writeExecutable(package + "/" + to, file.readAll());
    };
    copy("scripts/setup.sh", "scripts/setup.sh");
    copy("scripts/system-titles.txt", "scripts/system-titles.txt");
    copy("tests/fake_rpxrecomp.sh", "bin/rpxrecomp");
    for (const char *header : {"recomp_abi.h", "ppc.h", "iosu_abi.h", "arm.h"})
        copy(QString("runtime/") + header, QString("runtime/") + header);
    write(data + "/dumps/fw/fw-body.bin", firmware("", 0x604));
    write(data + "/dumps/console/system/title/00050010/1000400a/code/root.rpx", "rpx");
    write(data + "/dumps/console/system/title/00050010/1000400a/code/coreinit.rpl", "rpl");
    write(data + "/dumps/console/system/config/system.xml", "<system/>");
    write(data + "/dumps/console/system/rights/ticket/apps/0000/00000000.tik", "ticket");
    write(data + "/dumps/console/storage_mlc01/sys/title/00050010/10047100/code/set.rpx", "rpx");
    const std::vector<std::pair<const char *, QString>> values{{"CAFE_PACKAGE_ROOT", package},
                                                               {"CAFE_BUILD_ROOT", build},
                                                               {"CAFE_REPO", "/checkout"},
                                                               {"XDG_DATA_HOME", base + "/data"},
                                                               {"XDG_CONFIG_HOME", base + "/config"},
                                                               {"FAKE_LOG", base + "/log"},
                                                               {"FAKE_RUNTIME", package + "/runtime"}};
    for (const auto &[name, value] : values) qputenv(name, value.toUtf8());
    for (const char *name : {"RECOMP_NAND", "CAFE_DUMPS", "FW_BODY", "RECOMP_IN_SHELL"}) qunsetenv(name);
    NandStore::onTitlesBuilt = [&] {
        bundles.clear();
        for (const auto &[kind, file] :
             {std::pair(CAFE_UI_BUNDLE_IOSU, "/iosu/iosu.so"), std::pair(CAFE_UI_BUNDLE_ROOT, "/root/app.so"),
              std::pair(CAFE_UI_BUNDLE_TITLE, "/bundles/set/set.so")})
            if (QFile::exists(build + file))
                bundles.push_back(
                    {kind, (build + file).toUtf8(), "", kind == CAFE_UI_BUNDLE_TITLE ? 0x0005001010047100u : 0});
    };
    QString message;
    QEventLoop waiting;
    const auto listen = [&](NandStore &store) {
        QObject::connect(&store, &NandStore::finished, [&](const QString &text) {
            message = text;
            waiting.quit();
        });
    };
    {
        NandStore store;
        listen(store);
        assert(NandStore::location() == data + "/nand" && store.missingTools().isEmpty() &&
               store.buildBlocked().isEmpty());
        store.initialize();
        waiting.exec();
        assert(store.exists());
        qputenv("FAKE_BREAK", "nothing");
        qputenv("FAKE_MATCH", "root.rpx");
        store.build();
        waiting.exec();
        qunsetenv("FAKE_BREAK");
        assert(!store.succeeded() && message.contains("the build of root ended") &&
               !QFile::exists(build + "/root/app.so"));
        store.build();
        store.cancel();
        waiting.exec();
        assert(!store.succeeded() && message.startsWith("Canceled"));
        store.build();
        waiting.exec();
        assert(store.succeeded() && store.systemBuilt() == 1 && QFile::exists(build + "/bundles/set/set.so"));
        assert(QDir(package).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot) ==
               QStringList({"bin", "runtime", "scripts"}));
    }
    // The next start is from another place, and has nothing to build again.
    const QString moved = base + "/another place";
    assert(QDir().rename(package, moved));
    package = moved;
    qputenv("CAFE_PACKAGE_ROOT", package.toUtf8());
    qputenv("FAKE_RUNTIME", (package + "/runtime").toUtf8());
    {
        NandStore store;
        store.recheck();
        assert(store.exists() && store.missingTools().isEmpty() && store.systemBuilt() == 1);
        bool launched = false;
        QObject::connect(&store, &NandStore::launchReady, [&] { launched = true; });
        store.play("0005001010047100", "System Settings");
        assert(launched && !store.busy());
    }
    // An update of Cafe can need its system files compiled again after the dump and the firmware are gone.
    // The storage has the root program, and the last build says where the firmware was.
    {
        write(data + "/nand/slc/title/00050010/1000400a/code/root.rpx", "rpx");
        assert(QDir().rename(data + "/dumps", base + "/elsewhere"));
        assert(QFile::remove(build + "/root/app.so"));
        NandStore store;
        listen(store);
        store.recheck();
        assert(store.playBlocked().isEmpty() && !store.hasDump());
        const auto build_core = [&] {
            store.play("0005001010047100", "System Settings");
            if (store.busy()) waiting.exec();
            return store.succeeded() && QFile::exists(build + "/root/app.so") && QFile::exists(build + "/iosu/iosu.so");
        };
        assert(build_core());
        // IOSU needs the firmware and no dump. The storage has a copy of the one that it was compiled from.
        const QString kept = data + "/nand/firmware/fw-body.bin";
        assert(contents(kept) == firmware("", 0x604) && store.firmwarePath() == kept);
        assert(QFile::remove(build + "/iosu/iosu.so") && build_core());
        assert(QFile::remove(build + "/iosu/iosu.so") && QFile::remove(kept));
        store.recheck();
        assert(store.playBlocked() == "Choose your console's decrypted firmware on the Storage page" && !build_core());
        write(build + "/iosu/iosu.sources",
              QByteArray(64, '0') + "  " + (base + "/elsewhere/fw/fw-body.bin").toUtf8() + '\n');
        NandStore next;
        next.recheck();
        assert(next.hasFirmware() && next.firmwarePath() == base + "/elsewhere/fw/fw-body.bin" &&
               next.playBlocked().isEmpty());
        // Not a file that is gone as well.
        write(build + "/iosu/iosu.sources", QByteArray(64, '0') + "  " + (base + "/gone.bin").toUtf8() + '\n');
        assert(NandStore().firmwarePath() == data + "/dumps/fw/fw-body.bin");
        // Without the root program anywhere, the dump is what is missing.
        assert(QFile::remove(build + "/root/app.so") &&
               QFile::remove(data + "/nand/slc/title/00050010/1000400a/code/root.rpx"));
        store.recheck();
        assert(store.playBlocked() == "Choose your console dump on the Storage page");
    }
    // Without its recompiler it does not send the user to a source tree.
    assert(QFile::remove(package + "/bin/rpxrecomp"));
    assert(NandStore().missingTools().contains("Download Cafe again"));
    NandStore::onTitlesBuilt = {};
    bundles.clear();
    for (const auto &[name, value] : values) qunsetenv(name);
    qunsetenv("FAKE_MATCH");
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    assert(NandStore::describeStep("rpx-progress: phase pull /vol/system/config") == "Pulling /vol/system/config");
    assert(NandStore::describeStep("rpx-progress: phase pull /vol/system_slc/rights") == "Copying the game tickets");
    assert(NandStore::describeStep("rpx-progress: phase rpxrecomp") == "Building the recompiler");
    assert(NandStore::describeStep("rpx-progress: phase nand") == "Updating the console storage");
    assert(NandStore::describeStep("== nand init (/a/nand)").isEmpty());
    assert(NandStore::describeStep("rpx-progress: phase host") == "Building the runtime");
    assert(NandStore::describeStep("rpx-progress: phase menu") == "Building Wii U Menu");
    assert(NandStore::describeStep("== chat (skipped: /a/code not in dump)").isEmpty());
    assert(NandStore::describeStep("   Compiling rpxrecomp v0.1.0").isEmpty());
    assert(NandStore::describeError("/a/b.c:12:3: error: unknown type name 'x'") == "unknown type name 'x'");
    assert(NandStore::describeError("error: could not compile `rpxrecomp`") == "could not compile `rpxrecomp`");
    assert(NandStore::describeError("/code/coreinit.rpl: not found") == "/code/coreinit.rpl: not found");
    // As CMake prints them before "-- Configuring incomplete, errors occurred!".
    assert(NandStore::describeError(
               "CMake Error: The current CMakeCache.txt directory /a is different than the directory /b") ==
           "The current CMakeCache.txt directory /a is different than the directory /b");
    assert(NandStore::describeError("CMake Error at CMakeLists.txt:7 (find_package):") ==
           "CMake stopped at CMakeLists.txt:7");
    assert(NandStore::describeError("-- Configuring incomplete, errors occurred!").isEmpty());
    assert(NandStore::describeError("make: *** [host.mk:41: host] Error 1").isEmpty());

    QTemporaryDir scratch;
    assert(scratch.isValid());
    const QString nand = scratch.path() + "/nand";
    qunsetenv("RECOMP_MODS_DIR");
    qputenv("XDG_CONFIG_HOME", (scratch.path() + "/config").toUtf8());
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (scratch.path() + "/repo").toUtf8());
    qputenv("CAFE_DUMPS", (scratch.path() + "/dumps").toUtf8());
    qputenv("CAFE_DEBUG", (scratch.path() + "/missing").toUtf8());
    CafeTitleSource host{};
    NandStore::setHost(&host);
    NandStore::program = scratch.path() + "/cafe";
    write(NandStore::program, "old");
    {
        QFile old(NandStore::program);
        assert(old.open(QIODevice::ReadWrite) &&
               old.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
    }
    write(nand + "/nand.json", "{}");
    write(nand + "/mlc/usr/save/00050000/10101d00/user/80000001/save.dat", "progress");
    write(nand + "/mlc/usr/save/00050010/1004d100/meta/meta.xml", "<menu/>");

    NandStore store;
    assert(store.staleBundle().isEmpty());
    host.bundles = list_bundles;
    // What Cafe cannot build again does not count: a game or an app that is not in the storage or the dump.
    bundles = {{CAFE_UI_BUNDLE_TITLE, "/bundles/set/set.so", "old"},
               {CAFE_UI_BUNDLE_TITLE, "/bundles/0005000010101d00/kart.so", "kart.so was built for ABI 1"}};
    store.recheck();
    assert(store.staleBundle().isEmpty() && store.staleName().isEmpty());
    assert(QDir().mkpath(nand + "/mlc/usr/title/00050000/10101d00"));
    NandStore::nameOf = [](const QString &) { return QString("Kart"); };
    store.recheck();
    assert(store.staleBundle() == "kart.so was built for ABI 1" && store.staleName() == "Kart" &&
           store.staleId() == "0005000010101d00");
    NandStore::nameOf = {};
    bundles = {{CAFE_UI_BUNDLE_ROOT, "/root/app.so", "old"}};
    store.recheck();
    assert(store.staleBundle() == "old" && store.staleName() == "Cafe's system files" && store.staleId().isEmpty());
    assert(NandStore::location() == nand && store.exists() && !store.hasDump());
    assert(store.backupsPath() == scratch.path() + "/backups");
    assert(store.hasSaves("0005000010101d00") && !store.hasSaves("0005000010101e00") && !store.hasSaves("10101d00"));
    // Without rpxrecomp, setup.sh, cafe-debug and a dump, none of the commands can run.
    assert(!store.missingTools().isEmpty() && !store.pullBlocked().isEmpty() && !store.buildBlocked().isEmpty());

    QString message;
    QEventLoop waiting;
    QObject::connect(&store, &NandStore::finished, [&](const QString &text) {
        message = text;
        waiting.quit();
    });
    store.backupSaves("0005000010101e00", "Other");
    assert(message == "This game has no saves yet" && !store.succeeded() && store.lastJob() == "backup");

    // One title's saves, under a name a file can hold.
    store.backupSaves("0005000010101d00", "Kart: Deluxe/8");
    assert(store.busy() && store.job() == "backup");
    waiting.exec();
    const QStringList kart = archives(store, "Kart Deluxe8");
    assert(store.succeeded() && !store.busy() && kart.size() == 1 &&
           message == "Backed up the saves of Kart: Deluxe/8");
    assert(QRegularExpression("^Backed up (today|yesterday), \\d\\d:\\d\\d$").match(store.result()).hasMatch());
    const QString one = listing(store.backupsPath() + "/" + kart[0]);
    assert(one.contains("usr/save/00050000/10101d00/user/80000001/save.dat") && !one.contains("1004d100"));

    // Every title's saves.
    store.backupSaves();
    waiting.exec();
    const QStringList all = archives(store, "All saves");
    assert(store.succeeded() && all.size() == 1);
    const QString both = listing(store.backupsPath() + "/" + all[0]);
    assert(both.contains("usr/save/00050000/10101d00/user/80000001/save.dat") &&
           both.contains("usr/save/00050010/1004d100/meta/meta.xml"));

    // Until it is complete an archive has another name, and one that was stopped or failed is not kept.
    const QByteArray path = qgetenv("PATH");
    const auto left = [&] { return QDir(store.backupsPath()).entryList(QDir::Files); };
    const QStringList finished = left();
    writeExecutable(scratch.path() + "/bin/tar",
                    "#!/bin/sh\necho half > \"$2\"\n[ -z \"$FAKE_FAIL\" ] || exit 1\nsleep 30\n");
    qputenv("PATH", (scratch.path() + "/bin:").toUtf8() + path);
    {
        NandStore stopped;
        for (const bool cancel : {true, false}) {
            stopped.backupSaves();
            while (left().size() == finished.size()) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            assert(left().filter(QRegularExpression("tar\\.gz$")) == finished);
            if (!cancel) break; // Closing Cafe ends it.
            QEventLoop ended;
            QObject::connect(&stopped, &NandStore::finished, &ended, &QEventLoop::quit);
            stopped.cancel();
            ended.exec();
            assert(left() == finished);
            // Also before the command has its process group.
            slow_group = true;
            stopped.backupSaves();
            stopped.cancel();
            slow_group = false;
            for (QDeadlineTimer limit(10000); stopped.busy() && !limit.hasExpired();)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            assert(!stopped.busy() && left() == finished);
        }
    }
    assert(left() == finished);
    // Two open Cafes write different files, and stopping one leaves the other's.
    {
        NandStore one, two;
        one.backupSaves();
        two.backupSaves();
        for (QDeadlineTimer limit(10000); left().size() < finished.size() + 2 && !limit.hasExpired();)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        assert(left().size() == finished.size() + 2);
        QEventLoop ended;
        QObject::connect(&one, &NandStore::finished, &ended, &QEventLoop::quit);
        one.cancel();
        ended.exec();
        assert(left().size() == finished.size() + 1);
    }
    // Two that end in the same second are both kept.
    write(scratch.path() + "/bin/tar", "#!/bin/sh\necho whole > \"$2\"\n");
    for (int i = 0; i < 3; i++) {
        store.backupSaves("0005000010101d00", "Twice");
        waiting.exec();
        assert(store.succeeded() && archives(store, "Twice").size() == i + 1);
    }
    for (const QString &archive : archives(store, "Twice")) assert(QFile::remove(store.backupsPath() + "/" + archive));
    write(scratch.path() + "/bin/tar", "#!/bin/sh\necho half > \"$2\"\nexit 1\n");
    qputenv("FAKE_FAIL", "1");
    store.backupSaves();
    waiting.exec();
    assert(!store.succeeded() && message.startsWith("Could not back up the saves") && left() == finished);
    qunsetenv("FAKE_FAIL");
    qputenv("PATH", path);

    // Importing a game installs it, then builds the installed copy. The tool is a script that logs
    // its arguments and environment.
    const QString log = scratch.path() + "/tool.log", tool = scratch.path() + "/repo/target/release/rpxrecomp";
    writeExecutable(
        tool,
        "#!/bin/sh\n"
        "echo \"$@\" >> " +
            log.toUtf8() +
            "\n"
            "if [ \"$1\" = nus ]; then . '" +
            scratch.path().toUtf8() +
            "/nus.sh'; fi\n"
            "if [ \"$1 $2\" = \"nand install\" ]; then\n"
            "  [ -d \"$3/code\" ] || { echo \"$3: no app.xml and no title ID in the path\" >&2; exit 1; }\n"
            "  [ -z \"$FAKE_STALL\" ] || { . \"$FAKE_STALL\"; sleep 30; }\n"
            "  mkdir -p \"$4/mlc/usr/title/${FAKE_ID%????????}/${FAKE_ID#????????}\"\n"
            "  [ \"$5\" = --json ] || exit 2\n"
            R"sh(  case $FAKE_ID in
    0005000c*) game= ;;
    *) game=',"game":"00050000'${FAKE_ID#????????}'"' ;;
  esac
  if [ -n "$FAKE_BAD_GAME" ]; then game=',"game":"00050000deadbeef"'; fi
  printf '{"version":1,"id":"%s","name":"Gambit","action":"%s"%s}\n' "$FAKE_ID" "${FAKE_WORD:-installed}" "$game"
  echo 'diagnostic after the report' >&2
)sh"
            "else echo \"HOST=$HOST\" >> " +
            log.toUtf8() +
            "\n"
            "  [ \"$RPX_SKIP_HOST\" = 1 ] || { echo 'this would replace the open Cafe'; exit 1; }\n"
            "  [ -z \"$FAKE_PRIORITY\" ] || exec sleep 30\n"
            "  [ -z \"$RPX_PROGRESS\" ] || printf 'rpx-progress: build 4\\nrpx-progress: object\\nrpx-progress: object\\nrpx-progress: link\\n'\n"
            "fi\n");
    // What every title needs is compiled.
    const std::vector<Bundle> core{{CAFE_UI_BUNDLE_IOSU, "/iosu/iosu.so", ""},
                                   {CAFE_UI_BUNDLE_ROOT, "/root/app.so", ""}};
    bundles = core;
    NandStore importer;
    assert(importer.importBlocked().isEmpty());
    const QString dump = scratch.path() + "/dump";
    write(dump + "/code/app.xml", "<app/>");
    const QString output = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/..");
    QObject::connect(&importer, &NandStore::finished, [&](const QString &text) {
        message = text;
        waiting.quit();
    });

    int listed = 0;
    NandStore::onTitlesBuilt = [&] { ++listed; };
    qputenv("FAKE_ID", "0005000012345600");
    // The progress lines a build prints reach the popup, and stay out of the logs and the outcome.
    QStringList progress;
    QObject::connect(&importer, &NandStore::progressChanged,
                     [&] { progress << importer.progressTitle() + "|" + importer.progressDetail(); });
    importer.importTitle(QUrl::fromLocalFile(dump).toString());
    assert(importer.busy() && importer.job() == "import" &&
           importer.step() == "Copying the game to the console storage");
    assert(importer.compiling() && importer.progressTitle() == "Adding your game" && importer.progressIndeterminate());
    waiting.exec();
    assert(progress.contains("Getting Gambit ready|Compiling code, 2 of 4") &&
           progress.last() == "Getting Gambit ready|Linking" && importer.progressPercent() == 99 &&
           !importer.compiling());
    assert(importer.succeeded() && message == "Gambit is ready to play." && listed == 2);
    QFile logged(log);
    assert(logged.open(QIODevice::ReadOnly));
    const QStringList lines = QString::fromUtf8(logged.readAll()).split('\n', Qt::SkipEmptyParts);
    assert(lines.size() == 3 && lines[0] == "nand install " + dump + " " + nand + " --json");
    assert(lines[1] == "title build 0005000012345600 --nand " + nand + " --out " + output);
    assert(lines[2] == "HOST=" + QCoreApplication::applicationDirPath());

    importer.importTitle(scratch.path() + "/missing");
    waiting.exec();
    assert(!importer.succeeded() && message == "Could not add the game: no app.xml and no title ID in the path" &&
           listed == 3);
    logged.readAll();

    // A folder picker returns one of the game's folders when the player opens the game itself.
    for (const char *child : {"/code", "/content/", "/meta"}) {
        QDir().mkpath(dump + child);
        importer.importTitle(QUrl::fromLocalFile(dump + child).toString());
        waiting.exec();
        assert(importer.succeeded() &&
               QString::fromUtf8(logged.readAll()).startsWith("nand install " + dump + " " + nand + " --json\n"));
    }
    const QString unnamed = scratch.path() + "/0005000E/1234560A";
    QDir().mkpath(unnamed + "/code");
    importer.importTitle(unnamed + "/code");
    waiting.exec();
    assert(importer.succeeded() &&
           QString::fromUtf8(logged.readAll()).startsWith("nand install " + unnamed + " " + nand + " --json\n"));
    listed = 0;

    // An update rebuilds the installed base game, including its code mods.
    assert(QDir().mkpath(nand + "/mods"));
    qputenv("FAKE_ID", "0005000e12345600");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && listed == 2);
    const QString build = lines[1];
    assert(QString::fromUtf8(logged.readAll()).split('\n').contains(build));

    // A title that is already installed is built again, which retries a build that failed. Titles run in
    // processes of their own, so the next Play uses the new build without a restart.
    qputenv("FAKE_ID", "0005000012345600");
    qputenv("FAKE_WORD", "unchanged");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && !importer.restartNeeded() && listed == 4);
    assert(message == "Gambit was already installed, so nothing was copied. Gambit is ready to play.");
    // Another version replaces it.
    qputenv("FAKE_WORD", "replaced");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && message == "Replaced Gambit with this version. Gambit is ready to play.");
    qputenv("FAKE_ID", "0005000c12345600");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && message == "Replaced Gambit with this version. It has no program to compile.");
    listed = 4;

    updating(importer, scratch.path(), nand);
    listed = 4;

    logged.readAll();
    importer.rebuildTitle("0005000012345600", "Gambit");
    assert(importer.busy() && importer.job() == "rebuild" && importer.rebuildingId() == "0005000012345600");
    importer.rebuildTitle("0005000012345600", "Gambit");
    assert(importer.busy() && importer.tasks().size() == 1);
    waiting.exec();
    assert(importer.succeeded() && !importer.restartNeeded() && listed == 5 && importer.lastJob() == "rebuild");
    assert(message == "Compiled Gambit." && QString::fromUtf8(logged.readAll()).startsWith(build + "\n"));

    importer.rebuildTitle("00050000../badid");
    assert(!importer.busy() && !importer.succeeded() && message.contains("invalid", Qt::CaseInsensitive));
    importer.rebuildTitle("0005000011111111");
    assert(!importer.busy() && !importer.succeeded() && message.contains("console storage"));
    assert(QDir().mkpath(nand + "/mlc/usr/title/00050000/abcdef12"));
    importer.rebuildTitle("00050000ABCDEF12");
    assert(importer.rebuildingId() == "00050000abcdef12");
    waiting.exec();
    assert(importer.succeeded() && listed == 8);

    // Importing a title with no program clears stale rebuildingId from the prior rebuild.
    qputenv("FAKE_ID", "0005000c12345600");
    qputenv("FAKE_WORD", "installed");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && importer.rebuildingId().isEmpty());
    // A report for an unrelated game must never schedule a build.
    logged.readAll();
    qputenv("FAKE_ID", "0005000e12345600");
    qputenv("FAKE_BAD_GAME", "1");
    importer.importTitle(dump);
    waiting.exec();
    assert(!importer.succeeded() && message.contains("installation result"));
    assert(!logged.readAll().contains("title build"));
    qunsetenv("FAKE_BAD_GAME");
    qputenv("FAKE_ID", "0005000c12345600");
    // Only another Cafe program needs a restart, whatever its file's time says, and later commands do not
    // clear that. All of these files have the same size and time.
    const QDateTime built = QFileInfo(NandStore::program).lastModified();
    const auto link = [&](const QByteArray &data) {
        QFile::remove(NandStore::program);
        write(NandStore::program, data);
        QFile file(NandStore::program);
        assert(file.open(QIODevice::ReadWrite) && file.setFileTime(built, QFileDevice::FileModificationTime));
        file.close();
        assert(QFileInfo(NandStore::program).lastModified() == built);
    };
    assert(!importer.programReplaced());
    QFile::remove(NandStore::program);
    assert(!importer.programReplaced());
    for (int i = 0; i < 20; ++i) {
        link("old");
        assert(!importer.programReplaced() && !importer.restartNeeded());
        link("new");
        assert(importer.programReplaced() && importer.restartNeeded());
        // Another build can also bring the running one back.
        link("old");
        assert(!importer.programReplaced());
    }
    link("new");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && importer.restartNeeded());

    // A source tree whose titles this Cafe cannot load builds none. The ID is the one recomp.mk gives them.
    const QString runtime = scratch.path() + "/repo/runtime";
    write(runtime + "/recomp_abi.h", "one");
    write(runtime + "/ppc.h", "two");
    QProcess make;
    make.setWorkingDirectory(runtime);
    make.start("sh", {"-c", "sha256sum recomp_abi.h ppc.h | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1"});
    assert(make.waitForFinished());
    const QByteArray id = make.readAll().trimmed();
    host.build_id = id.constData();
    importer.rebuildTitle("0005000012345600", "Gambit");
    waiting.exec();
    assert(importer.succeeded());
    write(runtime + "/ppc.h", "three");
    importer.rebuildTitle("0005000012345600", "Gambit");
    assert(!importer.busy() && !importer.succeeded() && message.contains("Run make"));
    host.build_id = nullptr;

    // Canceling the copy removes what it had copied, under the names that src/title.rs gives it, and
    // nothing else. PID stands for the copying process.
    const QString titles = nand + "/mlc/usr/title/", outside = scratch.path() + "/outside/",
                  stall = scratch.path() + "/stall";
    const QStringList copies{".rpxrecomp-PID-0.partial", ".rpxrecomp-PID-7.partial", ".rpxrecomp-PID-10.partial",
                             ".rpxrecomp-PID-18446744073709551615.partial"};
    const QStringList spared{".rpxrecomp-1-0.partial",
                             ".rpxrecomp-0-0.partial",
                             ".rpxrecomp-0PID-0.partial",
                             ".rpxrecomp-+PID-0.partial",
                             ".rpxrecomp-PID1-0.partial",
                             ".rpxrecomp--PID-0.partial",
                             ".rpxrecomp--0.partial",
                             ".rpxrecomp-4294967296-0.partial",
                             ".rpxrecomp-PID-01.partial",
                             ".rpxrecomp-PID-00.partial",
                             ".rpxrecomp-PID-18446744073709551616.partial",
                             ".rpxrecomp-PID-99999999999999999999999.partial",
                             ".rpxrecomp-PID-.partial",
                             ".rpxrecomp-PID.partial",
                             ".rpxrecomp-PID-+1.partial",
                             ".rpxrecomp-PID--1.partial",
                             ".rpxrecomp-PID- 1.partial",
                             ".rpxrecomp-PID-1 .partial",
                             ".rpxrecomp-PID-0x1.partial",
                             ".rpxrecomp-PID-1-2.partial",
                             ".rpxrecomp-PID-\u0661.partial",
                             ".rpxrecomp-PID-notes.partial",
                             ".rpxrecomp-PID-1.partial.partial",
                             ".rpxrecomp-PID-1.partial-old",
                             ".RPXRECOMP-PID-1.partial",
                             "x.rpxrecomp-PID-1.partial"};
    write(outside + "mine", "x");
    QString script = "cd '" + titles + "00050000'\n";
    for (const QString &name : copies + spared) script += "mkdir \"" + QString(name).replace("PID", "$$") + "\"\n";
    // Links in and beside a copy, a file with a copy's name, and a linked group of titles.
    script += "echo half > .rpxrecomp-$$-0.partial/a.rpx; ln -s '" + outside +
              "' .rpxrecomp-$$-0.partial/link; ln -s '" + outside +
              "' .rpxrecomp-$$-5.partial\n"
              "echo file > .rpxrecomp-$$-6.partial; mkdir -p '" +
              outside + "'.rpxrecomp-$$-0.partial/deep; ln -s '" + outside +
              "' ../0005000f\n"
              "echo $$ > '" +
              stall + ".pid.new'; mv '" + stall + ".pid.new' '" + stall + ".pid'\n";
    write(stall, script.toUtf8());
    qputenv("FAKE_STALL", stall.toUtf8());
    const auto cancelCopy = [&] {
        QFile::remove(stall + ".pid");
        importer.importTitle(dump);
        while (!QFile::exists(stall + ".pid")) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        importer.cancel();
        waiting.exec();
        assert(!importer.succeeded() && message == "Canceled. Nothing was added.");
        QFile file(stall + ".pid");
        assert(file.open(QIODevice::ReadOnly));
        return QString::fromUtf8(file.readAll()).trimmed();
    };
    const QString pid = cancelCopy();
    const auto there = [&](const QString &folder, const QString &name) {
        return QFileInfo(folder + QString(name).replace("PID", pid));
    };
    for (const QString &name : copies) assert(!there(titles + "00050000/", name).exists());
    for (const QString &name : spared) assert(there(titles + "00050000/", name).isDir());
    assert(there(titles + "00050000/", ".rpxrecomp-PID-5.partial").isSymLink() &&
           there(titles + "00050000/", ".rpxrecomp-PID-6.partial").isFile());
    assert(QFile::exists(outside + "mine") && there(outside, ".rpxrecomp-PID-0.partial/deep").isDir());
    // Neither does it follow a link in place of the titles folder.
    assert(QFile::remove(titles + "0005000f") && QDir().rename(nand + "/mlc/usr/title", outside + "titles") &&
           QFile::link(outside + "titles", nand + "/mlc/usr/title"));
    write(stall, ("mkdir '" + titles + "00050000/'.rpxrecomp-$$-0.partial; echo $$ > '" + stall + ".pid.new'; mv '" +
                  stall + ".pid.new' '" + stall + ".pid'\n")
                     .toUtf8());
    assert(QDir(outside + "titles/00050000/.rpxrecomp-" + cancelCopy() + "-0.partial").exists());
    assert(QFile::remove(nand + "/mlc/usr/title") && QDir().rename(outside + "titles", nand + "/mlc/usr/title"));
    // Closing Cafe during the copy removes it as well.
    write(stall,
          "mkdir '" + titles.toUtf8() + "00050000/'.rpxrecomp-$$-3.partial; touch '" + stall.toUtf8() + ".pid'\n");
    QFile::remove(stall + ".pid");
    {
        NandStore closed;
        closed.importTitle(dump);
        while (!QFile::exists(stall + ".pid")) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    assert(QDir(titles + "00050000").entryList({".rpxrecomp-*-3.partial"}, QDir::Dirs | QDir::Hidden).isEmpty());
    qunsetenv("FAKE_STALL");

    // The game's name comes from the library when it knows one.
    qputenv("FAKE_ID", "0005000012345600");
    NandStore::nameOf = [](const QString &id) {
        return id == "0005000012345600" ? QString("Gambit: The Game") : QString();
    };
    importer.importTitle(dump);
    waiting.exec();
    assert(message == "Gambit: The Game is ready to play." && importer.rebuildingName() == "Gambit: The Game");
    NandStore::nameOf = {};

#ifdef Q_OS_LINUX
    // A build already running drops priority when play starts. New builds also limit make.
    qputenv("FAKE_PRIORITY", "1");
    for (bool alreadyPlaying : {false, true}) {
        importer.setSessionActive(alreadyPlaying);
        importer.rebuildTitle("0005000012345600", "Gambit");
        auto *child = importer.findChildren<QProcess *>().last();
        assert(child->waitForStarted(5000) && child->processId() > 0);
        importer.setSessionActive(true);
        assert(getpriority(PRIO_PROCESS, child->processId()) == 19);
        if (alreadyPlaying) assert(child->processEnvironment().value("JOBS") == "1");
        importer.cancel();
        waiting.exec();
    }
    importer.setSessionActive(false);
    qunsetenv("FAKE_PRIORITY");
#endif

    // Play starts a title that can run, without running anything.
    QStringList launched;
    QObject::connect(&importer, &NandStore::launchReady, [&](const QString &id, const QString &) { launched << id; });
    bool compiled = true;
    NandStore::isReady = [&](const QString &) { return compiled; };
    logged.readAll();
    importer.play("0005000012345600", "Gambit");
    assert(!importer.busy() && launched.size() == 1 && logged.readAll().isEmpty());
    // A different ready title can launch while the original rebuild keeps its worker.
    importer.rebuildTitle("0005000012345600", "Gambit");
    importer.play("0005001010047100", "System Settings");
    assert(importer.busy() && importer.job() == "rebuild" && launched.size() == 2 &&
           launched.last() == "0005001010047100");
    waiting.exec();
    assert(importer.succeeded() && launched.size() == 2);
    launched.removeLast();
    logged.readAll();
    // A queued rebuild takes priority when requested, even with an older, usable bundle.
    const QString gambit = "0005000012345600", other = "00050000abcdef12";
    importer.rebuildTitle(gambit, "Gambit");
    importer.importTitle(dump);
    importer.rebuildTitle(other, "Other");
    importer.play(other, "Other");
    const auto tasks = importer.tasks();
    assert(tasks.size() == 3 && tasks[1].toMap()["titleId"] == other && importer.pendingPlay() == other);
    const int install = tasks.last().toMap()["key"].toInt();
    importer.prioritize(install);
    assert(importer.tasks()[1].toMap()["key"] == install);
    importer.cancelTask(install);
    assert(importer.tasks().size() == 2);
    importer.play(gambit, "Gambit");
    assert(importer.pendingPlay() == gambit && importer.tasks().size() == 2);
    waiting.exec();
    assert(launched == QStringList({gambit, gambit}) && importer.rebuildingId() == other);
    waiting.exec();
    assert(!importer.busy() && launched.size() == 2 && logged.readAll().count("title build ") == 2);
    launched.removeLast();
    // Play while the previous process is stopping starts a fresh job once it exits.
    importer.rebuildTitle(gambit, "Gambit");
    importer.cancel();
    importer.play(gambit, "Gambit", true);
    assert(importer.tasks().size() == 2 && launched.size() == 1);
    waiting.exec();
    assert(importer.busy() && importer.pendingPlay() == gambit && launched.size() == 1);
    waiting.exec();
    assert(!importer.busy() && launched == QStringList({gambit, gambit}));
    launched.removeLast();
    // A canceled launch keeps preparation. Storage writes resume only after the session ends.
    importer.play(gambit, "Gambit", true);
    importer.cancelLaunch();
    importer.importTitle(dump);
    importer.importTitle(dump);
    assert(importer.tasks().size() == 2 && importer.pendingPlay().isEmpty());
    importer.setSessionActive(true);
    waiting.exec();
    assert(importer.busy() && importer.job().isEmpty() && importer.tasks().size() == 1 && launched.size() == 1);
    importer.setSessionActive(false);
    QCoreApplication::processEvents();
    assert(importer.job() == "import");
    waiting.exec();
    assert(!importer.busy() && importer.succeeded() && launched.size() == 1);
    logged.readAll();
    // Ending a session removes only its own wait, including a request that joined an existing rebuild.
    importer.rebuildTitle(gambit, "Gambit");
    importer.play(other, "Other", false, true);
    assert(importer.tasks().size() == 2);
    importer.releaseGuest();
    assert(importer.tasks().size() == 1 && !importer.canceling());
    importer.play(gambit, "Gambit", false, true);
    assert(importer.held());
    importer.releaseGuest();
    assert(!importer.held() && !importer.canceling() && importer.busy());
    waiting.exec();
    assert(importer.succeeded() && launched.size() == 1);
    logged.readAll();
    // The copy has not reported its ID yet. Play joins it once known, even for a forced rebuild.
    importer.importTitle(dump);
    importer.play(gambit, "Gambit", true);
    assert(importer.tasks().size() == 2 && launched.size() == 1);
    waiting.exec();
    assert(!importer.busy() && launched == QStringList({gambit, gambit}) &&
           logged.readAll().count("title build ") == 1);
    launched.removeLast();
    // One that is outdated for its mods is compiled first, though it can run.
    importer.play("0005000012345600", "Gambit", true);
    assert(importer.busy() && importer.job() == "play" && launched.size() == 1);
    waiting.exec();
    assert(importer.succeeded() && launched.size() == 2 &&
           QString::fromUtf8(logged.readAll()).contains("0005000012345600"));
    launched.removeLast();
    // Otherwise it compiles the title, then starts it.
    compiled = false;
    NandStore::onTitlesBuilt = [&] { compiled = compiled || !importer.succeeded(); };
    importer.play("0005000012345600", "Gambit");
    assert(importer.busy() && importer.job() == "play" && importer.progressTitle() == "Getting Gambit ready" &&
           launched.size() == 1);
    compiled = false;
    NandStore::onTitlesBuilt = [&] { compiled = true; };
    waiting.exec();
    assert(importer.succeeded() && launched.size() == 2);
    // A build that is canceled starts over, unless the title can run as it is.
    for (const bool ready : {false, true}) {
        compiled = false;
        NandStore::onTitlesBuilt = {};
        importer.play("0005000012345600", "Gambit");
        compiled = ready;
        importer.cancel();
        waiting.exec();
        assert(message == (ready ? "Canceled. Press Play to try again."
                                 : "Canceled. Gambit starts compiling from the beginning when you press Play."));
    }
    // Hiding the progress window leaves the automatic launch intact.
    compiled = false;
    NandStore::onTitlesBuilt = {};
    importer.play("0005000012345600", "Gambit");
    NandStore::onTitlesBuilt = [&] { compiled = true; };
    importer.showProgress();
    importer.hideProgress();
    waiting.exec();
    assert(importer.succeeded() && message == "Gambit is ready to play." && launched.size() == 3);
    launched.removeLast();
    // A build that ends well and still cannot start does not try to.
    compiled = false;
    NandStore::onTitlesBuilt = {};
    importer.play("0005000012345600", "Gambit");
    waiting.exec();
    assert(!importer.succeeded() && message.startsWith("Could not start Gambit") && launched.size() == 2);
    // For a running title it never starts another one: it only tells that the game is ready.
    int ends = 0;
    const auto counted = QObject::connect(&importer, &NandStore::finished, [&] { ++ends; });
    NandStore::onTitlesBuilt = {};
    importer.play("0005000012345600", "Gambit", false, true);
    assert(importer.busy() && importer.held() && importer.compiling() &&
           importer.progressTitle() == "Getting Gambit ready");
    NandStore::onTitlesBuilt = [&] { compiled = true; };
    waiting.exec();
    assert(importer.succeeded() && importer.held() && message == "Gambit is ready to play." && ends == 1 &&
           launched.size() == 2);
    // Compiled meanwhile by someone else, it is ready at once.
    logged.readAll();
    importer.play("0005000012345600", "Gambit", false, true);
    assert(!importer.busy() && importer.succeeded() && ends == 2 && launched.size() == 2 && logged.readAll().isEmpty());
    // A canceled one says what that means.
    compiled = false;
    NandStore::onTitlesBuilt = {};
    importer.play("0005000012345600", "Gambit", false, true);
    importer.cancel();
    waiting.exec();
    assert(!importer.succeeded() && ends == 3 && message == "Gambit was not compiled, so it did not start.");
    // It does not build the system files that the running title uses.
    bundles.clear();
    importer.play("0005000012345600", "Gambit", false, true);
    assert(!importer.busy() && !importer.succeeded() && ends == 4 &&
           message.startsWith("Could not start Gambit. Cafe's system files changed"));
    QObject::disconnect(counted);
    // Without what every title needs, it says what to choose.
    importer.play("0005000012345600", "Gambit");
    assert(!importer.held());
    assert(!importer.busy() && !importer.succeeded() &&
           message.startsWith("Cafe's system files need compiling first."));

    // A standalone program runs without the system files, whether they are missing or outdated. A console
    // title that is compiled still needs them.
    const QString homebrew = "ffffffffffffffff";
    NandStore::isStandalone = [&](const QString &id) { return id == homebrew; };
    compiled = true;
    logged.readAll();
    launched.clear();
    for (const bool outdated : {false, true}) {
        if (outdated)
            bundles = {{CAFE_UI_BUNDLE_IOSU, "/iosu/iosu.so", "old"}, {CAFE_UI_BUNDLE_ROOT, "/root/app.so", "old"}};
        importer.play(homebrew, "demo");
        assert(!importer.busy() && launched == QStringList(homebrew));
        importer.play(gambit, "Gambit");
        assert(!importer.busy() && !importer.succeeded() && launched == QStringList(homebrew) &&
               message.startsWith("Cafe's system files need compiling first."));
        // Nor does it wait for a game that compiles.
        importer.rebuildTitle(gambit, "Gambit");
        importer.play(homebrew, "demo");
        assert(importer.busy() && launched == QStringList({homebrew, homebrew}));
        waiting.exec();
        assert(launched.size() == 2 && logged.readAll().count("title build ") == 1);
        launched.clear();
    }
    bundles.clear();
    launched = {gambit, gambit};
    NandStore::isStandalone = {};

    // The parts that cannot run are the only ones setup.sh builds, before the title.
    write(scratch.path() + "/repo/scripts/system-titles.txt",
          "# comment\nmenu:00050010/10040?00::Wii U Menu\nset:00050010/10047100::System Settings\n"
          "hbm:00050030/1001010a:--slot hbm:HOME Menu\n");
    const QString setup = scratch.path() + "/repo/scripts/setup.sh";
    writeExecutable(
        setup,
        "#!/bin/sh\necho \"setup $@\" >> " + log.toUtf8() +
            "\n[ -z \"$FAKE_FAIL\" ] || { echo 'x.c:1: error: broken'; echo 'make: *** [all] Error 1'; exit 1; }\n");
    const QString console = scratch.path() + "/dumps";
    write(console + "/system/title/00050010/1000400a/code/root.rpx", "rpx");
    for (const char *title : {"00050010/10040100", "00050010/10047100"}) {
        write(console + "/storage_mlc01/sys/title/" + title + "/code/app.rpx", "rpx");
        write(nand + "/mlc/sys/title/" + title + "/code/app.rpx", "rpx");
    }
    write(scratch.path() + "/repo/build/dumps/fw/fw-body.bin", firmware("", 0x604));
    qunsetenv("FW_BODY");
    NandStore builder;
    QObject::connect(&builder, &NandStore::finished, [&](const QString &text) {
        message = text;
        waiting.quit();
    });
    QObject::connect(&builder, &NandStore::launchReady, [&](const QString &id, const QString &) { launched << id; });
    // HOME Menu has no program in this dump, so it does not count.
    assert(builder.systemTotal() == 2 && builder.systemBuilt() == 0);
    logged.readAll();
    bundles = {core[1]};
    NandStore::onTitlesBuilt = [&] {
        bundles = core;
        compiled = true;
    };
    builder.play("0005000012345600", "Gambit");
    // The recheck before play found everything, so nothing ran.
    assert(launched.size() == 3 && logged.readAll().isEmpty());
    bundles = {core[1]};
    compiled = false;
    NandStore::onTitlesBuilt = {};
    builder.play("0005000012345600", "Gambit");
    assert(builder.busy() && builder.progressStep() == "Part 1 of 2: system files");
    NandStore::onTitlesBuilt = [&] {
        bundles = core;
        compiled = true;
    };
    waiting.exec();
    const QStringList steps = QString::fromUtf8(logged.readAll()).split('\n', Qt::SkipEmptyParts);
    assert(builder.succeeded() && launched.size() == 4 && steps[0].startsWith("setup ") &&
           steps[0].endsWith(" --part iosu"));
    assert(steps[1].contains("0005000012345600"));

    // Play joining an existing rebuild still gets the missing system files on its first attempt.
    bundles = {core[1]};
    NandStore::onTitlesBuilt = {};
    builder.recheck();
    builder.rebuildTitle(gambit, "Gambit");
    builder.play(gambit, "Gambit");
    assert(builder.tasks().size() == 1 && builder.progressStep() == "Part 1 of 2: system files");
    NandStore::onTitlesBuilt = [&] {
        bundles = core;
        compiled = true;
    };
    waiting.exec();
    const QByteArray joined = logged.readAll();
    assert(builder.succeeded() && launched.size() == 5 && launched.last() == gambit);
    assert(joined.startsWith("setup ") && joined.count("title build ") == 1);
    launched.removeLast();

    // The system apps: the missing ones, and all of them when none is.
    bundles = core;
    bundles.push_back({CAFE_UI_BUNDLE_TITLE, "/bundles/menu/men.so", "", 0x0005001010040100});
    bundles.push_back({CAFE_UI_BUNDLE_TITLE, "/bundles/set/set.so", "old"});
    NandStore::onTitlesBuilt = {};
    builder.recheck();
    assert(builder.systemBuilt() == 1 && builder.systemOutdated() == 1);
    NandStore::onTitlesBuilt = [&] { bundles.back().problem.clear(), bundles.back().id = 0x0005001010047100; };
    builder.build();
    builder.play(gambit, "Gambit");
    assert(builder.busy() && launched.size() == 5 && launched.last() == gambit);
    launched.removeLast();
    waiting.exec();
    assert(builder.succeeded() && QString::fromUtf8(logged.readAll()).endsWith(" --part set\n"));
    NandStore::onTitlesBuilt = {};
    builder.recheck();
    builder.build();
    waiting.exec();
    assert(builder.succeeded() && QString::fromUtf8(logged.readAll())
                                      .endsWith(output.toUtf8() + " --part iosu --part root --part menu --part set\n"));
    // The first error is the reason, not make's last line.
    qputenv("FAKE_FAIL", "1");
    builder.build();
    waiting.exec();
    assert(!builder.succeeded() && message == "Could not build the system apps: broken");
    qunsetenv("FAKE_FAIL");
    // Even a successful command must leave the requested apps usable.
    bundles = core;
    builder.recheck();
    builder.build();
    waiting.exec();
    assert(!builder.succeeded() && message.contains("not built: Wii U Menu, System Settings."));
    bundles.clear();

    // Reset creates the new storage before it moves the current one, which stays when that fails.
    write(nand + "/marker", "mine");
    write(nand + "/slc/title/00050010/1000400a/code/coreinit.rpl", "rpl");
    write(nand + "/slc/title/00050010/1000400a/code/root.rpx", "rpx");
    write(nand + "/slc/config/system.xml", "xml");
    write(nand + "/slc/rights/ticket/apps/1.tik", "tik");
    const auto backups = [&] { return QDir(scratch.path()).entryList({"nand.*"}, QDir::Dirs); };
    // A complete NAND lets an incomplete dump build titles, but not replace that NAND.
    builder.recheck();
    assert(builder.hasDump() && !builder.missingTools().isEmpty());
    builder.reset();
    assert(!builder.busy() && QFile::exists(nand + "/marker") && backups().isEmpty());
    for (const char *file :
         {"title/00050010/1000400a/code/coreinit.rpl", "config/system.xml", "rights/ticket/apps/1.tik"})
        write(console + "/system/" + file, "x");
    // Stopping it removes the copy and leaves other processes' alone.
    write(tool, "#!/bin/sh\ncd '" + scratch.path().toUtf8() +
                    "'; mkdir .rpxrecomp-$$-0.partial .rpxrecomp-1-0.partial; touch copying; sleep 30\n");
    {
        NandStore closed;
        for (const bool cancel : {true, false}) {
            closed.reset();
            while (!QFile::exists(scratch.path() + "/copying"))
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            assert(QFile::remove(scratch.path() + "/copying"));
            if (!cancel) break;
            QEventLoop ended;
            QObject::connect(&closed, &NandStore::finished, &ended, &QEventLoop::quit);
            closed.cancel();
            ended.exec();
            assert(QDir(scratch.path() + "/.rpxrecomp-1-0.partial").removeRecursively());
        }
    }
    assert(QDir(scratch.path()).entryList({".rpxrecomp-*"}, QDir::Dirs | QDir::Hidden) ==
           QStringList{".rpxrecomp-1-0.partial"});
    assert(QFile::exists(nand + "/marker") && backups().isEmpty());
    // So does stopping one of two resets that started together.
    write(tool, "#!/bin/sh\nmkdir -p \"$5\"; sleep 30\n");
    {
        NandStore one, two;
        one.reset();
        two.reset();
        for (QDeadlineTimer limit(10000); backups().size() < 2 && !limit.hasExpired();)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        assert(backups().size() == 2);
        QEventLoop ended;
        QObject::connect(&one, &NandStore::finished, &ended, &QEventLoop::quit);
        one.cancel();
        ended.exec();
        assert(backups().size() == 1);
    }
    assert(backups().isEmpty());
    write(tool, "#!/bin/sh\n[ -z \"$FAKE_FAIL\" ] || { echo 'simulated storage failure'; exit 1; }\n"
                "[ -n \"$FAKE_EMPTY\" ] && exit 0\n"
                "mkdir -p \"$5\" && cp -r '" +
                    nand.toUtf8() + "/slc' '" + nand.toUtf8() + "/mlc' '" + nand.toUtf8() +
                    "/nand.json' \"$5\"\n"
                    "[ -z \"$FAKE_DROP\" ] || rm -r \"$5/$FAKE_DROP\"\n"
                    "[ -z \"$FAKE_BLOCK\" ] || touch \"$5/firmware\"\n");
    qputenv("FAKE_FAIL", "1");
    builder.reset();
    waiting.exec();
    assert(!builder.succeeded() &&
           message == "Nothing was changed. Could not create new storage: simulated storage failure");
    assert(QFile::exists(nand + "/marker") && backups().isEmpty());
    qunsetenv("FAKE_FAIL");
    // A command that ends well without making one is no success.
    qputenv("FAKE_EMPTY", "1");
    builder.reset();
    waiting.exec();
    assert(!builder.succeeded() && QFile::exists(nand + "/marker") && backups().isEmpty());
    qunsetenv("FAKE_EMPTY");
    // Neither is one that made an incomplete one, which rpxrecomp only warns about. It is not kept.
    const std::pair<const char *, const char *> drops[] = {
        {"nand.json", "nand.json"},
        {"mlc", "mlc"},
        {"slc/config/system.xml", "console settings"},
        {"slc/rights", "game tickets"},
        {"slc/title/00050010/1000400a/code/coreinit.rpl", "system libraries"},
        {"slc/title/00050010/1000400a/code/root.rpx", "root.rpx"}};
    for (const auto &[file, named] : drops) {
        qputenv("FAKE_DROP", file);
        builder.reset();
        waiting.exec();
        assert(!builder.succeeded() && QFile::exists(nand + "/marker") && backups().isEmpty());
        assert(message.startsWith("Nothing was changed.") && message.contains(named));
    }
    qunsetenv("FAKE_DROP");
    // The swap can fail as well: at once, after the current one was moved, or also on the way back.
    const auto rename = NandStore::move;
    int moves = 0;
    for (const int works : {0, 1}) {
        moves = 0;
        NandStore::move = [&](const QString &from, const QString &to) {
            return (++moves == 1 ? works : !to.endsWith("/nand") || from.contains(".backup ")) && rename(from, to);
        };
        builder.reset();
        waiting.exec();
        assert(!builder.succeeded() && builder.exists() && QFile::exists(nand + "/marker") && moves == (works ? 3 : 1));
        assert(message.contains("Yours is unchanged") && backups().size() == 1 && message.contains(backups()[0]) &&
               backups()[0].startsWith("nand.new "));
        assert(QDir(scratch.path() + "/" + backups()[0]).removeRecursively());
    }
    moves = 0;
    NandStore::move = [&](const QString &from, const QString &to) { return ++moves == 1 && rename(from, to); };
    builder.reset();
    waiting.exec();
    const QStringList kept = QDir(scratch.path()).entryList({"nand.backup *"}, QDir::Dirs);
    assert(!builder.succeeded() && !builder.exists() && moves == 3 && kept.size() == 1);
    assert(QFile::exists(scratch.path() + "/" + kept[0] + "/marker"));
    // It says where the storage is and how to get it back.
    assert(!message.contains("unchanged") && message.contains("Rename " + kept[0] + " to nand in " + scratch.path()));
    NandStore::move = rename;
    assert(QDir().rename(scratch.path() + "/" + kept[0], nand));
    for (const QString &unused : backups()) assert(QDir(scratch.path() + "/" + unused).removeRecursively());
    builder.recheck();
    assert(builder.exists() && backups().isEmpty());
    // Cafe's copy of the firmware goes into the new storage, or the current one stays.
    write(nand + "/firmware/fw-body.bin", firmware("kept", 0x604));
    qputenv("FAKE_BLOCK", "1");
    builder.reset();
    waiting.exec();
    assert(!builder.succeeded() && message.startsWith("Nothing was changed.") && QFile::exists(nand + "/marker") &&
           backups().isEmpty());
    qunsetenv("FAKE_BLOCK");
    builder.reset();
    waiting.exec();
    assert(contents(nand + "/firmware/fw-body.bin") == firmware("kept", 0x604));
    assert(QFile::remove(nand + "/firmware/fw-body.bin"));
    assert(builder.succeeded() && builder.exists() && !QFile::exists(nand + "/marker") && backups().size() == 1);
    assert(QFile::exists(scratch.path() + "/" + backups()[0] + "/marker") && message.contains(backups()[0]));

    // The console's root program is compiled from the dump or the storage. Without it in either, nothing new can be.
    const QString rootProgram = console + "/system/title/00050010/1000400a/code/root.rpx";
    assert(QFile::remove(rootProgram) && QFile::remove(nand + "/slc/title/00050010/1000400a/code/root.rpx"));
    builder.recheck();
    assert(builder.exists() && builder.nandProblem().isEmpty() && !builder.hasDump() &&
           !builder.missingTools().isEmpty());
    assert(builder.dumpStatus().contains("system/title/00050010/1000400a/code/root.rpx") &&
           builder.dumpStatus().contains("from your console"));
    logged.readAll();
    builder.reset();
    assert(!builder.busy() && backups().size() == 1);
    compiled = false;
    builder.play("0005000012345600", "Gambit");
    assert(!builder.busy() && !builder.succeeded() &&
           message.contains("Copy system/title/00050010/1000400a/code/root.rpx from your console"));
    // What is compiled still plays, and the system apps are still known.
    bundles = core;
    compiled = true;
    const auto before = launched.size();
    builder.play("0005000012345600", "Gambit");
    assert(launched.size() == before + 1 && builder.systemTotal() == 2 && logged.readAll().isEmpty());
    bundles.clear();
    write(rootProgram, "rpx");

    // Custom dump and firmware paths persist, accept file URLs, normalize storage_mlc01, and recheck live.
    qunsetenv("CAFE_DUMPS");
    qunsetenv("FW_BODY");
    QFile::remove(scratch.path() + "/repo/build/dumps/fw/fw-body.bin");
    // An existing iosu.sources beside the test can point to firmware outside the fixture.
    qputenv("CAFE_BUILD_ROOT", (scratch.path() + "/empty-build").toUtf8());
    NandStore setupStore;
    assert(!setupStore.hasDump() && !setupStore.hasFirmware() && !setupStore.restartNeeded());
    const QString customDump = scratch.path() + "/my-dump";
    const QString customFw = scratch.path() + "/my-fw/fw-body.bin";
    write(customDump + "/readme.txt", "x");
    // The Storage page has the dump under Console files. Other pages name the page.
    setupStore.setDumpPath(customDump);
    assert(setupStore.buildBlocked() == "Choose your console dump under Console files");
    assert(setupStore.playBlocked() == "Choose your console dump on the Storage page");
    QString refused;
    QObject::connect(&setupStore, &NandStore::finished, [&](const QString &text) { refused = text; });
    setupStore.play("0005000012345600", "Gambit");
    assert(refused.endsWith("Choose your console dump on the Storage page."));
    // The storage still has what came from the earlier dump, until that one is chosen again.
    const QString earlier = scratch.path() + "/repo/build/dumps/console";
    assert(setupStore.exists() && setupStore.dumpChanged());
    setupStore.setDumpPath(earlier);
    assert(!setupStore.dumpChanged());
    setupStore.setDumpPath(customDump);
    assert(setupStore.dumpChanged());
    assert(!setupStore.hasDump() && setupStore.dumpStatus().contains("is not a console dump"));
    write(customDump + "/storage_mlc01/sys/title/00050010/10040100/meta/meta.xml", "<meta/>");
    setupStore.recheck();
    assert(!setupStore.hasDump() && setupStore.dumpStatus().contains("incomplete"));
    write(customDump + "/system/title/00050010/1000400a/code/root.rpx", "x");
    for (const char *file :
         {"title/00050010/1000400a/code/coreinit.rpl", "config/system.xml", "rights/ticket/apps/1.tik"})
        write(customDump + "/system/" + file, "x");
    // Picking storage_mlc01 directly steps up to the parent dump root.
    setupStore.setDumpPath(QUrl::fromLocalFile(customDump + "/storage_mlc01").toString());
    assert(setupStore.dumpsPath() == customDump && setupStore.hasDump());
    // So does any other folder in it, which a folder picker returns when the player opens the dump itself.
    write(customDump + "/slccmpt01/title/x", "x");
    for (const char *child : {"slccmpt01", "system"}) {
        setupStore.setDumpPath({});
        setupStore.setDumpPath(customDump + "/" + child);
        assert(setupStore.dumpsPath() == customDump && setupStore.hasDump());
    }
    // A dump beside another one is used as it is, and only the dump's own folders step up.
    write(customDump + "/older/storage_mlc01/sys/title/x", "x");
    setupStore.setDumpPath(customDump + "/older");
    assert(setupStore.dumpsPath() == customDump + "/older");
    setupStore.setDumpPath(customDump + "/system/config");
    assert(setupStore.dumpsPath() == customDump + "/system/config" && !setupStore.hasDump());
    setupStore.setDumpPath(customDump);
    setupStore.setFirmwarePath(QUrl::fromLocalFile(customFw).toString());
    assert(setupStore.firmwarePath() == customFw && !setupStore.hasFirmware());
    // Files that are not the decrypted body are named.
    write(customFw, "fw");
    setupStore.recheck();
    assert(!setupStore.hasFirmware() && setupStore.firmwareStatus().contains("not a decrypted fw.img body"));
    write(customFw, firmware("\xEF\xA2\x82\xD9", 0x700));
    setupStore.recheck();
    assert(!setupStore.hasFirmware() && setupStore.firmwareStatus().contains("still encrypted"));
    write(customFw, firmware("\xEF\xA2\x82\xD9", 0x804));
    setupStore.recheck();
    assert(!setupStore.hasFirmware() && setupStore.firmwareStatus().contains("0x200-byte header"));
    // Only one version is tested. Another one works as far as Cafe can tell, so it is a warning.
    write(customFw, firmware("", 0x604));
    setupStore.recheck();
    assert(setupStore.hasFirmware() && !setupStore.firmwareWrong() &&
           setupStore.firmwareStatus().contains("not tested"));
    const QByteArray tested = NandStore::testedFirmware;
    NandStore::testedFirmware = QCryptographicHash::hash(firmware("", 0x604), QCryptographicHash::Sha256).toHex();
    setupStore.recheck();
    assert(setupStore.hasFirmware() && setupStore.firmwareStatus().isEmpty());
    write(customFw, firmware("x", 0x604));
    setupStore.recheck();
    assert(setupStore.hasFirmware() && setupStore.firmwareStatus().contains("not tested"));
    // The storage got a copy of the tested one. One that Cafe cannot vouch for neither replaces it nor is offered.
    const QString copy = nand + "/firmware/fw-body.bin";
    assert(contents(copy) == firmware("", 0x604) && !setupStore.firmwareCopyDiffers());
    assert((QFile::permissions(copy) & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)) ==
           0);
    // Another good one replaces it only when the player says so.
    NandStore::testedFirmware = QCryptographicHash::hash(firmware("x", 0x604), QCryptographicHash::Sha256).toHex();
    setupStore.recheck();
    assert(setupStore.firmwareCopyDiffers() && contents(copy) == firmware("", 0x604));
    setupStore.replaceFirmwareCopy();
    assert(!setupStore.firmwareCopyDiffers() && contents(copy) == firmware("x", 0x604));
    // It stands in while the player's file is gone, and not for a file that is there and wrong.
    assert(QFile::remove(customFw));
    setupStore.recheck();
    assert(setupStore.hasFirmware() && !setupStore.firmwareWrong() && setupStore.firmwarePath() == copy);
    assert(setupStore.firmwareStatus() == "Your firmware file is gone, so Cafe uses its own copy.");
    write(customFw, "fw");
    setupStore.recheck();
    assert(!setupStore.hasFirmware() && setupStore.firmwarePath() == customFw);
    write(customFw, firmware("x", 0x604));
    // A damaged copy is made again.
    write(copy, "cut off");
    setupStore.recheck();
    assert(setupStore.firmwarePath() == customFw && contents(copy) == firmware("x", 0x604));
    // Without a copy, the player must not delete their own file.
    assert(QFile::remove(copy) && QDir().rmdir(nand + "/firmware"));
    write(nand + "/firmware", "in the way");
    setupStore.recheck();
    assert(setupStore.hasFirmware() &&
           setupStore.firmwareStatus() == "Cafe could not make its own copy of this firmware, so keep your file.");
    assert(QFile::remove(nand + "/firmware"));
    setupStore.recheck();
    assert(setupStore.firmwareStatus().isEmpty() && contents(copy) == firmware("x", 0x604));
    NandStore::testedFirmware = tested;
    // Saved paths reload on a new NandStore instance when env vars are unset.
    NandStore reloaded;
    assert(reloaded.dumpsPath() == customDump && reloaded.hasDump());
    assert(reloaded.firmwarePath() == customFw && reloaded.hasFirmware());
    // Env vars take precedence over saved paths.
    qputenv("CAFE_DUMPS", (scratch.path() + "/env-dumps").toUtf8());
    qputenv("FW_BODY", (scratch.path() + "/env-fw.bin").toUtf8());
    NandStore overridden;
    assert(overridden.dumpsPath() == scratch.path() + "/env-dumps" && !overridden.hasDump());
    assert(overridden.firmwarePath() == scratch.path() + "/env-fw.bin" && !overridden.hasFirmware());
    assert(QFile::remove(copy));
    // Empty string clears saved path back to default.
    qunsetenv("CAFE_DUMPS");
    qunsetenv("FW_BODY");
    reloaded.setDumpPath({});
    reloaded.setFirmwarePath({});
    assert(reloaded.dumpsPath() == scratch.path() + "/repo/build/dumps/console");
    assert(reloaded.firmwarePath() == scratch.path() + "/repo/build/dumps/fw/fw-body.bin");

    qunsetenv("CAFE_BUILD_ROOT");
    system_apps();
    packaged();
    added_program();
    tickets();
    downloading();
    restoring();
    shaders();
}
