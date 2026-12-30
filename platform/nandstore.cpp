#include "nandstore.h"
#include "../runtime/platform.h"
#include "titlecatalog.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <cstdio>
#include <utility>
#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
    for (const long long part :
         {(long long)file.st_dev, (long long)file.st_ino, (long long)file.st_size, (long long)times[0].tv_sec,
          (long long)times[0].tv_nsec, (long long)times[1].tv_sec, (long long)times[1].tv_nsec})
        identity += QByteArray::number(part) + ' ';
    return identity;
#endif
}

const CafeTitleSource *host;
const QRegularExpression game_id(R"(^00050000[0-9a-fA-F]{8}\z)");

void report(const QString &line) { std::fprintf(stderr, "nand: %s\n", qPrintable(line)); }

// "today, 21:14", "yesterday, 08:02" or "December 23, 08:02", with the year of another one.
QString day_and_time(const QDateTime &time) {
    const QDate today = QDate::currentDate();
    const qint64 days = time.date().daysTo(today);
    return (days == 0 ? QString("today")
            : days == 1
                ? QString("yesterday")
                : QLocale::c().toString(time.date(), time.date().year() == today.year() ? "MMMM d" : "MMMM d, yyyy")) +
           time.toString(", HH:mm");
}

QString stamp() { return QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss"); }

// Part of a name that no other open Cafe uses.
QString unique() { return QUuid::createUuid().toString(QUuid::Id128).left(12); }

// The read-only folder of a packaged Cafe (runtime/package.h), or empty for one built from source.
QString package_root() {
    const QString root = qEnvironmentVariable("CAFE_PACKAGE_ROOT");
    return root.isEmpty() ? QString() : QDir::cleanPath(root);
}

// Both setup.sh and the compiler honor a build root set by the caller.
QString output_directory() {
    if (const QString build = qEnvironmentVariable("CAFE_BUILD_ROOT"); !build.isEmpty()) return QDir::cleanPath(build);
    return QDir::cleanPath(QCoreApplication::applicationDirPath() + "/..");
}

#ifndef Q_OS_WIN
QString data_directory() {
    const QString data = qEnvironmentVariable("XDG_DATA_HOME");
    return (QDir::isAbsolutePath(data) ? data : QDir::homePath() + "/.local/share") + "/rpxrecomp";
}
#endif

QString executable(const QString &name) {
    return QFileInfo(name).isAbsolute() ? (QFileInfo(name).isExecutable() ? name : QString())
                                        : QStandardPaths::findExecutable(name);
}

QString repository() {
    if (const QString package = package_root(); !package.isEmpty()) return package;
    // The portable Windows build has bin/ beside scripts/ and no launcher to set CAFE_PACKAGE_ROOT.
    const QDir app(QCoreApplication::applicationDirPath());
    return qEnvironmentVariable("CAFE_REPO", QDir::cleanPath(app.filePath(app.dirName() == "bin" ? ".." : "../../..")));
}

// Where Cafe puts what it copies or downloads from a console.
QString own_dumps() {
#ifndef Q_OS_WIN
    if (!package_root().isEmpty()) return data_directory() + "/dumps";
#endif
    return repository() + "/build/dumps";
}

// The first bytes of a file, or fewer if it is shorter.
QByteArray head(const QString &path, qint64 size) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.read(size) : QByteArray();
}

// Whether fw.img's program is at this offset: a big-endian ARM ELF, as src/iosu.rs checks.
bool arm_program_at(const QByteArray &data, qsizetype offset) {
    return data.mid(offset, 6) == QByteArray("\x7f"
                                             "ELF\x01\x02",
                                             6) &&
           data.mid(offset + 0x12, 2) == QByteArray("\0\x28", 2);
}

// Whether this is a decrypted fw.img body.
bool is_firmware(const QString &path) { return arm_program_at(head(path, 0x820), 0x604); }

QByteArray contents(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// The hash and the path of the firmware that IOSU was last compiled from, as sha256sum writes them: the hash,
// two characters and the path.
std::pair<QByteArray, QString> compiled_firmware() {
    QFile sources(output_directory() + "/iosu/iosu.sources");
    const QByteArray line = sources.open(QIODevice::ReadOnly) ? sources.readLine() : QByteArray();
    return {line.left(64), QString::fromUtf8(line.mid(66)).trimmed()};
}

bool holds_files(const QString &path) {
    return QDirIterator(path, QDir::Files, QDirIterator::Subdirectories).hasNext();
}

// The parts of a console's system volume that games cannot do without, below a dump's system/ or a NAND's
// slc/: what is missing, each with what it is for.
QStringList missing_system_parts(const QString &system, const QString &prefix) {
    QStringList missing;
    if (!QFileInfo(system + "/title/00050010/1000400a/code/coreinit.rpl").isFile())
        missing << prefix + "title/00050010/1000400a (system libraries)";
    if (!QFileInfo(system + "/config/system.xml").isFile()) missing << prefix + "config (console settings)";
    if (!holds_files(system + "/rights/ticket/apps")) missing << prefix + "rights (game tickets)";
    return missing;
}

// The games that a dump's tickets are for. A file holds several tickets one after another, as src/nand/install.rs
// reads them.
int count_ticket_games(const QString &tickets) {
    constexpr qsizetype base = 0x2A4, version = 0x1BC, title = 0x1DC, extension = 0x2A8;
    QSet<QByteArray> games;
    for (QDirIterator each(tickets, QDir::Files, QDirIterator::Subdirectories); each.hasNext();) {
        const QByteArray file = contents(each.next());
        for (qsizetype at = 0; at + base <= file.size();) {
            if (const QByteArray id = file.mid(at + title, 8); id.startsWith(QByteArray::fromHex("00050000")))
                games << id;
            at += base;
            if (!file[at - base + version]) continue;
            if (at - base + extension + 4 > file.size()) break;
            at += qFromBigEndian<quint32>(file.constData() + at - base + extension);
        }
    }
    return int(games.size());
}

const QStringList regions{"jpn", "usa", "eur"};

// What the console's settings say, or the only Wii U Menu of the dump. The settings also hold the console's serial
// number, so nothing else is taken from them.
QString console_region(const QString &dump) {
    static const QRegularExpression area(R"(<product_area[^>]*>\s*(\d+)\s*</product_area>)");
    switch (area.match(QString::fromUtf8(contents(dump + "/system/config/sys_prod.xml"))).captured(1).toInt()) {
    case 1: return regions[0];
    case 2: return regions[1];
    case 4: return regions[2];
    }
    const QStringList menus = QDir(dump + "/storage_mlc01/sys/title/00050010").entryList({"10040?00"}, QDir::Dirs);
    return menus.size() == 1 ? regions.value(menus[0].mid(5, 1).toInt()) : QString();
}

// The console's root program, which every title runs under. It is compiled from the dump, or without one from the NAND.
const char *const root_program = "title/00050010/1000400a/code/root.rpx";

// What a storage folder that was just created from a dump lacks.
QStringList missing_storage_parts(const QString &storage) {
    QStringList missing;
    if (!QFileInfo(storage + "/nand.json").isFile()) missing << "nand.json";
    if (!QFileInfo(storage + "/mlc").isDir()) missing << "mlc";
    missing << missing_system_parts(storage + "/slc", "slc/");
    if (!QFileInfo(storage + "/slc/" + root_program).isFile()) missing << QString("slc/") + root_program;
    return missing;
}

// The folders that verifying requires: MLC_DIRECTORIES and SLC_DIRECTORIES in src/nand.rs.
const char *const verified_folders[] = {
    "mlc/sys",
    "mlc/usr",
    "mlc/sys/title",
    "mlc/sys/config",
    "mlc/sys/import",
    "mlc/sys/update",
    "mlc/usr/title",
    "mlc/usr/import",
    "mlc/usr/save",
    "mlc/usr/boss",
    "mlc/usr/nsec",
    "mlc/usr/packages",
    "mlc/usr/save/system",
    "mlc/usr/save/system/acp",
    "mlc/usr/save/system/act",
    "mlc/usr/save/system/boss",
    "mlc/usr/save/system/fpd",
    "mlc/usr/save/system/nim",
    "mlc/usr/save/system/pdm",
    "mlc/usr/save/system/no_delete/group",
    "mlc/usr/save/system/no_delete/pairing",
    "slc/logs",
    "slc/rights/ticket",
    "slc/title",
    "slc/import",
    "slc/security",
    "slc/proc",
    "slc/proc/acp",
    "slc/proc/prefs",
    "slc/proc/usb",
    "slc/tmp",
    "slc/config",
};

// The entries of scripts/system-titles.txt, whether the console has those titles or not.
std::vector<QStringList> system_title_fields() {
    std::vector<QStringList> entries;
    QFile list(repository() + "/scripts/system-titles.txt");
    if (!list.open(QIODevice::ReadOnly)) return entries;
    for (const QString &line : QString::fromUtf8(list.readAll()).split('\n'))
        if (const QStringList fields = line.trimmed().split(':'); !line.startsWith('#') && fields.size() >= 4)
            entries.push_back(fields);
    return entries;
}

// Whether a folder of titles holds this one with a program, as setup.sh checks it.
bool has_program(const QString &titles, const QString &title) {
    return !QDir(titles + "/" + title + "/code").entryList({"*.rpx"}, QDir::Files).isEmpty();
}

// The low half of the ID of the Wii U Menu that the NAND starts, or empty. setup.sh builds only that one.
QString configured_menu(const QString &nand) {
    QFile settings(nand + "/slc/config/system.xml");
    if (!settings.open(QIODevice::ReadOnly)) return {};
    static const QRegularExpression menu(
        R"(<default_title_id[^>]*>\s*00050010(10040[0-9a-fA-F]00)\s*</default_title_id>)");
    return menu.match(QString::fromUtf8(settings.readAll())).captured(1).toLower();
}

QString first_names(const QStringList &names) {
    // Two names and a count fit one line, but not "and 1 more".
    return names.size() <= 3 ? names.join(", ")
                             : names.mid(0, 2).join(", ") + QString(" and %1 more").arg(names.size() - 2);
}

// The lock a running host holds on its NAND.
bool lock_exclusive(QFile &file) {
#ifdef Q_OS_WIN
    // The runtime can retry after a restart. A UI status check must return immediately.
    OVERLAPPED at{};
    return LockFileEx(HANDLE(_get_osfhandle(file.handle())), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1,
                      0, &at);
#else
    return platform::try_lock_file(file.handle());
#endif
}

// Whether this is the name of a copy that the process staged, as is_staging_name in src/title.rs: its ID
// and a 64-bit counter, written without a sign, leading zeros or other digits.
bool is_own_copy(const QString &name, qint64 process) {
    const QString start = QString(".rpxrecomp-%1-").arg(process), end = ".partial";
    if (!name.startsWith(start) || !name.endsWith(end) || name.size() <= start.size() + end.size()) return false;
    const QString count = name.mid(start.size(), name.size() - start.size() - end.size());
    bool fits = false;
    const qulonglong number = count.toULongLong(&fits);
    return fits && QString::number(number) == count;
}

// Ends a command that has started: before that, its process group may not exist, and the signal would reach
// nothing. Windows has no process groups to reach the commands' own children.
void stop(QProcess *process) {
#ifdef Q_OS_WIN
    process->kill();
#else
    ::kill(-pid_t(process->processId()), SIGTERM);
#endif
}
} // namespace

