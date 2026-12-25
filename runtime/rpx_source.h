// The original files behind recompiled bundles, which hold no guest data of their own. A file is
// used only if its SHA-256 is the one the recompiler read.
#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

struct VerifiedRpx {
    std::string path;
    std::vector<std::vector<uint8_t>> sections;
};

// The files that the recompiler recorded beside the bundle: <name>.sources, in the format of sha256sum. All of
// them, or those with this SHA-256.
std::vector<std::string> recorded_files(const std::string &bundle_path, const char *sha256 = nullptr);

// Loads the RPX or RPL a bundle's module came from. Looks in RECOMP_DUMP_DIR and RECOMP_SYSTEM_LIBS,
// at the paths recorded beside the bundle, in the title and the OS title of the NAND tree (if nand
// is not empty), then beside the bundle.
bool load_module_source(const std::string &bundle_path, const char *module_name, const char *sha256,
                        const std::string &nand, uint64_t title_id, VerifiedRpx &out, std::string &error);

// Whether the NAND holds other program files for a game than the ones with these SHA-256 its bundle was
// built from, as after adding or replacing an update. The update's files count in place of the game's.
bool installed_program_changed(const std::string &bundle_path, const std::set<std::string> &hashes,
                               const std::string &nand, uint64_t title_id);

// Reads the decrypted fw.img body an IOSU bundle came from: RECOMP_FW_IMG, RECOMP_DUMP_DIR, the
// recorded path, or beside the bundle.
bool load_firmware_source(const std::string &bundle_path, const char *sha256, std::vector<uint8_t> &out,
                          std::string &error);

// Splits an RPX or RPL into its sections, inflated.
bool parse_rpx(const std::string &path, const std::vector<uint8_t> &file, VerifiedRpx &out, std::string &error);
