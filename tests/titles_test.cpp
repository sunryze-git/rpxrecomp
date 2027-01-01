#include "qt_write.h"
#include "titles.h"
#include <QDir>
#include <QTemporaryDir>
#include <cassert>

int main() {
    QTemporaryDir scratch;
    assert(scratch.isValid());
    qputenv("RECOMP_NAND", (scratch.path() + "/nand").toUtf8());

    const QString metaA = scratch.path() + "/meta-a";
    const QString metaB = scratch.path() + "/meta-b";
    write(metaA + "/meta.xml",
          "<menu><longname_en>Starlight Drift</longname_en><product_code>WUP-P-STLD</product_code></menu>");
    write(metaB + "/meta.xml",
          "<menu><longname_en>Cobalt Harbor</longname_en><product_code>WUP-P-CBHB</product_code></menu>");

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
    assert(model.rowCount() == 1 &&
           model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Cobalt Harbor");

    // Filter by hex title ID.
    model.setFilter("10101D00");
    assert(model.rowCount() == 1 &&
           model.data(model.index(0, 0), TitleLibrary::NameRole).toString() == "Starlight Drift");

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

    // Reading again merges what the host can start with the installed games it cannot start yet.
    const QString nand = scratch.path() + "/nand", games = nand + "/mlc/usr/title/00050000/";
    for (const char *low : {"10101d00", "20202020", "30303030"}) write(games + low + "/code/game.rpx", "rpx");
    write(games + "20202020/meta/meta.xml", "<menu><longname_en>Dune Relay</longname_en></menu>");
    write(games + ".rpxrecomp-1-0.partial/code/game.rpx", "rpx");
    write(games + "40404040/content/data.bin", "no program");
    // A title outside the library can have a system folder but only user metadata.
    constexpr uint64_t unlisted = 0x00050010abcdef01;
    const QString system = nand + "/mlc/sys/title/00050010/abcdef01";
    assert(!TitleLibrary::installed(unlisted) && TitleLibrary::name(unlisted).isEmpty());
    assert(QDir().mkpath(system) && TitleLibrary::installed(unlisted));
    write(nand + "/mlc/usr/title/00050010/abcdef01/meta/meta.xml", "<menu><shortname_en>User</shortname_en></menu>");
    assert(TitleLibrary::name(unlisted) == "User");
    write(system + "/meta/meta.xml", "<menu><shortname_en>System</shortname_en></menu>");
    assert(TitleLibrary::name(unlisted) == "System");
    // One is compiled but not in this NAND.
    static const CafeUiTitle running[] = {{0x0005000010101d00ULL, metaABytes.constData(), ""},
                                          {0x0005000050505050ULL, "", ""}};
    static const CafeUiBundle found[] = {
        {CAFE_UI_BUNDLE_TITLE, 0, "/bundles/0005000030303030/game.so", "built for ABI 1"}};
    CafeTitleSource host{};
    host.rescan = [](void *, const CafeUiTitle **titles, uint32_t *count) { *titles = running, *count = 2; };
    host.bundles = [](void *, const CafeUiBundle **list, uint32_t *count) { *list = found, *count = 1; };
    TitleLibrary::setHost(&host);
    assert(!model.outdatedGames());
    TitleLibrary::reload();
    assert(model.totalCount() == 3 && model.outdatedGames() == 1);
    const auto state = [&](const QString &name) {
        for (int row = 0; row < model.rowCount(); ++row)
            if (model.data(model.index(row, 0), TitleLibrary::NameRole).toString() == name)
                return model.data(model.index(row, 0), TitleLibrary::StateRole).toInt();
        return -1;
    };
    assert(state("Starlight Drift") == int(TitleLibrary::State::Ready));
    assert(state("Dune Relay") == int(TitleLibrary::State::NotCompiled));
    assert(state("0005000030303030") == int(TitleLibrary::State::Outdated));
    assert(TitleLibrary::ready(0x0005000010101d00ULL) && !TitleLibrary::ready(0x0005000020202020ULL));
    // The same titles leave the page where it is.
    resets = 0;
    TitleLibrary::reload();
    assert(!resets);
    // Adding it to the NAND offers the build there is.
    write(games + "50505050/code/game.rpx", "rpx");
    TitleLibrary::reload();
    assert(TitleLibrary::ready(0x0005000050505050ULL));
    // A program of its own can start without being in the NAND.
    static const CafeUiTitle alone[] = {{0x0005000010101d00ULL, metaABytes.constData(), ""}, {UINT64_MAX, "", "demo"}};
    host.rescan = [](void *, const CafeUiTitle **titles, uint32_t *count) { *titles = alone, *count = 2; };
    TitleLibrary::reload();
    assert(TitleLibrary::ready(UINT64_MAX) && TitleLibrary::standalone(UINT64_MAX));
    assert(!TitleLibrary::standalone(0x0005000010101d00ULL) && !TitleLibrary::standalone(0x0005000050505050ULL));
    // Without the NAND nothing is left to start, so the library shows the setup guide.
    assert(QDir(nand).removeRecursively());
    static const CafeUiTitle compiled[] = {{0x0005000010101d00ULL, "", ""}, {0x0005000050505050ULL, "", ""}};
    host.rescan = [](void *, const CafeUiTitle **titles, uint32_t *count) { *titles = compiled, *count = 2; };
    TitleLibrary::reload();
    assert(!model.totalCount());
    TitleLibrary::setTitles(compiled, 2);
    assert(!model.totalCount());

    TitleLibrary::setTitles(initial, 2);
    // A replaced icon gets a new URL, so the image cache does not answer for it. One that is missing or cut short
    // gives no image until it is whole.
    const auto url = [&] { return model.data(model.index(1, 0), TitleLibrary::IconRole).toString(); };
    const auto image = [&] {
        QSize size;
        return TitleIcons().requestImage(url().mid(QString("image://title/").size()), &size, {});
    };
    const auto tga = [&](int bytes) {
        QByteArray data(18, 0);
        data[2] = 2, data[12] = 2, data[14] = 2, data[16] = 32;
        data.append(bytes, '\x40');
        // Until the change time differs, however coarse the file system's clock is.
        const QString path = metaA + "/iconTex.tga";
        const QDateTime before = QFileInfo(path).metadataChangeTime();
        do write(path, data);
        while (QFileInfo(path).metadataChangeTime() == before);
        TitleLibrary::setTitles(initial, 2);
    };
    assert(url().startsWith("image://title/0005000010101d00/") && image().isNull());
    const QString missing = url();
    tga(7);
    const QString broken = url();
    assert(broken != missing && image().isNull());
    tga(16);
    assert(url() != broken && image().size() == QSize(2, 2));
    const QString whole = url();
    TitleLibrary::setTitles(initial, 2);
    assert(url() == whole);
}
