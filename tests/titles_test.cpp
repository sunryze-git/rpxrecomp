#include "titles.h"
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <cassert>

namespace {
void write(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly) && file.write(data) == data.size());
}
} // namespace

int main() {
    QTemporaryDir scratch;
    assert(scratch.isValid());
    qputenv("RECOMP_NAND", (scratch.path() + "/nand").toUtf8());

    const QString metaA = scratch.path() + "/meta-a";
    const QString metaB = scratch.path() + "/meta-b";
    write(metaA + "/meta.xml", "<menu><longname_en>Starlight Drift</longname_en><product_code>WUP-P-STLD</product_code></menu>");
    write(metaB + "/meta.xml", "<menu><longname_en>Cobalt Harbor</longname_en><product_code>WUP-P-CBHB</product_code></menu>");

    const QByteArray metaABytes = metaA.toUtf8();
    const QByteArray metaBBytes = metaB.toUtf8();
    const CafeUiTitle initial[] = {
        {0x0005000010101d00ULL, metaABytes.constData(), ""},
        {0x0005000010102e00ULL, metaBBytes.constData(), ""},
    };
    TitleLibrary::setTitles(initial, 2);

    TitleLibrary model;
    assert(model.totalCount() == 2 && model.rowCount() == 2);
    // Alphabetical sort: Cobalt Harbor first, Starlight Drift second.
    assert(model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Cobalt Harbor");
    assert(model.data(model.index(1, 0), TitleLibrary::NameRole).toString() == "Starlight Drift");

    int resets = 0, filterChanges = 0, totalChanges = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, [&] { ++resets; });
    QObject::connect(&model, &TitleLibrary::filterChanged, [&] { ++filterChanges; });
    QObject::connect(&model, &TitleLibrary::totalCountChanged, [&] { ++totalChanges; });

    // Filter by name (case-insensitive).
    model.setFilter("drift");
    assert(model.rowCount() == 1 && model.totalCount() == 2 && resets == 1 && filterChanges == 1);
    assert(model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Starlight Drift");

    // Filter by product code.
    model.setFilter("cbhb");
    assert(model.rowCount() == 1 && model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Cobalt Harbor");

    // Filter by hex title ID.
    model.setFilter("10101D00");
    assert(model.rowCount() == 1 && model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Starlight Drift");

    // Non-matching filter leaves totalCount intact.
    model.setFilter("zzzz");
    assert(model.rowCount() == 0 && model.totalCount() == 2);

    // Clearing filter restores all entries.
    model.setFilter("  ");
    assert(model.rowCount() == 2 && model.totalCount() == 2);

    // Live setTitles() resets active models and updates totalCount.
    const CafeUiTitle updated[] = {
        {0x0005000010101d00ULL, metaABytes.constData(), ""},
        {0x0005000010102e00ULL, metaBBytes.constData(), ""},
        {0x0005000010103f00ULL, "", "Amber Peak"},
    };
    TitleLibrary::setTitles(updated, 3);
    assert(model.totalCount() == 3 && model.rowCount() == 3 && totalChanges == 1);
    assert(model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Amber Peak");

    // The first title Cafe builds counts at once, without a restart.
    static const CafeUiTitle *built = nullptr;
    static uint32_t builtCount = 0;
    CafeUiHost host{};
    host.rescan = [](void *, const CafeUiTitle **list, uint32_t *count) { *list = built, *count = builtCount; };
    TitleLibrary::setHost(&host);
    TitleLibrary::reload();
    assert(TitleLibrary::count() == 0 && model.totalCount() == 0);
    built = updated;
    builtCount = 1;
    TitleLibrary::reload();
    assert(TitleLibrary::count() == 1 && model.totalCount() == 1);
}
