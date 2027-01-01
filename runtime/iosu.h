// IOSU processes recompiled from ARM (rpxrecomp iosu) and the kernel stand-in they run on.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct Process;

namespace iosu {

constexpr uint32_t kMcpPid = 1;

// Loads an iosu.so, starts its processes and returns once MCP has started the PowerPC side. Without
// the file it returns false, and the runtime has no IOSU processes. Before any process runs,
// `before_processes` gets the PIDs the bundle has, a bit each; the host stands in for the others.
bool start(const std::string &path, const std::function<void(uint32_t)> &before_processes = {});

// Stop dispatching once outstanding work drains, so the library can edit
// storage between games. Never release the storage lock on a timeout.
bool park();
void resume();

// The build ID start() needs an iosu.so to have, or empty when it takes any.
const char *build_id();

// Why start() cannot use the iosu.so, or empty.
std::string problem(const std::string &path);

// BSP's PPC Exe attribute as MCP writes it: 1 takes the PowerPC out of reset.
void set_ppc_execute(uint8_t value);

// The PowerPC kernel's requests to MCP for each process but root: MCP prepares the title and
// launches it into the process's RAM partition, which sets the title the process's requests carry,
// its file system access and its policies. The launch waits for MCP with the runtime lock held and
// returns its error; the close at the end does not wait. Without IOSU processes both do nothing.
struct TitleMemory {
    uint32_t codegen_size = 0, codegen_core = 0;
    bool overlay_arena = false;
};
int32_t launch_title(uint32_t upid, uint64_t title_id, TitleMemory &memory);
void close_title(uint32_t upid);

// The GamePad's HOME button, seen by the foreground process's VPADRead: reported to AUXIL's /dev/im
// as that process's vpadbase reports it. Needs the runtime lock.
void press_home_button(const Process &process);

// What the IOSU processes that have used a host device are to it. They are not in processes(). Needs the runtime lock.
std::vector<Process *> device_clients();

} // namespace iosu
