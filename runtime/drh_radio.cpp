#include "drh_radio.h"
#ifdef __linux__
#include "runtime.h"
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

extern char **environ;

namespace drh {
namespace {
using namespace std::chrono_literals;

// Time for the user to answer the polkit prompt.
constexpr auto kConnectTimeout = 180s;

std::string helper_path() {
    if (const char *path = getenv("RECOMP_DRH_HELPER"); path && *path) return path;
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : (self.parent_path() / "cafe-drh-radio").string();
}

// Helpers still undoing their changes after stop(). A new helper would refuse to run beside one.
std::mutex g_reap_mutex;
std::condition_variable g_reaped;
int g_reaping = 0;

void reap_later(pid_t pid) {
    std::lock_guard lock(g_reap_mutex);
    ++g_reaping;
    std::thread([pid] {
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        std::lock_guard lock(g_reap_mutex);
        --g_reaping;
        g_reaped.notify_all();
    }).detach();
}

void close_all(std::vector<int> &fds) {
    for (int fd : fds) close(fd);
    fds.clear();
}
}  // namespace

RadioEvent parse_radio_event(std::string_view line) {
    auto word = [&](std::string_view name) { return line == name; };
    if (word("ap-enabled")) return {RadioEvent::ApEnabled, {}};
    if (word("sockets")) return {RadioEvent::Sockets, {}};
    if (word("station-connected")) return {RadioEvent::StationConnected, {}};
    if (word("station-disconnected")) return {RadioEvent::StationDisconnected, {}};
    if (word("stopped")) return {RadioEvent::Stopped, {}};
    if (line.starts_with("error ")) return {RadioEvent::Error, std::string(line.substr(6))};
    return {};
}

Radio::Radio(Callback on_change) : on_change_(std::move(on_change)) {}

Radio::~Radio() { stop(); }

bool Radio::start(const RadioOptions &options) {
    stop();
    {
        std::unique_lock lock(g_reap_mutex);
        g_reaped.wait_for(lock, 20s, [] { return g_reaping == 0; });
    }
    {
        std::lock_guard lock(mutex_);
        status_ = {};
    }
    peer_uid_ = options.peer_uid;
    connected_ = false;
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    std::string elevate = getenv("RECOMP_DRH_ELEVATE") ? getenv("RECOMP_DRH_ELEVATE") : "pkexec";
    std::string helper = helper_path();
    if (!runtime || !*runtime || helper.empty() || helper[0] != '/' || (elevate != "pkexec" && elevate != "sudo" && elevate != "none")) {
        set(RadioState::Failed, "the GamePad radio needs XDG_RUNTIME_DIR, an absolute helper path and RECOMP_DRH_ELEVATE of pkexec, sudo or none");
        return false;
    }
    std::string pattern = std::string(runtime) + "/cafe-drh-XXXXXX";
    if (!mkdtemp(pattern.data())) {
        set(RadioState::Failed, "cannot create the radio socket directory");
        return false;
    }
    dir_ = pattern;
    path_ = dir_ + "/helper.sock";
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path_.size() >= sizeof address.sun_path) {
        set(RadioState::Failed, "the radio socket path is too long");
        stop();
        return false;
    }
    memcpy(address.sun_path, path_.c_str(), path_.size());
    listener_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (listener_ < 0 || wake_ < 0 || bind(listener_, (sockaddr *)&address, sizeof address) != 0 || listen(listener_, 1) != 0) {
        set(RadioState::Failed, "cannot listen for the radio helper");
        stop();
        return false;
    }

    std::vector<std::string> args;
    if (elevate == "pkexec") args = {"pkexec"};
    else if (elevate == "sudo") args = {"sudo", "-A"};
    args.insert(args.end(), {helper, "--interface", options.interface, "--socket", path_});
    if (!options.country.empty()) args.insert(args.end(), {"--country", options.country});
    if (!options.hostapd.empty()) args.insert(args.end(), {"--hostapd", options.hostapd});
    if (options.channel) args.insert(args.end(), {"--channel", std::to_string(options.channel)});
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    set(RadioState::Starting, "starting the GamePad radio");
    if (int error = posix_spawnp(&helper_, argv[0], nullptr, nullptr, argv.data(), environ)) {
        helper_ = -1;
        set(RadioState::Failed, std::string("cannot start the radio helper: ") + strerror(error));
        stop();
        return false;
    }
    log_line("GamePad: radio helper started for %s", options.interface.c_str());
    thread_ = std::jthread([this](std::stop_token token) { worker(token); });
    return true;
}

