// cafe-drh-radio: the privileged half of Cafe's native GamePad link. It sets up the Wi-Fi adapter as the
// GamePad's access point (hostapd, DHCP, a monitor interface for the hardware TSF), hands Cafe the bound
// DRC sockets over its unix socket and reports station events until Cafe goes away. On Cafe's request it
// runs WPS pairing and saves the pairing. Run it as root through pkexec or sudo; Cafe runs the DRC protocol
// itself.
//
// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2: core/drh/server/backend_linux.cpp
// (adapter preparation, hostapd startup, WPS pairing, DHCP, media QoS, cleanup), core/drh/pairing.cpp and
// core/drh/runtime_transport.cpp (socket options, TSF monitor socket).
#include "logic.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/ether.h>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace drh_radio;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

void note(const std::string &text) { fprintf(stderr, "cafe-drh-radio: %s\n", text.c_str()); }

sigset_t g_blocked;

// Runs a tool without a shell; its output (stdout and stderr) goes to `output`.
bool capture(const std::vector<std::string> &args, std::string &output) {
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipes[0]);
        close(pipes[1]);
        return false;
    }
    if (pid == 0) {
        sigprocmask(SIG_UNBLOCK, &g_blocked, nullptr);
        dup2(pipes[1], 1);
        dup2(pipes[1], 2);
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(pipes[1]);
    char buffer[512];
    output.clear();
    for (ssize_t n; (n = read(pipes[0], buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR);)
        if (n > 0) output.append(buffer, n);
    close(pipes[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    while (!output.empty() && std::isspace((unsigned char)output.back())) output.pop_back();
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool iw(const std::vector<std::string> &args, std::string &output) {
    std::vector<std::string> command{"iw"};
    command.insert(command.end(), args.begin(), args.end());
    return capture(command, output);
}

// The requesting user is whoever pkexec or sudo ran us for.
std::optional<uid_t> requesting_uid() {
    for (const char *name : {"PKEXEC_UID", "SUDO_UID"})
        if (const char *value = getenv(name)) {
            unsigned long uid;
            auto [end, error] = std::from_chars(value, value + strlen(value), uid);
            if (error == std::errc{} && *end == 0 && uid != 0) return uid;
        }
    return std::nullopt;
}

// Root-owned all the way up, no symlinks, nothing writable by others.
bool trusted_executable(const std::string &path) {
    std::filesystem::path current;
    for (const auto &part : std::filesystem::path(path)) {
        current /= part;
        struct stat info;
        if (lstat(current.c_str(), &info) != 0 || S_ISLNK(info.st_mode) || info.st_uid != 0 || (info.st_mode & 022))
            return false;
    }
    return access(path.c_str(), X_OK) == 0;
}

bool process_named(std::initializer_list<std::string_view> names, bool others_only) {
    DIR *proc = opendir("/proc");
    if (!proc) return false;
    bool found = false;
    while (dirent *entry = readdir(proc)) {
        pid_t pid = atoi(entry->d_name);
        if (pid <= 0 || (others_only && pid == getpid())) continue;
        std::error_code ec;
        auto exe = std::filesystem::read_symlink("/proc/" + std::string(entry->d_name) + "/exe", ec);
        std::string name = ec ? "" : exe.filename().string();
        if (ec) {
            std::ifstream comm("/proc/" + std::string(entry->d_name) + "/comm");
            std::getline(comm, name);
        }
        if (std::ranges::find(names, std::string_view(name)) != names.end()) found = true;
    }
    closedir(proc);
    return found;
}

class Radio {
public:
    explicit Radio(Options options, uid_t uid) : opt_(std::move(options)), uid_(uid) {}
    ~Radio() {
        cleanup();
        if (link_ >= 0) close(link_);
        if (signals_ >= 0) close(signals_);
    }

    int run() {
        sigemptyset(&g_blocked);
        for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaddset(&g_blocked, sig);
        sigprocmask(SIG_BLOCK, &g_blocked, nullptr);
        signals_ = signalfd(-1, &g_blocked, SFD_CLOEXEC | SFD_NONBLOCK);
        control_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (signals_ < 0 || control_ < 0 || !connect_cafe()) return 1;
        bool ok = start();
        if (ok) serve();
        else if (!stop_) event("error " + error_);
        cleanup();
        event("stopped");
        return ok ? 0 : 1;
    }

private:
    Options opt_;
    uid_t uid_;
    Pairing pairing_;
    int channel_ = 0;
    std::string error_, wiphy_, work_dir_, config_path_, line_buffer_, country_requested_, country_before_;
    // Pairing: the code and both WPS PINs are secrets like the PSK.
    std::string code_, pin_, checksum_pin_, link_buffer_, pair_config_path_, blob_path_, control_dir_, client_path_;
    std::deque<Command> commands_;
    std::vector<Mac> gamepads_;
    bool unpaired_ = false;
    int link_ = -1, signals_ = -1, control_ = -1, dhcp_ = -1, hostapd_out_ = -1, monitor_ = -1, tsf_ = -1;
    pid_t hostapd_ = -1;
    bool stop_ = false, cleaned_ = false, nm_claimed_ = false, saved_ = false, monitor_made_ = false,
         tidconf_ = false, rts_ = false, bitrates_ = false, ap_up_ = false;
    bool was_up_ = false;
    int saved_mtu_ = 1500;
    Mac saved_mac_{};

    void event(const std::string &text) {
        std::string line = text;
        std::ranges::replace(line, '\n', ' ');
        line += '\n';
        if (link_ >= 0) (void)send(link_, line.data(), line.size(), MSG_NOSIGNAL);
    }

    bool fail(const std::string &message) {
        error_ = message;
        note(message);
        return false;
    }

    bool connect_cafe() {
        struct stat info;
        if (lstat(opt_.socket.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) || info.st_uid != uid_) {
            note("the socket is not a socket owned by the requesting user");
            return false;
        }
        link_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        memcpy(address.sun_path, opt_.socket.c_str(), opt_.socket.size());
        ucred peer{};
        socklen_t length = sizeof peer;
        if (link_ < 0 || connect(link_, (sockaddr *)&address, sizeof address) != 0 ||
            getsockopt(link_, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 || peer.uid != uid_) {
            note("cannot connect to Cafe's socket");
            if (link_ >= 0) close(link_);
            link_ = -1;
            return false;
        }
        return true;
    }

    // Cafe closing the socket or a signal ends the session. Command lines are queued.
    bool poll_stop(int timeout_ms) {
        pollfd fds[2] = {{signals_, POLLIN, 0}, {link_, POLLIN, 0}};
        if (poll(fds, 2, timeout_ms) > 0) {
            if (fds[0].revents) stop_ = true;
            if (fds[1].revents) {
                char buffer[256];
                ssize_t n = read(link_, buffer, sizeof buffer);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) stop_ = true;
                if (n > 0) link_buffer_.append(buffer, n);
                for (size_t end; (end = link_buffer_.find('\n')) != std::string::npos; link_buffer_.erase(0, end + 1))
                    if (Command command = parse_command(std::string_view(link_buffer_).substr(0, end)); command.kind != Command::None)
                        commands_.push_back(command);
                if (link_buffer_.size() > 4096) link_buffer_.clear();
            }
        }
        return stop_;
    }

    bool pause(std::chrono::milliseconds duration) {
        for (auto end = Clock::now() + duration; !stop_ && Clock::now() < end;)
            poll_stop(std::max<int>(1, std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count()));
        return !stop_;
    }

    bool start() {
        if (!trusted_executable(opt_.hostapd)) return fail("hostapd is not a root-owned executable");
        if (!check_free() || !load_pairing() || !check_adapter()) return false;
        code_ = pairing_code(pairing_.ap_mac);
        pin_ = wps_pin(code_);
        checksum_pin_ = wps_checksum_pin(pin_);
        note("preparing the adapter");
        if (!prepare_interface()) return false;
        make_monitor();
        if (!write_config() || !start_ap(true)) return false;
        if (!configure_network() || !open_dhcp()) return false;
        configure_qos();
        event("ap " + mac_text(pairing_.ap_mac));
        if (unpaired_) event("unpaired");
        return send_sockets();
    }

    bool check_free() {
        std::string out;
        for (auto path : {"/sys/class/net/drcdtsf", "/tmp/drcd.sock"})
            if (access(path, F_OK) == 0) return fail("Barista already owns the radio");
        if (process_named({"barista-engine", "barista-hostapd"}, false)) return fail("Barista already owns the radio");
        if (process_named({"cafe-drh-radio"}, true)) return fail("another radio helper is running");
        if (access(("/sys/class/net/" + std::string(kMonitorName)).c_str(), F_OK) == 0)
            return fail("the monitor interface name is already in use");
        if (!iw({"dev", opt_.interface, "info"}, out)) return fail("cannot inspect " + opt_.interface);
        auto wiphy = wiphy_index(out);
        if (!wiphy) return fail("cannot find the PHY of " + opt_.interface);
        wiphy_ = *wiphy;
        if (std::string type = interface_type(out); type != "managed") return fail(opt_.interface + " is in " + type + " mode");
        if (!iw({"dev"}, out) || ap_on_phy(out, wiphy_)) return fail("an access point is already running on the adapter");
        // The adapter must be dedicated to the GamePad: never take down a connection in use.
        if (capture({"nmcli", "-g", "GENERAL.STATE", "device", "show", opt_.interface}, out) && out.starts_with("100"))
            return fail(opt_.interface + " is connected to a network; use a dedicated adapter");
        std::ifstream routes("/proc/net/route");
        for (std::string name, destination, rest; routes >> name >> destination && std::getline(routes, rest);)
            if (name == opt_.interface && destination == "00000000")
                return fail(opt_.interface + " carries the default route; use a dedicated adapter");
        return true;
    }

    // A missing pairing gives a candidate; a saved file that is wrong in any other way is left alone.
    bool load_pairing() {
        int fd = open(std::string(kCredentialsPath).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT) return make_candidate();
        struct stat info;
        if (fd < 0 || fstat(fd, &info) != 0 || info.st_uid != 0 || (info.st_mode & 022)) {
            if (fd >= 0) close(fd);
            return fail("the saved pairing is not a root-owned file that only root can write");
        }
        std::string text = read_all(fd);
        close(fd);
        if (auto problem = parse_pairing(text, pairing_)) return *problem == kNoPairing ? make_candidate() : fail(*problem);
        channel_ = opt_.channel ? opt_.channel : pairing_.channel;
        return true;
    }

    // Kept in memory and saved only after a GamePad pairs with it.
    bool make_candidate() {
        ifreq hwaddr = request(opt_.interface);
        Mac mac;
        uint8_t key[32];
        if (ioctl(control_, SIOCGIFHWADDR, &hwaddr) != 0) return fail("cannot read the MAC address of " + opt_.interface);
        memcpy(mac.data(), hwaddr.ifr_hwaddr.sa_data, mac.size());
        if ((mac[0] & 1) || mac == Mac{}) return fail(opt_.interface + " has no usable MAC address");
        if (getrandom(key, sizeof key, 0) != (ssize_t)sizeof key) return fail("cannot generate a key");
        channel_ = opt_.channel ? opt_.channel : 36;
        pairing_ = {mac, runtime_ssid(mac), hex_text(key, sizeof key), channel_};
        unpaired_ = true;
        note("no saved pairing; a new one is used until a GamePad pairs");
        return true;
    }

    static std::string read_all(int fd) {
        std::string text;
        char buffer[1024];
        for (ssize_t n; (n = read(fd, buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR);)
            if (n > 0) text.append(buffer, n);
        return text;
    }

    static bool write_all(int fd, std::string_view data) {
        for (size_t done = 0; done < data.size();) {
            ssize_t n = write(fd, data.data() + done, data.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += n;
        }
        return true;
    }

    bool write_private(const std::string &path, std::string_view data) {
        unlink(path.c_str());
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        bool ok = fd >= 0 && write_all(fd, data);
        if (fd >= 0) close(fd);
        return ok;
    }

    bool check_adapter() {
        std::string out;
        if (!iw({"phy", "phy" + wiphy_, "info"}, out)) return fail("cannot inspect the adapter's capabilities");
        if (!supports_ap(out)) return fail("the adapter cannot run an access point");
        auto state = channel_state(out, channel_);
        if (state == ChannelState::NoIr && !opt_.country.empty() && set_country()) {
            iw({"phy", "phy" + wiphy_, "info"}, out);
            state = channel_state(out, channel_);
        }
        if (state == ChannelState::NoIr) return fail("the regulatory domain marks channel " + std::to_string(channel_) + " no-IR; pass --country");
        if (state != ChannelState::Usable) return fail("channel " + std::to_string(channel_) + " is not available");
        return true;
    }

    // Only the world domain is replaced, and only restored if it is still ours.
    bool set_country() {
        std::string out;
        if (!iw({"reg", "get"}, out) || regulatory_country(out) != "00") return false;
        if (!iw({"reg", "set", opt_.country}, out)) return false;
        country_before_ = "00";
        country_requested_ = opt_.country;
        note("regulatory country set to " + opt_.country);
        pause(250ms);
        return true;
    }

    void restore_country() {
        if (country_before_.empty()) return;
        std::string out;
        if (iw({"reg", "get"}, out) && regulatory_country(out) == country_requested_) iw({"reg", "set", country_before_}, out);
        country_before_.clear();
    }

    ifreq request(const std::string &name) const {
        ifreq ifr{};
        snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name.c_str());
        return ifr;
    }

    bool set_up(const std::string &name, bool up) {
        ifreq ifr = request(name);
        if (ioctl(control_, SIOCGIFFLAGS, &ifr) != 0) return false;
        ifr.ifr_flags = up ? (ifr.ifr_flags | IFF_UP) : (ifr.ifr_flags & ~IFF_UP);
        return ioctl(control_, SIOCSIFFLAGS, &ifr) == 0;
    }

    bool set_mac(const Mac &mac) {
        ifreq ifr = request(opt_.interface);
        ifr.ifr_hwaddr.sa_family = ARPHRD_ETHER;
        memcpy(ifr.ifr_hwaddr.sa_data, mac.data(), mac.size());
        return ioctl(control_, SIOCSIFHWADDR, &ifr) == 0;
    }

    void remove_console_address() {
        ifreq ifr = request(opt_.interface);
        auto *address = reinterpret_cast<sockaddr_in *>(&ifr.ifr_addr);
        address->sin_family = AF_INET;
        inet_pton(AF_INET, std::string(kConsoleIp).c_str(), &address->sin_addr);
        ioctl(control_, SIOCDIFADDR, &ifr);
    }

    // Barista's order: release the interface from NetworkManager, take it down, drop a stale session
    // address, set it to managed type and give it the AP's MAC.
    bool prepare_interface() {
        ifreq flags = request(opt_.interface), hwaddr = request(opt_.interface), mtu = request(opt_.interface);
        if (ioctl(control_, SIOCGIFFLAGS, &flags) != 0 || ioctl(control_, SIOCGIFHWADDR, &hwaddr) != 0)
            return fail("cannot read the state of " + opt_.interface);
        was_up_ = flags.ifr_flags & IFF_UP;
        memcpy(saved_mac_.data(), hwaddr.ifr_hwaddr.sa_data, 6);
        if (ioctl(control_, SIOCGIFMTU, &mtu) == 0) saved_mtu_ = mtu.ifr_mtu;
        saved_ = true;

        std::string out;
        bool managed = !(capture({"nmcli", "-g", "GENERAL.NM-MANAGED", "device", "show", opt_.interface}, out) && out == "no");
        if (managed && capture({"nmcli", "device", "set", opt_.interface, "managed", "no"}, out)) {
            nm_claimed_ = true;
            // Some adapters report the PHY busy for a moment after NetworkManager lets go.
            if (!pause(5250ms)) return fail("cancelled");
        }
        if (!set_up(opt_.interface, false)) return fail("cannot bring " + opt_.interface + " down");
        remove_console_address();
        if (!iw({"dev", opt_.interface, "set", "type", "managed"}, out)) return fail("cannot set the interface type: " + out);
        if (!set_mac(pairing_.ap_mac)) return fail("cannot set the AP MAC address");
        return true;
    }

    // The monitor must exist before hostapd starts: on mt7921e, adding it to a running AP breaks the
    // association. Without it the media clock falls back to transport time, so a failure is not fatal.
    void make_monitor() {
        std::string out;
        const std::string name(kMonitorName);
        if (!iw({"dev", opt_.interface, "interface", "add", name, "type", "monitor", "flags", "none"}, out)) {
            note("no TSF monitor interface: " + out);
            return;
        }
        monitor_made_ = true;
        if (!set_up(name, true)) {
            note("cannot bring the TSF monitor interface up");
            drop_monitor();
        }
    }

    void drop_monitor() {
        if (!monitor_made_) return;
        std::string out;
        iw({"dev", std::string(kMonitorName), "del"}, out);
        monitor_made_ = false;
    }

    bool write_config() {
        char dir[] = "/run/cafe-drh-radio-XXXXXX";
        if (!mkdtemp(dir)) return fail("cannot create a private directory");
        work_dir_ = dir;
        config_path_ = work_dir_ + "/hostapd.conf";
        pair_config_path_ = work_dir_ + "/pairing.conf";
        blob_path_ = work_dir_ + "/credential.bin";
        control_dir_ = work_dir_ + "/control";
        client_path_ = work_dir_ + "/control-client";
        return write_private(config_path_, hostapd_config(opt_.interface, pairing_, channel_)) ||
               fail("cannot write the hostapd config");
    }

    // Cafe hears ap-enabled only for the first start; a restart after pairing reports the pairing result.
    bool start_ap(bool announce) {
        for (int attempt = 1; attempt <= 3; ++attempt) {
            if (!launch_hostapd(config_path_)) return false;
            if (wait_enabled(20s)) {
                ap_up_ = true;
                if (announce) event("ap-enabled");
                return true;
            }
            note("access point attempt " + std::to_string(attempt) + " failed: " + error_);
            stop_hostapd();
            if (stop_ || attempt == 3) return false;
            std::string out;
            if (!set_up(opt_.interface, false) || !iw({"dev", opt_.interface, "set", "type", "managed"}, out) || !set_mac(pairing_.ap_mac))
                return fail("cannot reset the interface for another attempt");
            if (!pause(750ms * attempt)) return false;
        }
        return false;
    }

    bool launch_hostapd(const std::string &config) {
        int pipes[2];
        if (pipe2(pipes, O_CLOEXEC) != 0) return fail("pipe failed");
        fcntl(pipes[0], F_SETFL, O_NONBLOCK);
        pid_t pid = fork();
        if (pid < 0) {
            close(pipes[0]);
            close(pipes[1]);
            return fail("fork failed");
        }
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            sigprocmask(SIG_UNBLOCK, &g_blocked, nullptr);
            int null = open("/dev/null", O_RDONLY);
            dup2(null, 0);
            dup2(pipes[1], 1);
            dup2(pipes[1], 2);
            execl(opt_.hostapd.c_str(), opt_.hostapd.c_str(), "-dd", config.c_str(), (char *)nullptr);
            _exit(127);
        }
        close(pipes[1]);
        hostapd_ = pid;
        hostapd_out_ = pipes[0];
        line_buffer_.clear();
        return true;
    }

    // Reads hostapd's output; calls `handle` for each line until it returns true.
    template <class F> bool read_lines(F handle) {
        char buffer[4096];
        ssize_t n;
        while ((n = read(hostapd_out_, buffer, sizeof buffer)) > 0) {
            line_buffer_.append(buffer, n);
            if (line_buffer_.size() > 1 << 20) line_buffer_.clear();
        }
        const bool eof = n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
        for (size_t end; (end = line_buffer_.find('\n')) != std::string::npos;) {
            std::string line = line_buffer_.substr(0, end);
            line_buffer_.erase(0, end + 1);
            if (handle(line)) return true;
        }
        if (eof) error_ = "hostapd exited";
        return false;
    }

    bool wait_enabled(std::chrono::seconds timeout) {
        HostapdStartup startup;
        std::string last_error;
        bool ready = false;
        auto handle = [&](const std::string &line) {
            auto result = startup.observe(line);
            if (result == HostapdStartup::Result::Ready) return ready = true;
            if (result == HostapdStartup::Result::Failed || hostapd_init_failure(line)) {
                last_error = result == HostapdStartup::Result::Failed ? "hostapd disabled the access point"
                                                                      : "hostapd failed: " + redact(line, {pairing_.psk, pin_, checksum_pin_, code_});
                return true;
            }
            return false;
        };
        for (auto end = Clock::now() + timeout; Clock::now() < end;) {
            pollfd fds[3] = {{signals_, POLLIN, 0}, {link_, POLLIN, 0}, {hostapd_out_, POLLIN, 0}};
            poll(fds, 3, 250);
            if (fds[0].revents || fds[1].revents) {
                poll_stop(0);
                if (stop_) return error_ = "cancelled", false;
            }
            error_.clear();
            if (read_lines(handle)) {
                if (!ready) error_ = startup.failure(last_error);
                return ready;
            }
            if (!error_.empty()) return error_ = startup.failure("hostapd exited before the access point was enabled"), false;
        }
        return error_ = startup.failure("timed out waiting for the access point"), false;
    }

    void stop_hostapd() {
        if (hostapd_ > 0) {
            int status = 0;
            if (waitpid(hostapd_, &status, WNOHANG) == 0) {
                kill(hostapd_, SIGTERM);
                for (int i = 0; i < 30 && waitpid(hostapd_, &status, WNOHANG) == 0; ++i) std::this_thread::sleep_for(100ms);
                if (kill(hostapd_, 0) == 0 && waitpid(hostapd_, &status, WNOHANG) == 0) {
                    kill(hostapd_, SIGKILL);
                    while (waitpid(hostapd_, &status, 0) < 0 && errno == EINTR) {}
                }
            }
            hostapd_ = -1;
        }
        if (hostapd_out_ >= 0) close(hostapd_out_);
        hostapd_out_ = -1;
        ap_up_ = false;
    }

    bool configure_network() {
        auto set_address = [&](unsigned long what, std::string_view text) {
            ifreq ifr = request(opt_.interface);
            auto *address = reinterpret_cast<sockaddr_in *>(&ifr.ifr_addr);
            address->sin_family = AF_INET;
            inet_pton(AF_INET, std::string(text).c_str(), &address->sin_addr);
            return ioctl(control_, what, &ifr) == 0;
        };
        ifreq mtu = request(opt_.interface);
        mtu.ifr_mtu = kMtu;
        if (!set_address(SIOCSIFADDR, kConsoleIp) || !set_address(SIOCSIFNETMASK, "255.255.255.0") ||
            ioctl(control_, SIOCSIFMTU, &mtu) != 0)
            return fail("cannot configure " + std::string(kConsoleIp) + "/24 on " + opt_.interface);
        return true;
    }

    // Clients without an address send to the limited broadcast, so the wildcard bind is limited to the
    // interface instead.
    bool open_dhcp() {
        dhcp_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
        int one = 1;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(67);
        if (dhcp_ < 0 || setsockopt(dhcp_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
            setsockopt(dhcp_, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) != 0 ||
            setsockopt(dhcp_, SOL_SOCKET, SO_BINDTODEVICE, opt_.interface.c_str(), opt_.interface.size() + 1) != 0 ||
            bind(dhcp_, (sockaddr *)&address, sizeof address) != 0)
            return fail(std::string("cannot open the DHCP socket: ") + strerror(errno));
        return true;
    }

    void serve_dhcp() {
        uint8_t packet[2048];
        for (ssize_t n; (n = recv(dhcp_, packet, sizeof packet, 0)) > 0;) {
            auto request = parse_dhcp(packet, n);
            if (!request || (request->type != 1 && request->type != 3)) continue;
            auto reply = dhcp_reply(*request);
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(68);
            inet_pton(AF_INET, std::string(kBroadcastIp).c_str(), &to.sin_addr);
            sendto(dhcp_, reply.data(), reply.size(), 0, (sockaddr *)&to, sizeof to);
        }
    }

    // Prioritise the media TID with RTS/CTS and fix the TX rate, best effort as in Barista.
    void configure_qos() {
        std::string out;
        if (iw({"dev", opt_.interface, "set", "tidconf", "tids", "0x20", "rtscts", "on"}, out)) tidconf_ = true;
        else if (iw({"phy", "phy" + wiphy_, "set", "rts", "0"}, out)) rts_ = true;
        if (iw({"dev", opt_.interface, "set", "bitrates", "ht-mcs-5", "6", "lgi-5"}, out)) bitrates_ = true;
    }

    void restore_qos() {
        std::string out;
        if (tidconf_) iw({"dev", opt_.interface, "set", "tidconf", "tids", "0x20", "rtscts", "off"}, out);
        if (rts_) iw({"phy", "phy" + wiphy_, "set", "rts", "off"}, out);
        if (bitrates_) iw({"dev", opt_.interface, "set", "bitrates"}, out);
        tidconf_ = rts_ = bitrates_ = false;
    }

    int udp_socket(uint16_t port, bool media) {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
        int one = 1, priority = 5, tos = 0xa0;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        inet_pton(AF_INET, std::string(kConsoleIp).c_str(), &address.sin_addr);
        if (fd >= 0 &&
            (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
             (media && (setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &priority, sizeof priority) != 0 ||
                        setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos) != 0)) ||
             setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, opt_.interface.c_str(), opt_.interface.size() + 1) != 0 ||
             bind(fd, (sockaddr *)&address, sizeof address) != 0)) {
            close(fd);
            fd = -1;
        }
        return fd;
    }

    // The raw monitor socket stays here; Cafe gets only the samples (drh::TsfSample) over a socket pair.
    int tsf_socket() {
        unsigned index = if_nametoindex(std::string(kMonitorName).c_str());
        if (!monitor_made_ || index == 0) return -1;
        int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_ALL)), on = 1;
        sockaddr_ll address{};
        address.sll_family = AF_PACKET;
        address.sll_protocol = htons(ETH_P_ALL);
        address.sll_ifindex = index;
        int pair[2];
        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof on) != 0 ||
            bind(fd, (sockaddr *)&address, sizeof address) != 0 ||
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) {
            if (fd >= 0) close(fd);
            return -1;
        }
        monitor_ = fd;
        tsf_ = pair[0];
        return pair[1];
    }

    void relay_tsf() {
        uint8_t packet[512];
        for (int n = 0; n < 64; ++n) {
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(timespec))]{};
            iovec buffer{packet, sizeof packet};
            msghdr message{};
            message.msg_iov = &buffer;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof control;
            // Only the radiotap header matters, so a truncated frame is fine.
            ssize_t size = recvmsg(monitor_, &message, 0);
            if (size < 0 && errno == EINTR) continue;
            if (size <= 0) return;
            cmsghdr *header = CMSG_FIRSTHDR(&message);
            if (!header || header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_TIMESTAMPNS) continue;
            timespec received;
            memcpy(&received, CMSG_DATA(header), sizeof received);
            auto tsf = radiotap_tsf(packet, size_t(size));
            if (!tsf) continue;
            struct { int64_t received_ns; uint64_t tsf; } sample{int64_t(received.tv_sec) * 1000000000 + received.tv_nsec, *tsf};
            if (send(tsf_, &sample, sizeof sample, MSG_NOSIGNAL) < 0 && errno != EAGAIN) {
                close(monitor_);
                monitor_ = -1;
                return;
            }
        }
    }

    // One message carries the sockets in the order of drh::Sockets; the TSF socket is left out when there
    // is no monitor interface.
    bool send_sockets() {
        std::vector<int> fds;
        for (size_t i = 0; i < kPorts.size(); ++i) {
            int fd = udp_socket(kPorts[i], i == 1 || i == 2);
            if (fd < 0) {
                for (int made : fds) close(made);
                return fail("cannot bind " + std::string(kConsoleIp) + ":" + std::to_string(kPorts[i]));
            }
            fds.push_back(fd);
        }
        if (int tsf = tsf_socket(); tsf >= 0) fds.push_back(tsf);
        else note("the TSF socket is unavailable");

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
        bool sent = sendmsg(link_, &message, MSG_NOSIGNAL) == (ssize_t)data.iov_len;
        for (int fd : fds) close(fd);
        return sent || fail("cannot send the sockets to Cafe");
    }

    void serve() {
        note("serving the GamePad link");
        auto handle = [&](const std::string &line) {
            switch (hostapd_event(line)) {
            case HostapdEvent::Connected: event("station-connected"); break;
            case HostapdEvent::Disconnected: event("station-disconnected"); break;
            case HostapdEvent::ApDisabled: error_ = "the access point was disabled"; return true;
            default: break;
            }
            return false;
        };
        error_.clear();
        while (!stop_) {
            if (read_lines(handle) || !error_.empty()) {
                event("error " + error_);
                return;
            }
            while (!commands_.empty() && !stop_) {
                Command command = commands_.front();
                commands_.pop_front();
                if (command.kind != Command::Pair) continue;
                if (!pair(command.seconds)) {
                    if (!stop_) event("error " + error_);
                    return;
                }
            }
            if (stop_) break;
            pollfd fds[5] = {{signals_, POLLIN, 0}, {link_, POLLIN, 0}, {hostapd_out_, POLLIN, 0}, {dhcp_, POLLIN, 0},
                             {monitor_, POLLIN, 0}};
            poll(fds, 5, -1);
            if (fds[0].revents || fds[1].revents) poll_stop(0);
            if (fds[3].revents) serve_dhcp();
            if (fds[4].revents) relay_tsf();
        }
    }

    // Barista's pairing: a WPS registrar on the AP's BSSID hands the GamePad the runtime credentials. The
    // address, DHCP, the monitor and Cafe's sockets stay. False when the access point cannot come back.
    bool pair(int seconds) {
        note("pairing started");
        stop_hostapd();
        std::string outcome = run_pairing(seconds);
        stop_hostapd();
        for (const auto &path : {pair_config_path_, blob_path_, client_path_}) unlink(path.c_str());
        if (stop_) return false;
        if (outcome == "paired" && !save_pairing()) outcome = "pair-failed cannot save the pairing: " + error_;
        if (!start_ap(false)) return false;
        note(outcome == "paired" ? "paired a GamePad" : "pairing ended: " + outcome);
        event(outcome);
        return true;
    }

    std::string run_pairing(int seconds) {
        auto blob = credential_blob(pairing_);
        if (!write_private(blob_path_, {(const char *)blob.data(), blob.size()}) ||
            !write_private(pair_config_path_, pairing_hostapd_config(opt_.interface, pairing_, channel_, blob_path_, control_dir_)))
            return "pair-failed cannot write the pairing files";
        if (!launch_hostapd(pair_config_path_) || !wait_enabled(20s) || !arm_wps(seconds)) return "pair-failed " + error_;
        event("pairing " + code_);
        gamepads_.clear();
        std::string outcome;
        auto handle = [&](const std::string &line) {
            auto found = pairing_event(line);
            if (found.kind == PairingEvent::Enrollee && found.mac) gamepads_.push_back(*found.mac);
            else if (found.kind == PairingEvent::Success) outcome = "paired";
            else if (found.kind == PairingEvent::Disabled) outcome = "pair-failed the pairing access point was disabled";
            return !outcome.empty();
        };
        for (auto deadline = Clock::now() + std::chrono::seconds(seconds + 1); !stop_;) {
            error_.clear();
            if (read_lines(handle)) return outcome;
            if (!error_.empty()) return "pair-failed " + error_;
            while (!commands_.empty()) {
                Command command = commands_.front();
                commands_.pop_front();
                if (command.kind == Command::PairStop) {
                    std::string reply;
                    control("WPS_CANCEL", reply);
                    return "pair-stopped";
                }
                event("pair-failed busy");
            }
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) return "pair-timeout";
            pollfd fds[5] = {{signals_, POLLIN, 0}, {link_, POLLIN, 0}, {hostapd_out_, POLLIN, 0}, {dhcp_, POLLIN, 0},
                             {monitor_, POLLIN, 0}};
            poll(fds, 5, int(left));
            if (fds[0].revents || fds[1].revents) poll_stop(0);
            if (fds[3].revents) serve_dhcp();
            if (fds[4].revents) relay_tsf();
        }
        return "pair-stopped";
    }

    // Barista's ArmWpsPinAny: the PIN as the guest builds it, then once with a valid WPS checksum.
    bool arm_wps(int seconds) {
        std::string reply;
        for (const std::string &pin : {pin_, checksum_pin_}) {
            if (!control("WPS_PIN any " + pin + " " + std::to_string(seconds), reply)) return false;
            if (reply.find("FAIL") == std::string::npos) return true;
            if (checksum_pin_ == pin_) break;
        }
        return fail("hostapd refused the WPS PIN");
    }

    // One request on hostapd's control socket. The reply is never logged: it can carry the PIN.
    bool control(const std::string &command, std::string &reply) {
        const std::string server = control_dir_ + "/" + opt_.interface;
        sockaddr_un local{}, remote{};
        local.sun_family = remote.sun_family = AF_UNIX;
        memcpy(local.sun_path, client_path_.c_str(), client_path_.size());
        memcpy(remote.sun_path, server.c_str(), server.size());
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (attempt && !pause(100ms)) return fail("cancelled");
            unlink(client_path_.c_str());
            int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            pollfd ready{fd, POLLIN, 0};
            char buffer[256];
            ssize_t n = -1;
            if (fd >= 0 && bind(fd, (sockaddr *)&local, sizeof local) == 0 && connect(fd, (sockaddr *)&remote, sizeof remote) == 0 &&
                send(fd, command.data(), command.size(), 0) == (ssize_t)command.size() && poll(&ready, 1, 1000) > 0)
                n = recv(fd, buffer, sizeof buffer, 0);
            if (fd >= 0) close(fd);
            unlink(client_path_.c_str());
            if (n > 0) {
                reply.assign(buffer, n);
                return true;
            }
        }
        return fail("no answer from hostapd's control socket");
    }

    // The first save keeps the old file as a backup. The new file replaces it atomically.
    bool save_pairing() {
        const std::string path(kCredentialsPath), directory = path.substr(0, path.rfind('/')), backup = path + ".cafe-backup";
        if (mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) return fail("cannot create " + directory);
        std::string previous;
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 && errno != ENOENT) return fail("cannot read " + path);
        if (fd >= 0) {
            previous = read_all(fd);
            close(fd);
            int copy = open(backup.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (copy < 0 && errno != EEXIST) return fail("cannot create " + backup);
            if (copy >= 0) {
                bool ok = write_all(copy, previous) && fsync(copy) == 0;
                close(copy);
                if (!ok) return unlink(backup.c_str()), fail("cannot write " + backup);
            }
        }
        Pairing saved = pairing_;
        saved.channel = channel_;
        std::string temporary = path + ".XXXXXX";
        fd = mkostemp(temporary.data(), O_CLOEXEC);
        if (fd < 0) return fail("cannot create a file in " + directory);
        bool ok = fchmod(fd, 0600) == 0 && write_all(fd, serialize_pairing(previous, saved, gamepads_)) && fsync(fd) == 0;
        ok = close(fd) == 0 && ok && rename(temporary.c_str(), path.c_str()) == 0;
        if (!ok) return unlink(temporary.c_str()), fail("cannot write " + path);
        if (int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); dir >= 0) {
            fsync(dir);
            close(dir);
        }
        unpaired_ = false;
        return true;
    }

    // Idempotent. Undoes only what this run did, in Barista's order.
    void cleanup() {
        if (std::exchange(cleaned_, true)) return;
        for (int *fd : {&monitor_, &tsf_})
            if (*fd >= 0) close(std::exchange(*fd, -1));
        drop_monitor();
        if (dhcp_ >= 0) close(dhcp_);
        dhcp_ = -1;
        restore_qos();
        stop_hostapd();
        restore_interface();
        restore_country();
        for (const auto &path : {config_path_, pair_config_path_, blob_path_, client_path_, control_dir_ + "/" + opt_.interface})
            if (!path.empty()) unlink(path.c_str());
        if (!control_dir_.empty()) rmdir(control_dir_.c_str());
        if (!work_dir_.empty()) rmdir(work_dir_.c_str());
    }

    void restore_interface() {
        if (!saved_) return;
        std::string out;
        set_up(opt_.interface, false);
        remove_console_address();
        iw({"dev", opt_.interface, "set", "type", "managed"}, out);
        set_mac(saved_mac_);
        ifreq mtu = request(opt_.interface);
        mtu.ifr_mtu = saved_mtu_;
        ioctl(control_, SIOCSIFMTU, &mtu);
        if (was_up_) set_up(opt_.interface, true);
        if (nm_claimed_) capture({"nmcli", "device", "set", opt_.interface, "managed", "yes"}, out);
        saved_ = nm_claimed_ = false;
    }
};

}  // namespace

