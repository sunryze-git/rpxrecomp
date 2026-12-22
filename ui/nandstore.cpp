#include "nandstore.h"
#include "../runtime/mods.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <cstdio>
#include <utility>
#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
// Tells one file at a path from another without reading it, or empty when there is none. Two files can be
// written within one tick of the file system's clock, so the times alone do not. Windows does not let a
// program's file be replaced while it runs.
QByteArray file_identity(const QString &path) {
#ifdef Q_OS_WIN
    const QFileInfo info(path);
    if (!info.exists()) return {};
    return QByteArray::number(info.size()) + ' ' + QByteArray::number(info.lastModified().toMSecsSinceEpoch());
#else
    struct stat file{};
    if (stat(QFile::encodeName(path).constData(), &file) != 0) return {};
    QByteArray identity;
#ifdef __APPLE__
    const timespec times[] = {file.st_mtimespec, file.st_ctimespec};
#else
    const timespec times[] = {file.st_mtim, file.st_ctim};
#endif
    for (const long long part : {(long long)file.st_dev, (long long)file.st_ino, (long long)file.st_size,
                                 (long long)times[0].tv_sec, (long long)times[0].tv_nsec, (long long)times[1].tv_sec,
                                 (long long)times[1].tv_nsec})
        identity += QByteArray::number(part) + ' ';
    return identity;
#endif
}

const CafeUiHost *host;

void report(const QString &line) { std::fprintf(stderr, "nand: %s\n", qPrintable(line)); }

QString stamp() { return QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss"); }

// The folder Cafe runs from, whose parent holds the bundles setup.sh builds.
QString output_directory() { return QDir::cleanPath(QCoreApplication::applicationDirPath() + "/.."); }

QString executable(const QString &name) {
    return QFileInfo(name).isAbsolute() ? (QFileInfo(name).isExecutable() ? name : QString())
                                         : QStandardPaths::findExecutable(name);
}

void open_folder(const QString &path) { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); }

// The lock a running host holds on its NAND.
bool lock_exclusive(QFile &file) {
#ifdef Q_OS_WIN
    OVERLAPPED at{};
    return LockFileEx(HANDLE(_get_osfhandle(file.handle())), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                      &at);
#else
    return flock(file.handle(), LOCK_EX | LOCK_NB) == 0;
#endif
}

// Ends a command. Windows has no process groups to reach the commands' own children.
void stop(QProcess *process) {
#ifdef Q_OS_WIN
    process->kill();
#else
    ::kill(-pid_t(process->processId()), SIGTERM);
#endif
}
} // namespace

void NandStore::setHost(const CafeUiHost *value) { host = value; }

QString NandStore::location() {
    if (qEnvironmentVariableIsSet("RECOMP_NAND")) return QDir::cleanPath(qEnvironmentVariable("RECOMP_NAND"));
#ifdef Q_OS_WIN
    const QString data = QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"));
    if (!QDir::isAbsolutePath(data)) return {};
#else
    const QString data = qEnvironmentVariable("XDG_DATA_HOME", QDir::homePath() + "/.local/share");
#endif
    return QDir::cleanPath(data + "/rpxrecomp/nand");
}

QString NandStore::describeStep(const QString &line) {
    if (!line.startsWith("== ")) return {};
    const QString step = line.mid(3).trimmed();
    if (step.startsWith("pull ")) return "Pulling " + step.mid(5);
    if (step.contains("(skipped")) return {};
    const QString word = step.section(' ', 0, 0);
    if (word == "rpxrecomp") return "Building the recompiler";
    if (word.startsWith("nand")) return "Updating the NAND";
    if (word == "host") return "Building the runtime";
    if (word == "iosu") return "Building IOSU";
    return "Building " + word;
}

