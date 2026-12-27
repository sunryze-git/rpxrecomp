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

std::vector<Game> games(const QString &nand);
bool installed(const QString &nand, uint64_t title);
Metadata metadata(const QString &meta);
Extras extras(const QString &nand, uint64_t game);
} // namespace catalog
