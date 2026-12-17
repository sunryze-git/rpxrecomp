#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace mods {
struct DataPatch {
  uint32_t addr;
  std::vector<uint8_t> bytes;
};
struct Mod {
  std::string id, name, dir, content_dir, plugin_path;
  std::vector<uint64_t> title_ids;
  bool enabled = true;
  int32_t priority = 0;
  uint32_t refresh_hz = 0;
  std::vector<DataPatch> data_patches;
};
bool parse_manifest(const std::string &path, const std::string &dir, Mod &out,
                    std::string &error);
std::string default_mods_dir(const std::string &nand_root);
std::vector<Mod> discover_mods(const std::string &mods_root, uint64_t title_id);
} // namespace mods
