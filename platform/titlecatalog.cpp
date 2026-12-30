#include "titlecatalog.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QXmlStreamReader>

namespace catalog {
namespace {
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
} // namespace

std::vector<Game> games(const QString &nand) {
    static const QRegularExpression lowId(R"(^[0-9a-f]{8}\z)");
    const QDir games(nand + "/mlc/usr/title/00050000");
    std::vector<Game> list;
    for (const QString &low : games.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!lowId.match(low).hasMatch() ||
            QDir(games.filePath(low + "/code")).entryList({"*.rpx"}, QDir::Files).isEmpty())
            continue;
        list.push_back({"00050000" + low, games.filePath(low)});
    }
    return list;
}

QString directory(const QString &nand, const QString &id, const QString &suffix) {
    const QString folder = "/title/" + id.left(8) + "/" + id.mid(8) + suffix;
    for (const char *area : {"sys", "usr"}) {
        const QString path = nand + "/mlc/" + area + folder;
        if (QFileInfo(path).isDir()) return path;
    }
    return {};
}

Metadata metadata(const QString &meta) {
    Metadata entry;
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

Extras extras(const QString &nand, uint64_t game) {
    const QString low = QStringLiteral("%1").arg(uint32_t(game), 8, 16, QLatin1Char('0'));
    const QString usr = nand + "/mlc/usr/title/";
    const QString update = usr + "0005000e/" + low + "/code";
    const bool present = QFileInfo(update).isDir();
    return {present, present ? read_app_version(update + "/app.xml") : 0,
            QFileInfo(usr + "0005000c/" + low + "/content").isDir()};
}
} // namespace catalog
