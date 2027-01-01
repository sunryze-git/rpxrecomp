// The Console settings page's store: each setting written through it reads back, the file keeps the
// console's format, a backup comes first, and refused values or a held NAND leave the files alone.
#include "consolestore.h"
#include "platform.h"
#include "qt_write.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>

// Stands in for the C library's, to fail as a file system without locks does.
static bool g_no_locks;
extern "C" int flock(int fd, int operation) noexcept {
    if (!g_no_locks) return int(syscall(SYS_flock, fd, operation));
    errno = ENOLCK;
    return -1;
}

namespace {
QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Files in the layout the console writes: a space before each line break, and an item that was
// rewritten followed by an empty line instead.
const QByteArray kCafe = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n"
                         "<cafe type=\"complex\" access=\"777\"> \n"
                         "  <version type=\"unsignedShort\" length=\"2\" access=\"777\">5</version> \n"
                         "  <language type=\"unsignedInt\" length=\"4\" access=\"777\">1</language> \n"
                         "  <cntry_reg type=\"unsignedInt\" length=\"4\" access=\"777\">49</cntry_reg> \n"
                         "  <initial_launch type=\"unsignedByte\" length=\"1\" access=\"777\">2</initial_launch>\n"
                         "\n"
                         "</cafe>\n";
const QByteArray kParent = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n"
                           "<parent type=\"complex\" access=\"777\"> \n"
                           "  <version type=\"unsignedShort\" length=\"2\" access=\"777\">10</version> \n"
                           "  <enable type=\"unsignedByte\" length=\"1\" access=\"777\">1</enable> \n"
                           "  <pin_code type=\"string\" length=\"5\" access=\"777\" /> \n"
                           "</parent>\n";
const QByteArray kDrc = "<?xml version=\"1.0\" encoding=\"utf-8\"?> \n"
                        "<DRCCfg type=\"complex\" access=\"7777\"> \n"
                        "  <rumble type=\"unsignedInt\" length=\"4\">1</rumble> \n"
                        "  <messageLED type=\"unsignedInt\" length=\"4\">1</messageLED> \n"
                        "</DRCCfg>\n";

QByteArray replaced(QByteArray text, const QByteArray &from, const QByteArray &to) {
    assert(text.count(from) == 1);
    return text.replace(from, to);
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir scratch;
    assert(scratch.isValid());
    const QString nand = scratch.path() + "/nand", prefs = nand + "/slc/proc/prefs";
    qputenv("RECOMP_NAND", nand.toUtf8());

    // Without a NAND nothing is written.
    {
        ConsoleStore store;
        assert(!store.exists() && !store.set("language", 2) && !store.problem().isEmpty());
        assert(!QFileInfo::exists(prefs + "/cafe.xml"));
    }

    write(nand + "/nand.json", "{}");
    write(prefs + "/cafe.xml", kCafe);
    write(prefs + "/parent.xml", kParent);
    write(prefs + "/DRCCfg.xml", kDrc);
    ConsoleStore store;
    assert(store.exists() && store.backupsPath() == scratch.path() + "/backups/console");
    QVariantMap values = store.values();
    assert(values["language"].toInt() == 1 && values["country"].toInt() == 49);
    assert(values["setupDone"].toBool() && values["parental"].toBool() && values["rumble"].toBool());
    assert(ConsoleStore::languageNames().size() == ConsoleStore::languageCodes().size());
    assert(ConsoleStore::countryNames().size() == ConsoleStore::countryCodes().size());

    // Values the page does not offer are refused before anything is touched.
    for (const auto &[key, value] : std::initializer_list<std::pair<const char *, int>>{{"language", 0},
                                                                                        {"language", 3},
                                                                                        {"language", -1},
                                                                                        {"country", 1},
                                                                                        {"country", 110},
                                                                                        {"country", 53},
                                                                                        {"setupDone", 2},
                                                                                        {"parental", 1},
                                                                                        {"rumble", 2},
                                                                                        {"missing", 0}}) {
        assert(!store.set(key, value) && !store.problem().isEmpty());
    }
    assert(read(prefs + "/cafe.xml") == kCafe && read(prefs + "/parent.xml") == kParent &&
           read(prefs + "/DRCCfg.xml") == kDrc);
    assert(!QFileInfo::exists(store.backupsPath()));

    // A rewritten item gets the line break the console gives it, the rest of the file stays as it was,
    // and the file as it was is backed up first.
    assert(store.set("language", 2) && store.problem().isEmpty());
    QByteArray cafe = replaced(kCafe, ">1</language> \n", ">2</language>\n\n");
    assert(read(prefs + "/cafe.xml") == cafe);
    const QStringList backups = QDir(store.backupsPath()).entryList({"cafe *.xml"}, QDir::Files);
    assert(backups.size() == 1 && read(store.backupsPath() + "/" + backups[0]) == kCafe);

    assert(store.set("country", 18));
    cafe = replaced(cafe, ">49</cntry_reg> \n", ">18</cntry_reg>\n\n");
    assert(read(prefs + "/cafe.xml") == cafe);
    assert(store.set("setupDone", 0));
    cafe = replaced(cafe, ">2</initial_launch>", ">0</initial_launch>");
    assert(read(prefs + "/cafe.xml") == cafe);
    assert(store.set("setupDone", 1));
    cafe = replaced(cafe, ">0</initial_launch>", ">2</initial_launch>");
    assert(read(prefs + "/cafe.xml") == cafe);

    assert(store.set("parental", 0));
    assert(read(prefs + "/parent.xml") == replaced(kParent, ">1</enable> \n", ">0</enable>\n\n"));
    assert(store.set("rumble", 0));
    assert(read(prefs + "/DRCCfg.xml") == replaced(kDrc, ">1</rumble> \n", ">0</rumble>\n\n"));

    // Another store, as after a restart, reads every change back.
    values = ConsoleStore().values();
    assert(values["language"].toInt() == 2 && values["country"].toInt() == 18 && values["setupDone"].toBool());
    assert(!values["parental"].toBool() && !values["rumble"].toBool());

    // Writing the value a file already holds changes nothing.
    const QStringList before = QDir(store.backupsPath()).entryList(QDir::Files);
    assert(store.set("language", 2) && read(prefs + "/cafe.xml") == cafe);
    assert(QDir(store.backupsPath()).entryList(QDir::Files) == before);

    // A running title holds the NAND's lock.
    {
        QFile lock(nand + "/.lock");
        assert(lock.open(QIODevice::ReadWrite) && !platform::lock_file(lock.handle()));
        assert(!store.set("language", 5) && store.problem().contains("running game"));
        assert(read(prefs + "/cafe.xml") == cafe);
    }
    g_no_locks = true;
    assert(!store.set("language", 5) && store.problem().endsWith(strerror(ENOLCK)));
    g_no_locks = false;
    assert(read(prefs + "/cafe.xml") == cafe);
    assert(store.set("language", 5));
    cafe = replaced(cafe, ">2</language>", ">5</language>");
    assert(read(prefs + "/cafe.xml") == cafe);

    // A file the runtime cannot parse is left alone rather than replaced.
    write(prefs + "/parent.xml", "<parent><enable>1</enable>");
    assert(!store.set("parental", 0) && read(prefs + "/parent.xml") == "<parent><enable>1</enable>");

    // A missing file is created as the runtime creates it, with the console's defaults beside the item.
    QFile::remove(prefs + "/DRCCfg.xml");
    assert(ConsoleStore().values()["rumble"].toBool());
    assert(store.set("rumble", 0) && !ConsoleStore().values()["rumble"].toBool());
    const QByteArray drc = read(prefs + "/DRCCfg.xml");
    assert(drc.startsWith("<?xml version=\"1.0\" encoding=\"utf-8\"?> \n<DRCCfg type=\"complex\" access=\"777\"> \n"));
    assert(drc.contains("<rumble type=\"unsignedInt\" length=\"4\" access=\"777\">0</rumble>"));
}
