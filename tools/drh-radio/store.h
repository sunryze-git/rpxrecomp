// The saved pairing on disk. The helper runs as root and passes root as `owner`; the tests pass their own
// user. Only the owner may be able to change the file or its directory.
#pragma once
#include "logic.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace drh_radio {

inline bool read_all(int fd, std::string &text) {
    char buffer[1024];
    for (ssize_t n;;) {
        n = read(fd, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) return true;
        text.append(buffer, n);
    }
}

inline bool write_all(int fd, std::string_view data) {
    for (size_t done = 0; done < data.size();) {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

inline std::string error_text(const std::string &what) { return what + ": " + strerror(errno); }

inline std::string parent_directory(const std::string &path) { return path.substr(0, path.rfind('/')); }

inline bool owned_by(const struct stat &info, uid_t owner) { return info.st_uid == owner && !(info.st_mode & 022); }

// A real directory, not a link, that only `owner` can change. `missing` when there is nothing at the path.
inline std::optional<std::string> check_directory(const std::string &dir, uid_t owner, bool &missing) {
    struct stat info;
    missing = false;
    if (lstat(dir.c_str(), &info) != 0) {
        missing = errno == ENOENT;
        return error_text("cannot inspect " + dir);
    }
    if (!S_ISDIR(info.st_mode) || !owned_by(info, owner)) return dir + " is not a directory that only its owner can change";
    return std::nullopt;
}

// Opens a regular file of `owner` that only it can write, without following a link or blocking on a FIFO.
// `missing` when there is no file at the path.
inline int open_owned(const std::string &path, uid_t owner, bool &missing, std::string &error) {
    missing = false;
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        missing = errno == ENOENT;
        error = error_text("cannot open " + path);
        return -1;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || !owned_by(info, owner)) {
        close(fd);
        error = path + " is not a regular file that only its owner can write";
        return -1;
    }
    return fd;
}

// The saved file's text. `missing` only when neither the file nor its directory exists.
inline std::optional<std::string> read_saved(const std::string &path, uid_t owner, std::string &text, bool &missing) {
    if (auto problem = check_directory(parent_directory(path), owner, missing)) return problem;
    std::string error;
    int fd = open_owned(path, owner, missing, error);
    if (fd < 0) return error;
    text.clear();
    const bool read = read_all(fd, text);
    close(fd);
    if (!read) return error_text("cannot read " + path);
    return std::nullopt;
}

// The saved pairing. Only a missing file sets `missing`, which lets the helper make a new pairing; a file
// that exists but cannot be used fails.
inline std::optional<std::string> load_pairing(const std::string &path, uid_t owner, Pairing &out, bool &missing) {
    std::string text;
    if (auto problem = read_saved(path, owner, text, missing)) return missing ? std::nullopt : problem;
    return parse_pairing(text, out);
}

inline std::optional<std::string> sync_directory(const std::string &dir) {
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool ok = fd >= 0 && fsync(fd) == 0;
    std::string error = ok ? std::string() : error_text("cannot sync " + dir);
    if (fd >= 0) close(fd);
    if (!ok) return error;
    return std::nullopt;
}

// Copies the saved file to `backup` the first time. The copy is written in full, synced and then linked into
// place, so a backup is never partial and never replaced. An existing backup is relied on only if it is the
// owner's and holds a pairing; otherwise the save stops, so the saved file stays the one good copy.
inline std::optional<std::string> keep_backup(const std::string &backup, uid_t owner, std::string_view text) {
    bool missing = false;
    std::string existing;
    if (auto problem = read_saved(backup, owner, existing, missing); !missing) {
        if (problem) return problem;
        Pairing pairing;
        if (parse_pairing(existing, pairing)) return backup + " does not hold a pairing; move it away to save";
        return std::nullopt;
    }
    std::string temporary = backup + ".XXXXXX";
    int fd = mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) return error_text("cannot create a file for " + backup);
    bool ok = fchmod(fd, 0600) == 0 && write_all(fd, text) && fsync(fd) == 0;
    ok = close(fd) == 0 && ok && link(temporary.c_str(), backup.c_str()) == 0;
    std::string error = ok ? std::string() : error_text("cannot write " + backup);
    unlink(temporary.c_str());
    if (!ok) return error;
    return sync_directory(parent_directory(backup));
}

// Saves the pairing and the GamePads paired with it in place of the saved file, keeping its other keys.
// The directory is made private if it is missing. A saved file that cannot be used is never replaced.
// Fails when the result might not survive a power loss, even after the rename.
inline std::optional<std::string> store_pairing(const std::string &path, uid_t owner, const Pairing &pairing,
                                                const std::vector<Mac> &gamepads) {
    const std::string dir = parent_directory(path);
    bool missing = false;
    if (auto problem = check_directory(dir, owner, missing)) {
        if (!missing) return problem;
        if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return error_text("cannot create " + dir);
        if (auto again = check_directory(dir, owner, missing)) return again;
    }
    std::string previous;
    if (auto problem = read_saved(path, owner, previous, missing); problem && !missing) return problem;
    if (!missing) {
        Pairing old;
        if (auto problem = parse_pairing(previous, old)) return path + ": " + *problem;
        if (auto problem = keep_backup(path + ".cafe-backup", owner, previous)) return problem;
    }
    std::string temporary = path + ".XXXXXX";
    int fd = mkostemp(temporary.data(), O_CLOEXEC);
    if (fd < 0) return error_text("cannot create a file in " + dir);
    bool ok = fchmod(fd, 0600) == 0 && write_all(fd, serialize_pairing(previous, pairing, gamepads)) && fsync(fd) == 0;
    ok = close(fd) == 0 && ok && rename(temporary.c_str(), path.c_str()) == 0;
    if (!ok) {
        std::string error = error_text("cannot write " + path);
        unlink(temporary.c_str());
        return error;
    }
    if (auto problem = sync_directory(dir)) return "wrote " + path + " but " + *problem;
    return std::nullopt;
}

}  // namespace drh_radio
