#include "titles.h"
#include "nandstore.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QXmlStreamReader>
#include <algorithm>

namespace {

// Uncompressed and run-length encoded true-colour TGA, as the console's iconTex.tga is.
QImage decode_tga(const QByteArray &file) {
    if (file.size() < 18) return {};
    const auto *bytes = reinterpret_cast<const uchar *>(file.constData());
    const int id_length = bytes[0], type = bytes[2], width = bytes[12] | bytes[13] << 8,
              height = bytes[14] | bytes[15] << 8, depth = bytes[16];
    const bool top_down = bytes[17] & 0x20;
    if (bytes[1] != 0 || (type != 2 && type != 10) || (depth != 24 && depth != 32) || !width || !height || width > 1024 || height > 1024) return {};
    const int pixel = depth / 8;
    QImage image(width, height, QImage::Format_ARGB32);
    qsizetype position = 18 + id_length;
    const qsizetype total = qsizetype(width) * height;
    std::vector<uchar> pixels(total * 4);
    auto put = [&](qsizetype index, const uchar *source) {
        uchar *out = &pixels[index * 4];
        out[0] = source[0];
        out[1] = source[1];
        out[2] = source[2];
        out[3] = pixel == 4 ? source[3] : 255;
    };
    for (qsizetype index = 0; index < total;) {
        if (type == 2) {
            if (position + pixel > file.size()) return {};
            put(index++, bytes + position);
            position += pixel;
            continue;
        }
        if (position >= file.size()) return {};
        const int header = bytes[position++], count = (header & 0x7f) + 1;
        const bool run = header & 0x80;
        for (int i = 0; i < count && index < total; ++i) {
            if (position + pixel > file.size()) return {};
            put(index++, bytes + position);
            if (!run) position += pixel;
        }
        if (run) position += pixel;
    }
    for (int y = 0; y < height; ++y)
        std::copy_n(&pixels[qsizetype(top_down ? y : height - 1 - y) * width * 4], width * 4, image.scanLine(y));
    return image;
}

const CafeUiHost *host;

QString text_of(QXmlStreamReader &xml) { return xml.readElementText().simplified(); }

unsigned read_app_version(const QString &appXml) {
    QFile file(appXml);
    if (!file.open(QIODevice::ReadOnly)) return 0;
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement() && xml.name() == u"title_version") {
            bool ok = false;
            unsigned version = text_of(xml).toUInt(&ok, 16);
            return ok ? version : 0;
        }
    }
    return 0;
}

QString title_detail(uint64_t id, const QString &code, bool standalone) {
    QStringList parts;
    if (!code.isEmpty()) parts << code;
    if (!standalone && (id >> 32) == 0x00050000) {
        const QString low = QStringLiteral("%1").arg(uint32_t(id), 8, 16, QLatin1Char('0'));
        const QString usr = NandStore::location() + "/mlc/usr/title/";
        if (QFileInfo(usr + "0005000e/" + low + "/code").isDir()) {
            unsigned version = read_app_version(usr + "0005000e/" + low + "/code/app.xml");
            parts << (version ? QStringLiteral("Update v%1").arg(version) : QStringLiteral("Update"));
        }
        if (QFileInfo(usr + "0005000c/" + low + "/content").isDir()) parts << QStringLiteral("DLC");
    }
    return parts.join(QStringLiteral(" · "));
}

} // namespace

std::vector<TitleLibrary::Entry> &TitleLibrary::entries() {
    static std::vector<Entry> list;
    return list;
}

std::vector<TitleLibrary *> &TitleLibrary::instances() {
    static std::vector<TitleLibrary *> list;
    return list;
}

// The console software starts a title from the NAND, so one compiled for another NAND, or since removed from
// this one, cannot start. Standalone programs need none.
static bool startable(const CafeUiTitle &title) {
    return (title.name && *title.name) || (title.meta && *title.meta) || TitleLibrary::installed(title.id);
}

bool TitleLibrary::installed(uint64_t title) {
    const QString id = QStringLiteral("%1").arg(title, 16, 16, QLatin1Char('0')), folder = "/title/" + id.left(8) + "/" + id.mid(8);
    const QString mlc = NandStore::location() + "/mlc";
    return QFileInfo(mlc + "/usr" + folder).isDir() || QFileInfo(mlc + "/sys" + folder).isDir();
}

