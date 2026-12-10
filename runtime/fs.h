// The host side of coreinit's filesystem: the NAND and the calling process's open files.
#pragma once
#include "nand.h"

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
// Whether an import returns an FSStatus: the FS calls of coreinit and the FS calls of nn_save.
bool returns_fs_status(const char *library, const char *name);
// System font `type` (0 Chinese, 1 Korean, 2 standard, 3 Taiwanese) in the calling process's
// memory, loaded from the font title on first use: (address, size), or (0, 0) when it is missing.
// Needs the runtime lock.
std::pair<uint32_t, uint32_t> shared_font(uint32_t type);