void Radio::stop() {
    if (thread_.joinable()) {
        thread_.request_stop();
        uint64_t one = 1;
        (void)!write(wake_, &one, sizeof one);
        thread_.join();
    }
    // A connected helper undoes its changes when the connection closes, which takes a few seconds. One
    // that has not connected yet (the polkit prompt is open) exits by itself once the socket is gone.
    if (helper_ > 0) reap_later(std::exchange(helper_, -1));
    std::lock_guard lock(mutex_);
    for (int *fd : {&sockets_.message, &sockets_.video, &sockets_.audio, &sockets_.input, &sockets_.command, &sockets_.unknown, &sockets_.tsf, &listener_, &wake_})
        if (*fd >= 0) close(*fd), *fd = -1;
    if (!path_.empty()) unlink(path_.c_str());
    if (!dir_.empty()) rmdir(dir_.c_str());
    path_.clear();
    dir_.clear();
}

RadioStatus Radio::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

Sockets Radio::sockets() const {
    std::lock_guard lock(mutex_);
    return sockets_;
}

void Radio::set(RadioState state, std::string message) {
    RadioStatus status;
    {
        std::lock_guard lock(mutex_);
        // Failed is final until the next start.
        if (status_.state == RadioState::Failed && state != RadioState::Starting) return;
        status_ = {state, std::move(message)};
        status = status_;
    }
    log_line("GamePad: radio %s", status.message.c_str());
    if (on_change_) on_change_(status);
}

void Radio::apply(const RadioEvent &event, std::vector<int> &fds) {
    switch (event.kind) {
    case RadioEvent::ApEnabled: set(RadioState::Starting, "access point enabled"); break;
    case RadioEvent::Sockets: {
        if ((fds.size() != 6 && fds.size() != 7) || sockets().message >= 0) {
            close_all(fds);
            set(RadioState::Failed, "the radio helper sent an unexpected set of sockets");
            break;
        }
        {
            std::lock_guard lock(mutex_);
            int *slots[] = {&sockets_.message, &sockets_.video, &sockets_.audio, &sockets_.input, &sockets_.command, &sockets_.unknown, &sockets_.tsf};
            for (size_t i = 0; i < fds.size(); ++i) *slots[i] = fds[i];
            fds.clear();
        }
        set(RadioState::Ready, "sockets ready");
        break;
    }
    case RadioEvent::StationConnected: set(RadioState::Associated, "GamePad associated"); break;
    case RadioEvent::StationDisconnected: set(RadioState::Disconnected, "GamePad disconnected"); break;
    case RadioEvent::Error: set(RadioState::Failed, event.text); break;
    case RadioEvent::Stopped: set(RadioState::Failed, "the radio helper stopped"); break;
    case RadioEvent::None: break;
    }
}

void Radio::worker(std::stop_token stop) {
    int connection = -1;
    // Wait for the helper to connect, noticing if it ends first (authorization dismissed, no pkexec).
    for (auto end = std::chrono::steady_clock::now() + kConnectTimeout; connection < 0 && !stop.stop_requested();) {
        pollfd fds[2] = {{listener_, POLLIN, 0}, {wake_, POLLIN, 0}};
        poll(fds, 2, 200);
        if (fds[0].revents) connection = accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        int status = 0;
        if (connection < 0 && waitpid(helper_, &status, WNOHANG) == helper_) {
            helper_ = -1;
            set(RadioState::Failed, "the radio helper ended before connecting (authorization declined or helper missing)");
            return;
        }
        if (connection < 0 && std::chrono::steady_clock::now() >= end) {
            set(RadioState::Failed, "timed out waiting for the radio helper");
            return;
        }
    }
    if (connection < 0) return;
    connected_ = true;
    ucred peer{};
    socklen_t length = sizeof peer;
    if (getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 || peer.uid != peer_uid_) {
        set(RadioState::Failed, "the radio helper does not run as the expected user");
        close(connection);
        return;
    }

    std::string pending;
    std::vector<int> fds;
    while (!stop.stop_requested()) {
        pollfd events[2] = {{connection, POLLIN, 0}, {wake_, POLLIN, 0}};
        poll(events, 2, -1);
        if (!events[0].revents) continue;
        char data[512];
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 8)];
        iovec vector{data, sizeof data};
        msghdr message{};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        ssize_t n = recvmsg(connection, &message, MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EINTR) continue;
        for (cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header))
            if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS)
                for (size_t i = 0; i < (header->cmsg_len - CMSG_LEN(0)) / sizeof(int); ++i) {
                    int fd;
                    memcpy(&fd, CMSG_DATA(header) + i * sizeof fd, sizeof fd);
                    fds.push_back(fd);
                }
        if (message.msg_flags & MSG_CTRUNC) {
            close_all(fds);
            set(RadioState::Failed, "the radio helper sent too many descriptors");
            break;
        }
        if (n <= 0) {
            set(RadioState::Failed, "the radio helper closed the connection");
            break;
        }
        pending.append(data, n);
        for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1))
            apply(parse_radio_event(std::string_view(pending).substr(0, end)), fds);
        // Descriptors with no sockets line to claim them are not ours to keep.
        close_all(fds);
    }
    close(connection);
}

}  // namespace drh
#endif
