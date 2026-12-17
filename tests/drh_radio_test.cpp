// Host test of the GamePad radio without root or hardware: Cafe's side (runtime/drh_radio.cpp) against a
// fake helper, which is this program run with the helper's arguments, and the pure parts of the real helper
// (tools/drh-radio/logic.h). `drh_radio_test <cafe-drh-radio>` also runs the helper's --dry-run.
#include "../tools/drh-radio/logic.h"
#include "../tools/drh-radio/owners.h"
#include "../tools/drh-radio/store.h"
#include "drh_radio.h"
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <csignal>
#include <stop_token>
#include <thread>
#include <netinet/in.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

std::mutex log_lock;
std::string captured_log;

void log_line(const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    fprintf(stderr, "%s\n", line);
    std::lock_guard lock(log_lock);
    captured_log += line;
    captured_log += '\n';
}

namespace {

int failures = 0;
void check(bool ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr, "FAIL line %d: %s\n", line, what);
        ++failures;
    }
}
#define CHECK(condition) check(bool(condition), #condition, __LINE__)

// The fake helper: what cafe-drh-radio does on the wire, with loopback sockets. FAKE_MODE picks the
// behaviour, FAKE_PORTS names a file for the UDP ports and FAKE_MARK one written when Cafe closes.
int fake_helper(int argc, char **argv) {
    std::string path, mode = getenv("FAKE_MODE");
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string_view(argv[i]) == "--socket") path = argv[i + 1];
    int link = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path.c_str(), path.size());
    if (connect(link, (sockaddr *)&address, sizeof address) != 0) return 3;
    auto say = [&](const char *line) { return write(link, line, strlen(line)); };
    say("ap-enabled\n");
    // Before the sockets, as the helper sends them.
    say("ap 02:11:22:33:44:55\n");
    if (mode == "unpaired") say("unpaired\n");

    std::vector<int> fds;
    std::ofstream ports(getenv("FAKE_PORTS"));
    for (int i = 0; i < 6; ++i) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof local;
        bind(fd, (sockaddr *)&local, sizeof local);
        getsockname(fd, (sockaddr *)&local, &length);
        ports << ntohs(local.sin_port) << '\n';
        fds.push_back(fd);
    }
    ports.close();
    int pair[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
    (void)!write(pair[1], "tsf", 3);
    if (mode != "six") fds.push_back(pair[0]);
    if (mode == "five") fds.pop_back(), fds.pop_back();

    char text[] = "sockets\n";
    iovec data{text, sizeof text - 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 7)]{};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
    cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
    memcpy(CMSG_DATA(header), fds.data(), sizeof(int) * fds.size());
    if (mode != "silent") sendmsg(link, &message, 0);
    if (mode == "error") say("error boom\n");
    else if (mode != "silent") {
        say("station-connected\n");
        say("station-disconnected\n");
    }
    // A helper that stops reading: Cafe's commands fail. It stays until Cafe closes.
    if (mode == "deaf") {
        shutdown(link, SHUT_RD);
        pollfd hangup{link, 0, 0};
        poll(&hangup, 1, 10000);
        std::ofstream(getenv("FAKE_MARK")) << "closed\n";
        return 0;
    }
    // Pairing commands, answered as the helper does: pair-ok pairs, pair-timeout runs out, pair-stop waits for
    // pair-stop, pair-busy refuses, pair-late takes a while to arm. Only "pair 90" is accepted.
    std::string pending;
    char scratch[64];
    for (ssize_t n; (n = read(link, scratch, sizeof scratch)) > 0;) {
        pending.append(scratch, n);
        for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
            std::string line = pending.substr(0, end);
            if (line.starts_with("pair ")) {
                if (mode == "pair-busy") say("pair-failed busy\n");
                else if (line != "pair 90") say("pair-failed bad seconds\n");
                else {
                    if (mode == "pair-late") usleep(1500000);
                    say("pairing 0123\n");
                    if (mode == "pair-ok") say("paired\n");
                    else if (mode == "pair-timeout") say("pair-timeout\n");
                }
            } else if (line == "pair-stop" && mode == "pair-stop") say("pair-stopped\n");
        }
    }
    std::ofstream(getenv("FAKE_MARK")) << "closed\n";
    return 0;
}

struct Watch {
    std::mutex lock;
    std::vector<drh::RadioState> states;
};