TitleLibrary::Entry TitleLibrary::read(uint64_t id, const QString &meta) {
    Entry entry{id, {}, {}, {}, meta};
    QFile file(meta + "/meta.xml");
    if (!meta.isEmpty() && file.open(QIODevice::ReadOnly)) {
        QXmlStreamReader xml(&file);
        while (!xml.atEnd()) {
            xml.readNext();
            if (!xml.isStartElement()) continue;
            if (xml.name() == u"longname_en") entry.name = text_of(xml);
            else if (xml.name() == u"shortname_en" && entry.name.isEmpty()) entry.name = text_of(xml);
            else if (xml.name() == u"product_code") entry.code = text_of(xml);
        }
    }
    return entry;
}

void TitleLibrary::setHost(const CafeUiHost *value) { host = value; }

void TitleLibrary::reload() {
    if (!host || !host->rescan) return;
    const CafeUiTitle *titles = nullptr;
    uint32_t count = 0;
    host->rescan(host->user, &titles, &count);
    std::vector<Entry> list;
    for (uint32_t i = 0; i < count; ++i)
        if (startable(titles[i])) list.push_back(offered(titles[i]));

    // Bundles that cannot be used, by their directory: a game's title ID or setup.sh's name.
    QStringList outdated;
    const CafeUiBundle *bundles = nullptr;
    count = 0;
    if (host->bundles) host->bundles(host->user, &bundles, &count);
    for (uint32_t i = 0; i < count; ++i)
        if (*bundles[i].problem) outdated << QFileInfo(QString::fromUtf8(bundles[i].path)).dir().dirName();
    const auto add = [&](const QString &id, const QString &directory, State state) {
        const uint64_t title = id.toULongLong(nullptr, 16);
        if (std::ranges::any_of(list, [title](const Entry &entry) { return entry.id == title; })) return;
        Entry entry = offered({title, (directory + "/meta").toUtf8().constData(), ""});
        entry.state = state;
        list.push_back(std::move(entry));
    };
    const QString mlc = NandStore::location() + "/mlc";
    const QDir games(mlc + "/usr/title/00050000");
    for (const QString &low : games.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        // An unfinished copy has no title ID for a name.
        if (low.size() != 8 || QDir(games.filePath(low + "/code")).entryList({"*.rpx"}, QDir::Files).isEmpty()) continue;
        const QString id = "00050000" + low;
        add(id, games.filePath(low), outdated.contains(id) ? State::Outdated : State::NotCompiled);
    }
    // HOME Menu is not started from the library.
    for (const auto &title : NandStore::systemTitles())
        if (outdated.contains(title.name) && title.name != "hbm")
            add(title.id, mlc + "/sys/title/" + title.id.left(8) + "/" + title.id.mid(8), State::Outdated);
    replace(std::move(list));
}

TitleLibrary::Entry TitleLibrary::offered(const CafeUiTitle &title) {
    Entry entry = read(title.id, QString::fromUtf8(title.meta));
    entry.standalone = title.name && *title.name;
    // The image cache goes by URL, so a replaced icon needs a new one.
    if (!entry.meta.isEmpty())
        entry.icon = QStringLiteral("image://title/%1/%2")
                         .arg(entry.id, 16, 16, QLatin1Char('0'))
                         .arg(QFileInfo(entry.meta + "/iconTex.tga").metadataChangeTime().toMSecsSinceEpoch());
    entry.detail = title_detail(entry.id, entry.code, entry.standalone);
    if (entry.name.isEmpty()) entry.name = QString::fromUtf8(title.name);
    if (entry.name.isEmpty()) entry.name = QStringLiteral("%1").arg(entry.id, 16, 16, QLatin1Char('0'));
    return entry;
}

void TitleLibrary::setTitles(const CafeUiTitle *titles, uint32_t count) {
    std::vector<Entry> list;
    for (uint32_t i = 0; i < count; ++i)
        if (startable(titles[i])) list.push_back(offered(titles[i]));
    replace(std::move(list));
}

void TitleLibrary::replace(std::vector<Entry> list) {
    std::ranges::sort(list, [](const Entry &a, const Entry &b) {
        const int order = a.name.localeAwareCompare(b.name);
        return order ? order < 0 : a.id < b.id;
    });
    // Reading again happens often, and a reset would move the page.
    if (list == entries()) return;
    for (TitleLibrary *model : instances()) model->beginResetModel();
    entries() = std::move(list);
    for (TitleLibrary *model : instances()) {
        model->rebuildFiltered();
        model->endResetModel();
        emit model->totalCountChanged();
    }
}

