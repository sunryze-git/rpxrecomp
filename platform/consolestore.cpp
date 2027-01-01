#include "consolestore.h"
#include "../runtime/platform.h"
#include "../runtime/ucdb.h"
#include "fileio.h"
#include "nandstore.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace {

struct Choice {
    int code;
    const char *name;
};

// What System Settings offers on a North American console, the one the runtime presents (hle_mcp.cpp).
// Its title (00050010-10047100) carries English, French, Spanish and Portuguese.
const Choice kLanguages[] = {{1, "English"}, {2, "French"}, {5, "Spanish"}, {9, "Portuguese"}};
const Choice kCountries[] = {
    {8, "Anguilla"},
    {9, "Antigua and Barbuda"},
    {10, "Argentina"},
    {11, "Aruba"},
    {12, "Bahamas"},
    {13, "Barbados"},
    {14, "Belize"},
    {15, "Bolivia"},
    {16, "Brazil"},
    {17, "British Virgin Islands"},
    {18, "Canada"},
    {19, "Cayman Islands"},
    {20, "Chile"},
    {21, "Colombia"},
    {22, "Costa Rica"},
    {23, "Dominica"},
    {24, "Dominican Republic"},
    {25, "Ecuador"},
    {26, "El Salvador"},
    {27, "French Guiana"},
    {28, "Grenada"},
    {29, "Guadeloupe"},
    {30, "Guatemala"},
    {31, "Guyana"},
    {32, "Haiti"},
    {33, "Honduras"},
    {34, "Jamaica"},
    {35, "Martinique"},
    {36, "Mexico"},
    {37, "Montserrat"},
    {38, "Netherlands Antilles"},
    {39, "Nicaragua"},
    {40, "Panama"},
    {41, "Paraguay"},
    {42, "Peru"},
    {43, "St. Kitts and Nevis"},
    {44, "St. Lucia"},
    {45, "St. Vincent and the Grenadines"},
    {46, "Suriname"},
    {47, "Trinidad and Tobago"},
    {48, "Turks and Caicos Islands"},
    {49, "United States"},
    {50, "Uruguay"},
    {51, "US Virgin Islands"},
    {52, "Venezuela"},
};

struct Item {
    const char *key, *name;
    UcType type;
    uint32_t width;
    bool flag; // shown as on or off
};

// The files of all of them are in proc/prefs. SCI reads cafe and parent, nsysccr reads DRCCfg.
const Item kItems[] = {
    {"language", "cafe.language", UcType::UnsignedInt, 4, false},
    {"country", "cafe.cntry_reg", UcType::UnsignedInt, 4, false},
    {"setupDone", "cafe.initial_launch", UcType::UnsignedByte, 1, true},
    {"parental", "parent.enable", UcType::UnsignedByte, 1, true},
    {"rumble", "DRCCfg.rumble", UcType::UnsignedInt, 4, true},
};

const Item *find_item(const QString &key) {
    for (const Item &item : kItems)
        if (key == item.key) return &item;
    return nullptr;
}

template<size_t N>
bool offered(const Choice (&choices)[N], int code) {
    for (const Choice &choice : choices)
        if (choice.code == code) return true;
    return false;
}

// The value to store for a setting, or -1 for one the page does not offer.
int64_t stored_value(const QString &key, int value) {
    if (key == "language") return offered(kLanguages, value) ? value : -1;
    if (key == "country") return offered(kCountries, value) ? value : -1;
    // 0 runs initial setup at the Menu's next boot, as rpxrecomp nand init leaves it; 2 is set up.
    if (key == "setupDone") return value == 0 ? 0 : value == 1 ? 2 : -1;
    // Turning parental controls on needs a PIN, which System Settings asks for.
    if (key == "parental") return value == 0 ? 0 : -1;
    if (key == "rumble") return value == 0 || value == 1 ? value : -1;
    return -1;
}