// The tools sit in the source tree that built the host: build/recomp/host/cafe is three levels down.
NandStore::NandStore(QObject *parent)
    : QObject(parent), root(location()),
      repo(qEnvironmentVariable("CAFE_REPO", QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../../.."))) {
    for (const char *kind : {"release", "debug"}) {
        const QString candidate = repo + "/target/" + kind + "/rpxrecomp";
        if (tool.isEmpty() && QFileInfo(candidate).isExecutable()) tool = candidate;
    }
    if (QFileInfo(repo + "/scripts/setup.sh").isExecutable()) setup = repo + "/scripts/setup.sh";
    if (QFileInfo(repo + "/scripts/shell.sh").isExecutable()) shell = repo + "/scripts/shell.sh";
    agent = executable(qEnvironmentVariable("CAFE_DEBUG", "cafe-debug"));
    default_dumps = QDir::cleanPath(repo + "/build/dumps/console");
    default_firmware = QDir::cleanPath(repo + "/build/dumps/fw/fw-body.bin");
    QSettings saved("cafe", "cafe");
    const QString savedDump = saved.value("console/dumpPath").toString().trimmed();
    const QString savedFw = saved.value("console/firmwarePath").toString().trimmed();
    const QString envDump = qEnvironmentVariable("CAFE_DUMPS").trimmed();
    const QString envFw = qEnvironmentVariable("FW_BODY").trimmed();
    dumps = !envDump.isEmpty()   ? QDir::cleanPath(envDump)
          : !savedDump.isEmpty() ? QDir::cleanPath(savedDump)
                                 : default_dumps;
    firmware = !envFw.isEmpty()   ? QDir::cleanPath(envFw)
             : !savedFw.isEmpty() ? QDir::cleanPath(savedFw)
                                  : default_firmware;
    if (program.isEmpty()) program = QCoreApplication::applicationFilePath();
    program_identity = file_identity(program);
    // Kept open, so that the running program can still be read after a build replaced it.
    started_program.setFileName(program);
    (void)started_program.open(QIODevice::ReadOnly);
    clock.start();
    ticker.setInterval(1000);
    connect(&ticker, &QTimer::timeout, this, &NandStore::progressChanged);
    refresh();
}

NandStore::~NandStore() {
    if (!process) return;
    // The commands' own children, such as make and cargo, go with them.
    process->disconnect(this);
    stop(process);
    process->waitForFinished(3000);
}

bool NandStore::compiling() const { return running == "build" || running == "rebuild" || running == "import"; }

QString NandStore::progressTitle() const {
    if (!compiling()) return {};
    if (!subject.isEmpty()) return "Compiling " + subject;
    if (running == "import") return "Adding to the NAND";
    if (progress.stageIndex() == 0) return "Preparing the build";
    const QString name = QString::fromStdString(progress.stageName());
    return name == "host" ? "Compiling the runtime" : name == "iosu" ? "Compiling IOSU" : "Compiling " + name;
}

QString NandStore::progressDetail() const {
    using Phase = BuildProgress::Phase;
    switch (progress.currentPhase()) {
    case Phase::Compiling: return QString("Compiling code, %1 of %2").arg(progress.objectsDone()).arg(progress.objectsTotal());
    case Phase::Linking: return "Linking";
    case Phase::Preparing: break;
    }
    if (progress.stageName() == "host") return "Building the runtime";
    if (subject.isEmpty() && progress.stageIndex() == 0) return status.isEmpty() ? "Working" : status;
    return "Generating code";
}

QString NandStore::progressStep() const {
    return progress.stageCount() > 0 ? QString("Step %1 of %2").arg(progress.stageIndex()).arg(progress.stageCount()) : QString();
}

QString NandStore::progressEta() const {
    return QString::fromStdString(BuildProgress::describe(progress.remaining(clock.elapsed())));
}

QString NandStore::staleBundle() const {
    return host && host->outdated ? QString::fromUtf8(host->outdated(host->user)) : QString();
}

int NandStore::built() const { return listed ? listed() : 0; }

QString NandStore::backupsPath() const { return QFileInfo(root).absolutePath() + "/backups"; }

QString NandStore::missingTools() const {
    if (tool.isEmpty()) return "rpxrecomp is not built (make recompiler)";
    if (!dumped) return "no console dump at " + dumps;
    return {};
}

QString NandStore::pullBlocked() const {
    if (setup.isEmpty()) return "scripts/setup.sh was not found in " + repo;
    if (agent.isEmpty()) return "Install cafe-debug, the console agent's client, to pull from a console";
    return {};
}

QString NandStore::buildBlocked() const {
    if (setup.isEmpty()) return "scripts/setup.sh was not found in " + repo;
    if (!dumped) return "Choose or pull a console dump first";
    if (!firmware_ready) return "Choose a decrypted fw.img body (fw-body.bin)";
    return {};
}

QString NandStore::importBlocked() const {
    if (tool.isEmpty()) return "rpxrecomp is not built (make recompiler)";
    if (!initialized) return "Create the NAND first";
    return {};
}

// Whether the checked program has the contents of the running one, as after a build with nothing to do.
bool NandStore::sameProgram() {
    if (!started_program.seek(0) || !checked_program->isOpen() || checked_program->size() != started_program.size()) return false;
    while (!checked_program->atEnd()) {
        const QByteArray part = checked_program->read(1 << 20);
        if (part.isEmpty() || part != started_program.read(part.size())) return false;
    }
    return true;
}

bool NandStore::programReplaced() {
    const QByteArray identity = file_identity(program);
    // A build in progress can have removed the file.
    if (identity.isEmpty() || identity == program_identity) return needs_restart;
    program_identity = identity;
    // It stays open until the next one, so that no later file gets its inode number.
    auto file = std::make_unique<QFile>(program);
    (void)file->open(QIODevice::ReadOnly);
    checked_program = std::move(file);
    const bool replaced = !sameProgram();
    if (std::exchange(needs_restart, replaced) != replaced) emit changed();
    return needs_restart;
}

// Whether the source tree makes titles that this Cafe cannot load.
bool NandStore::sourceChanged() const {
    const auto hash = [](const QByteArray &data) { return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex(); };
    const auto differs = [&](const char *id, const QStringList &headers) {
        if (!id || !*id) return false;
        QByteArray sums;
        for (const QString &name : headers) {
            QFile file(repo + "/runtime/" + name);
            if (!file.open(QIODevice::ReadOnly)) return false;
            sums += hash(file.readAll()) + '\n';
        }
        return hash(sums) != id;
    };
    return host && (differs(host->build_id, {"recomp_abi.h", "ppc.h"}) || differs(host->iosu_build_id, {"iosu_abi.h", "arm.h"}));
}

void NandStore::refresh() {
    programReplaced();
    initialized = QFileInfo::exists(root + "/nand.json");
    dumped = QFileInfo(dumps + "/storage_mlc01/sys/title").isDir();
    firmware_ready = QFileInfo(firmware).isFile();
    installed = 0;
    for (const char *group : {"00050010", "0005001b", "00050030"})
        installed += int(QDir(root + "/mlc/sys/title/" + group).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
    emit changed();
}

void NandStore::recheck() { refresh(); }

void NandStore::showInFiles() { open_folder(root); }
void NandStore::showDumps() {
    if (dumps.isEmpty()) return;
    QDir().mkpath(dumps);
    open_folder(dumps);
}

void NandStore::setDumpPath(const QString &location) {
    if (busy()) return;
    const QUrl url(location);
    QString chosen = (url.isLocalFile() ? url.toLocalFile() : location).trimmed();
    if (!chosen.isEmpty()) {
        chosen = QDir::cleanPath(chosen);
        // If the user picked storage_mlc01 directly, step up to the dump root containing it.
        if (QFileInfo(chosen).fileName() == "storage_mlc01" && QFileInfo(chosen + "/sys/title").isDir())
            chosen = QFileInfo(chosen).absolutePath();
    }
    QSettings saved("cafe", "cafe");
    if (chosen.isEmpty()) saved.remove("console/dumpPath");
    else saved.setValue("console/dumpPath", chosen);
    dumps = chosen.isEmpty() ? default_dumps : chosen;
    refresh();
}

void NandStore::setFirmwarePath(const QString &location) {
    if (busy()) return;
    const QUrl url(location);
    QString chosen = (url.isLocalFile() ? url.toLocalFile() : location).trimmed();
    if (!chosen.isEmpty()) chosen = QDir::cleanPath(chosen);
    QSettings saved("cafe", "cafe");
    if (chosen.isEmpty()) saved.remove("console/firmwarePath");
    else saved.setValue("console/firmwarePath", chosen);
    firmware = chosen.isEmpty() ? default_firmware : chosen;
    refresh();
}

void NandStore::showBackups() {
    QDir().mkpath(backupsPath());
    open_folder(backupsPath());
}

void NandStore::finish(const QString &message, bool ok) {
    ended = running;
    running.clear();
    status.clear();
    reasonPrefix.clear();
    subject.clear();
    hidden = false;
    ticker.stop();
    outcome = message;
    success = ok;
    // Also after a failed or canceled build, which keeps the titles it finished.
    if (ended == "build" && onTitlesBuilt) onTitlesBuilt();
    if (process) {
        process->deleteLater();
        process = nullptr;
    }
    refresh();
    emit finished(message);
}

void NandStore::run(const QString &name, const QString &program, const QStringList &arguments, const QString &done,
                    const QString &failed, std::function<void()> then, const QStringList &environment,
                    const QString &step) {
    if (process) return;
    running = name;
    if (compiling() && sourceChanged())
        return finish("The source tree is newer than this Cafe. Run make, then restart Cafe.", false);
    process = new QProcess(this);
    process->setProcessChannelMode(QProcess::MergedChannels);
    // Makes the builds print the lines that progress follows.
    QProcessEnvironment values = QProcessEnvironment::systemEnvironment();
    values.insert("RPX_PROGRESS", "1");
    // Titles are built for the Cafe that is open. Replacing it would make the user restart it.
    values.insert("RPX_SKIP_HOST", "1");
    for (const QString &entry : environment) values.insert(entry.section('=', 0, 0), entry.section('=', 1));
    process->setProcessEnvironment(values);
    // In a process group of their own, so that cancel reaches everything they start.
#ifndef Q_OS_WIN
    process->setChildProcessModifier([] { setpgid(0, 0); });
#endif
    connect(process, &QProcess::readyRead, this, [this] {
        while (process->canReadLine()) {
            const QString line = QString::fromUtf8(process->readLine()).trimmed();
            if (progress.feed(line.toStdString(), clock.elapsed())) {
                emit progressChanged();
                continue;
            }
            report(line);
            if (!line.isEmpty()) lastLine = line;
            if (const QString step = describeStep(line); !step.isEmpty()) {
                status = step;
                emit changed();
            }
        }
    });
    connect(process, &QProcess::errorOccurred, this, [this, failed](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finish(failed, false);
    });
    connect(process, &QProcess::finished, this, [this, done, failed, then](int code, QProcess::ExitStatus exit) {
        if (const QString rest = QString::fromUtf8(process->readAll()).trimmed(); !rest.isEmpty()) {
            report(rest);
            lastLine = rest.section('\n', -1).trimmed();
        }
        const bool ok = code == 0 && exit == QProcess::NormalExit;
        if (ok && !canceled && then) {
            process->deleteLater();
            process = nullptr;
            return then();
        }
        // The tool's errors end with the reason, after the path they name.
        const QString reason = lastLine.section(": ", -1);
        finish(canceled ? QString("Canceled")
               : ok     ? done
               : !reasonPrefix.isEmpty() && !reason.isEmpty() ? reasonPrefix + ": " + reason
                                                              : failed,
               ok && !canceled);
    });
    report(QFileInfo(program).fileName() + " " + arguments.join(' '));
    status = step;
    outcome.clear();
    canceled = false;
    lastLine.clear();
    progress.reset(clock.elapsed());
    ticker.start();
    process->start(program, arguments);
    emit changed();
    emit progressChanged();
}

void NandStore::cancel() {
    if (!process || canceled) return;
    canceled = true;
    stop(process);
    emit changed();
}

void NandStore::showProgress() {
    if (!hidden) return;
    hidden = false;
    emit changed();
}

void NandStore::hideProgress() {
    if (hidden || !compiling()) return;
    hidden = true;
    emit changed();
}

void NandStore::verify() {
    if (tool.isEmpty()) return;
    run("verify", tool, {"nand", "verify", root}, "Verified, no problems found", "Problems found, see Logs");
}

void NandStore::initialize() {
    if (!missingTools().isEmpty() || initialized) return;
    run("init", tool, {"nand", "init", "--from", dumps, root}, "Created from your dump", "Could not create it, see Logs");
}

void NandStore::reset() {
    if (process || !missingTools().isEmpty() || !initialized) return;
    const QString backup = root + ".backup " + stamp();
    QFile lock(root + "/.lock");
    running = "reset";
    if (!QDir::isAbsolutePath(root) || QFileInfo(root).isSymLink() || !QFileInfo(root + "/mlc").isDir()
        || !QFileInfo(root + "/nand.json").isFile() || !lock.open(QIODevice::ReadWrite)
        || !lock_exclusive(lock))
        return finish("Cannot reset this NAND. Check its path and close other sessions.", false);
    if (!QDir().rename(root, backup)) {
        report("cannot rename " + root + " to " + backup);
        return finish("Could not back up the NAND, see Logs", false);
    }
    report("saved the previous NAND at " + backup);
    running.clear();
    refresh();
    run("reset", tool, {"nand", "init", "--from", dumps, root}, "Created a fresh NAND. The old one is kept as " + QFileInfo(backup).fileName(),
        "Could not create the new NAND, see Logs");
}

QString NandStore::saveDirectory(const QString &id) const {
    return root + "/mlc/usr/save/" + id.left(8) + "/" + id.mid(8);
}

QString NandStore::titleDirectory(const QString &id) const {
    for (const char *titles : {"sys", "usr"}) {
        const QString path = root + "/mlc/" + titles + "/title/" + id.left(8) + "/" + id.mid(8);
        if (QFileInfo(path).isDir()) return path;
    }
    return {};
}

bool NandStore::hasSaves(const QString &id) const { return id.size() == 16 && QFileInfo(saveDirectory(id)).isDir(); }

void NandStore::showSaves(const QString &id) {
    if (hasSaves(id)) open_folder(saveDirectory(id));
}

void NandStore::showTitle(const QString &id) {
    if (const QString path = titleDirectory(id); !path.isEmpty()) open_folder(path);
}

void NandStore::backupSaves(const QString &id, const QString &name) {
    if (process) return;
    const QString source = id.isEmpty() ? root + "/mlc/usr/save" : saveDirectory(id);
    running = "backup";
    if ((!id.isEmpty() && id.size() != 16) || !QFileInfo(source).isDir())
        return finish(id.isEmpty() ? "There are no saves yet" : "This title has no saves yet", false);
    QString label = id.isEmpty() ? QString("All saves") : name.isEmpty() ? id : name;
    for (const QChar bad : QStringLiteral("/\\:*?\"<>|")) label.remove(bad);
    label = label.simplified();
    if (!QDir().mkpath(backupsPath())) return finish("Could not create " + backupsPath(), false);
    const QString file = backupsPath() + "/" + label + " " + stamp() + ".tar.gz";
    running.clear();
    run("backup", "tar", {"-czf", file, "-C", root + "/mlc", QDir(root + "/mlc").relativeFilePath(source)},
        "Saved to " + QFileInfo(file).fileName(), "Could not back up the saves, see Logs");
}

void NandStore::pull(const QString &console) {
    if (process || !pullBlocked().isEmpty()) return;
    QStringList arguments{"--pull", "--no-build", "--dumps", dumps, "--nand", root};
    if (!console.trimmed().isEmpty()) arguments << "--console" << console.trimmed();
    run("pull", setup, arguments, "Pulled a fresh dump and updated the NAND", "Could not pull from the console, see Logs");
}

void NandStore::build() {
    if (process || !buildBlocked().isEmpty()) return;
    run("build", setup, {"--dumps", dumps, "--fw", firmware, "--nand", root, "--out", output_directory()},
        "System apps are ready.", "Could not build the titles, see Logs");
}

void NandStore::importTitle(const QString &location) {
    if (process || !importBlocked().isEmpty()) return;
    const QUrl url(location);
    const QString source = url.isLocalFile() ? url.toLocalFile() : location;
    reasonPrefix = "Could not add the title";
    building.clear();
    building_name.clear();
    run("import", tool, {"nand", "install", source, root}, {}, "Could not add the title, see Logs",
        [this] {
            const auto installed = QRegularExpression(R"(: (?:already )?installed ([0-9a-f]{16}) \((.+)\)$)").match(lastLine);
            if (!installed.hasMatch()) return finish("Could not add the title, see Logs", false);
            buildInstalled(installed.captured(1), installed.captured(2));
        },
        {}, "Adding to the NAND");
}

// Only games have a program to recompile. An update changes its game's program, so the game is
// built again; an update with no game installed waits for it.
void NandStore::buildInstalled(const QString &installedId, const QString &name) {
    const bool update = installedId.startsWith("0005000e");
    const QString id = update ? "00050000" + installedId.mid(8) : installedId;
    if (!id.startsWith("00050000")) {
        if (onTitlesBuilt) onTitlesBuilt();
        return finish("Added " + name + " to the NAND. It has no program to build.", true);
    }
    const QString directory = titleDirectory(id);
    if (update && directory.isEmpty())
        return finish("Added the update for " + name + " to the NAND. It applies when the game is added.", true);
    if (directory.isEmpty()) return finish("Could not find " + name + " in the NAND, see Logs", false);
    buildTitleBundle("import", id, name, directory);
}

void NandStore::rebuildTitle(const QString &id, const QString &name) {
    if (busy()) {
        // finish() would discard the running process.
        success = false;
        outcome = "Cafe is busy. Wait for the current job to finish.";
        emit changed();
        emit finished(outcome);
        return;
    }
    running = "rebuild";
    building.clear();
    building_name.clear();
    if (const QString blocked = importBlocked(); !blocked.isEmpty()) return finish(blocked, false);
    if (!QRegularExpression(R"(^00050000[0-9a-fA-F]{8}\z)").match(id).hasMatch())
        return finish("Invalid game title ID", false);
    const QString game = id.toLower();
    const QString directory = titleDirectory(game);
    if (directory.isEmpty()) return finish("Could not find " + game + " in the NAND", false);
    buildTitleBundle("rebuild", game, name.isEmpty() ? game : name, directory);
}

void NandStore::buildTitleBundle(const QString &job, const QString &id, const QString &name, const QString &directory) {
    building = id;
    building_name = name;
    subject = name;
    reasonPrefix.clear();
    const QString bundle = output_directory() + "/bundles/" + id;
    QStringList arguments{directory, "-o", bundle, "--nand", "--coreinit", "all", "--gx2", "real"};
    const QString modsDir = QString::fromStdString(mods::default_mods_dir(root.toStdString()));
    if (QFileInfo(modsDir).isDir()) arguments << "--mods-dir" << modsDir;
    // The generated build needs the compiler of the dev shell.
    if (!shell.isEmpty()) arguments.prepend(tool);
    const bool rebuild = job == "rebuild";
    run(job, shell.isEmpty() ? tool : shell, arguments, {},
        rebuild ? "Could not rebuild " + name + ". See Logs" : "Added " + name + " to the NAND, but building it failed. See Logs",
        [this, name, rebuild] {
            if (onTitlesBuilt) onTitlesBuilt();
            finish(rebuild ? "Rebuilt " + name + "." : "Added " + name + " to your library.", true);
        },
        {"HOST=" + QCoreApplication::applicationDirPath()}, "Recompiling " + name);
}
