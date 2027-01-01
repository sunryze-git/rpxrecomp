#include "qt_write.h"
#include "session.h"
#include "titles.h"
#include <QGuiApplication>
#include <QTemporaryDir>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

namespace {
uint64_t reported; // the title the runtime last reported
int stops;
std::vector<std::pair<uint64_t, CafeUiCompiled>> answers; // what the runtime heard about the games it waits for
}

int main(int argc, char **argv) {
    QTemporaryDir data;
    if (!data.isValid() || !qputenv("XDG_DATA_HOME", data.path().toUtf8())) return 1;
    qputenv("RECOMP_NAND", (data.path() + "/nand").toUtf8());
    qputenv("CAFE_REPO", (data.path() + "/repo").toUtf8());
    write(data.path() + "/repo/scripts/system-titles.txt",
          "menu:00050010/10040?00::Wii U Menu\nfrd:00050030/1001510a:--slot overlay:Friend List\n"
          "set:00050010/10047?00::System Settings\n"
          "hbm:00050030/1001010a:--slot hbm:HOME Menu\nmanual:00050030/1001710a:--slot overlay:Manual\n"
          "browser:00050030/10012?0a:--slot overlay:Internet Browser\n");
    const auto install = [&](const char *title) {
        write(data.path() + "/nand/mlc/sys/title/" + title + "/code/app.rpx", "rpx");
    };
    QGuiApplication app(argc, argv);
    CafeUiHost host{};
    host.launch = [](void *, uint64_t) {};
    host.title_id = [](void *) { return reported; };
    host.stop = [](void *) { ++stops; };
    host.compiled = [](void *, uint64_t id, CafeUiCompiled outcome) { answers.push_back({id, outcome}); };
    Session::setHost(&host);
    TitleLibrary::setHost(&host.library);

    Session session;
    session.launch("0005000010000002", "Two");
    reported = 0x0005000010000002;
    session.refresh();
    session.started();
    session.launch("0005000010000003", "Three");
    assert(!session.starting() && session.title() == "Two");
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
    assert(!session.failureCause().contains("ticket"));
    // MCP's code for a missing or invalid ticket is known.
    session.returned("fatal [host]: MCP refuses to launch 0005000010000005: -262152", {}, "0005000010000005");
    assert(session.failureCause().contains("start this game. Its ticket") &&
           !session.failureCause().contains("-262152"));
    // A running title asked for another that was refused. The running one stopped, and can start again.
    for (const auto &[target, name] :
         {std::pair{"0005003010010109", "0005003010010109"}, std::pair{"0005000010000007", "Seven"}}) {
        const CafeUiTitle both[] = {listed, {0x0005000010000007, "", "Seven"}};
        TitleLibrary::setTitles(both, 2);
        session.returned(QStringLiteral("fatal [host]: MCP refuses to launch %1: -5").arg(target), {},
                         "0005000010000005");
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
    // The run ended because a title asked for one that has no program. It is named.
    const auto cannot = [](const char *id) {
        return QStringLiteral("[main] kernel: cannot launch %1: no recompiled program").arg(id);
    };
    QStringList notices, errors;
    int menus = 0;
    QObject::connect(&session, &Session::notice, [&](const QString &text) { notices << text; });
    QObject::connect(&session, &Session::menuRequested, [&] { ++menus; });
    QObject::connect(&session, &Session::returnedToLibrary, [&](const QString &error) { errors << error; });
    session.launch("0005000010000005", "Five");
    session.returned(cannot("0005000010000007"));
    assert(session.failedTitle() == "Seven" && session.failedTitleId() == "0005000010000007");
    assert(session.failedToStart() && session.failedUncompiled() && !session.canRestartFailed());
    assert(session.failureCause() == "Seven is not in the console storage.");
    // An app that Cafe has no way to compile.
    install("00050010/10099100");
    session.returned(cannot("0005001010099100"));
    assert(!session.canRestartFailed() && session.failureCause() == "Cafe cannot run 0005001010099100.");
    // A known app has its name, in the storage or not.
    session.returned(cannot("000500301001510a"));
    assert(session.failedTitle() == "Friend List" &&
           session.failureCause() == "Friend List is not in the console storage.");
    install("00050030/1001510a");
    assert(session.failureCause() == "Friend List is not compiled. Build it on the Storage page.");
    assert(errors.size() == 3 && !errors.contains(QString()) && notices.isEmpty());
    // Closing a game for a Wii U Menu that is not compiled ends in the library without a failure.
    session.returned("crash [GX2]: SIGSEGV", "/out/recomp-crash-1.txt", "0005000010000005");
    install("00050010/10040200");
    session.returned(cannot("0005001010040200"));
    assert(session.failedTitleId() == "0005000010000005" && !session.failedUncompiled() && errors.last().isEmpty());
    assert(notices.takeFirst() == "Wii U Menu is not compiled. Build it on the Storage page.");
    // What the running title goes on without. Only the player's press of HOME opens Cafe's menu.
    session.missing(0x000500301001710A, false);
    assert(!menus && notices.takeFirst() == "Manual is not in the console storage.");
    install("00050010/10047200");
    session.missing(0x0005001010047200, false);
    assert(!menus && notices.takeFirst() == "System Settings is not compiled. Build it on the Storage page.");
    for (const uint64_t home : {0x000500301001000A, 0x000500301001010A, 0x000500301001020A}) {
        session.missing(home, true);
        assert(std::exchange(menus, 0) == 1 && !notices.takeFirst().isEmpty());
        session.missing(home, false);
        const QString name = home == 0x000500301001010A ? "HOME Menu" : catalog::titleId(home);
        assert(!menus && notices.takeFirst() == "This needs " + name + ", which is not in the console storage.");
    }
    install("00050030/1001010a");
    session.missing(0x000500301001010A, true);
    assert(std::exchange(menus, 0) == 1 &&
           notices.takeFirst() == "HOME Menu is not compiled. Build it on the Storage page.");
    session.missing(0x000500301001010A, false);
    assert(!menus &&
           notices.takeFirst() == "This needs HOME Menu, which is not compiled. Build it on the Storage page.");
    // The app that the player chose is named, whether it is compiled or not.
    session.missing(0x000500301001010A, false, 0x000500301001210A);
    assert(!menus && notices.takeFirst() ==
                         "Internet Browser needs HOME Menu, which is not compiled. Build it on the Storage page.");
    session.missing(0, true);
    assert(menus == 1 && notices.isEmpty());
    const QString code = data.path() + "/nand/mlc/sys/title/00050030/1001010a/code/";
    assert(QFile::remove(code + "app.rpx"));
    write(code + "cos.xml", "<app><argstr type=\"string\">app.rpx</argstr></app>");
    session.missing(0x000500301001010A, false);
    assert(notices.takeFirst().contains("mlc/sys/title/00050030/1001010a/code/app.rpx"));

    // The running title starts a game that is not compiled, and waits for the answer.
    QStringList requests;
    QObject::connect(&session, &Session::compileRequested,
                     [&](const QString &id, const QString &name) { requests << id + " " + name; });
    const auto answered = [&](uint64_t id, CafeUiCompiled outcome) {
        const bool only = answers.size() == 1 && answers[0].first == id && answers[0].second == outcome;
        answers.clear();
        return only;
    };
    constexpr uint64_t kFive = 0x0005000010000005, kSeven = 0x0005000010000007;
    for (const bool ok : {true, false}) {
        session.launch("0005000010000005", "Five");
        session.started();
        session.compile(kSeven);
        assert(requests.takeFirst() == "0005000010000007 Seven" && session.compilingId() == "0005000010000007" &&
               answers.empty());
        // The same request again changes nothing, and another one does not take its place.
        session.compile(kSeven);
        assert(requests.isEmpty() && answers.empty());
        session.compile(kFive);
        assert(requests.isEmpty() && answered(kFive, CAFE_UI_NOT_OFFERED) &&
               session.compilingId() == "0005000010000007");
        session.compiled(ok);
        assert(answered(kSeven, ok ? CAFE_UI_COMPILED : CAFE_UI_NOT_COMPILED) && session.compilingId().isEmpty());
        // A second answer is late.
        session.compiled(!ok);
        assert(answers.empty());
    }
    // Only a game of the library is compiled.
    for (const uint64_t id :
         {uint64_t(0), uint64_t(0x0005000010000099), uint64_t(0x0005001010040200), uint64_t(0x000500301001510A)}) {
        session.compile(id);
        assert(requests.isEmpty() && session.compilingId().isEmpty() && answered(id, CAFE_UI_NOT_OFFERED));
    }
    // Stopping the title, or its end, ends the wait, and the build's end finds nobody.
    int changes = 0;
    QObject::connect(&session, &Session::compilingChanged, [&] { ++changes; });
    for (const bool stopped : {true, false}) {
        session.compile(kSeven);
        assert(changes == 1 && requests.size() == 1);
        if (stopped) session.stop();
        else session.returned({});
        assert(changes == 2 && session.compilingId().isEmpty());
        session.compiled(true);
        assert(answers.empty());
        changes = 0;
        requests.clear();
    }

    // A save that may not have reached the disk is told at once, and again when the run is over.
    notices.clear();
    const QString broken = QString::fromLocal8Bit(strerror(EIO));
    session.launch("0005000010000005", "Five");
    session.saveFailed(kFive, ENOSPC, false);
    session.saveFailed(kSeven, EIO, false);
    assert(notices == QStringList({"Five may not have saved: the disk is full.",
                                   "Seven may not have saved because of the error \"" + broken + "\"."}));
    assert(session.unsavedHeading().isEmpty());
    session.saveFailed(kFive, ENOSPC, true);
    assert(session.unsavedHeading().isEmpty() && notices.size() == 2);
    session.returned({});
    assert(session.unsavedHeading() == "Five may not have saved" && session.unsavedCause() == "The disk is full.");
    // The next run has its own.
    session.launch("0005000010000005", "Five");
    session.saveFailed(kFive, EIO, true);
    session.returned({});
    assert(session.unsavedCause() == "The error was \"" + broken + "\".");
    session.launch("0005000010000005", "Five");
    for (const uint64_t id : {kFive, kSeven}) session.saveFailed(id, ENOSPC, true);
    session.returned({});
    assert(session.unsavedHeading() == "Some saves may be lost");
    assert(session.unsavedCause() ==
           "Five may not have saved: the disk is full.\nSeven may not have saved: the disk is full.");
    session.launch("0005000010000005", "Five");
    session.returned({});
    assert(session.unsavedHeading().isEmpty() && session.unsavedNotice().isEmpty());
    // A program without an ID is the one that runs, and an applet's save folder leaves out the end of its ID.
    notices.clear();
    session.launch("ffffffffffffffff", "Homebrew");
    session.saveFailed(0, ENOSPC, false);
    session.saveFailed(0x0005003010015100, ENOSPC, false);
    assert(notices.size() == 2 && notices[0].startsWith("Homebrew may") && notices[1].startsWith("Friend List may"));
    session.returned({});

    // A title that ends normally leaves the last failure in place, since the dialog may still show it.
    session.launch("0005000010000006", "Six");
    session.returned({});
    assert(session.failedTitleId() == "0005000010000005");
}