QByteArray NandStore::testedFirmware = "fd492b8648fd6f8bf4f13d86575f4a348e294ced02b84b27ba652cd065490b7b";

void NandStore::setHost(const CafeTitleSource *value) { host = value; }

QString NandStore::location() {
    if (qEnvironmentVariableIsSet("RECOMP_NAND")) return QDir::cleanPath(qEnvironmentVariable("RECOMP_NAND"));
#ifdef Q_OS_WIN
    const QString data = QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"));
    if (!QDir::isAbsolutePath(data)) return {};
    return QDir::cleanPath(data + "/rpxrecomp/nand");
#else
    return QDir::cleanPath(data_directory() + "/nand");
#endif
}

QString NandStore::describeStep(const QString &line) {
    const QString prefix = "rpx-progress: phase ";
    if (!line.startsWith(prefix)) return {};
    return describePhase(line.mid(prefix.size()));
}

QString NandStore::describePhase(const QString &word) {
    if (word == "pull /vol/system_slc/rights") return "Copying the game tickets";
    if (word.startsWith("pull ")) return "Pulling " + word.mid(5);
    if (word == "rpxrecomp") return "Building the recompiler";
    if (word == "tickets") return "Adding the tickets";
    if (word == "nand") return "Updating the console storage";
    if (word == "host") return "Building the runtime";
    if (word == "iosu" || word == "root") return "Building the console's system files";
    for (const QStringList &fields : system_title_fields())
        if (fields[0] == word) return "Building " + fields[3];
    return "Building " + word;
}

QString NandStore::describeError(const QString &line) {
    // Keep the module path when the recompiler ends its message with just "not found".
    if (line.endsWith(".rpl: not found", Qt::CaseInsensitive) || line.endsWith(".rpx: not found", Qt::CaseInsensitive))
        return line;
    // The compiler's and cargo's own errors, before anything a later step prints about them.
    static const QRegularExpression error(R"((?:^|\s)(?:fatal error|error|CMake Error): (.+)$)");
    if (const auto match = error.match(line); match.hasMatch()) return match.captured(1);
    // CMake gives the reason on the lines after this one.
    static const QRegularExpression place(R"(^CMake Error at (\S+))");
    if (const auto match = place.match(line); match.hasMatch()) return "CMake stopped at " + match.captured(1);
    return {};
}

std::vector<NandStore::SystemTitle> NandStore::systemTitles(const QString &dump) {
    std::vector<SystemTitle> titles;
    QString region; // the digit that ? stands for, from the Menu, which is first in the list
    const QString nand = location() + "/mlc/sys/title",
                  source = dump.isEmpty() ? QString() : dump + "/storage_mlc01/sys/title";
    for (const QStringList &fields : system_title_fields()) {
        const QString group = fields[1].section('/', 0, 0) + "/";
        QString low = fields[1].section('/', 1);
        if (low.contains('?')) {
            const qsizetype digit = low.indexOf('?');
            const bool menu = fields[0] == "menu";
            const QRegularExpression pattern(
                QRegularExpression::anchoredPattern(QString(low).replace('?', "[0-9a-fA-F]")));
            low = menu ? configured_menu(location()) : region.isEmpty() ? QString() : low.replace(digit, 1, region);
            // A directory without a program can explain a missing app, but cannot set the region.
            QString incomplete;
            for (const QString &place : {source, nand}) {
                if (!low.isEmpty() || place.isEmpty()) continue;
                for (const QString &found :
                     QDir(place + "/" + group).entryList(QDir::Dirs, QDir::Name).filter(pattern)) {
                    if (has_program(place, group + found)) {
                        low = found;
                        break;
                    }
                    if (place == nand && incomplete.isEmpty()) incomplete = found;
                }
            }
            if (menu) region = low.mid(digit, 1);
            if (low.isEmpty()) low = incomplete;
            if (low.isEmpty()) continue;
        }
        const bool installed = has_program(nand, group + low);
        const bool buildable = installed || (!source.isEmpty() && has_program(source, group + low));
        if (buildable || QFileInfo(nand + "/" + group + low).isDir())
            titles.push_back({fields[0], fields[1].section('/', 0, 0) + low, fields[3], installed, buildable});
    }
    return titles;
}

QString NandStore::missingSystemProgram(const QString &id) {
    const QString code = "mlc/sys/title/" + id.left(8).toLower() + "/" + id.mid(8).toLower() + "/code/";
    static const QRegularExpression program(R"(<argstr[^>]*>\s*([^/<>]+\.rpx)\s*</argstr>)",
                                            QRegularExpression::CaseInsensitiveOption);
    const auto match = program.match(QString::fromUtf8(contents(location() + "/" + code + "cos.xml")));
    if (match.hasMatch()) return code + match.captured(1);
    const auto files = QJsonDocument::fromJson(contents(location() + "/nand.json"))["seed"]["files"].toObject();
    for (auto it = files.begin(); it != files.end(); ++it)
        if (it.key().startsWith(code) && it.key().endsWith(".rpx", Qt::CaseInsensitive)) return it.key();
    return code + "*.rpx";
}

QString NandStore::systemName(uint64_t id) {
    const QString title = QString("%1").arg(id, 16, 16, QLatin1Char('0'));
    for (const QStringList &fields : system_title_fields()) {
        const QString pattern = QString(fields[1]).remove('/').replace('?', "[0-9a-f]");
        if (QRegularExpression(QRegularExpression::anchoredPattern(pattern)).match(title).hasMatch()) return fields[3];
    }
    return {};
}

// The tools sit in the package, or in the source tree that built the host: build/recomp/host/cafe is three
// levels down.
NandStore::NandStore(QObject *parent, bool keepFirmwareCopy)
    : QObject(parent), keep_firmware(keepFirmwareCopy), kept(own_dumps()), root(location()), repo(repository()) {
    const bool packaged = !package_root().isEmpty();
    for (const char *place : {"target/release", "target/debug", "bin"}) {
        if (packaged != (QString(place) == "bin")) continue;
        const QString candidate = repo + "/" + place + "/rpxrecomp";
        if (tool.isEmpty() && QFileInfo(candidate).isExecutable()) tool = candidate;
    }
    if (QFileInfo(repo + "/scripts/setup.sh").isExecutable()) setup = repo + "/scripts/setup.sh";
    if (!packaged && QFileInfo(repo + "/scripts/shell.sh").isExecutable()) shell = repo + "/scripts/shell.sh";
    agent = executable(qEnvironmentVariable("CAFE_DEBUG", "cafe-debug"));
    default_dumps = QDir::cleanPath(kept + "/console");
    default_firmware = QDir::cleanPath(kept + "/fw/fw-body.bin");
    QSettings saved("cafe", "cafe");
    const QString savedDump = saved.value("console/dumpPath").toString().trimmed();
    const QString savedFw = saved.value("console/firmwarePath").toString().trimmed();
    const QString envDump = qEnvironmentVariable("CAFE_DUMPS").trimmed();
    const QString envFw = qEnvironmentVariable("FW_BODY").trimmed();
    dumps = !envDump.isEmpty()     ? QDir::cleanPath(envDump)
            : !savedDump.isEmpty() ? QDir::cleanPath(savedDump)
                                   : default_dumps;
    chosen_firmware = !envFw.isEmpty()     ? QDir::cleanPath(envFw)
                      : !savedFw.isEmpty() ? QDir::cleanPath(savedFw)
                                           : default_firmware;
    if (const QString file = saved.value("console/keysPath").toString().trimmed(); !file.isEmpty())
        keys = QDir::cleanPath(file);
    // The last build says where the firmware was, for example when setup.sh was run by hand.
    if (envFw.isEmpty() && savedFw.isEmpty() && !QFileInfo(chosen_firmware).isFile())
        if (const QString last = compiled_firmware().second; QFileInfo(last).isFile())
            chosen_firmware = QDir::cleanPath(last);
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
    for (QProcess *each : {lister, checker}) {
        if (!each) continue;
        each->disconnect(this);
        each->kill();
        each->waitForFinished(1000);
    }
    if (!process) return;
    // The commands' own children, such as make and cargo, go with them.
    process->disconnect(this);
    if (process->waitForStarted(3000)) stop(process);
    else process->kill();
    // Preparing shaders saves what is done, after at most two seconds for the driver.
    process->waitForFinished(command.preparing ? 5000 : 3000);
    removeUnfinished();
}

bool NandStore::compiling() const {
    return command.job == "build" || command.job == "rebuild" || command.job == "import" || command.job == "play";
}

QString NandStore::progressTitle() const {
    if (!compiling()) return {};
    if (command.job == "build") return "Building the system apps";
    if (command.job == "rebuild") return "Compiling " + building_name;
    if (!updating.isEmpty() && building_name.isEmpty()) return "Updating " + updating_name;
    return building_name.isEmpty() ? "Adding your game" : "Getting " + building_name + " ready";
}

QString NandStore::progressDetail() const {
    using Phase = BuildProgress::Phase;
    switch (progress.currentPhase()) {
    case Phase::Compiling:
        return QString("Compiling code, %1 of %2").arg(progress.objectsDone()).arg(progress.objectsTotal());
    case Phase::Downloading:
        if (progress.objectsDone() == progress.objectsTotal()) return "Installing the update";
        return QString("Downloading the update, %1 of %2 MB").arg(progress.objectsDone()).arg(progress.objectsTotal());
    case Phase::Linking: return "Linking";
    case Phase::ReadingShaders:
        return QString("Reading shaders, %1 of %2").arg(progress.objectsDone()).arg(progress.objectsTotal());
    case Phase::CompilingShaders:
        return QString("Preparing shaders, %1 of %2").arg(progress.objectsDone()).arg(progress.objectsTotal());
    case Phase::Preparing: break;
    }
    if (command.preparing) return command.status;
    if (progress.stageName() == "host") return "Building the runtime";
    // IOSU compiles without saying how far it is.
    if (progress.stageName() == "iosu") return "Compiling the console's system files";
    if (progress.stageIndex() == 0 && !command.subject) return command.status.isEmpty() ? "Working" : command.status;
    return "Generating code";
}

QString NandStore::progressStep() const {
    if (command.parts > 1)
        return QString("Part %1 of %2: %3")
            .arg(command.part)
            .arg(command.parts)
            .arg(command.preparing ? "shaders"
                 : command.subject ? "the game"
                                   : "system files");
    if (progress.stageCount() == 0) return {};
    return QString("Step %1 of %2").arg(progress.stageIndex()).arg(progress.stageCount()) +
           (command.status.isEmpty() ? "" : ": " + command.status);
}