uint32_t read_number(UcDb &db, const Item &item) {
    uint32_t value = 0;
    for (uint8_t byte : db.read(item.name, item.width)) value = value << 8 | byte;
    return value;
}

} // namespace

ConsoleStore::ConsoleStore(QObject *parent)
    : QObject(parent), root(NandStore::location()), db(std::make_unique<UcDb>((root + "/slc").toStdString())) {}

ConsoleStore::~ConsoleStore() = default;

bool ConsoleStore::exists() const { return QFileInfo::exists(root + "/nand.json"); }

QVariantMap ConsoleStore::values() const {
    QVariantMap map;
    for (const Item &item : kItems) {
        const uint32_t value = read_number(*db, item);
        map.insert(item.key, item.flag ? QVariant(value != 0) : QVariant(int(value)));
    }
    return map;
}

QStringList ConsoleStore::languageNames() {
    QStringList names;
    for (const Choice &choice : kLanguages) names << choice.name;
    return names;
}

QVariantList ConsoleStore::languageCodes() {
    QVariantList codes;
    for (const Choice &choice : kLanguages) codes << choice.code;
    return codes;
}

QStringList ConsoleStore::countryNames() {
    QStringList names;
    for (const Choice &choice : kCountries) names << choice.name;
    return names;
}

QVariantList ConsoleStore::countryCodes() {
    QVariantList codes;
    for (const Choice &choice : kCountries) codes << choice.code;
    return codes;
}

QString ConsoleStore::backupsPath() const { return QFileInfo(root).absolutePath() + "/backups/console"; }

void ConsoleStore::refresh() {
    refusal.clear();
    emit changed();
}

bool ConsoleStore::refuse(const QString &reason) {
    refusal = reason;
    emit changed();
    return false;
}

bool ConsoleStore::set(const QString &key, int value) {
    const Item *item = find_item(key);
    const int64_t number = stored_value(key, value);
    if (!item || number < 0) return refuse("That value is not one the console offers");
    if (!exists()) return refuse("Create the console storage first");
    const QString file_key = QString(item->name).section('.', 0, 0);
    const QString path = root + "/slc/proc/prefs/" + file_key + ".xml";

    // A running title holds this lock and reads the files whenever it likes.
    QFile lock(root + "/.lock");
    if (!lock.open(QIODevice::ReadWrite)) return refuse("The console storage cannot be locked: " + lock.errorString());
    if (const auto failed = platform::lock_file(lock.handle()))
        return refuse(failed == std::errc::operation_would_block
                          ? "Stop the running game to change console settings"
                          : "The console storage cannot be locked: " + QString::fromStdString(failed.message()));

    QFile file(path);
    if (file.exists()) {
        UcXml document;
        std::string error;
        if (!file.open(QIODevice::ReadOnly) || !UcXml::parse(file.readAll().toStdString(), document, error) ||
            document.root.name != file_key.toStdString())
            return refuse(file_key + ".xml is not in the console's format, so it is left alone");
        file.close();
    }
    if (db->contains(item->name) && read_number(*db, *item) == uint32_t(number)) {
        refusal.clear();
        emit changed();
        return true;
    }
    if (file.exists()) {
        const QString backup = backupsPath() + "/" + file_key + " " + fileio::stamp() + ".xml";
        // A backup from the same second already holds the file as it was before.
        if (!QFileInfo::exists(backup) && (!QDir().mkpath(backupsPath()) || !QFile::copy(path, backup)))
            return refuse("Could not back up " + file_key + ".xml to " + backupsPath());
    }
    uint8_t bytes[4];
    for (uint32_t i = 0; i < item->width; i++) bytes[i] = uint8_t(number >> (8 * (item->width - 1 - i)));
    if (!db->write(item->name, item->type, item->width, bytes)) {
        // UcDb keeps an unsaved change in memory; read the files afresh instead.
        db = std::make_unique<UcDb>((root + "/slc").toStdString());
        return refuse("Could not write " + path);
    }
    refusal.clear();
    emit changed();
    return true;
}
