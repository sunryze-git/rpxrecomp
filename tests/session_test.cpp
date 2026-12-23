#include "session.h"
#include "titles.h"
#include <QGuiApplication>
#include <QTemporaryDir>
#include <cassert>

namespace {
uint64_t reported; // the title the runtime last reported
int stops;
}

int main(int argc, char **argv) {
    QTemporaryDir data;
    if (!data.isValid() || !qputenv("XDG_DATA_HOME", data.path().toUtf8())) return 1;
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
    assert(session.failureCause().contains("start this title"));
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

    // A title that ends normally leaves the last failure in place, since the dialog may still show it.
    session.launch("0005000010000006", "Six");
    session.returned({});
    assert(session.failedTitleId() == "0005000010000005");
}
