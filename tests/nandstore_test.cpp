#include "nandstore.h"
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QUrl>
#include <cassert>

namespace {
void write(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly) && file.write(data) == data.size());
}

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
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    assert(NandStore::describeStep("== pull /vol/system/config") == "Pulling /vol/system/config");
    assert(NandStore::describeStep("== rpxrecomp") == "Building the recompiler");
    assert(NandStore::describeStep("== nand: checking /a/nand") == "Updating the NAND");
    assert(NandStore::describeStep("== nand init (/a/nand)") == "Updating the NAND");
    assert(NandStore::describeStep("== host (/a/host/cafe)") == "Building the runtime");
    assert(NandStore::describeStep("== menu") == "Building menu");
    assert(NandStore::describeStep("== chat (skipped: /a/code not in dump)").isEmpty());
    assert(NandStore::describeStep("   Compiling rpxrecomp v0.1.0").isEmpty());

    QTemporaryDir scratch;
    assert(scratch.isValid());
    const QString nand = scratch.path() + "/nand";
    qunsetenv("RECOMP_MODS_DIR");
    qputenv("XDG_CONFIG_HOME", (scratch.path() + "/config").toUtf8());
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (scratch.path() + "/repo").toUtf8());
    qputenv("CAFE_DUMPS", (scratch.path() + "/dumps").toUtf8());
    qputenv("CAFE_DEBUG", (scratch.path() + "/missing").toUtf8());
    CafeUiHost host{};
    NandStore::setHost(&host);
    NandStore::program = scratch.path() + "/cafe";
    write(NandStore::program, "old");
    {
        QFile old(NandStore::program);
        assert(old.open(QIODevice::ReadWrite) && old.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
    }
    write(nand + "/nand.json", "{}");
    write(nand + "/mlc/usr/save/00050000/10101d00/user/80000001/save.dat", "progress");
    write(nand + "/mlc/usr/save/00050010/1004d100/meta/meta.xml", "<menu/>");

    NandStore store;
    assert(store.staleBundle().isEmpty());
    host.outdated = [](void *) { return "/bundles/set/set.so was built for ABI 1"; };
    assert(store.staleBundle() == "/bundles/set/set.so was built for ABI 1");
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
    assert(message == "This title has no saves yet" && !store.succeeded() && store.lastJob() == "backup");

    // One title's saves, under a name a file can hold.
    store.backupSaves("0005000010101d00", "Kart: Deluxe/8");
    assert(store.busy() && store.job() == "backup");
    waiting.exec();
    const QStringList kart = archives(store, "Kart Deluxe8");
    assert(store.succeeded() && !store.busy() && kart.size() == 1 && message == "Saved to " + kart[0]);
    const QString one = listing(store.backupsPath() + "/" + kart[0]);
    assert(one.contains("usr/save/00050000/10101d00/user/80000001/save.dat") && !one.contains("1004d100"));

    // Every title's saves.
    store.backupSaves();
    waiting.exec();
    const QStringList all = archives(store, "All saves");
    assert(store.succeeded() && all.size() == 1);
    const QString both = listing(store.backupsPath() + "/" + all[0]);
    assert(both.contains("usr/save/00050000/10101d00/user/80000001/save.dat") && both.contains("usr/save/00050010/1004d100/meta/meta.xml"));

    // Importing a game installs it, then builds the installed copy. The tool is a script that logs
    // its arguments and environment.
    const QString log = scratch.path() + "/tool.log", tool = scratch.path() + "/repo/target/release/rpxrecomp";
    write(tool, "#!/bin/sh\n"
                "echo \"$@\" >> " + log.toUtf8() + "\n"
                "if [ \"$1 $2\" = \"nand install\" ]; then\n"
                "  [ -d \"$3/code\" ] || { echo \"$3: no app.xml and no title ID in the path\"; exit 1; }\n"
                "  mkdir -p \"$4/mlc/usr/title/${FAKE_ID%????????}/${FAKE_ID#????????}\"\n"
                "  echo \"$4: ${FAKE_WORD:-installed} $FAKE_ID (Gambit)\"\n"
                "else echo \"HOST=$HOST\" >> " + log.toUtf8() + "\n"
                "  [ \"$RPX_SKIP_HOST\" = 1 ] || { echo 'this would replace the open Cafe'; exit 1; }\n"
                "  [ -z \"$RPX_PROGRESS\" ] || printf 'rpx-progress: build 4\\nrpx-progress: object\\nrpx-progress: object\\nrpx-progress: link\\n'\n"
                "fi\n");
    QFile::setPermissions(tool, QFile::permissions(tool) | QFile::ExeUser);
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
    QObject::connect(&importer, &NandStore::progressChanged, [&] { progress << importer.progressTitle() + "|" + importer.progressDetail(); });
    importer.importTitle(QUrl::fromLocalFile(dump).toString());
    assert(importer.busy() && importer.job() == "import" && importer.step() == "Adding to the NAND");
    assert(importer.compiling() && importer.progressTitle() == "Adding to the NAND" && importer.progressIndeterminate());
    waiting.exec();
    assert(progress.contains("Compiling Gambit|Compiling code, 2 of 4") && progress.last() == "Compiling Gambit|Linking" && importer.progressPercent() == 99 && !importer.compiling());
    assert(importer.succeeded() && message == "Added Gambit to your library." && listed == 1);
    QFile logged(log);
    assert(logged.open(QIODevice::ReadOnly));
    const QStringList lines = QString::fromUtf8(logged.readAll()).split('\n', Qt::SkipEmptyParts);
    assert(lines.size() == 3 && lines[0] == "nand install " + dump + " " + nand);
    assert(lines[1] == nand + "/mlc/usr/title/00050000/12345600 -o " + output + "/bundles/0005000012345600 --nand --coreinit all --gx2 real");
    assert(lines[2] == "HOST=" + QCoreApplication::applicationDirPath());

    importer.importTitle(scratch.path() + "/missing");
    waiting.exec();
    assert(!importer.succeeded() && message == "Could not add the title: no app.xml and no title ID in the path");

    // An update rebuilds the installed base game, including its code mods.
    assert(QDir().mkpath(nand + "/mods"));
    qputenv("FAKE_ID", "0005000e12345600");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && listed == 2);
    const QString build = lines[1] + " --mods-dir " + nand + "/mods";
    assert(QString::fromUtf8(logged.readAll()).split('\n').contains(build));

    // A title that is already installed is built again, which retries a build that failed. Titles run in
    // processes of their own, so the next Play uses the new build without a restart.
    qputenv("FAKE_ID", "0005000012345600");
    qputenv("FAKE_WORD", "already installed");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && !importer.restartNeeded() && listed == 3);
    assert(message == "Added Gambit to your library.");

    logged.readAll();
    importer.rebuildTitle("0005000012345600", "Gambit");
    assert(importer.busy() && importer.job() == "rebuild" && importer.rebuildingId() == "0005000012345600");
    importer.rebuildTitle("bad");
    assert(importer.busy() && !importer.succeeded() && message.contains("busy"));
    waiting.exec();
    assert(importer.succeeded() && !importer.restartNeeded() && listed == 4 && importer.lastJob() == "rebuild");
    assert(message == "Rebuilt Gambit." && QString::fromUtf8(logged.readAll()).startsWith(build + "\n"));

    importer.rebuildTitle("00050000../badid");
    assert(!importer.busy() && !importer.succeeded() && message.contains("invalid", Qt::CaseInsensitive));
    importer.rebuildTitle("0005000011111111");
    assert(!importer.busy() && !importer.succeeded() && message.contains("NAND"));
    assert(QDir().mkpath(nand + "/mlc/usr/title/00050000/abcdef12"));
    importer.rebuildTitle("00050000ABCDEF12");
    assert(importer.rebuildingId() == "00050000abcdef12");
    waiting.exec();
    assert(importer.succeeded() && listed == 5);

    // Importing a title with no program clears stale rebuildingId from the prior rebuild.
    qputenv("FAKE_ID", "0005000c12345600");
    qputenv("FAKE_WORD", "installed");
    importer.importTitle(dump);
    waiting.exec();
    assert(importer.succeeded() && importer.rebuildingId().isEmpty());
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

    // Custom dump and firmware paths persist, accept file URLs, normalize storage_mlc01, and recheck live.
    qunsetenv("CAFE_DUMPS");
    qunsetenv("FW_BODY");
    NandStore setupStore;
    assert(!setupStore.hasDump() && !setupStore.hasFirmware() && !setupStore.restartNeeded());
    const QString customDump = scratch.path() + "/my-dump";
    const QString customFw = scratch.path() + "/my-fw/fw-body.bin";
    write(customDump + "/storage_mlc01/sys/title/00050010/10040100/meta/meta.xml", "<meta/>");
    // Picking storage_mlc01 directly steps up to the parent dump root.
    setupStore.setDumpPath(QUrl::fromLocalFile(customDump + "/storage_mlc01").toString());
    assert(setupStore.dumpsPath() == customDump && setupStore.hasDump());
    setupStore.setFirmwarePath(QUrl::fromLocalFile(customFw).toString());
    assert(setupStore.firmwarePath() == customFw && !setupStore.hasFirmware());
    write(customFw, "fw");
    setupStore.recheck();
    assert(setupStore.hasFirmware());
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
    // Empty string clears saved path back to default.
    qunsetenv("CAFE_DUMPS");
    qunsetenv("FW_BODY");
    reloaded.setDumpPath({});
    reloaded.setFirmwarePath({});
    assert(reloaded.dumpsPath() == scratch.path() + "/repo/build/dumps/console");
    assert(reloaded.firmwarePath() == scratch.path() + "/repo/build/dumps/fw/fw-body.bin");
}
