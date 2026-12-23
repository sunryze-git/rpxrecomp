#include "session.h"
#include "titles.h"
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <cassert>

namespace {
uint64_t reported; // the title the runtime last reported
int stops;

void write(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) std::exit(1);
}
}

int main(int argc, char **argv) {
    QTemporaryDir data;
    if (!data.isValid() || !qputenv("XDG_DATA_HOME", data.path().toUtf8())) return 1;
    qputenv("RECOMP_NAND", (data.path() + "/nand").toUtf8());
    qputenv("CAFE_REPO", (data.path() + "/repo").toUtf8());
    write(data.path() + "/repo/scripts/system-titles.txt",
          "menu:00050010/10040?00::Wii U Menu\nfrd:00050030/1001510a:--slot overlay:Friend List\n"
          "hbm:00050030/1001010a:--slot hbm:HOME Menu\nmanual:00050030/1001710a:--slot overlay:Manual\n");
    const auto install = [&](const char *title) { write(data.path() + "/nand/mlc/sys/title/" + title + "/code/app.rpx", "rpx"); };
    QGuiApplication app(argc, argv);
    CafeUiHost host{};
    host.launch = [](void *, uint64_t) {};
    host.title_id = [](void *) { return reported; };
    host.stop = [](void *) { ++stops; };
    Session::setHost(&host);
    TitleLibrary::setHost(&host);

    Session session;
    session.launch("0005000010000002", "Two");
    reported = 0x0005000010000002;
    session.refresh();
    session.started();
    session.returned({});

    // The next title draws before the runtime reports it, then crashes without a report file.
    reported = 0;
    session.launch("0005000010000003", "Three");
    assert(session.title() == "Three" && session.titleId().isEmpty());
    session.started();
    session.returned("The runtime crashed.");
    assert(session.failedTitleId() == "0005000010000003" && session.failedTitle() == "Three");
    assert(!session.failedToStart());

    // One that stops before its first frame did not start.
    session.launch("0005000010000003", "Three");
    session.returned("fatal [CPU]: no firmware");
    assert(session.failedToStart());

    // A crash report names the title that crashed, which wins over what was shown.
    session.launch("0005000010000004", "Four");
    reported = 0x0005000010000004;
    session.refresh();
    session.started();
    session.returned("crash [GX2]: SIGSEGV", "/out/recomp-crash-1.txt", "0005000010000005");
    assert(session.failedTitleId() == "0005000010000005" && session.failedTitle() == "0005000010000005");
    assert(session.failureCause().startsWith("The game crashed.") && session.failureReport({}).contains("SIGSEGV"));

    // Only a title the library lists can start again. HOME Menu can crash, but is not listed.
    const CafeUiTitle listed{0x0005000010000005, "", "Five"};
    TitleLibrary::setTitles(&listed, 1);
    assert(session.canRestartFailed());
    session.returned("crash [CPU]: SIGSEGV", "/out/recomp-crash-2.txt", "000500301001010a");
    assert(session.failedTitleId() == "000500301001010a" && !session.canRestartFailed());
    session.returned("crash [GX2]: SIGSEGV", "/out/recomp-crash-1.txt", "0005000010000005");

    // One the console software refused is explained without the code, which the report keeps.
    session.returned("fatal [host]: MCP refuses to launch 0005000010000005: -5", {}, "0005000010000005");
    assert(!session.canRestartFailed() && !session.failureCause().contains("-5"));
    assert(session.failedToStart());
    assert(session.failureReport({}).contains("0005000010000005: -5"));
    assert(session.failureCause().contains("start this game"));
    // A running title asked for another that was refused. The running one stopped, and can start again.
    for (const auto &[target, name] : {std::pair{"0005003010010109", "0005003010010109"}, std::pair{"0005000010000007", "Seven"}}) {
        const CafeUiTitle both[] = {listed, {0x0005000010000007, "", "Seven"}};
        TitleLibrary::setTitles(both, 2);
        session.returned(QStringLiteral("fatal [host]: MCP refuses to launch %1: -5").arg(target), {}, "0005000010000005");
        assert(session.failedTitleId() == "0005000010000005" && session.failedTitle() == "Five");
        assert(session.canRestartFailed() && session.failureCause().contains(QStringLiteral("start %1.").arg(name)));
        assert(!session.failedToStart());
        assert(session.failureReport({}).contains(QStringLiteral("launch %1: -5").arg(target)));
    }
    session.returned("crash [GX2]: SIGSEGV", "/out/recomp-crash-1.txt", "0005000010000005");
    assert(session.canRestartFailed());

    // Stopping lasts until the title is gone, and asking again changes nothing.
    session.launch("0005000010000005", "Five");
    session.stop();
    session.stop();
    assert(session.stopping() && session.starting() && stops == 1);
    session.returned({});
    assert(!session.stopping() && !session.starting());
    // The Wii U Menu asked for a game that is not compiled. The game is named, and can be compiled from here.
    const auto cannot = [](const char *id) { return QStringLiteral("[main] kernel: cannot launch %1: no recompiled program").arg(id); };
    QStringList notices, errors;
    int menus = 0;
    QObject::connect(&session, &Session::notice, [&](const QString &text) { notices << text; });
    QObject::connect(&session, &Session::menuRequested, [&] { ++menus; });
    QObject::connect(&session, &Session::returnedToLibrary, [&](const QString &error) { errors << error; });
    write(data.path() + "/nand/mlc/usr/title/00050000/10000007/code/app.xml", "<app/>");
    session.launch("0005000010000005", "Five");
    session.returned(cannot("0005000010000007"));
    assert(session.failedTitle() == "Seven" && session.failedTitleId() == "0005000010000007");
    assert(session.failedToStart() && session.failedUncompiled() && session.canRestartFailed());
    assert(session.failureCause() == "Seven is not compiled. Compile it to play it.");
    // An app that Cafe has no way to compile.
    install("00050010/10099100");
    session.returned(cannot("0005001010099100"));
    assert(!session.canRestartFailed() && session.failureCause() == "Cafe cannot run 0005001010099100.");
    // A known app has its name, in the storage or not.
    session.returned(cannot("000500301001510a"));
    assert(session.failedTitle() == "Friend List" && session.failureCause() == "Friend List is not in the console storage.");
    install("00050030/1001510a");
    assert(session.failureCause() == "Friend List is not compiled. Build it on the Storage page.");
    assert(errors.size() == 3 && !errors.contains(QString()) && notices.isEmpty());
    // Closing a game for a Wii U Menu that is not compiled ends in the library without a failure.
    session.returned("crash [GX2]: SIGSEGV", "/out/recomp-crash-1.txt", "0005000010000005");
    install("00050010/10040200");
    session.returned(cannot("0005001010040200"));
    assert(session.failedTitleId() == "0005000010000005" && !session.failedUncompiled() && errors.last().isEmpty());
    assert(notices.takeFirst() == "Wii U Menu is not compiled. Build it on the Storage page.");
    // What the running title goes on without. Only HOME opens Cafe's menu.
    session.missing(0x000500301001710A);
    assert(!menus && notices.takeFirst() == "Manual is not in the console storage.");
    session.missing(0x000500301001010A);
    assert(menus == 1 && !notices.takeFirst().isEmpty());
    session.missing(0);
    assert(menus == 2 && notices.isEmpty());

    // A title that ends normally leaves the last failure in place, since the dialog may still show it.
    session.launch("0005000010000006", "Six");
    session.returned({});
    assert(session.failedTitleId() == "0005000010000005");
}
