// The window's GamePad calls while a title runs in another process: both ends of ui/remote in one process,
// each with a fake host.
#include "remote.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

namespace {

struct Pad {
    int status = 0, pair_result = 1, pair_seconds = -1, pairs = 0;
    std::string adapter;
    CafeUiPairing pairing{};
};

CafeUiHost fake_host(Pad &pad) {
    CafeUiHost host{};
    host.user = &pad;
    host.gamepad_status = [](void *user) { return static_cast<Pad *>(user)->status; };
    host.gamepad_adapter = [](void *user, const char *name) { static_cast<Pad *>(user)->adapter = name; };
    host.gamepad_pair = [](void *user, int seconds) {
        auto &pad = *static_cast<Pad *>(user);
        pad.pair_seconds = seconds;
        ++pad.pairs;
        return pad.pair_result;
    };
    host.gamepad_pairing = [](void *user, CafeUiPairing *out) { *out = static_cast<Pad *>(user)->pairing; };
    host.title_id = [](void *) -> uint64_t { return 0; };
    host.setting = [](void *, const char *, double) {};
    return host;
}

bool until(const std::function<bool()> &done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 5000) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }
    return true;
}

CafeUiPairing pairing_of(const CafeUiHost &host) {
    CafeUiPairing out{};
    host.gamepad_pairing(host.user, &out);
    return out;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    Pad library, title;
    const CafeUiHost library_host = fake_host(library), title_host = fake_host(title);
    remote::Link link;
    const CafeUiHost window = remote::through(library_host, link);

    // No title: the library's own radio.
    library.status = 2;
    library.pairing.state = 3;
    library.pairing.paired = 1;
    window.gamepad_adapter(window.user, "wlan1");
    assert(library.adapter == "wlan1");
    assert(window.gamepad_pair(window.user, 600) == 1 && library.pair_seconds == 600);
    assert(window.gamepad_status(window.user) == 2 && pairing_of(window).state == 3 && pairing_of(window).paired == 1);

    // A title connects: its process owns the radio, and every GamePad call goes there.
    const QString name = link.open();
    assert(!name.isEmpty());
    remote::Client client(&title_host);
    client.connectTo(name, 0x1234);
    assert(until([&] { return link.connected(); }));
    title.status = 4;
    assert(until([&] { return window.gamepad_status(window.user) == 4; }));
    assert(pairing_of(window).state == 0 && pairing_of(window).paired == 0);

    window.gamepad_adapter(window.user, "wlan2");
    assert(until([&] { return title.adapter == "wlan2"; }) && library.adapter == "wlan1");

    // Pairing: preparing at once, then the title's state with the code it shows.
    assert(window.gamepad_pair(window.user, 300) == 1);
    assert(pairing_of(window).state == 1);
    assert(until([&] { return title.pair_seconds == 300; }) && library.pair_seconds == 600);
    title.pairing.state = 2;
    std::strcpy(title.pairing.code, "0123");
    title.pairing.seconds_left = 299;
    assert(until([&] { return pairing_of(window).state == 2; }));
    assert(std::string(pairing_of(window).code) == "0123" && pairing_of(window).seconds_left == 299);
    // Not again while one is under way.
    assert(window.gamepad_pair(window.user, 300) == 0 && title.pairs == 1);
    // Stopping goes through.
    assert(window.gamepad_pair(window.user, 0) == 1);
    assert(until([&] { return title.pair_seconds == 0; }));
    title.pairing = {};
    title.pairing.state = 5;
    assert(until([&] { return pairing_of(window).state == 5; }));

    // A pairing the title's radio refuses ends as failed, with the reason.
    title.pair_result = 0;
    title.pairing = {};
    assert(window.gamepad_pair(window.user, 300) == 1);
    assert(until([&] { return pairing_of(window).state == 6; }));
    assert(std::strlen(pairing_of(window).message) > 0);
    // A pairing System Settings starts afterwards shows as it goes, through to its result.
    title.pairing.state = 1;
    assert(until([&] { return pairing_of(window).state == 1; }));
    title.pairing.state = 3;
    title.pairing.paired = 1;
    assert(until([&] { return pairing_of(window).state == 3 && pairing_of(window).paired == 1; }));
    // The radio's own state wins again once a pairing runs.
    title.pair_result = 1;
    assert(window.gamepad_pair(window.user, 300) == 1);
    title.pairing.state = 2;
    std::strcpy(title.pairing.code, "3210");
    assert(until([&] { return pairing_of(window).state == 2 && std::string(pairing_of(window).code) == "3210"; }));

    // The title goes: back to the library's radio.
    link.close();
    assert(until([&] { return !link.connected(); }));
    assert(window.gamepad_status(window.user) == 2 && pairing_of(window).state == 3);
    window.gamepad_adapter(window.user, "wlan3");
    assert(library.adapter == "wlan3" && title.adapter == "wlan2");
    std::fprintf(stderr, "remote_test: ok\n");
    return 0;
}