QString NandStore::progressEta() const {
    return QString::fromStdString(BuildProgress::describe(progress.remaining(clock.elapsed())));
}

QString NandStore::backupsPath() const { return QFileInfo(root).absolutePath() + "/backups"; }

namespace {
// What to do about a program or source file that does not fit this Cafe.
QString repair() {
    return package_root().isEmpty() ? "Run make in the rpxrecomp folder, then restart Cafe" : "Download Cafe again";
}
QString no_recompiler() { return "The recompiler is missing. " + repair(); }
}

QString NandStore::missingTools() const {
    if (tool.isEmpty()) return no_recompiler();
    // Not `dumped`: a complete NAND does not make an incomplete dump good for a new one.
    if (!dump_complete) return "Choose a complete console dump first";
    return {};
}

QString NandStore::pullBlocked() const {
    if (setup.isEmpty()) return "scripts/setup.sh was not found in " + repo;
    if (agent.isEmpty()) return "Copying straight from a Wii U needs the cafe-debug tool. Without it, choose a folder";
    return {};
}

QStringList NandStore::missingCore() const {
    QStringList missing;
    for (const char *name : {"iosu", "root"})
        if (!ready_parts.contains(name)) missing << name;
    return missing;
}

QString NandStore::partsBlocked(const QStringList &parts, const QString &place) const {
    if (setup.isEmpty()) return "scripts/setup.sh was not found in " + repo;
    if (parts.contains("root") && !dump_builds && !QFileInfo(root + "/slc/" + root_program).isFile())
        return QFileInfo(dumps + "/storage_mlc01/sys/title").isDir()
                   ? QString("Copy system/") + root_program + " from your console into the dump, then recheck it " +
                         place
                   : "Choose your console dump " + place;
    if (parts.contains("iosu") && !firmware_ready) return "Choose your console's decrypted firmware " + place;
    return {};
}

QString NandStore::buildBlocked() const { return partsBlocked(missingCore(), "under Console files"); }

QString NandStore::playBlocked() const {
    const QStringList core = missingCore();
    return core.isEmpty() ? QString() : partsBlocked(core);
}

QString NandStore::importBlocked() const {
    if (tool.isEmpty()) return no_recompiler();
    if (!initialized) return "Create the console storage first";
    return {};
}

// Whether the checked program has the contents of the running one, as after a build with nothing to do.
bool NandStore::sameProgram() {
    if (!started_program.seek(0) || !checked_program->isOpen() || checked_program->size() != started_program.size())
        return false;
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
    const auto hash = [](const QByteArray &data) {
        return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    };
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
    return host && (differs(host->build_id, {"recomp_abi.h", "ppc.h"}) ||
                    differs(host->iosu_build_id, {"iosu_abi.h", "arm.h"}));
}

void NandStore::readDump() {
    const QString titles = dumps + "/storage_mlc01/sys/title", system = dumps + "/system";
    dumped = dump_builds = dump_complete = false;
    const bool there = QFileInfo(dumps).isDir() && !QDir(dumps).isEmpty();
    dump_wrong = there || dumps != default_dumps;
    if (!dump_wrong) {
        dump_status = "Dump: choose the folder that holds storage_mlc01 and system from your console.";
        return;
    }
    if (!there) {
        dump_status = QFileInfo(dumps).isDir()
                          ? "This dump folder is empty. Choose the one that holds storage_mlc01 and system."
                          : "This dump folder is gone. Choose it again.";
        return;
    }
    if (!QFileInfo(titles).isDir()) {
        dump_status = "This folder is not a console dump. Choose the one that holds storage_mlc01 and system.";
        return;
    }
    QStringList missing = missing_system_parts(system, "system/");
    dump_builds = QFileInfo(system + "/" + root_program).isFile();
    if (!dump_builds) missing << QString("system/") + root_program + " (the console's root program)";
    dump_complete = missing.isEmpty();
    // A complete NAND holds what an incomplete dump lacks, so it only has to be good for building.
    dumped = dump_complete || (dump_builds && initialized && nand_problem.isEmpty());
    dump_wrong = !dumped;
    dump_status.clear();
    if (!dumped)
        dump_status = "This dump is incomplete. Copy the rest from your console. Missing: " + missing.join(", ") + ".";
    else if (!dump_complete)
        dump_status = "This dump lacks " + missing.join(", ") + ", which your console storage already has.";
    else if (!initialized && !holds_files(system + "/proc/prefs"))
        dump_status = "This dump has no system/proc/prefs, so settings start at their defaults.";
}

void NandStore::readKeys() {
    const QFileInfo file(keys);
    // Only its size is looked at. Nothing but the download reads the keys.
    keys_ready = file.isFile() && file.size() == 1024;
    keys_status = keys.isEmpty() || keys_ready ? QString()
                  : !file.isFile()
                      ? QString("This file is gone. Choose it again.")
                      : QString("This is not otp.bin. It has %1 bytes, and otp.bin has 1024.").arg(file.size());
}

void NandStore::readSettings() {
    QStringList missing;
    if (!QFileInfo(dumps + "/system/config/system.xml").isFile()) missing << "system/config";
    if (!holds_files(dumps + "/system/rights/ticket/apps")) missing << "system/rights";
    settings_ready = missing.isEmpty();
    ticket_games = settings_ready ? count_ticket_games(dumps + "/system/rights/ticket/apps") : 0;
    found_region = settings_ready ? console_region(dumps) : QString();
    settings_status = settings_ready || (dumps == default_dumps && !QFileInfo(dumps).isDir()) ? QString()
                      : !QFileInfo(dumps).isDir() ? QString("This folder is gone. Choose it again.")
                                                  : "This folder has no " + missing.join(" and no ") + ".";
}

void NandStore::readFirmware() {
    // FW_BODY names the one file to use.
    const bool copied = !QFileInfo(chosen_firmware).isFile() && qEnvironmentVariable("FW_BODY").trimmed().isEmpty() &&
                        is_firmware(firmwareCopy());
    firmware = copied ? firmwareCopy() : chosen_firmware;
    const QByteArray data = head(firmware, 0x820);
    const bool there = QFileInfo(firmware).isFile();
    firmware_ready = arm_program_at(data, 0x604);
    firmware_wrong = !firmware_ready && (there || firmware != default_firmware);
    if (firmware_ready) {
        QStringList notes;
        if (copied) notes << "Your firmware file is gone, so Cafe uses its own copy.";
        if (firmwareHash() != testedFirmware)
            notes
                << "Cafe was not tested with this firmware, so games may not start. It was tested with the one from system version 5.5.6.";
        firmware_status = notes.join(' ');
    } else if (!firmware_wrong) firmware_status = "Firmware: choose the decrypted body of your console's fw.img.";
    else if (!there) firmware_status = "This firmware file is gone. Choose it again.";
    else if (data.startsWith("\xEF\xA2\x82\xD9"))
        firmware_status =
            arm_program_at(data, 0x804)
                ? "This firmware still has its 0x200-byte header. Choose the file without it."
                : "This firmware is still encrypted. Choose the decrypted body, not the fw.img from the dump.";
    else firmware_status = "This file is not a decrypted fw.img body. Choose another one.";
    if (keep_firmware) keepFirmware();
}

// The SHA-256 of the firmware, or empty. The file is read again only once it is another one.
QByteArray NandStore::firmwareHash() {
    if (const QByteArray identity = file_identity(firmware); identity.isEmpty() || identity != firmware_identity) {
        QFile file(firmware);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        // No firmware is this large, and reading it holds up the interface.
        if (QFileInfo(firmware).size() > 64 * 1024 * 1024 || !file.open(QIODevice::ReadOnly) || !hash.addData(&file))
            return {};
        firmware_hash = hash.result().toHex();
        firmware_identity = identity;
    }
    return firmware_hash;
}

QString NandStore::firmwareCopy() const { return root + "/firmware/fw-body.bin"; }

void NandStore::keepFirmware() {
    const QString copy = firmwareCopy();
    const QByteArray hash = initialized && firmware_ready && firmware != copy ? firmwareHash() : QByteArray();
    // The first bytes do not tell a whole file from one that was cut off.
    if (hash.isEmpty() || (hash != testedFirmware && hash != compiled_firmware().first)) {
        copy_differs = false;
        compared_copy.clear();
        return;
    }
    if (!is_firmware(copy) && !writeFirmwareCopy()) {
        report("cannot keep a copy of the firmware in " + copy);
        firmware_status =
            (firmware_status + " Cafe could not make its own copy of this firmware, so keep your file.").trimmed();
    }
    const QByteArray both = file_identity(firmware) + ' ' + file_identity(copy);
    if (both == compared_copy) return;
    copy_differs = is_firmware(copy) && contents(firmware) != contents(copy);
    compared_copy = both;
}

bool NandStore::writeFirmwareCopy() {
    const QByteArray data = contents(firmware);
    if (QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex() != firmwareHash()) return false;
    if (!QDir().mkpath(QFileInfo(firmwareCopy()).path())) return false;
    QSaveFile file(firmwareCopy());
    return file.open(QIODevice::WriteOnly) && file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) &&
           file.write(data) == data.size() && file.commit();
}

void NandStore::replaceFirmwareCopy() {
    if (busy()) return;
    refresh();
    if (copy_differs && !writeFirmwareCopy()) report("cannot replace the copy of the firmware in " + firmwareCopy());
    refresh();
}