// A child process named like the helper for `microseconds`, killed and reaped on every way out of its scope.
class NamedChild {
public:
    explicit NamedChild(useconds_t microseconds) : pid_(fork()) {
        if (pid_ == 0) {
            prctl(PR_SET_NAME, "cafe-drh-radio");
            usleep(microseconds);
            _exit(0);
        }
        CHECK(pid_ > 0);
        if (pid_ > 0) usleep(100000);
    }
    ~NamedChild() {
        if (pid_ <= 0) return;
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
    NamedChild(const NamedChild &) = delete;
    NamedChild &operator=(const NamedChild &) = delete;
    bool started() const { return pid_ > 0; }

private:
    pid_t pid_;
};

bool wait_for(const drh::Radio &radio, drh::RadioState state) {
    for (int i = 0; i < 1000; ++i) {
        if (radio.status().state == state) return true;
        usleep(10000);
    }
    return false;
}

std::string scratch_dir;

// Runs the fake helper in `mode`; returns the radio's final state after the helper's events.
void run_mode(const char *mode, uid_t peer_uid, drh::RadioState expect, const std::function<void(drh::Radio &, Watch &)> &inspect) {
    setenv("FAKE_MODE", mode, 1);
    std::string ports = scratch_dir + "/ports", mark = scratch_dir + "/mark";
    std::filesystem::remove(mark);
    setenv("FAKE_PORTS", ports.c_str(), 1);
    setenv("FAKE_MARK", mark.c_str(), 1);
    Watch watch;
    drh::Radio radio([&](const drh::RadioStatus &status) {
        std::lock_guard lock(watch.lock);
        watch.states.push_back(status.state);
    });
    drh::RadioOptions options;
    options.interface = "wlan9";
    options.peer_uid = peer_uid;
    CHECK(radio.start(options));
    CHECK(wait_for(radio, expect));
    inspect(radio, watch);
    radio.stop();
    // The helper is reaped in the background and writes the mark once it sees the connection close.
    if (peer_uid == getuid() && std::string_view(mode) != "silent") {
        for (int i = 0; i < 500 && !std::filesystem::exists(mark); ++i) usleep(10000);
        CHECK(std::filesystem::exists(mark));
    }
}

std::vector<int> read_ports() {
    std::ifstream in(scratch_dir + "/ports");
    std::vector<int> ports;
    for (int port; in >> port;) ports.push_back(port);
    return ports;
}

void test_protocol() {
    using drh::RadioEvent;
    CHECK(drh::parse_radio_event("ap-enabled").kind == RadioEvent::ApEnabled);
    CHECK(drh::parse_radio_event("sockets").kind == RadioEvent::Sockets);
    CHECK(drh::parse_radio_event("station-connected").kind == RadioEvent::StationConnected);
    CHECK(drh::parse_radio_event("station-disconnected").kind == RadioEvent::StationDisconnected);
    CHECK(drh::parse_radio_event("stopped").kind == RadioEvent::Stopped);
    CHECK(drh::parse_radio_event("error no adapter").kind == RadioEvent::Error);
    CHECK(drh::parse_radio_event("error no adapter").text == "no adapter");
    CHECK(drh::parse_radio_event("sockets now").kind == RadioEvent::None);
    CHECK(drh::parse_radio_event("ap 02:11:22:33:44:55").kind == RadioEvent::Ap);
    CHECK(drh::parse_radio_event("ap 02:11:22:33:44:55").text == "02:11:22:33:44:55");
    CHECK(drh::parse_radio_event("ap 02:11:22:33:44").kind == RadioEvent::None);
    CHECK(drh::parse_radio_event("ap 02:11:22:33:44:5g").kind == RadioEvent::None);
    CHECK(drh::parse_radio_event("unpaired").kind == RadioEvent::Unpaired);
    CHECK(drh::parse_radio_event("pairing 0123").kind == RadioEvent::Pairing);
    CHECK(drh::parse_radio_event("pairing 0123").text == "0123");
    CHECK(drh::parse_radio_event("pairing 0124").kind == RadioEvent::None);
    CHECK(drh::parse_radio_event("pairing 012").kind == RadioEvent::None);
    CHECK(drh::parse_radio_event("paired").kind == RadioEvent::Paired);
    CHECK(drh::parse_radio_event("pair-timeout").kind == RadioEvent::PairTimeout);
    CHECK(drh::parse_radio_event("pair-stopped").kind == RadioEvent::PairStopped);
    CHECK(drh::parse_radio_event("pair-failed busy").kind == RadioEvent::PairFailed);
    CHECK(drh::parse_radio_event("pair-failed busy").text == "busy");
    CHECK(drh::parse_radio_event("pair-failed").kind == RadioEvent::PairFailed);
    CHECK(drh::parse_radio_event("").kind == RadioEvent::None);
}

void test_radio() {
    using drh::RadioState;
    // Sockets arrive in drh::Sockets order and the whole sequence is reported.
    run_mode("ok", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &watch) {
        drh::Sockets sockets = radio.sockets();
        int fds[] = {sockets.message, sockets.video, sockets.audio, sockets.input, sockets.command, sockets.unknown};
        auto ports = read_ports();
        CHECK(ports.size() == 6);
        for (size_t i = 0; i < 6 && i < ports.size(); ++i) {
            sockaddr_in local{};
            socklen_t length = sizeof local;
            CHECK(fds[i] >= 0 && getsockname(fds[i], (sockaddr *)&local, &length) == 0 && ntohs(local.sin_port) == ports[i]);
            int type = 0;
            length = sizeof type;
            CHECK(getsockopt(fds[i], SOL_SOCKET, SO_TYPE, &type, &length) == 0 && type == SOCK_DGRAM);
        }
        char text[8] = {};
        CHECK(sockets.tsf >= 0 && read(sockets.tsf, text, sizeof text) == 3 && std::string(text) == "tsf");
        std::lock_guard lock(watch.lock);
        std::vector<RadioState> expected{RadioState::Starting, RadioState::Starting, RadioState::Ready, RadioState::Associated, RadioState::Disconnected};
        CHECK(watch.states == expected);
    });

