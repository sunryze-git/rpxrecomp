// Host test of the GamePad radio without root or hardware: Cafe's side (runtime/drh_radio.cpp) against a
// fake helper, which is this program run with the helper's arguments, and the pure parts of the real helper
// (tools/drh-radio/logic.h). `drh_radio_test <cafe-drh-radio>` also runs the helper's --dry-run.
#include "../tools/drh-radio/logic.h"
#include "drh_radio.h"
#include <arpa/inet.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

void log_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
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
    char scratch[16];
    while (read(link, scratch, sizeof scratch) > 0) {}
    std::ofstream(getenv("FAKE_MARK")) << "closed\n";
    return 0;
}

struct Watch {
    std::mutex lock;
    std::vector<drh::RadioState> states;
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
    if (peer_uid == getuid() && std::string_view(mode) != "silent") CHECK(std::filesystem::exists(mark));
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
    CHECK(redact("wpa_psk=" + psk, psk) == "[line withheld]" && redact("plain", psk) == "plain");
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
    test_hostapd();
    test_dhcp();
    test_radiotap();
    test_radio();
    if (argc > 1) test_helper(argv[1]);
    std::filesystem::remove_all(scratch_dir);
    if (failures) fprintf(stderr, "%d failures\n", failures);
    else fprintf(stderr, "drh_radio_test: ok\n");
    return failures != 0;
}
