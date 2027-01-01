// The host side of coreinit's filesystem: the NAND and the calling process's open files.
#pragma once
#include "nand.h"
#include "runtime.h"
#include <cerrno>
#include <cstring>

struct stat;

// The 32 GB console's MLC: 60,948,480 sectors of 512 bytes, as read from a console.
constexpr uint32_t kSectorSize = 512;
constexpr uint64_t kInternalBytes = 60948480ull * kSectorSize;
// Free space of a 32 GB console's internal storage with only system titles installed. The
// figure is a placeholder, not read from a console, and does not depend on the host's disk.
constexpr uint64_t kInternalFreeBytes = 23ull << 30;

// The NAND the runtime runs on: RECOMP_NAND, else RECOMP_VOL as /vol, else the user's NAND if it
// exists, else the vol beside the executable.
Nand &nand();
// The calling process's file tables and working directory.
FsClientState &fs_client();
// Writes the FSStat (0x64 bytes) of a host file or directory to guest memory. The owner write bit
// says whether the asking view may change it (Nand::read_only).
void write_fs_stat(uint32_t out, const struct stat &info, bool writable = false);
// Completes an asynchronous FS command that was accepted: its callback or message queue
// (FSAsyncData at async_data, read now) is served later on the process's FS callback thread.
// Needs the runtime lock.
void fs_complete_async(uint32_t client, uint32_t block, int32_t status, uint32_t async_data);
// What an import that nothing implements returns when it returns an FSStatus.
constexpr int32_t kFsStatusUnsupportedCommand = -14;
// What the guest is told when a file did not reach storage: the errno as an FSError of /dev/fsa. On the console
// a block device's I/O error becomes MEDIA_ERROR (IOS-FS 0x1073205c), but coreinit sends a request with that answer
// again. A host reports a failed write-back only once, so a second flush can succeed, and a second close would find
// no handle, which is fatal to the title. ACCESS_ERROR reaches the title at once.
inline int32_t fsa_sync_result(int error) {
    if (!error) return 0;
    log_line("FS: a file may not be saved: %s", strerror(error));
    bool full = error == ENOSPC;
#ifdef EDQUOT
    full |= error == EDQUOT;
#endif
    return full ? -0x3001C : -0x30019; // STORAGE_FULL, ACCESS_ERROR
}
// The same as the FSStatus that coreinit makes of the FSError (0x0204b148).
inline int32_t fs_sync_result(int error) {
    const int32_t result = fsa_sync_result(error);
    return result == 0 ? 0 : result == -0x3001C ? -12 : -9;
}
// Whether an import returns an FSStatus: the FS calls of coreinit and the FS calls of nn_save.
bool returns_fs_status(const char *library, const char *name);
// System font `type` (0 Chinese, 1 Korean, 2 standard, 3 Taiwanese) in the calling process's
// memory, loaded from the font title on first use: (address, size), or (0, 0) when it is missing.
// Needs the runtime lock.
std::pair<uint32_t, uint32_t> shared_font(uint32_t type);
