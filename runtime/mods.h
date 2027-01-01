#pragma once
#include "recomp_abi.h"
#include "recomp_mod_abi.h"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mods {
struct DataPatch {
    uint32_t addr;
    std::vector<uint8_t> bytes;
};
struct Mod {
    std::string id;                    // its folder's name
    std::string package;               // the ID its author gave it, which updates share, or empty
    std::string version;               // like 1.2.0, or empty
    std::vector<std::string> programs; // SHA-256 of the .rpx files it was made for, or empty for any
    std::string name, dir, content_dir, plugin_path;
    std::vector<uint64_t> title_ids;
    bool enabled = true;
    int32_t priority = 0;
    uint32_t refresh_hz = 0;
    std::vector<std::string> patches;
    std::vector<uint32_t> code_hooks;
    std::vector<DataPatch> data_patches;
    // The values that a Cemu pack's choices give its code patches, by name, such as $fps.
    std::map<std::string, std::string> presets;
};
bool parse_manifest(const std::string &path, const std::string &dir, Mod &out, std::string &error);
std::string default_mods_dir(const std::string &nand_root);
// A missing folder holds no mods. Any other folder that cannot be read gives none and sets problem, a sentence
// without its full stop.
std::vector<Mod> discover_all_mods(const std::string &mods_root, std::string &problem,
                                   std::vector<std::string> *warnings = nullptr);
std::vector<Mod> discover_mods(const std::string &mods_root, uint64_t title_id, const std::string &program_sha256,
                               std::string &problem);

bool range_in_sections(const RecompSection *sections, uint32_t count, uint32_t addr, uint32_t len);
size_t apply_data_patches(const std::vector<Mod> &mods, const RecompBundle &bundle, uint8_t *mem,
                          std::vector<std::string> *warnings = nullptr);

// Sends input to the plugins of the shown title. Returns whether one of them takes it.
bool dispatch_input(uint64_t shown_title, const RecompModInput &input);
// Moves the input to another title: releases what the plugins of the last one hold. Same thread as above.
void show_title(uint64_t shown_title);
// Whether a plugin of the shown title asks for the mouse.
bool wants_mouse(uint64_t shown_title);

class Session {
public:
    Session();
    ~Session();
    void activate_for_bundle(const RecompBundle &bundle, uint8_t *mem, ppc_func_t **code_table, uint32_t code_base,
                             uint32_t code_size, std::vector<Mod> mods);
    void reapply_patches();
    void on_vblank(uint64_t frame);
    void shutdown();

private:
    struct State;
    std::unique_ptr<State> state;
};
} // namespace mods
