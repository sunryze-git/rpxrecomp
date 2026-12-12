#include "nandstore.h"
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <sys/file.h>
#include <QFileInfo>
#include <QUrl>
#include <cstdio>

namespace {
const CafeUiHost *host;

void report(const QString &line) { std::fprintf(stderr, "nand: %s\n", qPrintable(line)); }
} // namespace

void NandStore::setHost(const CafeUiHost *value) { host = value; }

QString NandStore::location() {
    if (qEnvironmentVariableIsSet("RECOMP_NAND")) return QDir::cleanPath(qEnvironmentVariable("RECOMP_NAND"));
    const QString data = qEnvironmentVariable("XDG_DATA_HOME", QDir::homePath() + "/.local/share");
    return QDir::cleanPath(data + "/rpxrecomp/nand");
}

// The tools sit in the source tree that built the host: build/recomp/host/cafe is three levels down.
NandStore::NandStore(QObject *parent) : QObject(parent), root(location()) {
    const QString repo = qEnvironmentVariable("CAFE_REPO", QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../../.."));
    for (const char *kind : {"release", "debug"}) {
        const QString candidate = repo + "/target/" + kind + "/rpxrecomp";
        if (tool.isEmpty() && QFileInfo(candidate).isExecutable()) tool = candidate;
    }
    dumps = qEnvironmentVariable("CAFE_DUMPS", repo + "/build/dumps/console");
    if (tool.isEmpty()) missing = "rpxrecomp is not built (make recompiler)";
    else if (!QFileInfo(dumps + "/storage_mlc01/sys/title").isDir())
        missing = "no console dump at " + dumps + " (see scripts/setup.sh --pull)";
    refresh();
}

int NandStore::built() const { return int(host->title_count); }

void NandStore::refresh() {
    initialized = QFileInfo::exists(root + "/nand.json");
    installed = 0;
    for (const char *group : {"00050010", "0005001b", "00050030"})
        installed += int(QDir(root + "/mlc/sys/title/" + group).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
    emit changed();
}

void NandStore::showInFiles() { QDesktopServices::openUrl(QUrl::fromLocalFile(root)); }

void NandStore::run(const QStringList &arguments, const QString &success, const QString &failure) {
    if (process) return;
    process = new QProcess(this);
    process->setProcessChannelMode(QProcess::MergedChannels);
    connect(process, &QProcess::readyRead, this, [this] {
        while (process->canReadLine()) report(QString::fromUtf8(process->readLine()).trimmed());
    });
    connect(process, &QProcess::errorOccurred, this, [this, failure](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        outcome = failure;
        process->deleteLater();
        process = nullptr;
        emit changed();
    });
    connect(process, &QProcess::finished, this, [this, success, failure](int code, QProcess::ExitStatus status) {
        report(QString::fromUtf8(process->readAll()).trimmed());
        outcome = code == 0 && status == QProcess::NormalExit ? success : failure;
        process->deleteLater();
        process = nullptr;
        refresh();
    });
    report("rpxrecomp " + arguments.join(' '));
    outcome.clear();
    process->start(tool, arguments);
    emit changed();
}

void NandStore::verify() {
    if (tool.isEmpty()) return;
    run({"nand", "verify", root}, "Verified, no problems found", "Problems found, see Logs");
}

void NandStore::initialize() {
    if (!missing.isEmpty() || initialized) return;
    run({"nand", "init", "--from", dumps, root}, "Created from your dump", "Could not create it, see Logs");
}

void NandStore::reset() {
    if (process || !missing.isEmpty() || !initialized) return;
    const QString backup = root + ".backup";
    QFile lock(root + "/.lock");
    if (!QDir::isAbsolutePath(root) || QFileInfo(root).isSymLink() || !QFileInfo(root + "/mlc").isDir()
        || !QFileInfo(root + "/nand.json").isFile() || !lock.open(QIODevice::ReadWrite)
        || flock(lock.handle(), LOCK_EX | LOCK_NB) != 0) {
        outcome = "Cannot reset this NAND. Check its path and close other sessions.";
        emit changed();
        return;
    }
    if (!QDir().rename(root, backup)) {
        outcome = "Could not back up the NAND. Check Logs.";
        report("cannot rename " + root + " to " + backup + ". Move any previous backup first.");
        emit changed();
        return;
    }
    report("saved the previous NAND at " + backup);
    refresh();
    initialize();
}