int main(int argc, char **argv) {
    Options options;
    if (auto problem = parse_args(argc, argv, options)) {
        fprintf(stderr, "cafe-drh-radio: %s\n", problem->c_str());
        return 2;
    }
    std::optional<uid_t> uid = requesting_uid();
    if (options.dry_run) {
        // A plan without root: nothing is opened, changed or started.
        if (!uid) uid = getuid();
        struct stat info;
        if (lstat(options.socket.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) || info.st_uid != *uid) {
            fprintf(stderr, "cafe-drh-radio: --socket is not a socket owned by uid %u\n", *uid);
            return 2;
        }
        printf("plan: run as root for uid %u, connect to %s and check its peer\n", *uid, options.socket.c_str());
        printf("plan: refuse if Barista, another helper or a foreign cafetsf owns the adapter\n");
        printf("plan: read the saved pairing from %s%s; without one, a new pairing in memory: the adapter's MAC, a random PSK, channel %d\n",
               std::string(kCredentialsPath).c_str(), options.channel ? "" : ", channel from it", options.channel ? options.channel : 36);
        printf("plan: check %s for AP mode and channel%s%s\n", options.interface.c_str(),
               options.channel ? (" " + std::to_string(options.channel)).c_str() : "",
               options.country.empty() ? "" : (", regulatory country " + options.country + " if the channel is no-IR").c_str());
        printf("plan: release %s from NetworkManager, set it down, managed type and the AP MAC\n", options.interface.c_str());
        printf("plan: add monitor interface %s and bring it up\n", std::string(kMonitorName).c_str());
        printf("plan: start %s on a private 0600 config\n", options.hostapd.c_str());
        printf("plan: address %s/24 mtu %d, DHCP lease %s\n", std::string(kConsoleIp).c_str(), kMtu, std::string(kGamePadIp).c_str());
        printf("plan: bind UDP 50010 50020 50021 50022 50023 50025 and the TSF packet socket, send them to Cafe\n");
        printf("plan: on 'pair <seconds>' from Cafe: stop the access point, start the pairing hostapd (WPS PIN from the AP MAC)"
               " with a private 0600 config, credential blob and control socket, then restart the access point\n");
        printf("plan: after a successful pairing only: copy %s once to %s.cafe-backup, write a 0600 file in its directory,"
               " fsync and rename it over the old one\n", std::string(kCredentialsPath).c_str(), std::string(kCredentialsPath).c_str());
        printf("plan: forward station events; undo everything when Cafe disconnects or on SIGINT, SIGTERM, SIGHUP\n");
        return 0;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "cafe-drh-radio: must run as root (pkexec or sudo)\n");
        return 1;
    }
    if (!uid) {
        fprintf(stderr, "cafe-drh-radio: no requesting user; run it through pkexec or sudo\n");
        return 1;
    }
    clearenv();
    setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("LANG", "C", 1);
    return Radio(std::move(options), *uid).run();
}
