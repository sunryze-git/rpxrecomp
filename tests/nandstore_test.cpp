#include "nandstore.h"
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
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
    qputenv("RECOMP_NAND", nand.toUtf8());
    qputenv("CAFE_REPO", (scratch.path() + "/repo").toUtf8());
    qputenv("CAFE_DUMPS", (scratch.path() + "/dumps").toUtf8());
    qputenv("CAFE_DEBUG", (scratch.path() + "/missing").toUtf8());
    CafeUiHost host{};
    NandStore::setHost(&host);
    write(nand + "/nand.json", "{}");
    write(nand + "/mlc/usr/save/00050000/10101d00/user/80000001/save.dat", "progress");
    write(nand + "/mlc/usr/save/00050010/1004d100/meta/meta.xml", "<menu/>");

    NandStore store;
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
}