int TitleLibrary::outdatedGames() const {
    return int(std::ranges::count_if(entries(), [](const Entry &entry) { return entry.state == State::Outdated && entry.id >> 32 == 0x00050000; }));
}

bool TitleLibrary::ready(uint64_t id) {
    return std::ranges::any_of(entries(), [id](const Entry &entry) { return entry.id == id && entry.state == State::Ready; });
}

bool TitleLibrary::contains(uint64_t id) {
    return std::ranges::any_of(entries(), [id](const Entry &entry) { return entry.id == id; });
}

QString TitleLibrary::name(uint64_t id) {
    for (const Entry &entry : entries())
        if (entry.id == id) return entry.name;
    const QString high = QStringLiteral("%1").arg(uint32_t(id >> 32), 8, 16, QLatin1Char('0')),
                  low = QStringLiteral("%1").arg(uint32_t(id), 8, 16, QLatin1Char('0'));
    for (const char *titles : {"sys", "usr"}) {
        const QString meta = NandStore::location() + "/mlc/" + titles + "/title/" + high + "/" + low + "/meta";
        if (QFileInfo(meta).isDir()) return read(id, meta).name;
    }
    return {};
}

QImage TitleLibrary::icon(uint64_t id) {
    for (const Entry &entry : entries()) {
        if (entry.id != id || entry.meta.isEmpty()) continue;
        QFile file(entry.meta + "/iconTex.tga");
        return file.open(QIODevice::ReadOnly) ? decode_tga(file.readAll()) : QImage();
    }
    return {};
}

TitleLibrary::TitleLibrary(QObject *parent) : QAbstractListModel(parent) {
    instances().push_back(this);
    rebuildFiltered();
}

TitleLibrary::~TitleLibrary() {
    auto &list = instances();
    list.erase(std::remove(list.begin(), list.end(), this), list.end());
}

void TitleLibrary::setFilter(const QString &value) {
    if (value == query) return;
    beginResetModel();
    query = value;
    rebuildFiltered();
    endResetModel();
    emit filterChanged();
}

void TitleLibrary::rebuildFiltered() {
    visible.clear();
    const QString needle = query.trimmed();
    const auto &list = entries();
    visible.reserve(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        if (needle.isEmpty()) {
            visible.push_back(i);
            continue;
        }
        const Entry &entry = list[i];
        const QString id = QStringLiteral("%1").arg(entry.id, 16, 16, QLatin1Char('0'));
        if (entry.name.contains(needle, Qt::CaseInsensitive)
            || entry.code.contains(needle, Qt::CaseInsensitive)
            || id.contains(needle, Qt::CaseInsensitive))
            visible.push_back(i);
    }
}

int TitleLibrary::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(visible.size());
}

QVariant TitleLibrary::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= rowCount()) return {};
    return value(entries()[visible[index.row()]], role);
}

QVariantMap TitleLibrary::find(const QString &titleId) const {
    QVariantMap result;
    const uint64_t id = titleId.toULongLong(nullptr, 16);
    for (const Entry &entry : entries()) {
        if (entry.id != id) continue;
        const auto roles = roleNames();
        for (auto role = roles.begin(); role != roles.end(); ++role)
            result[QString::fromLatin1(role.value())] = value(entry, role.key());
    }
    return result;
}

QVariant TitleLibrary::value(const Entry &entry, int role) {
    const QString id = QStringLiteral("%1").arg(entry.id, 16, 16, QLatin1Char('0'));
    switch (role) {
    case NameRole: return entry.name;
    case CodeRole: return entry.code;
    case IdRole: return id;
    case IconRole: return entry.icon;
    case StandaloneRole: return entry.standalone;
    case DetailRole: return entry.detail;
    case StateRole: return int(entry.state);
    }
    return {};
}

QHash<int, QByteArray> TitleLibrary::roleNames() const {
    return {{NameRole, "name"}, {CodeRole, "code"}, {IdRole, "titleId"}, {IconRole, "icon"},
            {StandaloneRole, "standalone"}, {DetailRole, "detail"}, {StateRole, "state"}};
}

QImage TitleIcons::requestImage(const QString &id, QSize *size, const QSize &) {
    const QImage image = TitleLibrary::icon(id.section('/', 0, 0).toULongLong(nullptr, 16));
    if (size) *size = image.size();
    return image;
}
