// Locks a title's process, so that a title that takes it over reaches neither the user's files nor other programs.
//
// Landlock limits the files it can open, and a system call filter refuses what Landlock does not cover: other
// processes, local sockets, files' permissions and times, and new programs. Only on Linux.
#pragma once
#include <string>
#include <vector>

namespace isolation {

// What stays open to the process. A folder stands for everything in it, and what does not exist is left out.
struct Rules {
    std::vector<std::string> read;
    // Read, change, create and remove.
    std::vector<std::string> write;
    // The same, and symbolic links may be made.
    std::vector<std::string> links;
    // Device files, to read, write and control.
    std::vector<std::string> devices;
    // Internet sockets. Local ones are refused either way.
    bool network = false;
};

// Why this system cannot lock a process, or empty.
std::string problem();
// Locks this process for good, while it has a single thread. Returns why it failed, or nothing. After a failure the
// process may be locked in part, and has to end. `newest` is for tests: the Landlock version to make do with.
std::string lock(const Rules &rules, int newest = 1 << 30);

} // namespace isolation
