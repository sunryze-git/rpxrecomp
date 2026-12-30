// Console inventory and title metadata. A game can be installed before its first build.
#pragma once
#include <QString>
#include <cstdint>
#include <vector>

namespace catalog {
struct Game {
    QString id, directory;
};
struct Metadata {
    QString name, code;
};
struct Extras {
    bool update;
    unsigned version;
    bool dlc;
};

// The 16 hex digits that name a title in paths and settings.
inline QString titleId(uint64_t id) { return QStringLiteral("%1").arg(id, 16, 16, QLatin1Char('0')); }
std::vector<Game> games(const QString &nand);
// Look in system storage first. A title folder can exist without the requested subdirectory.
QString directory(const QString &nand, const QString &id, const QString &suffix = {});
Metadata metadata(const QString &meta);
// title_version in a code/app.xml, or 0.
unsigned read_app_version(const QString &appXml);
Extras extras(const QString &nand, uint64_t game);
} // namespace catalog