    run_mode("six", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.sockets().unknown >= 0 && radio.sockets().tsf == -1);
    });

    run_mode("error", getuid(), RadioState::Failed, [](drh::Radio &radio, Watch &) {
        // The first failure is kept.
        for (int i = 0; i < 20 && radio.status().message != "boom"; ++i) usleep(10000);
        CHECK(radio.status().message == "boom");
    });

    run_mode("five", getuid(), RadioState::Failed, [](drh::Radio &radio, Watch &) {
        CHECK(radio.status().message.find("unexpected set of sockets") != std::string::npos);
        CHECK(radio.sockets().message == -1);
    });

    // A peer that is not the expected user is refused before anything is read.
    run_mode("ok", getuid() + 1, RadioState::Failed, [](drh::Radio &radio, Watch &) {
        CHECK(radio.status().message.find("expected user") != std::string::npos);
        CHECK(radio.sockets().message == -1);
    });

    // A helper another process stopped (the library's, when a title takes the radio) is still undoing its
    // changes: starting waits for it, since the new helper would refuse to run beside it.
    if (NamedChild other(800000); other.started()) {
        const auto begun = std::chrono::steady_clock::now();
        run_mode("ok", getuid(), RadioState::Disconnected, [](drh::Radio &, Watch &) {});
        CHECK(std::chrono::steady_clock::now() - begun > std::chrono::milliseconds(600));
    }

    // Stopping the GamePad cuts the wait short, and no helper (no authorization prompt) starts after it.
    if (NamedChild other(5000000); other.started()) {
        setenv("RECOMP_DRH_HELPER", "/bin/true", 1);
        drh::Radio radio;
        drh::RadioOptions options;
        options.interface = "wlan9";
        std::stop_source cancel;
        std::jthread canceller([&] {
            usleep(300000);
            cancel.request_stop();
        });
        const auto begun = std::chrono::steady_clock::now();
        CHECK(!radio.start(options, cancel.get_token()));
        CHECK(std::chrono::steady_clock::now() - begun < std::chrono::milliseconds(1500));
        CHECK(radio.status().state == RadioState::Failed && radio.status().message == "cancelled");
        CHECK(!radio.start(options, cancel.get_token()));
        setenv("RECOMP_DRH_HELPER", std::filesystem::read_symlink("/proc/self/exe").c_str(), 1);
    }

    // A helper that ends without connecting, as when authorization is declined.
    setenv("RECOMP_DRH_HELPER", "/bin/false", 1);
    {
        drh::Radio radio;
        drh::RadioOptions options;
        options.interface = "wlan9";
        CHECK(radio.start(options));
        CHECK(wait_for(radio, RadioState::Failed));
        CHECK(radio.status().message.find("ended before connecting") != std::string::npos);
        radio.stop();
    }
    {
        setenv("RECOMP_DRH_ELEVATE", "su", 1);
        drh::Radio radio;
        CHECK(!radio.start({}));
        CHECK(radio.status().state == RadioState::Failed);
        setenv("RECOMP_DRH_ELEVATE", "none", 1);
    }
    // The socket directory is gone after stop.
    CHECK(std::filesystem::is_empty(scratch_dir + "/run"));
}

bool wait_pairing(const drh::Radio &radio, drh::PairingState state) {
    for (int i = 0; i < 1000; ++i) {
        if (radio.pairing().state == state) return true;
        usleep(10000);
    }
    return false;
}

void test_radio_pairing() {
    using drh::PairingState;
    using drh::RadioState;
    {
        std::lock_guard lock(log_lock);
        captured_log.clear();
    }
    run_mode("unpaired", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &watch) {
        auto mac = radio.ap_mac();
        CHECK(mac && *mac == (std::array<uint8_t, 6>{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}));
        CHECK(radio.unpaired());
        CHECK(radio.pairing().state == PairingState::Idle);
        std::lock_guard lock(watch.lock);
        // ap and unpaired are not radio states.
        CHECK(watch.states.size() == 5);
    });
    run_mode("ok", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.ap_mac() && !radio.unpaired());
    });

    run_mode("pair-ok", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &watch) {
        CHECK(!radio.pair(0) && !radio.pair(3601));
        CHECK(radio.pair(90, 7));
        CHECK(radio.pairing().state == PairingState::Starting || radio.pairing().state == PairingState::Active ||
              radio.pairing().state == PairingState::Succeeded);
        CHECK(wait_pairing(radio, PairingState::Succeeded));
        // The result says whose request it ends.
        CHECK(radio.pairing().token == 7);
        CHECK(radio.pairing().code.empty());
        CHECK(radio.status().state == RadioState::Disconnected);
        std::lock_guard lock(watch.lock);
        CHECK(watch.states.size() == 5);
    });

    // The code is reported while pairing and the deadline counts from then.
    run_mode("pair-stop", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::Active));
        auto status = radio.pairing();
        CHECK(status.code == "0123");
        CHECK(status.deadline > std::chrono::steady_clock::now() + std::chrono::seconds(80));
        CHECK(!radio.pair(90));
        radio.stop_pairing();
        CHECK(wait_pairing(radio, PairingState::Stopped));
        CHECK(radio.pairing().code.empty());
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::Active));
    });

    // The helper says when the code is armed; the time left counts from then, not from the request.
    run_mode("pair-late", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::Active));
        CHECK(radio.pairing().deadline > std::chrono::steady_clock::now() + std::chrono::milliseconds(89500));
    });

    // A command the helper cannot take fails the pairing, and does not kill Cafe with SIGPIPE.
    run_mode("deaf", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::Failed));
        CHECK(!radio.pairing().message.empty());
    });

    run_mode("pair-timeout", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::TimedOut));
    });

    run_mode("pair-busy", getuid(), RadioState::Disconnected, [](drh::Radio &radio, Watch &) {
        CHECK(radio.pair(90));
        CHECK(wait_pairing(radio, PairingState::Failed));
        CHECK(radio.pairing().message == "busy");
        CHECK(radio.status().state == RadioState::Disconnected);
    });

    // Not before the sockets arrive.
    run_mode("silent", getuid(), RadioState::Starting, [](drh::Radio &radio, Watch &) {
        CHECK(!radio.pair(90));
        CHECK(radio.pairing().state == PairingState::Idle);
    });

    std::lock_guard lock(log_lock);
    CHECK(captured_log.find("0123") == std::string::npos);
    CHECK(captured_log.find("pairing") != std::string::npos);
}