void NandStore::readNand() {
    initialized = QFileInfo::exists(root + "/nand.json");
    nand_problem = initialized ? missing_system_parts(root + "/slc", "").join(", ") : QString();
    // The names in parentheses say it without the paths inside the NAND.
    static const QRegularExpression path(R"([^ ,]+ \(([^)]*)\))");
    nand_problem.replace(path, "\\1");
    installed = 0;
    for (const char *group : {"00050010", "0005001b", "00050030"})
        installed += int(QDir(root + "/mlc/sys/title/" + group).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
    game_count = int(QDir(root + "/mlc/usr/title/00050000").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
}

QString NandStore::systemDetail() const {
    if (!installed) return {};
    const QString titles = root + "/mlc/sys/title";
    QStringList words;
    // The version title of each region has "VER", three numbers and the region's letter.
    for (const QString &title : QDir(titles + "/00050010").entryList({"10041[012]00"}, QDir::Dirs)) {
        const QByteArray version = head(titles + "/00050010/" + title + "/content/version.bin", 17);
        if (version.size() < 17 || !version.startsWith("VER")) continue;
        const auto part = [&](int index) {
            return QString::number(qFromBigEndian<quint32>(version.constData() + 4 * index));
        };
        words << "Version " + part(1) + "." + part(2) + "." + part(3);
        const qsizetype region = QByteArray("JUE").indexOf(version[16]);
        if (region >= 0) words << QStringList{"Japan", "America", "Europe"}[region];
        break;
    }
    // Counting takes a moment, and only what changes nand.json changes these titles.
    if (const QByteArray nand = file_identity(root + "/nand.json") + QByteArray::number(installed);
        nand != sized_nand) {
        sized_nand = nand;
        system_size = 0;
        for (QDirIterator each(titles, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); each.hasNext();) {
            each.next();
            system_size += each.fileInfo().size();
        }
    }
    return (words.isEmpty() ? QString() : words.join(", ") + ". ") + QString::number(installed) +
           (installed == 1 ? " title, " : " titles, ") +
           QLocale().formattedDataSize(system_size, 0, QLocale::DataSizeSIFormat);
}

QString NandStore::lastBackup() const {
    static const QRegularExpression dated(R"(^All saves (\d{4}-\d\d-\d\d \d\d-\d\d-\d\d)(?: \(\d+\))?\.tar\.gz$)");
    QDateTime last;
    for (const QString &file : QDir(backupsPath()).entryList({"All saves *.tar.gz"}, QDir::Files))
        if (const auto date = QDateTime::fromString(dated.match(file).captured(1), "yyyy-MM-dd HH-mm-ss");
            date.isValid() && (!last.isValid() || date > last))
            last = date;
    return last.isValid() ? day_and_time(last) : QString();
}

void NandStore::readBundles() {
    const CafeUiBundle *list = nullptr;
    uint32_t count = 0;
    if (host && host->bundles) host->bundles(host->user, &list, &count);
    ready_parts.clear();
    ready_titles.clear();
    stale_bundle.clear();
    stale_id.clear();
    stale_name.clear();
    const std::vector<SystemTitle> apps = systemTitles(dumps);
    QStringList outdated;
    for (uint32_t i = 0; i < count; ++i) {
        const QString path = QString::fromUtf8(list[i].path), problem = QString::fromUtf8(list[i].problem);
        const bool title = list[i].kind == CAFE_UI_BUNDLE_TITLE;
        // A title that cannot be used has no ID, so its folder says which one to rebuild.
        if (title && !problem.isEmpty()) outdated << QFileInfo(path).dir().dirName();
        else if (title && list[i].id) ready_titles << list[i].id;
        else if (!title && problem.isEmpty()) ready_parts << (list[i].kind == CAFE_UI_BUNDLE_ROOT ? "root" : "iosu");
        if (problem.isEmpty() || !stale_bundle.isEmpty()) continue;
        // Only what can be built again counts: not a game that is no longer in the storage.
        const QString folder = title ? QFileInfo(path).dir().dirName() : QString();
        const auto app =
            std::ranges::find_if(apps, [&](const SystemTitle &each) { return each.name == folder && each.buildable; });
        if (!title) stale_name = "Cafe's system files";
        else if (app != apps.end()) stale_name = app->label;
        else if (folder.startsWith("00050000") && folder.size() == 16 && !titleDirectory(folder).isEmpty()) {
            stale_id = folder;
            stale_name = nameOf ? nameOf(folder) : QString();
            if (stale_name.isEmpty()) stale_name = folder;
        } else continue;
        stale_bundle = problem;
    }
    system_total = system_built = system_outdated = 0;
    QStringList unavailable;
    for (const SystemTitle &title : apps) {
        const bool runs = usable(title);
        if (!title.buildable) {
            unavailable << title.label + " (" + missingSystemProgram(title.id) + ")";
            continue;
        }
        ++system_total;
        if (runs) {
            ++system_built;
            continue;
        }
        if (outdated.contains(title.name)) ++system_outdated;
    }
    system_unavailable = first_names(unavailable);
}

bool NandStore::usable(const SystemTitle &title) const {
    return title.installed && ready_titles.contains(title.id.toULongLong(nullptr, 16));
}

void NandStore::refresh() {
    programReplaced();
    readNand();
    readDump();
    readKeys();
    readSettings();
    readFirmware();
    readBundles();
    // What a verify found may be repaired by now. Only another one can tell.
    if (ended == "verify" && !success && !process && storageState() != verified_state)
        outcome = "Changed since the last check. Verify it again.";
    emit changed();
}

void NandStore::recheck() {
    if (onTitlesBuilt) onTitlesBuilt();
    refresh();
}

void NandStore::setDumpPath(const QString &location) {
    if (busy()) return;
    const QUrl url(location);
    QString chosen = (url.isLocalFile() ? url.toLocalFile() : location).trimmed();
    if (!chosen.isEmpty()) {
        chosen = QDir::cleanPath(chosen);
        // Qt's own folder picker returns the first folder in the dump when the player opens the dump itself.
        const QString parent = QFileInfo(chosen).absolutePath();
        if (!QFileInfo(chosen + "/storage_mlc01").isDir() && QFileInfo(parent + "/storage_mlc01/sys/title").isDir())
            chosen = parent;
        // The same for a folder with only the settings and tickets.
        else if (QFileInfo(chosen).fileName() == "system" && QFileInfo(chosen + "/config").isDir() &&
                 QFileInfo(chosen + "/rights").isDir())
            chosen = parent;
    }
    chosen_region.clear();
    forgetDownload();
    useDump(chosen);
    refresh();
}

void NandStore::useDump(const QString &chosen) {
    if (initialized && storage_dump.isEmpty()) storage_dump = dumps;
    QSettings saved("cafe", "cafe");
    if (chosen.isEmpty()) saved.remove("console/dumpPath");
    else saved.setValue("console/dumpPath", chosen);
    dumps = chosen.isEmpty() ? default_dumps : chosen;
}

bool NandStore::isDump(const QString &location) const {
    const QUrl url(location);
    const QString chosen = QDir::cleanPath(url.isLocalFile() ? url.toLocalFile() : location);
    return QFileInfo(chosen + "/storage_mlc01/sys/title").isDir() ||
           (QFileInfo(chosen).fileName() == "storage_mlc01" && QFileInfo(chosen + "/sys/title").isDir());
}

void NandStore::setFirmwarePath(const QString &location) {
    if (busy()) return;
    const QUrl url(location);
    QString chosen = (url.isLocalFile() ? url.toLocalFile() : location).trimmed();
    if (!chosen.isEmpty()) chosen = QDir::cleanPath(chosen);
    useFirmware(chosen);
    refresh();
}

void NandStore::useFirmware(const QString &chosen) {
    QSettings saved("cafe", "cafe");
    if (chosen.isEmpty()) saved.remove("console/firmwarePath");
    else saved.setValue("console/firmwarePath", chosen);
    chosen_firmware = chosen.isEmpty() ? default_firmware : chosen;
}

void NandStore::setKeysPath(const QString &location) {
    if (busy()) return;
    const QUrl url(location);
    keys = (url.isLocalFile() ? url.toLocalFile() : location).trimmed();
    QSettings saved("cafe", "cafe");
    if (keys.isEmpty()) saved.remove("console/keysPath");
    else saved.setValue("console/keysPath", keys = QDir::cleanPath(keys));
    forgetDownload();
    refresh();
}

void NandStore::setRegion(const QString &name) {
    if (busy() || !regions.contains(name) || name == region()) return;
    chosen_region = name;
    forgetDownload();
    emit changed();
}

void NandStore::forgetDownload() {
    download_state.clear();
    download_title.clear();
    download_missing.clear();
    download_firmware = keys_rejected = keys_fit = false;
}

void NandStore::download() {
    if (busy() || session_active) return;
    refresh();
    forgetDownload();
    // What was chosen can be gone since. The guide then asks for it again.
    if (tool.isEmpty() || !keys_ready || !settings_ready || region().isEmpty() || complete()) return emit changed();
    // One for each region, so that no dump has the titles of two.
    const QString to = QDir::cleanPath(kept + "/download-" + region());
    if (std::exchange(download_to, to) != to) {
        saved_titles.clear();
        download_total = 0;
    }
    download_state = "running";
    run("download", tool, {"nus", "system", "--otp", keys, "--to", to, "--settings", dumps, "--region", region()}, {},
        "Could not download the system software", [this, to] {
            useDump(to);
            useFirmware(to + "/fw-body.bin");
            refresh();
            if (!dump_complete || !firmware_ready)
                return finish("The download is incomplete. " + (dump_complete ? firmware_status : dump_status), false);
            if (initialized) replaceStorage();
            else createStorage("Your console is ready.");
        });
}

bool NandStore::feedDownload(const QString &line) {
    const QString prefix = "rpx-progress: nus ";
    if (!line.startsWith(prefix)) return false;
    const QString word = line.mid(prefix.size()).section(' ', 0, 0), value = line.mid(prefix.size()).section(' ', 1);
    const auto name = [&] {
        const QString known = systemName(value.toULongLong(nullptr, 16));
        return known.isEmpty() ? "System title " + value : known;
    };
    if (word == "titles") download_total = value.toInt();
    else if (word == "title") download_title = name();
    else if (word == "saved") {
        saved_titles << value;
        keys_fit = true;
    } else if (word == "failed") {
        saved_titles.remove(value);
        download_missing << name();
    } else if (word == "keys-rejected") keys_rejected = true;
    else if (word == "firmware") download_firmware = true;
    emit changed();
    return true;
}

QVariantList NandStore::tasks() const {
    QVariantList list = jobs.tasks();
    if (download_state == "running")
        list.prepend(QVariantMap{
            {"key", 0}, {"kind", "download"}, {"titleId", QString()}, {"name", "System software"}, {"active", true}});
    return list;
}

void NandStore::finish(const QString &message, bool ok) {
    const bool compiled = compiling();
    const auto completed = std::exchange(jobs.active, {});
    const Command last = std::exchange(command, {});
    const bool launch = completed.key && jobs.launch == completed.key;
    const bool guest = completed.key && jobs.guest == completed.key;
    if (launch) jobs.launch = 0;
    if (guest) jobs.guest = 0;
    ended = last.job;
    if (download_state == "running")
        download_state = ended != "download"           ? ""
                         : last.canceled               ? "canceled"
                         : keys_rejected && !keys_fit  ? "keys"
                         : !download_missing.isEmpty() ? "missing"
                                                       : "failed";
    ticker.stop();
    success = ok;
    if (process) {
        process->deleteLater();
        process = nullptr;
    }
    // Also after a failed or canceled build, which keeps what it finished.
    if (compiled && onTitlesBuilt) onTitlesBuilt();
    refresh();
    outcome = message.isEmpty() ? canceledMessage(last.preparing) : message;
    if ((launch || guest || ended == "play") && ok && !last.canceled &&
        ((isReady && !isReady(completed.id)) || !missingCore().isEmpty())) {
        success = false;
        outcome = "Could not start " + completed.name + ": " +
                  (stale_bundle.isEmpty() ? "its build is missing" : "its build is outdated") + ".";
    }
    if (!listed_id.isEmpty() && (ended == "backup" || ended == "restore")) listBackups(listed_id);
    emit changed();
    emit finished(outcome, launch || guest);
    if (guest) emit guestReady(success && !last.canceled);
    if (!guest && success && !last.canceled && !completed.id.isEmpty()) {
        if (session_active) {
            if ((!isRunning || !isRunning(completed.id)) && (!isReady || isReady(completed.id)) &&
                missingCore().isEmpty())
                emit titlePrepared(completed.id, completed.name);
        } else if (launch) {
            emit launchReady(completed.id, completed.name);
        }
    }
    dispatch();
}

// A row that shows it already says what was backed up, so there it is only when.
QString NandStore::result() const {
    if (outcome.isEmpty() || !success || ended != "backup") return outcome;
    return "Backed up " + day_and_time(backed_up);
}

QString NandStore::canceledMessage(bool shaders) const {
    if (shaders)
        return held() ? "Canceled. " + building_name + " is compiled, but it did not start."
                      : "Canceled. " + building_name + " is compiled, and its finished shaders are kept.";
    if (ended == "build")
        return system_built
                   ? QString("Canceled. %1 of %2 system apps are built and kept.").arg(system_built).arg(system_total)
                   : QString("Canceled. No system apps are built yet. Games run without them.");
    if (ended == "import")
        return building.isEmpty() ? QString(updating.isEmpty() ? "Canceled. Nothing was added."
                                                               : "Canceled. The installed version stays.")
               : isReady && isReady(building)
                   ? "Canceled. The previous build of " + building_name + " is kept."
                   : "Canceled. " + building_name + " is in your library. Press Play to compile it from the beginning.";
    if (ended == "play" && for_running) return building_name + " was not compiled, so it did not start.";
    if (ended == "play")
        return isReady && isReady(building)
                   ? QString("Canceled. Press Play to try again.")
                   : "Canceled. " + building_name + " starts compiling from the beginning when you press Play.";
    if (ended == "download") return "Canceled. The downloaded titles are kept.";
    if (ended == "init" || ended == "reset") return "Canceled. Nothing was changed.";
    if (ended == "rebuild") return "Canceled. The previous build of " + building_name + " is kept.";
    return "Canceled";
}

void NandStore::forgetTarget() {
    building.clear();
    building_name.clear();
    updating.clear();
    updating_name.clear();
}

void NandStore::run(const QString &name, const QString &program, const QStringList &arguments, const QString &done,
                    const QString &failed, std::function<void()> then, const QStringList &environment,
                    const QString &step, const QProcessEnvironment &base) {
    if (process) return;
    command.job = name;
    if (!compiling()) for_running = false;
    if (compiling() && !command.preparing && sourceChanged())
        return finish(package_root().isEmpty()
                          ? QString("The source tree is newer than this Cafe. Run make, then restart Cafe.")
                          : "Cafe's own files do not fit together. " + repair() + ".",
                      false);
    process = new QProcess(this);
    // Keep the install report separate from diagnostics, even when they arrive last.
    const bool installing = name == "import" && building.isEmpty();
    if (installing) process->setReadChannel(QProcess::StandardError);
    else process->setProcessChannelMode(QProcess::MergedChannels);
    // Makes the builds print the lines that progress follows.
    QProcessEnvironment values = base;
    values.insert("RPX_PROGRESS", "1");
    // Titles are built for the Cafe that is open. Replacing it would make the user restart it.
    values.insert("RPX_SKIP_HOST", "1");
    for (const QString &entry : environment) values.insert(entry.section('=', 0, 0), entry.section('=', 1));
    const bool playing = compiling() && session_active && !for_running;
    if (playing) values.insert("JOBS", "1");
    process->setProcessEnvironment(values);
    // In a process group of their own, so that cancel reaches everything they start.
#ifndef Q_OS_WIN
    process->setChildProcessModifier([isolated = command.preparing, background = compiling(), playing] {
        if (background) {
            [[maybe_unused]] const int priority = nice(playing ? 19 : 10);
        }
        setpgid(0, 0);
#ifdef Q_OS_LINUX
        // It loads the game's code, and its lock does not cover what is already open.
        if (isolated) syscall(SYS_close_range, 3, ~0u, 4 /* CLOSE_RANGE_CLOEXEC */);
#endif
    });
#else
    if (compiling())
        process->setCreateProcessArgumentsModifier([playing](QProcess::CreateProcessArguments *args) {
            args->flags |= playing ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS;
        });
#endif
    // Play can arrive before the child has created its process group.
    connect(process, &QProcess::started, this, &NandStore::deprioritizeBuild);
    connect(process, &QProcess::readyRead, this, [this] {
        while (process->canReadLine()) {
            const QString line = QString::fromUtf8(process->readLine()).trimmed();
            if (command.job == "download" && feedDownload(line)) continue;
            if (const QString tickets = "rpx-progress: tickets ";
                command.job == "tickets" && line.startsWith(tickets)) {
                command.new_tickets = line.mid(tickets.size()).toInt();
                continue;
            }
            if (command.preparing ? progress.feedShaders(line.toStdString(), clock.elapsed())
                                  : progress.feed(line.toStdString(), clock.elapsed())) {
                if (!command.subject && line.startsWith("rpx-progress: stage ")) {
                    command.status = describePhase(QString::fromStdString(progress.stageName()));
                    emit changed();
                }
                emit progressChanged();
                continue;
            }
            if (const QString step = describeStep(line); !step.isEmpty()) {
                command.status = step;
                emit changed();
                continue;
            }
            report(line);
            // make's own lines only say that something failed before them.
            static const QRegularExpression make(R"((^|: )make(\[\d+\])?: )");
            if (!line.isEmpty() && !make.match(line).hasMatch()) command.last_line = line;
            if (command.first_error.isEmpty()) command.first_error = describeError(line);
        }
    });
    connect(process, &QProcess::errorOccurred, this, [this, failed, then](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        const QString message = failed + ": " + process->errorString();
        if (!command.preparing || command.canceled) {
            removeUnfinished();
            return finish(command.canceled ? QString() : message, false);
        }
        report(message);
        process->deleteLater();
        process = nullptr;
        then();
    });
    connect(
        process, &QProcess::finished, this,
        [this, done, failed, then, installing](int code, QProcess::ExitStatus exit) {
            if (const QString rest = QString::fromUtf8(process->readAll()).trimmed(); !rest.isEmpty()) {
                report(rest);
                command.last_line = rest.section('\n', -1).trimmed();
            }
            const bool ok = code == 0 && exit == QProcess::NormalExit;
            // Play now asks the helper to flush the cache, then uses the normal completion path.
            if (command.skip_shaders) command.canceled = false;
            if (!ok || command.canceled) removeUnfinished();
            command.unfinished.clear();
            if (command.preparing && !ok && !command.canceled && !command.skip_shaders) report(failed);
            if ((ok || command.preparing) && !command.canceled && (then || installing)) {
                auto *completed = std::exchange(process, nullptr);
                completed->deleteLater();
                if (installing) return buildInstalled(completed->readAllStandardOutput());
                return then();
            }
            // Without its shaders the game is still ready. One that a running title waits for does not start.
            if (command.canceled) return finish({}, command.preparing && !held());
            if (ok) return finish(done, true);
            // It can have ended on either side of the exchange.
            if (command.job == "restore" && exit == QProcess::CrashExit)
                return finish(
                    "The restore was interrupted. This game has either its old saves or the restored ones, complete.",
                    false);
            // The tools' other errors end with the reason, after the path they name.
            const QString reason =
                !command.first_error.isEmpty() ? command.first_error : command.last_line.section(": ", -1);
            report("error: " + failed +
                   (command.last_line.isEmpty()
                        ? QString()
                        : ": " + (command.first_error.isEmpty() ? command.last_line : command.first_error)));
            finish(reason.isEmpty() ? failed + ". Open Logs for details." : failed + ": " + reason, false);
        });
    report(QFileInfo(program).fileName() + " " + arguments.join(' '));
    command.status = step;
    outcome.clear();
    command.last_line.clear();
    command.first_error.clear();
    progress.reset(clock.elapsed());
    ticker.start();
    process->start(program, arguments);
    if (process) process_id = process->processId();
    emit changed();
    emit progressChanged();
}

// A stopped command leaves what it had written. rpxrecomp's copies have names with its process ID.
void NandStore::removeUnfinished() {
    if (QFileInfo(command.unfinished).isDir()) QDir(command.unfinished).removeRecursively();
    else if (!command.unfinished.isEmpty()) QFile::remove(command.unfinished);
    const auto clear = [this](const QString &folder) {
        for (const QString &copy : QDir(folder).entryList(QDir::Dirs | QDir::Hidden | QDir::NoSymLinks))
            if (is_own_copy(copy, process_id)) QDir(folder + "/" + copy).removeRecursively();
    };
    if (command.job == "download") {
        for (const char *folder : {"", "/system", "/system/proc"}) clear(download_to + folder);
        return;
    }
    if (command.job == "init" || command.job == "reset") return clear(QFileInfo(root).absolutePath());
    if (command.job == "tickets") {
        const QString apps = root + "/slc/rights/ticket/apps";
        for (const QString &shard : QDir(apps).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
            clear(apps + "/" + shard);
        return;
    }
    if (command.job == "restore") return clear(QFileInfo(saveDirectory(backup_id)).absolutePath());
    if (command.job != "import" || !building.isEmpty()) return;
    if (!updating.isEmpty()) clear(root); // the download
    const QString titles = root + "/mlc/usr/title";
    // Links below the NAND lead to places that are not Cafe's to clean.
    if (QFileInfo(titles).canonicalFilePath() != QFileInfo(root).canonicalFilePath() + "/mlc/usr/title") return;
    for (const QString &group : QDir(titles).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        clear(titles + "/" + group);
}

void NandStore::cancel() {
    if (!process || command.canceled) return;
    command.canceled = true;
    jobs.active.stopping = !command.skip_shaders;
    if (process->state() == QProcess::Starting) connect(process, &QProcess::started, this, [this] { stop(process); });
    else stop(process);
    emit changed();
}

void NandStore::showProgress() {
    if (!command.hidden) return;
    command.hidden = false;
    emit changed();
}

void NandStore::hideProgress() {
    if (command.hidden || !compiling()) return;
    command.hidden = true;
    emit changed();
}

void NandStore::verify() {
    if (tool.isEmpty()) return;
    if (busy() || session_active) return;
    verified_state = storageState();
    run("verify", tool, {"nand", "verify", root}, "Verified, no problems found", "Problems found");
}

void NandStore::initialize() {
    if (busy() || session_active) return;
    refresh(); // the dump can have changed since it was checked
    if (!missingTools().isEmpty() || initialized) return;
    createStorage("Console storage created from your dump.");
}

void NandStore::createStorage(const QString &done) {
    run("init", tool, {"nand", "init", "--from", dumps, root}, {}, "Could not create the console storage",
        [this, done] { finishStorage(done); });
}

void NandStore::finishStorage(const QString &message) {
    refresh();
    if (!initialized) return finish("Could not create the console storage. Open Logs for details.", false);
    storage_dump.clear();
    if (!nand_problem.isEmpty())
        return finish("The console storage is incomplete. Missing: " + nand_problem + ".", false);
    finish(message, true);
}

void NandStore::reset() {
    if (busy() || session_active) return;
    refresh();
    if (!missingTools().isEmpty() || !initialized) return;
    replaceStorage();
}

void NandStore::replaceStorage() {
    if (!resettable()) {
        command.job = "reset";
        return finish("Cannot reset this storage. Check its path and close other sessions.", false);
    }
    // The current one stays in place until the new one is complete.
    const QString now = stamp(), fresh = root + ".new " + now + " " + unique(), backup = root + ".backup " + now;
    command.unfinished = fresh;
    run("reset", tool, {"nand", "init", "--from", dumps, fresh}, {},
        "Nothing was changed. Could not create new storage", [this, fresh, backup] {
            // rpxrecomp ends well with warnings when the dump lost files meanwhile.
            if (const QStringList missing = missing_storage_parts(fresh); !missing.isEmpty()) {
                QDir(fresh).removeRecursively();
                return finish(
                    "Nothing was changed. The new storage is incomplete. Missing: " + missing.join(", ") + ".", false);
            }
            // The player's own file may be gone.
            if (is_firmware(firmwareCopy()) &&
                !(QDir().mkpath(fresh + "/firmware") && QFile::copy(firmwareCopy(), fresh + "/firmware/fw-body.bin"))) {
                QDir(fresh).removeRecursively();
                return finish("Nothing was changed. Could not copy the firmware to the new storage.", false);
            }
            const bool moved = resettable() && move(root, backup);
            if (!moved || !move(fresh, root)) {
                report("cannot replace " + root + " with " + fresh);
                if (moved && !move(backup, root)) {
                    report("cannot move " + backup + " back to " + root);
                    const QString kept = QFileInfo(backup).fileName(), name = QFileInfo(root).fileName();
                    return finish(
                        "Could not put the new storage in place, or yours back. Your games and saves are in " + kept +
                            ". Rename " + kept + " to " + name + " in " + QFileInfo(root).absolutePath() +
                            " before you create or play anything.",
                        false);
                }
                return finish("Could not replace the storage. Yours is unchanged, and the new one is in " +
                                  QFileInfo(fresh).fileName() + ".",
                              false);
            }
            report("saved the previous console storage at " + backup);
            finishStorage("New storage created. The old one is kept as " + QFileInfo(backup).fileName() + ".");
        });
}

QByteArray NandStore::storageState() const {
    QCryptographicHash state(QCryptographicHash::Sha256);
    const auto add = [&](const QString &path, const QByteArray &what) {
        state.addData(path.toUtf8() + '\n' + what + '\n');
    };
    for (const char *folder : verified_folders) add(folder, QFileInfo(root + "/" + folder).isDir() ? "folder" : "");
    // MII_DATABASE in src/nand.rs, with the parents that something else can be in place of.
    for (QString folder = "mlc/usr/save/00050010/1004a100/user/common/db"; folder != "mlc/usr/save";
         folder = folder.section('/', 0, -2)) {
        const QFileInfo info(root + "/" + folder);
        add(folder, info.isDir() ? "folder" : info.exists() || info.isSymLink() ? "in the way" : "");
    }
    add("missing", missing_system_parts(root + "/slc", "").join(',').toUtf8());
    add("nand.json", file_identity(root + "/nand.json"));
    // Verifying looks for files that nobody recorded only among the system titles.
    QStringList files;
    for (QDirIterator each(root + "/mlc/sys/title", QDir::Files | QDir::Hidden | QDir::System,
                           QDirIterator::Subdirectories);
         each.hasNext();)
        files << each.next();
    files.sort();
    for (const QString &file : files) add(file, file_identity(file));
    QFile manifest(root + "/nand.json");
    const bool readable = manifest.open(QIODevice::ReadOnly);
    const QJsonObject recorded =
        readable ? QJsonDocument::fromJson(manifest.readAll())["seed"]["files"].toObject() : QJsonObject();
    for (const QString &file : recorded.keys()) {
        if (file.startsWith("mlc/sys/title/")) continue;
        const QString path = root + "/" + file;
        // Consoles change the files outside the titles. Those only have to be readable.
        if (file.startsWith("mlc/usr/title/") || file.startsWith("slc/title/")) add(file, file_identity(path));
        else if (const QFileInfo info(path); info.exists() && !info.isReadable()) add(file, "unreadable");
    }
    QFile lock(root + "/.lock");
    add(".lock", lock.open(QIODevice::ReadOnly) && !lock_exclusive(lock) ? "in use" : "free");
    return state.result();
}

bool NandStore::resettable() const {
    QFile lock(root + "/.lock");
    return QDir::isAbsolutePath(root) && !QFileInfo(root).isSymLink() && QFileInfo(root + "/mlc").isDir() &&
           QFileInfo(root + "/nand.json").isFile() && lock.open(QIODevice::ReadWrite) && lock_exclusive(lock);
}

QString NandStore::saveDirectory(const QString &id) const {
    return root + "/mlc/usr/save/" + id.left(8) + "/" + id.mid(8);
}

QString NandStore::titleDirectory(const QString &id) const { return catalog::directory(root, id); }

bool NandStore::hasSaves(const QString &id) const { return id.size() == 16 && QFileInfo(saveDirectory(id)).isDir(); }

bool NandStore::programAsAdded(const QString &id) const {
    QFile manifest(root + "/nand.json");
    if (!manifest.open(QIODevice::ReadOnly)) return false;
    const QJsonObject recorded = QJsonDocument::fromJson(manifest.readAll())["seed"]["files"].toObject();
    const QStringList names = recorded.keys();
    for (const QString group : {"00050000", "0005000e"}) {
        const QString code = "mlc/usr/title/" + group + "/" + id.mid(8).toLower() + "/code/";
        const auto expected = std::ranges::count_if(names, [&](const QString &name) { return name.startsWith(code); });
        if (!expected && group == "00050000") return false;
        qsizetype found = 0;
        for (QDirIterator each(root + "/" + code, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                               QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
             each.hasNext();) {
            const QString path = each.next();
            if (each.fileInfo().isDir()) continue;
            // Only a plain file is read: opening a pipe that nothing writes to never returns.
            QFile file(path);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (!each.fileInfo().isFile() || !file.open(QIODevice::ReadOnly) || !hash.addData(&file)) return false;
            if (recorded[QDir(root).relativeFilePath(path)].toString() != QLatin1String(hash.result().toHex()))
                return false;
            ++found;
        }
        if (found != expected) return false;
    }
    return true;
}

QDateTime NandStore::savesChanged(const QString &id) const {
    QDateTime newest;
    if (!hasSaves(id)) return newest;
    for (QDirIterator each(saveDirectory(id), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
         each.hasNext();) {
        each.next();
        newest = std::max(newest, each.fileInfo().lastModified());
    }
    return newest;
}

QString NandStore::backupFile(const QString &label) const {
    QString name = label;
    for (const QChar bad : QStringLiteral("/\\:*?\"<>|")) name.remove(bad);
    return backupsPath() + "/" + name.simplified() + " " + stamp();
}

void NandStore::listBackups(const QString &id) {
    if (lister) {
        lister->disconnect(this);
        lister->kill();
        lister->deleteLater();
        lister = nullptr;
    }
    if (id != listed_id) {
        listed_id = id;
        backup_list.clear();
        backups_listed = false;
        emit backupsChanged();
    }
    if (id.isEmpty() || tool.isEmpty()) return;
    const auto show = [this](const QByteArray &output) {
        static const QRegularExpression dated(
            R"(( before a restore)? (\d{4}-\d\d-\d\d \d\d-\d\d-\d\d)(?: \(\d+\))?\.tar\.gz$)");
        backup_list.clear();
        for (const QString &line : QString::fromUtf8(output).split('\n', Qt::SkipEmptyParts)) {
            const QString file = line.section('\t', 1);
            const QFileInfo info(backupsPath() + "/" + file);
            const auto name = dated.match(file);
            // A copied archive has another time than the backup.
            QDateTime date = QDateTime::fromString(name.captured(2), "yyyy-MM-dd HH-mm-ss");
            if (!date.isValid()) date = info.lastModified();
            const QString origin = name.capturedLength(1) > 0 ? QString("restore") : line.section('\t', 0, 0);
            backup_list << QVariantMap{{"file", file},
                                       {"date", date},
                                       {"size", QLocale().formattedDataSize(info.size(), 0)},
                                       {"origin", origin}};
        }
        std::ranges::stable_sort(backup_list, std::ranges::greater(),
                                 [](const QVariant &backup) { return backup.toMap()["date"].toDateTime(); });
        backups_listed = true;
        emit backupsChanged();
    };
    if (!QFileInfo(backupsPath()).isDir()) return show({});
    lister = new QProcess(this);
    connect(lister, &QProcess::finished, this, [this, show](int code, QProcess::ExitStatus exit) {
        QProcess *const done = std::exchange(lister, nullptr);
        done->deleteLater();
        for (const QByteArray &line : done->readAllStandardError().split('\n'))
            if (!line.isEmpty()) report(QString::fromUtf8(line));
        if (code == 0 && exit == QProcess::NormalExit) return show(done->readAllStandardOutput());
        backup_list.clear();
        backups_listed = false;
        emit backupsChanged();
    });
    lister->start(tool, {"nand", "backups", backupsPath(), id});
}

void NandStore::restoreSaves(const QString &id, const QString &name, const QString &backup) {
    if (busy() || session_active || tool.isEmpty() || id.size() != 16) return;
    const QString kept = backupFile((name.isEmpty() ? id : name) + " before a restore") + ".tar.gz";
    backup_id = id;
    command.unfinished = kept + ".partial";
    run("restore", tool, {"nand", "restore-save", backupsPath() + "/" + backup, id, kept, root},
        savesChanged(id).isValid() ? "Restored. The saves from before are in a new backup." : "Restored",
        "Your saves are unchanged. Could not restore the backup");
}

void NandStore::backupSaves(const QString &id, const QString &name) {
    if (busy() || session_active) return;
    const QString source = id.isEmpty() ? root + "/mlc/usr/save" : saveDirectory(id);
    command.job = "backup";
    backup_id = id;
    if ((!id.isEmpty() && id.size() != 16) || !QFileInfo(source).isDir())
        return finish(id.isEmpty() ? "There are no saves yet" : "This game has no saves yet", false);
    if (!QDir().mkpath(backupsPath())) return finish("Could not create " + backupsPath(), false);
    const QString file = backupFile(id.isEmpty() ? QString("All saves") : name.isEmpty() ? id : name);
    // An archive has its own name only once it is complete.
    const QString partial = file + " " + unique() + ".partial";
    command.unfinished = partial;
    run("backup", "tar", {"-czf", partial, "-C", root + "/mlc", QDir(root + "/mlc").relativeFilePath(source)}, {},
        "Could not back up the saves", [this, partial, file, id, name] {
            // Renaming replaces nothing, so an archive of the same second is kept.
            for (int n = 1; n < 100; ++n) {
                const QString archive = file + (n == 1 ? QString() : QString(" (%1)").arg(n)) + ".tar.gz";
                if (QFile::rename(partial, archive)) {
                    backed_up = QDateTime::currentDateTime();
                    return finish(id.isEmpty() ? "Backed up every game's saves"
                                               : "Backed up the saves of " + (name.isEmpty() ? id : name),
                                  true);
                }
                if (!QFile::exists(archive)) break;
            }
            QFile::remove(partial);
            finish("Could not back up the saves. Check the backups folder.", false);
        });
}

void NandStore::pull(const QString &console) {
    if (busy() || session_active || !pullBlocked().isEmpty()) return;
    QStringList arguments{"--pull", "--no-build", "--dumps", dumps, "--nand", root};
    if (!console.trimmed().isEmpty()) arguments << "--console" << console.trimmed();
    run("pull", setup, arguments, "Pulled a fresh dump and updated the console storage",
        "Could not pull from the console");
}

void NandStore::addTickets(const QString &location) {
    if (busy() || session_active || tool.isEmpty() || !initialized) return;
    const QUrl url(location);
    run(
        "tickets", tool, {"nand", "tickets", QDir::cleanPath(url.isLocalFile() ? url.toLocalFile() : location), root},
        {}, "Could not add the tickets", [this] { finishTickets(); }, {}, "Adding the tickets");
}

void NandStore::pullTickets(const QString &console) {
    if (busy() || session_active || !initialized || !pullBlocked().isEmpty()) return;
    // The chosen dump stays as it is.
    const QString copy = kept + "/.tickets-" + unique();
    command.job = "tickets";
    if (!QDir().mkpath(copy)) return finish("Could not create " + copy, false);
    QStringList arguments{"--pull", "--tickets", "--dumps", copy, "--nand", root};
    if (!console.trimmed().isEmpty()) arguments << "--console" << console.trimmed();
    command.unfinished = copy;
    run("tickets", setup, arguments, {}, "Could not copy the tickets", [this, copy] {
        QDir(copy).removeRecursively();
        finishTickets();
    });
}

void NandStore::finishTickets() {
    finish(command.new_tickets == 0   ? QString("Your console storage already has these tickets.")
           : command.new_tickets == 1 ? QString("Added tickets for 1 game.")
                                      : QString("Added tickets for %1 games.").arg(command.new_tickets),
           true);
}

void NandStore::build() {
    if (!buildBlocked().isEmpty()) return;
    jobs.submit({0, "build", {}, "System apps"});
    dispatch();
}

void NandStore::startBuild() {
    if (const QString blocked = buildBlocked(); !blocked.isEmpty()) return finish(blocked + ".", false);
    QStringList parts = missingCore();
    QStringList apps;
    for (const SystemTitle &title : systemTitles(dumps)) {
        if (!title.buildable) continue;
        apps << title.name;
        if (!usable(title)) parts << title.name;
    }
    if (parts.isEmpty()) {
        parts = QStringList{"iosu", "root"} + apps;
        const QString blocked =
            apps.isEmpty() ? QString("No system apps to build in the console storage or dump. Games run without them")
                           : partsBlocked(parts);
        if (!blocked.isEmpty()) {
            command.job = "build";
            return finish(blocked + ".", false);
        }
    }
    buildParts("build", parts, "Could not build the system apps", [this, parts] { finishApps(parts); });
}

void NandStore::finishApps(const QStringList &parts) {
    if (onTitlesBuilt) onTitlesBuilt();
    refresh();
    // setup.sh leaves out an app without a program, and a build can end well and not suit this Cafe.
    QStringList missing;
    for (const QString &part : missingCore())
        if (parts.contains(part)) missing << part;
    const auto titles = systemTitles(dumps);
    for (const QStringList &fields : system_title_fields())
        if (parts.contains(fields[0]) && std::ranges::none_of(titles, [&](const SystemTitle &title) {
                return title.name == fields[0] && usable(title);
            }))
            missing << fields[3];
    if (!missing.isEmpty())
        return finish("Some system apps were not built: " + first_names(missing) + ". Open Logs for details.", false);
    if (!system_unavailable.isEmpty())
        return finish("Built the available system files. Missing programs: " + system_unavailable + ".", true);
    if (system_total == 0)
        return finish("Cafe's system files are ready. No system apps were found in the console storage or dump.", true);
    finish("System apps are ready.", true);
}

void NandStore::buildParts(const QString &job, const QStringList &parts, const QString &failed,
                           std::function<void()> then) {
    QStringList arguments{"--dumps", dumps, "--fw", firmware, "--nand", root, "--out", output_directory()};
    for (const QString &part : parts) arguments << "--part" << part;
    command.system_apps_only = !parts.contains("iosu") && !parts.contains("root");
    run(job, setup, arguments, {}, failed, std::move(then));
}

bool NandStore::swapFolders(const QString &one, const QString &other) {
#ifdef __linux__
    return renameat2(AT_FDCWD, QFile::encodeName(one).constData(), AT_FDCWD, QFile::encodeName(other).constData(),
                     RENAME_EXCHANGE) == 0;
#else
    return false;
#endif
}

QDir NandStore::bundles() { return QDir(output_directory() + "/bundles"); }

namespace {
QString game_program(const QString &id) {
    const QDir bundle(NandStore::bundles().filePath(id.toLower()));
    for (const QString &name : bundle.entryList({"*.sources"}, QDir::Files)) {
        const QString program = bundle.filePath(name.chopped(8));
        if (QFileInfo::exists(program + ".so") || QFileInfo::exists(program + ".dll")) return program;
    }
    return {};
}
} // namespace

QString NandStore::programHash(const QString &id) {
    // The recompiler lists the files of a build as sha256sum does, the program first.
    const QString program = game_program(id);
    if (program.isEmpty()) return {};
    return QString::fromLatin1(head(program + ".sources", 64));
}

std::optional<QString> NandStore::compiledMods(const QString &id) {
    const QString program = game_program(id);
    if (program.isEmpty()) return {};
    const auto record = QJsonDocument::fromJson(contents(program + ".so.build.json")).object();
    const auto mods = record.value("code_mods");
    if (!mods.isString()) return {};
    return mods.toString();
}

void NandStore::deprioritizeBuild() {
    if (!session_active || for_running || !compiling() || !process || process->state() != QProcess::Running) return;
    const auto pid = process->processId();
    if (pid <= 0) return;
#ifdef Q_OS_WIN
    if (HANDLE child = OpenProcess(PROCESS_SET_INFORMATION, FALSE, DWORD(pid))) {
        SetPriorityClass(child, IDLE_PRIORITY_CLASS);
        CloseHandle(child);
    }
#else
    // Include compiler children already running. Raising priority again can require privileges.
    if (setpriority(PRIO_PGRP, id_t(pid), 19) != 0) report("Could not lower build priority during play.");
#endif
}

void NandStore::setSessionActive(bool active) {
    if (session_active == active) return;
    session_active = active;
    if (active) deprioritizeBuild();
    emit changed();
    // Give a title switch its chance to launch before resuming queued imports.
    if (!active) QMetaObject::invokeMethod(this, &NandStore::dispatch, Qt::QueuedConnection);
}

void NandStore::prioritize(int key) {
    jobs.prioritize(key);
    dispatch();
}

void NandStore::cancelLaunch() {
    jobs.launch = 0;
    emit changed();
}

void NandStore::cancelTask(int key) {
    if (!key) return;
    if (key == jobs.active.key) {
        command.skip_shaders = false;
        return cancel();
    }
    if (!jobs.remove(key)) return;
    if (jobs.launch == key) jobs.launch = 0;
    if (jobs.guest == key) {
        jobs.guest = 0;
        emit guestReady(false);
    }
    dispatch();
}

void NandStore::releaseGuest() {
    const int key = std::exchange(jobs.guest, 0);
    if (!key) return;
    // A guest can also be waiting on a rebuild somebody else started.
    if (jobs.lookup(key).guest_only) return cancelTask(key);
    if (key == jobs.active.key) {
        for_running = false;
        hideProgress();
    }
}

void NandStore::dispatch() {
    if (dispatching) return;
    QScopedValueRollback guard(dispatching, true);
    // A failed preflight or a cache hit can finish synchronously.
    while (!process && !jobs.active.key && !jobs.waiting.isEmpty()) {
        if (jobs.guest) jobs.prioritize(jobs.guest);
        const auto next = jobs.waiting.first();
        if (session_active && next.key != jobs.guest && (next.kind != "rebuild" || (isRunning && isRunning(next.id))))
            break;
        jobs.active = jobs.waiting.takeFirst();
        for_running = next.key == jobs.guest;
        command.hidden = !for_running;
        command.job = next.kind;
        forgetTarget();
        if (next.kind == "build") startBuild();
        else if (next.kind == "import") startImport(next.source);
        else if (next.kind == "update") startUpdate(next.id, next.name);
        else if (next.kind == "rebuild") startRebuild(next.id, next.name);
        else startPlay(next);
    }
    emit changed();
}

void NandStore::play(const QString &id, const QString &name, bool outdated, bool held) {
    const int key = jobs.submit({0, "play", id.toLower(), name, {}, outdated, held}, true);
    if (held) jobs.guest = key;
    else jobs.launch = key;
    if (key == jobs.active.key) {
        if (held) {
            for_running = true;
            showProgress();
        } else if (command.preparing && !command.canceled) {
            command.skip_shaders = true;
            cancel();
        }
    } else if (!held && process) tryLaunchReady();
    dispatch();
}

// Take a ready title out of the queue as soon as the worker no longer
// writes shared files. A requested rebuild must finish even on a cache hit.
void NandStore::tryLaunchReady() {
    if (session_active || !jobs.launch || jobs.launch == jobs.active.key) return;
    const auto job = jobs.lookup(jobs.launch);
    if (job.kind != "play" || job.outdated || job.id == jobs.active.id) return;
    if (!command.subject && !(command.system_apps_only && job.id.startsWith("00050000"))) return;
    recheck();
    if ((isReady && !isReady(job.id)) || !missingCore().isEmpty()) return;
    jobs.remove(job.key);
    jobs.launch = 0;
    emit changed();
    emit launchReady(job.id, job.name);
}

void NandStore::startPlay(const JobManager::Job &job) {
    const auto &id = job.id;
    const auto &name = job.name;
    building = id;
    building_name = name;
    recheck();
    const bool ready = !job.outdated && (!isReady || isReady(id));
    // The running title was started with other system files than the ones a build would make now.
    if (for_running && !missingCore().isEmpty())
        return finish("Could not start " + name +
                          ". Cafe's system files changed while a title runs. Stop it, then press Play.",
                      false);
    const auto launch = [this, name] { finish(name + " is ready to play.", true); };
    if (ready && missingCore().isEmpty()) {
        if (for_running) return launch();
        const bool requested = jobs.launch == job.key;
        if (requested) jobs.launch = 0;
        jobs.active = {};
        command = {};
        forgetTarget();
        emit changed();
        if (requested) emit launchReady(id, name);
        return;
    }
    if (id.startsWith("00050000")) return buildGame("play", id, name, ready && isReady, launch);
    QStringList needed = missingCore();
    const QString failed = "Could not get " + name + " ready";
    if (!ready) {
        const auto titles = systemTitles(dumps);
        const auto title = std::ranges::find_if(titles, [&](const SystemTitle &each) {
            return each.id.compare(id, Qt::CaseInsensitive) == 0 && each.buildable;
        });
        if (title == titles.end())
            return finish(failed + ". Missing " + missingSystemProgram(id) +
                              " in console storage and no program in the dump.",
                          false);
        needed << title->name;
    }
    if (const QString blocked = partsBlocked(needed); !blocked.isEmpty())
        return finish(failed + ". " + blocked + ".", false);
    buildParts("play", needed, failed, launch);
}

void NandStore::buildGame(const QString &job, const QString &id, const QString &name, bool compiled,
                          std::function<void()> then) {
    building = id;
    building_name = name;
    const QStringList core = missingCore();
    const QString blocked = playBlocked();
    if (job == "play" && !blocked.isEmpty())
        return finish("Cafe's system files need compiling first. " + blocked + ".", false);
    // Rebuild can prepare a bundle without a usable console. Never replace
    // system files underneath a running title.
    if (core.isEmpty() || (job == "rebuild" && (session_active || !blocked.isEmpty())))
        return buildTitleBundle(job, id, name, std::move(then));
    if (!blocked.isEmpty()) {
        // An added game still compiles, and its outcome says what else it needs.
        return buildTitleBundle(job, id, name, [this, name, blocked] {
            finish("Added " + name + ". To play it, " + blocked.left(1).toLower() + blocked.mid(1) + ".", true);
        });
    }
    command.parts = compiled ? 1 : shadersFor(id) ? 3 : 2;
    command.part = 1;
    buildParts(job, core, "Could not build Cafe's system files", [this, job, id, name, compiled, then] {
        if (compiled) return then();
        command.part = 2;
        buildTitleBundle(job, id, name, then);
    });
}

void NandStore::importTitle(const QString &location) {
    if (!importBlocked().isEmpty()) return;
    const QUrl url(location);
    QString source = QDir::cleanPath(url.isLocalFile() ? url.toLocalFile() : location);
    // As in setDumpPath: one of the folders in the game stands for the game.
    // A game without an app.xml has its title ID in its path instead.
    const QFileInfo chosen(source);
    const QString game = chosen.absolutePath();
    static const QRegularExpression titleFolder("/[0-9a-f]{8}/[0-9a-f]{8}$", QRegularExpression::CaseInsensitiveOption);
    if (QStringList{"code", "content", "meta"}.contains(chosen.fileName()) &&
        (QFileInfo(game + "/code/app.xml").isFile() || titleFolder.match(game).hasMatch()))
        source = game;
    jobs.submit({0, "import", {}, QFileInfo(source).fileName(), source});
    dispatch();
}

void NandStore::startImport(const QString &source) {
    if (const QString blocked = importBlocked(); !blocked.isEmpty()) return finish(blocked + ".", false);
    run("import", tool, {"nand", "install", source, root, "--json"}, {}, "Could not add the game", {}, {},
        "Copying the game to the console storage");
}

int NandStore::titleVersion(const QString &id) const {
    unsigned version = 0;
    for (const QString kind : {"00050000", "0005000e"})
        version = std::max(version, catalog::read_app_version(root + "/mlc/usr/title/" + kind + "/" +
                                                              id.mid(8).toLower() + "/code/app.xml"));
    return int(version);
}

void NandStore::checkUpdate(const QString &id) {
    if (checker || tool.isEmpty() || !game_id.match(id).hasMatch()) return;
    const auto show = [this, id](const QVariantMap &found) {
        newest[id.toLower()] = found;
        emit changed();
    };
    checker = new QProcess(this);
    const auto ended = [this, show](bool ran) {
        QProcess *const done = std::exchange(checker, nullptr);
        done->deleteLater();
        const QString error =
            ran ? QString::fromUtf8(done->readAllStandardError()).trimmed().section('\n', -1) : done->errorString();
        if (!error.isEmpty()) report(error);
        static const QRegularExpression answer(R"(^(\d+) (\d+)\s*\z)");
        const QString text = QString::fromUtf8(done->readAllStandardOutput());
        const auto found = answer.match(text);
        if (ran && done->exitCode() == 0 && text.trimmed() == "none") return show({{"state", "none"}});
        if (!ran || done->exitCode() != 0 || !found.hasMatch())
            return show({{"state", "failed"},
                         {"error", "Could not check for an update" +
                                       (error.isEmpty() ? QString() : ": " + error.section(": ", -1))}});
        show({{"state", "known"},
              {"version", found.captured(1).toInt()},
              {"size", QLocale().formattedDataSize(found.captured(2).toLongLong(), 0, QLocale::DataSizeSIFormat)}});
    };
    connect(checker, &QProcess::finished, this,
            [ended](int, QProcess::ExitStatus exit) { ended(exit == QProcess::NormalExit); });
    connect(checker, &QProcess::errorOccurred, this, [ended](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) ended(false);
    });
    show({{"state", "checking"}});
    checker->start(tool, {"nus", "newest", "0005000e" + id.mid(8)});
}

void NandStore::updateTitle(const QString &id, const QString &name) {
    if (!importBlocked().isEmpty() || !keys_ready || !game_id.match(id).hasMatch()) return;
    jobs.submit({0, "update", id.toLower(), name.isEmpty() ? id : name});
    dispatch();
}

void NandStore::startUpdate(const QString &id, const QString &name) {
    command.job = "import";
    updating = id;
    updating_name = name;
    const QString failed = "Could not update " + name;
    if (const QString blocked = importBlocked(); !blocked.isEmpty()) return finish(blocked + ".", false);
    readKeys();
    if (!keys_ready)
        return finish(failed + ". " + (keys_status.isEmpty() ? QString("Choose otp.bin first") : keys_status), false);
    run("import", tool, {"nus", "update", id, "--otp", keys, "--nand", root, "--json"}, {}, failed, {}, {},
        "Starting the download");
}

void NandStore::buildInstalled(const QByteArray &report) {
    const auto installed = QJsonDocument::fromJson(report).object();
    const QString installedId = installed["id"].toString(), id = installed["game"].toString();
    const QString how = installed["action"].toString();
    static const QRegularExpression titleId(R"(^0005000[0ce][0-9a-f]{8}\z)");
    const bool update = installedId.startsWith("0005000e");
    const bool game = installedId.startsWith("00050000");
    if (installed["version"].toInt() != 1 || !titleId.match(installedId).hasMatch() ||
        installed["name"].toString().isEmpty() || (game && id != installedId) ||
        (installed.contains("game") && (!(game || update) || id != "00050000" + installedId.right(8))) ||
        (how != "installed" && how != "replaced" && how != "unchanged"))
        return finish("Could not read the installation result. Open Logs for details.", false);
    QString name = nameOf ? nameOf(installedId) : QString();
    if (name.isEmpty()) name = installed["name"].toString();
    const QString title = update ? "the update for " + name : name;
    const QString outcome =
        how == "unchanged" ? (update ? "The update for " : "") + name + " was already installed, so nothing was copied."
        : how == "replaced" ? "Replaced " + title + " with this version."
                            : "Added " + title + ".";
    if (id.isEmpty())
        return finish(outcome + (update ? " It applies when you add the game." : " It has no program to compile."),
                      true);
    jobs.active.id = id;
    jobs.active.name = name;
    // Show the installed game and its progress while the first build runs.
    if (onTitlesBuilt) onTitlesBuilt();
    // An import only learns its title ID once the installer has published it.
    // Join a Play request made during that copy instead of building twice.
    for (const auto &queued : std::as_const(jobs.waiting)) {
        if (queued.id != id || queued.kind == "update") continue;
        if (queued.key == jobs.launch) jobs.launch = jobs.active.key;
        if (queued.key == jobs.guest) jobs.guest = jobs.active.key;
        jobs.remove(queued.key);
        break;
    }
    buildGame("import", id, name, false, [this, name, how, outcome] {
        finish((how == "installed" ? QString() : outcome + " ") + name + " is ready to play.", true);
    });
}

void NandStore::rebuildTitle(const QString &id, const QString &name) {
    jobs.submit({0, "rebuild", id.toLower(), name.isEmpty() ? id : name});
    dispatch();
}

void NandStore::startRebuild(const QString &id, const QString &name) {
    if (const QString blocked = importBlocked(); !blocked.isEmpty()) return finish(blocked + ".", false);
    if (!game_id.match(id).hasMatch()) return finish("Invalid game ID", false);
    if (titleDirectory(id).isEmpty()) return finish("Could not find " + id + " in the console storage", false);
    readBundles();
    if (for_running && !missingCore().isEmpty())
        return finish("Could not start " + name +
                          ". Cafe's system files changed while a title runs. Stop it, then press Play.",
                      false);
    buildGame("rebuild", id, name, false, [this, name] { finish("Compiled " + name + ".", true); });
}

void NandStore::buildTitleBundle(const QString &job, const QString &id, const QString &name,
                                 std::function<void()> then) {
    building = id;
    building_name = name;
    command.subject = true;
    const QString failed = job == "import"
                               ? (updating.isEmpty() ? "Added " : "Updated ") + name + ", but could not compile it"
                               : "Could not compile " + name;
    if (tool.isEmpty()) return finish(failed + ". " + no_recompiler() + ".", false);
    QStringList arguments{"title", "build", id, "--nand", root, "--out", output_directory()};
    // After the system files this is already the second part.
    if (command.part == 0 && shadersFor(id)) {
        command.part = 1;
        command.parts = 2;
    }
    // The generated build needs the compiler of the dev shell.
    if (!shell.isEmpty()) arguments.prepend(tool);
    run(
        job, shell.isEmpty() ? tool : shell, arguments, {}, failed,
        [this, job, id, then = std::move(then)] { prepareShaders(job, id, then); },
        {"HOST=" + (package_root().isEmpty() ? QCoreApplication::applicationDirPath() : package_root() + "/bin")},
        "Compiling " + name);
    if (process) tryLaunchReady();
}

std::optional<QProcessEnvironment> NandStore::shadersFor(const QString &id) const {
    // A running title saves its shaders itself, and either could lose what the other saved.
    if (!shaderEnvironment || (isRunning && isRunning(id))) return {};
    return shaderEnvironment(id);
}

void NandStore::prepareShaders(const QString &job, const QString &id, std::function<void()> then) {
    const auto environment = shadersFor(id);
    if (!environment) return then();
    command.preparing = true;
    command.part = command.parts;
    run(job, program, {"--prepare-shaders", output_directory() + "/bundles/" + id}, {},
        "The shaders were not prepared, so " + building_name + " compiles them as it runs", std::move(then),
        {"RECOMP_NAND=" + root}, "Preparing shaders", *environment);
}
