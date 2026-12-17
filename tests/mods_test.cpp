#include "mods.h"
#include <cstdio>
#ifdef _WIN32
#include <cstdlib>
#endif
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
static int failures;
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);             \
      failures++;                                                              \
    }                                                                          \
  } while (0)

static void write(const fs::path &p, const std::string &s) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p);
  f << s;
}

static void set_mods_dir(const char *value) {
#ifdef _WIN32
  _putenv_s("RECOMP_MODS_DIR", value);
#else
  if (*value)
    setenv("RECOMP_MODS_DIR", value, 1);
  else
    unsetenv("RECOMP_MODS_DIR");
#endif
}

int main() {
  auto root = fs::temp_directory_path() / "rpxrecomp-mods-test";
  std::error_code ec;
  fs::remove_all(root, ec);
  const auto moddir = root / "alpha";
  write(moddir / "mod.toml", R"([mod]
name = "Alpha"
title_ids = ["0x0005000012345678", "0005000012345679"]
enabled = true
priority = -2
refresh_hz = 60
plugin = "bin/plugin.dll"
[data_patches]
0x1000 = u8:255
0x1001 = u16:0x1234
0x1003 = u32:305419896
0x1007 = f32:1.0
0x100b = "3f 80 00 00"
0x100f = 3f800000
)");
  mods::Mod m;
  std::string error;
  bool parsed = mods::parse_manifest((moddir / "mod.toml").string(),
                                     moddir.string(), m, error);
  if (!parsed)
    std::fprintf(stderr, "parse error: %s\n", error.c_str());
  CHECK(parsed);
  CHECK(m.name == "Alpha" && m.id == "alpha" && m.priority == -2 &&
        m.refresh_hz == 60);
  CHECK(m.title_ids.size() == 2 &&
        m.plugin_path == (moddir / "bin/plugin.dll").string());
  CHECK(m.data_patches.size() == 6);
  if (m.data_patches.size() == 6) {
    CHECK(m.data_patches[0].bytes == std::vector<uint8_t>{0xff});
    CHECK(m.data_patches[1].bytes == (std::vector<uint8_t>{0x12, 0x34}));
    CHECK(m.data_patches[2].bytes ==
          (std::vector<uint8_t>{0x12, 0x34, 0x56, 0x78}));
    CHECK(m.data_patches[3].bytes == (std::vector<uint8_t>{0x3f, 0x80, 0, 0}));
    CHECK(m.data_patches[4].bytes == (std::vector<uint8_t>{0x3f, 0x80, 0, 0}));
  }
  write(root / "bad" / "mod.toml", "[mod]\nplugin = \"../escape.dll\"\n");
  CHECK(!mods::parse_manifest((root / "bad/mod.toml").string(),
                              (root / "bad").string(), m, error));
  write(root / "invalid" / "mod.toml", "[data_patches]\nxyz = nope\n");
  CHECK(!mods::parse_manifest((root / "invalid/mod.toml").string(),
                              (root / "invalid").string(), m, error));
  write(root / "beta" / "mod.toml",
        "[mod]\npriority = -2\ntitle_ids = 0005000012345678\n");
  write(root / "gamma" / "mod.toml", "[mod]\npriority = 1\n");
  write(root / "disabled" / "mod.toml", "[mod]\nenabled = false\n");
  auto found = mods::discover_mods(root.string(), 0x0005000012345678ULL);
  CHECK(found.size() == 2 && found[0].id == "alpha" && found[1].id == "beta");
  CHECK(mods::default_mods_dir("/nand") == "/nand/mods");
  CHECK(mods::default_mods_dir("").empty());
  set_mods_dir("/custom/mods");
  CHECK(mods::default_mods_dir("/nand") == "/custom/mods");
  set_mods_dir("");
  if (failures)
    return 1;
  fs::remove_all(root, ec);
  std::puts("mods_test: all checks passed");
  return 0;
}