void test_arguments() {
    using namespace drh_radio;
    auto parse = [](std::vector<const char *> args, Options &options) {
        args.insert(args.begin(), "cafe-drh-radio");
        return parse_args(args.size(), const_cast<char **>(args.data()), options);
    };
    Options options;
    CHECK(!parse({"--interface", "wlp9s0", "--socket", "/run/user/1000/x/s"}, options));
    CHECK(options.channel == 0 && options.hostapd == kDefaultHostapd && !options.dry_run);
    options = {};
    CHECK(!parse({"--interface", "wlan0", "--socket", "/s", "--country", "US", "--channel", "149", "--hostapd", "/usr/bin/hostapd", "--dry-run"}, options));
    CHECK(options.channel == 149 && options.country == "US" && options.dry_run);
    options = {};
    CHECK(parse({"--socket", "/s"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0;reboot", "--socket", "/s"}, options));
    options = {};
    CHECK(parse({"--interface", "../wlan0", "--socket", "/s"}, options));
    options = {};
    CHECK(parse({"--interface", "-wlan0", "--socket", "/s"}, options));
    options = {};
    CHECK(parse({"--interface", "averyveryverylongname", "--socket", "/s"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "relative"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "/s", "--country", "us"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "/s", "--channel", "0"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "/s", "--channel", "36x"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "/s", "--hostapd", "hostapd"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket", "/s", "--bogus", "1"}, options));
    options = {};
    CHECK(parse({"--interface", "wlan0", "--socket"}, options));
}

void test_pairing() {
    using namespace drh_radio;
    const std::string psk(64, 'a');
    std::string good = "ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + psk + "\nchannel=149\ngamepad_mac=aa:bb:cc:dd:ee:ff\ngamepad_name_aa:bb:cc:dd:ee:ff=Pad\n";
    Pairing pairing;
    CHECK(!parse_pairing(good, pairing));
    CHECK(mac_text(pairing.ap_mac) == "02:11:22:33:44:55" && pairing.channel == 149 && pairing.psk == psk);
    CHECK(parse_pairing("", pairing));
    CHECK(parse_pairing("ap_mac=02:11:22:33:44:55\nssid=WiiU000000000000\npsk=" + psk + "\nchannel=149\n", pairing));
    CHECK(parse_pairing("ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=abc\nchannel=149\n", pairing));
    CHECK(parse_pairing("ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + std::string(64, 'z') + "\nchannel=149\n", pairing));
    CHECK(parse_pairing("ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + psk + "\nchannel=0\n", pairing));
    CHECK(parse_pairing("ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + psk + "\nchannel=x\n", pairing));
    CHECK(!parse_mac("02:11:22:33:44:5"));
    CHECK(!parse_mac("02-11-22-33-44-55"));

    pairing = {};
    parse_pairing(good, pairing);
    std::string config = hostapd_config("wlp9s0", pairing, 149);
    CHECK(config.find("interface=wlp9s0\n") == 0);
    CHECK(config.find("bssid=02:11:22:33:44:55\n") != std::string::npos);
    CHECK(config.find("hw_mode=a\nchannel=149\n") != std::string::npos);
    CHECK(config.find("ssid=WiiU021122334455\nignore_broadcast_ssid=2\n") != std::string::npos);
    CHECK(config.find("wpa_psk=" + psk + "\n") != std::string::npos);
    CHECK(config.find("ctrl_interface") == std::string::npos);
    CHECK(hostapd_config("wlp9s0", pairing, 6).find("hw_mode=g\n") != std::string::npos);
    CHECK(redact("wpa_psk=" + psk, {psk}) == "[line withheld]" && redact("plain", {psk}) == "plain");
    CHECK(redact("WPS: PIN 22325678", {psk, "22325678", "2232"}) == "[line withheld]");
    CHECK(redact("code 2232", {psk, "22325678", "2232"}) == "[line withheld]");
    CHECK(redact("plain", {psk, "", "2232"}) == "plain");
}

// Barista's pairing: core/drh/pairing.cpp and backend_linux.cpp (BuildWpsPin, WritePairingHostapdConfig,
// WritePairingCredentialsBlob).
void test_pairing_mode() {
    using namespace drh_radio;
    const Mac ap{0xf8, 0x54, 0xf6, 0x7a, 0x5c, 0xae};
    CHECK(pairing_code(ap) == "2232");
    CHECK(pairing_code({0, 0, 0, 0, 0, 0x1e}) == "0132");
    CHECK(pairing_code({0, 0, 0, 0, 0, 0xff}) == "3333");
    CHECK(wps_pin("0132") == "01325678");
    CHECK(wps_checksum_pin("12345678") == "12345670");
    CHECK(wps_checksum_pin("01325678") == "01325676");
    CHECK(runtime_ssid(ap) == "WiiUf854f67a5cae");
    CHECK(pairing_ssid(ap, "2232") == "WiiUf854f67a5caf854f67a5cae_STA1");
    CHECK(pairing_ssid(ap, "2232").size() == 32);
    CHECK(pairing_ssid(ap, "0000") == "WiiUf854f67a5c0f854f67a5c00_STA1");

    const std::string psk = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    const Pairing pairing{ap, runtime_ssid(ap), psk, 36};
    std::string config = pairing_hostapd_config("wlp9s0", pairing, 36, "/run/x/cred.bin", "/run/x/ctrl");
    CHECK(config.find("interface=wlp9s0\n") == 0);
    for (const char *setting : {
             "driver=nl80211\n", "logger_stdout=-1\n", "logger_stdout_level=0\n", "ctrl_interface=/run/x/ctrl\n",
             "bssid=f8:54:f6:7a:5c:ae\n", "hw_mode=a\n", "channel=36\n", "beacon_int=100\n", "dtim_period=3\n",
             "macaddr_acl=0\n", "auth_algs=3\n", "wmm_enabled=1\n", "uapsd_advertisement_enabled=1\n",
             "wmm_ac_be_acm=0\n", "wmm_ac_be_aifs=2\n", "wmm_ac_be_cwmin=4\n", "wmm_ac_be_cwmax=5\n",
             "wmm_ac_be_txop_limit=47\n", "wmm_ac_bk_acm=0\n", "wmm_ac_bk_aifs=7\n", "wmm_ac_bk_cwmin=4\n",
             "wmm_ac_bk_cwmax=10\n", "wmm_ac_bk_txop_limit=0\n", "wmm_ac_vi_acm=0\n", "wmm_ac_vi_aifs=3\n",
             "wmm_ac_vi_cwmin=4\n", "wmm_ac_vi_cwmax=5\n", "wmm_ac_vi_txop_limit=94\n", "wmm_ac_vo_acm=0\n",
             "wmm_ac_vo_aifs=3\n", "wmm_ac_vo_cwmin=4\n", "wmm_ac_vo_cwmax=5\n", "wmm_ac_vo_txop_limit=47\n",
             "ieee80211n=1\n", "ssid=WiiUf854f67a5caf854f67a5cae_STA1\n", "ieee8021x=1\n", "eapol_version=1\n",
             "eap_server=1\n", "wps_state=2\n", "skip_cred_build=1\n", "extra_cred=/run/x/cred.bin\n",
             "wps_cred_processing=1\n", "uuid=22210203-0405-0607-0809-0a0b0c0d0e0f\n", "manufacturer=Broadcom\n",
             "model_name=SoftAP\n", "model_number=0\n", "serial_number=0\n", "device_type=6-a4c0e1f4-1\n",
             "device_name=WiiUf854f67a5cae\n", "os_version=80000000\n", "config_methods=label push_button\n",
             "vendor_elements=dd0800904c0700513206dd09001018020100040000\n"})
        CHECK(config.find(setting) != std::string::npos);
    CHECK(config.find("ignore_broadcast_ssid") == std::string::npos);
    CHECK(config.find(psk) == std::string::npos && config.find("wpa") == std::string::npos);
    CHECK(pairing_hostapd_config("wlp9s0", pairing, 6, "/c", "/d").find("hw_mode=g\nchannel=6\n") != std::string::npos);

    std::vector<uint8_t> expected{0x10, 0x0e, 0x00, 0x73,
                                  0x10, 0x26, 0x00, 0x01, 0x01,
                                  0x10, 0x45, 0x00, 0x10};
    for (char c : runtime_ssid(ap)) expected.push_back(uint8_t(c));
    expected.insert(expected.end(), {0x10, 0x03, 0x00, 0x02, 0x00, 0x20, 0x10, 0x0f, 0x00, 0x02, 0x00, 0x08, 0x10, 0x27, 0x00, 0x40});
    for (char c : psk) expected.push_back(uint8_t(c));
    expected.insert(expected.end(), {0x10, 0x20, 0x00, 0x06, 0xf8, 0x54, 0xf6, 0x7a, 0x5c, 0xae});
    CHECK(credential_blob(pairing) == expected);

    const uint8_t bytes[] = {0x00, 0x0f, 0xa5, 0xff};
    CHECK(hex_text(bytes, sizeof bytes) == "000fa5ff");
}

void test_save_pairing() {
    using namespace drh_radio;
    const Mac ap{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, pad{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff}, other{0x34, 0, 0, 0, 0, 1};
    const std::string psk(64, 'b');
    const std::string previous = "ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + psk +
        "\nchannel=149\ngamepad_mac=AA:BB:CC:DD:EE:FF\ngamepad_mac=bogus\ngamepad_name_aa:bb:cc:dd:ee:ff=Pad\nnote";
    Pairing loaded;
    CHECK(!parse_pairing(previous, loaded));
    std::string text = serialize_pairing(previous, loaded, {pad, other, other});
    CHECK(text == "gamepad_name_aa:bb:cc:dd:ee:ff=Pad\nnote\nap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + psk +
                      "\nchannel=149\ngamepad_mac=aa:bb:cc:dd:ee:ff\ngamepad_mac=34:00:00:00:00:01\n");
    Pairing read;
    CHECK(!parse_pairing(text, read));
    CHECK(read.ap_mac == ap && read.ssid == loaded.ssid && read.psk == psk && read.channel == 149);

    // A fresh pairing with no file before it.
    const Pairing fresh{pad, runtime_ssid(pad), std::string(64, 'c'), 36};
    text = serialize_pairing("", fresh, {other});
    CHECK(text == "ap_mac=aa:bb:cc:dd:ee:ff\nssid=WiiUaabbccddeeff\npsk=" + std::string(64, 'c') + "\nchannel=36\ngamepad_mac=34:00:00:00:00:01\n");
    CHECK(!parse_pairing(text, read) && read.ap_mac == pad);
    CHECK(serialize_pairing("", fresh, {}).find("gamepad_mac") == std::string::npos);

    // Lines without a value or without '=' never throw. Bare pairing keys and empty MACs are dropped.
    text = serialize_pairing("gamepad_mac\ngamepad_mac=\n=\nap_mac\n" + previous, loaded, {});
    CHECK(text.starts_with("=\ngamepad_name_aa:bb:cc:dd:ee:ff=Pad\nnote\nap_mac=02:11:22:33:44:55\n"));
    CHECK(text.ends_with("\nchannel=149\ngamepad_mac=aa:bb:cc:dd:ee:ff\n"));
    CHECK(parse_pairing("gamepad_mac\nap_mac\n=\n", read));
}

void write_text(const std::string &path, const std::string &text, mode_t mode = 0600) {
    std::filesystem::remove(path);
    std::ofstream(path) << text;
    chmod(path.c_str(), mode);
}

std::string read_text(const std::string &path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), {}};
}

// The saved pairing on disk, with this user standing in for root.
void test_load_pairing() {
    using namespace drh_radio;
    const uid_t me = getuid();
    const std::string dir = scratch_dir + "/drcd", path = dir + "/credentials.conf";
    const std::string good = "ap_mac=02:11:22:33:44:55\nssid=WiiU021122334455\npsk=" + std::string(64, 'a') + "\nchannel=149\n";
    Pairing pairing;
    bool missing = false;
    // Neither the directory nor the file: a candidate may be made.
    CHECK(!load_pairing(path, me, pairing, missing) && missing);
    std::filesystem::create_directory(dir);
    chmod(dir.c_str(), 0700);
    CHECK(!load_pairing(path, me, pairing, missing) && missing);

    write_text(path, good);
    CHECK(!load_pairing(path, me, pairing, missing) && !missing && pairing.channel == 149);
    // A file that exists but is unusable fails and is never taken for a missing one.
    for (const std::string &bad : {std::string(), std::string("ssid=WiiU021122334455\n"), "ap_mac=nonsense\n" + good.substr(25),
                                   good + "channel=x\n"}) {
        write_text(path, bad);
        missing = true;
        CHECK(load_pairing(path, me, pairing, missing) && !missing);
    }
    write_text(path, good, 0666);
    CHECK(load_pairing(path, me, pairing, missing) && !missing);
    write_text(path, good);
    CHECK(load_pairing(path, me + 1, pairing, missing) && !missing);
    std::filesystem::remove(path);
    std::filesystem::create_symlink(dir + "/elsewhere", path);
    write_text(dir + "/elsewhere", good);
    CHECK(load_pairing(path, me, pairing, missing) && !missing);
    std::filesystem::remove(path);
    CHECK(mkfifo(path.c_str(), 0600) == 0);
    CHECK(load_pairing(path, me, pairing, missing) && !missing);
    std::filesystem::remove(path);
    write_text(path, good);
    // The directory must be one only the owner can change.
    chmod(dir.c_str(), 0770);
    CHECK(load_pairing(path, me, pairing, missing) && !missing);
    chmod(dir.c_str(), 0700);
    const std::string linked = scratch_dir + "/drcd-link";
    std::filesystem::create_directory_symlink(dir, linked);
    CHECK(load_pairing(linked + "/credentials.conf", me, pairing, missing) && !missing);
    std::filesystem::remove(linked);

    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    std::string text;
    CHECK(!read_all(fd, text));
    close(fd);
    std::filesystem::remove_all(dir);
}

void test_store_pairing() {
    using namespace drh_radio;
    const uid_t me = getuid();
    const std::string dir = scratch_dir + "/drcd", path = dir + "/credentials.conf", backup = path + ".cafe-backup";
    const Mac ap{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, pad{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const Pairing pairing{ap, runtime_ssid(ap), std::string(64, 'a'), 36};
    auto mode = [](const std::string &p) {
        struct stat info{};
        lstat(p.c_str(), &info);
        return info.st_mode & 07777;
    };
    // No directory yet: it is made private, and there is nothing to back up.
    CHECK(!store_pairing(path, me, pairing, {pad}));
    CHECK(mode(dir) == 0700 && mode(path) == 0600 && !std::filesystem::exists(backup));
    Pairing read;
    bool missing = true;
    CHECK(!load_pairing(path, me, read, missing) && !missing && read.psk == pairing.psk);
    const std::string first = read_text(path) + "gamepad_name_aa:bb:cc:dd:ee:ff=Pad\n";
    write_text(path, first);
    // The first save over a file keeps it as the backup, once.
    CHECK(!store_pairing(path, me, pairing, {}));
    CHECK(read_text(backup) == first && mode(backup) == 0600);
    CHECK(read_text(path).find("gamepad_name_aa:bb:cc:dd:ee:ff=Pad\n") != std::string::npos);
    const std::string second = read_text(path);
    CHECK(!store_pairing(path, me, {ap, runtime_ssid(ap), std::string(64, 'b'), 36}, {}));
    CHECK(read_text(backup) == first && read_text(path) != second);
    write_text(path, second);

    // Anything else in the way fails without touching the saved file.
    auto refused = [&](const char *what) {
        const std::string before = read_text(path);
        if (!store_pairing(path, me, pairing, {pad})) {
            fprintf(stderr, "FAIL: saved over %s\n", what);
            ++failures;
        }
        CHECK(read_text(path) == before);
    };
    std::filesystem::remove(backup);
    std::filesystem::create_symlink(dir + "/elsewhere", backup);
    refused("a linked backup");
    CHECK(!std::filesystem::exists(dir + "/elsewhere"));
    std::filesystem::remove(backup);
    std::filesystem::create_directory(backup);
    refused("a backup that is a directory");
    std::filesystem::remove(backup);
    write_text(backup, first, 0666);
    refused("a backup others can write");
    // A backup cut short (an older build wrote it in place) is no copy to rely on.
    write_text(backup, "");
    refused("an empty backup");
    write_text(backup, first.substr(0, 30));
    refused("a partial backup");
    write_text(backup, first);

    write_text(path, second, 0666);
    refused("a file others can write");
    write_text(path, "ssid=WiiU021122334455\n");
    refused("a file with no ap_mac");
    write_text(path, second);
    CHECK(store_pairing(path, me + 1, pairing, {}));
    CHECK(read_text(path) == second);
    std::filesystem::remove(path);
    std::filesystem::create_symlink(dir + "/elsewhere", path);
    write_text(dir + "/elsewhere", second);
    refused("a linked file");
    CHECK(std::filesystem::is_symlink(path) && read_text(dir + "/elsewhere") == second);
    std::filesystem::remove(path);
    write_text(path, second);
    chmod(dir.c_str(), 0750 | 020);
    refused("a directory its group can write");
    chmod(dir.c_str(), 0700);
    const std::string linked = scratch_dir + "/drcd-link";
    std::filesystem::create_directory_symlink(dir, linked);
    CHECK(store_pairing(linked + "/credentials.conf", me, pairing, {}));
    std::filesystem::remove(linked);
    // No temporary file is left behind.
    CHECK(std::distance(std::filesystem::directory_iterator(dir), {}) == 3);  // file, backup, elsewhere
    std::filesystem::remove_all(dir);
}

void test_work_files() {
    using namespace drh_radio;
    // Nothing to clean up before the private directory exists, so never a path under /.
    CHECK(work_files("", "wlan0").empty());
    auto files = work_files("/run/cafe-drh-radio-abc", "wlan0");
    CHECK(files.size() == 5);
    for (const auto &path : files) CHECK(path.starts_with("/run/cafe-drh-radio-abc/") && path.size() > 24);
    CHECK(std::ranges::find(files, "/run/cafe-drh-radio-abc/control/wlan0") != files.end());
}

// The helper refuses the radio while Barista or another helper holds it. A fake /proc names the processes:
// by their executable, or by comm when the executable cannot be read (another user's process).
void test_owners() {
    using namespace drh_radio;
    const std::string proc = scratch_dir + "/proc";
    auto process = [&](int pid, const std::string &exe, const std::string &comm) {
        const std::string dir = proc + "/" + std::to_string(pid);
        std::filesystem::create_directories(dir);
        if (!exe.empty()) std::filesystem::create_symlink(exe, dir + "/exe");
        std::ofstream(dir + "/comm") << comm << "\n";
    };
    process(1, "/usr/lib/systemd/systemd", "systemd");
    process(2, "", "kthreadd");
    // This process is never its own rival.
    process(getpid(), "/usr/libexec/cafe-drh-radio", "cafe-drh-radio");
    std::filesystem::create_directories(proc + "/self");
    CHECK(!radio_owner({}, proc));
    const std::string socket = scratch_dir + "/drcd.sock";
    std::ofstream(socket) << "";
    CHECK(radio_owner({socket.c_str()}, proc) == "Barista already owns the radio");
    std::filesystem::remove(socket);

    process(40, "", "cafe-drh-radio");
    CHECK(radio_owner({}, proc) == "another radio helper is running");
    std::filesystem::remove_all(proc + "/40");
    for (const char *name : {"barista-hostapd", "barista-engine"}) {
        process(41, std::string("/usr/libexec/barista/") + name, "x");
        CHECK(radio_owner({}, proc) == "Barista already owns the radio");
        std::filesystem::remove_all(proc + "/41");
    }
    CHECK(!radio_owner({}, proc));
    std::filesystem::remove_all(proc);
}

void test_commands() {
    using namespace drh_radio;
    CHECK(parse_command("pair 600").kind == Command::Pair && parse_command("pair 600").seconds == 600);
    CHECK(parse_command("pair 1").kind == Command::Pair && parse_command("pair 3600").seconds == 3600);
    CHECK(parse_command("pair 0").kind == Command::None);
    CHECK(parse_command("pair 3601").kind == Command::None);
    CHECK(parse_command("pair 60x").kind == Command::None);
    CHECK(parse_command("pair").kind == Command::None);
    CHECK(parse_command("pair-stop").kind == Command::PairStop);
    CHECK(parse_command("pair-stop now").kind == Command::None);
    CHECK(parse_command("hello").kind == Command::None);
    CHECK(parse_command("").kind == Command::None);

    CHECK(pairing_event("wlp9s0: WPS-SUCCESS").kind == PairingEvent::Success);
    auto enrollee = pairing_event("wlp9s0: WPS-REG-SUCCESS aa:bb:cc:dd:ee:ff 12345678-9abc-def0-1234-56789abcdef0");
    CHECK(enrollee.kind == PairingEvent::Enrollee && enrollee.mac && mac_text(*enrollee.mac) == "aa:bb:cc:dd:ee:ff");
    enrollee = pairing_event("wlp9s0: AP-STA-CONNECTED aa:bb:cc:dd:ee:01");
    CHECK(enrollee.kind == PairingEvent::Enrollee && enrollee.mac && mac_text(*enrollee.mac) == "aa:bb:cc:dd:ee:01");
    CHECK(!pairing_event("wlp9s0: AP-STA-CONNECTED").mac);
    CHECK(pairing_event("wlp9s0: AP-DISABLED").kind == PairingEvent::Disabled);
    CHECK(pairing_event("wlp9s0: WPS-FAIL msg=8 config_error=18").kind == PairingEvent::None);
    CHECK(pairing_event("wlp9s0: AP-STA-DISCONNECTED aa:bb:cc:dd:ee:ff").kind == PairingEvent::None);
}

void test_hostapd() {
    using namespace drh_radio;
    HostapdStartup startup;
    CHECK(startup.observe("Channel 149 (not allowed for AP mode, NO-IR)") == HostapdStartup::Result::Waiting);
    CHECK(startup.observe("wlp9s0: AP-ENABLED") == HostapdStartup::Result::Ready);
    HostapdStartup failing;
    CHECK(failing.observe("wlp9s0: AP-DISABLED") == HostapdStartup::Result::Failed);
    CHECK(failing.failure("x") == "x");
    HostapdStartup blocked;
    blocked.observe("AP-NO-IR");
    CHECK(blocked.failure("x").find("no-IR") != std::string::npos);

    CHECK(hostapd_event("wlp9s0: AP-STA-CONNECTED aa:bb:cc:dd:ee:ff") == HostapdEvent::Connected);
    CHECK(hostapd_event("wlp9s0: AP-STA-DISCONNECTED aa:bb:cc:dd:ee:ff") == HostapdEvent::Disconnected);
    CHECK(hostapd_event("wlp9s0: AP-DISABLED") == HostapdEvent::ApDisabled);
    CHECK(hostapd_event("nl80211: Beacon set") == HostapdEvent::None);
    CHECK(hostapd_init_failure("Could not set channel for kernel driver"));
    CHECK(!hostapd_init_failure("wlp9s0: interface state UNINITIALIZED->ENABLED"));

    const std::string phy =
        "\t\tFrequencies:\n"
        "\t\t\t* 2437.0 MHz [6] (22.0 dBm)\n"
        "\t\t\t* 5180.0 MHz [36] (22.0 dBm)\n"
        "\t\t\t* 5260.0 MHz [52] (22.0 dBm) (no IR, radar detection)\n"
        "\t\t\t* 5745.0 MHz [149] (disabled)\n"
        "\t\t\t* 5955.0 MHz [1] (22.0 dBm)\n"
        "\tSupported interface modes:\n\t\t * managed\n\t\t * AP\n";
    CHECK(channel_state(phy, 36) == ChannelState::Usable);
    CHECK(channel_state(phy, 6) == ChannelState::Usable);
    CHECK(channel_state(phy, 52) == ChannelState::NoIr);
    CHECK(channel_state(phy, 149) == ChannelState::Unavailable);
    CHECK(channel_state(phy, 1) == ChannelState::Unavailable);  // 5955 MHz is 6 GHz channel 1
    CHECK(channel_state(phy, 165) == ChannelState::Unavailable);
    CHECK(supports_ap(phy) && !supports_ap("\t\t * managed\n"));

    CHECK(regulatory_country("global\ncountry 00: DFS-UNSET\n") == "00");
    CHECK(regulatory_country("global\ncountry US: DFS-FCC\n") == "US");
    CHECK(!regulatory_country("nothing"));
    CHECK(wiphy_index("Interface wlp9s0\n\tifindex 4\n\twiphy 12\n\ttype managed\n") == "12");
    CHECK(!wiphy_index("none"));
    CHECK(interface_type("Interface wlp9s0\n\twiphy 0\n\ttype managed\n\ttxpower 22\n") == "managed");
    const std::string listing = "phy#0\n\tInterface wlp9s0\n\t\ttype managed\nphy#1\n\tInterface wlan1\n\t\ttype AP\n";
    CHECK(ap_on_phy(listing, "1") && !ap_on_phy(listing, "0") && !ap_on_phy(listing, "2"));
}

void test_dhcp() {
    using namespace drh_radio;
    std::vector<uint8_t> discover(kDhcpHeader + 4, 0);
    discover[0] = 1, discover[1] = 1, discover[2] = 6;
    memcpy(&discover[4], "\x12\x34\x56\x78", 4);
    memcpy(&discover[28], "\xaa\xbb\xcc\xdd\xee\xff", 6);
    uint32_t cookie = htonl(kDhcpMagic);
    memcpy(&discover[kDhcpHeader], &cookie, 4);
    discover.insert(discover.end(), {53, 1, 1, 255});
    auto request = parse_dhcp(discover.data(), discover.size());
    CHECK(request && request->type == 1);
    auto reply = dhcp_reply(*request);
    CHECK(reply[0] == 2 && memcmp(&reply[4], "\x12\x34\x56\x78", 4) == 0);
    CHECK(reply[16] == 192 && reply[17] == 168 && reply[18] == 1 && reply[19] == 11);  // yiaddr
    CHECK(reply[20] == 192 && reply[21] == 168 && reply[22] == 1 && reply[23] == 10);  // siaddr
    CHECK(memcmp(&reply[28], "\xaa\xbb\xcc\xdd\xee\xff", 6) == 0);
    CHECK(reply[kDhcpHeader + 4] == 53 && reply[kDhcpHeader + 6] == 2);  // an offer
    discover[discover.size() - 2] = 3;
    CHECK(dhcp_reply(*parse_dhcp(discover.data(), discover.size()))[kDhcpHeader + 6] == 5);  // an ACK
    CHECK(!parse_dhcp(discover.data(), 100));
    discover[kDhcpHeader] = 0;
    CHECK(!parse_dhcp(discover.data(), discover.size()));
}

// Output and exit status of a shell command that runs only the helper's --dry-run.
int dry_run(const std::string &helper, const std::string &arguments, std::string &output) {
    FILE *pipe = popen((helper + " " + arguments + " 2>&1").c_str(), "r");
    char buffer[256];
    output.clear();
    while (size_t n = fread(buffer, 1, sizeof buffer, pipe)) output.append(buffer, n);
    int status = pclose(pipe);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void test_radiotap() {
    // Version 0, length 24, two presence words (TSFT, extended), padding to 16, then the TSF.
    uint8_t frame[32] = {0, 0, 24, 0, 0x01, 0, 0, 0x80, 0, 0, 0, 0, 0, 0, 0, 0,
                         0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01};
    CHECK(drh_radio::radiotap_tsf(frame, sizeof frame) == 0x0102030405060708ull);
    frame[4] = 0;  // no TSFT
    CHECK(!drh_radio::radiotap_tsf(frame, sizeof frame));
    frame[4] = 1;
    CHECK(!drh_radio::radiotap_tsf(frame, 20));  // header longer than the frame
}

void test_helper(const std::string &helper) {
    // A real socket owned by this user, as Cafe's would be.
    std::string path = scratch_dir + "/helper.sock";
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path.c_str(), path.size());
    CHECK(bind(listener, (sockaddr *)&address, sizeof address) == 0);
    std::string output;
    CHECK(dry_run(helper, "--interface wlp9s0 --country US --dry-run --socket " + path, output) == 0);
    CHECK(output.find("plan: add monitor interface cafetsf") != std::string::npos);
    CHECK(output.find("plan: start /usr/libexec/barista/barista-hostapd") != std::string::npos);
    CHECK(output.find("without one, a new pairing in memory") != std::string::npos);
    CHECK(output.find("plan: on 'pair <seconds>'") != std::string::npos);
    CHECK(output.find("credentials.conf.cafe-backup") != std::string::npos);
    CHECK(dry_run(helper, "--interface 'wl;x' --dry-run --socket " + path, output) == 2);
    CHECK(dry_run(helper, "--interface wlp9s0 --dry-run --socket " + path + "x", output) == 2);
    CHECK(dry_run(helper, "--interface wlp9s0 --dry-run --socket " + scratch_dir, output) == 2);
    CHECK(dry_run(helper, "--interface wlp9s0 --dry-run --channel 999 --socket " + path, output) == 2);
    close(listener);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--interface") return fake_helper(argc, argv);

    char pattern[] = "/tmp/drh-radio-test-XXXXXX";
    scratch_dir = mkdtemp(pattern);
    std::filesystem::create_directory(scratch_dir + "/run");
    setenv("XDG_RUNTIME_DIR", (scratch_dir + "/run").c_str(), 1);
    setenv("RECOMP_DRH_ELEVATE", "none", 1);
    setenv("RECOMP_DRH_HELPER", std::filesystem::read_symlink("/proc/self/exe").c_str(), 1);

    test_protocol();
    test_arguments();
    test_pairing();
    test_pairing_mode();
    test_save_pairing();
    test_load_pairing();
    test_store_pairing();
    test_work_files();
    test_owners();
    test_commands();
    test_hostapd();
    test_dhcp();
    test_radiotap();
    test_radio_pairing();
    test_radio();
    if (argc > 1) test_helper(argv[1]);
    std::filesystem::remove_all(scratch_dir);
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else fprintf(stderr, "drh_radio_test: ok\n");
    return failures != 0;
}
