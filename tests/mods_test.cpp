#ifdef TEST_MOD_PLUGIN
#include "recomp_mod_abi.h"

static const RecompModHost *api;

static ppc_func_t *first_orig, *second_orig;
static void first_hook(PPCContext *c) {
  first_orig(c);
  c->r[3] = c->r[3] * 10 + 2;
}
static void second_hook(PPCContext *c) {
  second_orig(c);
  c->r[3] = c->r[3] * 10 + 3;
}
static void rejected_hook(PPCContext *c) { c->r[3] = 999; }
static void post_init_hook_tick(uint64_t frame, void *user) {
  (void)frame;
  if (api->install_hook(user, 256, rejected_hook, NULL))
    *(uint8_t *)(uintptr_t)api->mem_base = 254;
}

static void tick(uint64_t frame, void *user) {
  uint8_t byte = (uint8_t)frame;
  api->write_mem(user, 18, &byte, 1);
  if (frame == 37)
    api->register_vblank_callback(user, tick, user);
}

bool recomp_mod_init(const RecompModHost *host) {
  api = host;
  void *ctx = host->host_ctx;
  uint8_t byte = 0;
  PPCContext c = {0};
  if (host->abi_version != RECOMP_MOD_ABI_VERSION || host->struct_size < sizeof(*host))
    return false;
  if (host->title_id == 789) {
    uint8_t *step = (uint8_t *)(uintptr_t)host->mem_base;
    if (host->install_hook(ctx, 260, first_hook, NULL) ||
        host->install_hook(ctx, 256, NULL, NULL) ||
        host->install_hook(NULL, 256, first_hook, NULL))
      return false;
    switch (*step) {
    case 0:
      if (!host->install_hook(ctx, 256, first_hook, &first_orig) ||
          !host->register_vblank_callback(ctx, post_init_hook_tick, ctx))
        return false;
      break;
    case 1:
      if (host->install_hook(ctx, 256, rejected_hook, NULL))
        ++*step;
      return false;
    default:
      if (!host->install_hook(ctx, 256, second_hook, &second_orig))
        return false;
    }
    ++*step;
    return true;
  }
  if (host->title_id == 456) {
    host->register_vblank_callback(ctx, tick, ctx);
    host->set_refresh_hz(ctx, 240);
    return false;
  }
  if (host->title_id != 123 || !host->mem_base ||
      !host->read_mem(ctx, 16, &byte, 1) || byte != 42 ||
      ((uint8_t *)(uintptr_t)host->mem_base)[16] != 42 ||
      host->read_mem(ctx, 15, &byte, 1) || host->write_mem(ctx, 24, &byte, 1) ||
      host->lookup_link(ctx, "entry") != 256 || host->lookup_link(ctx, "none") ||
      !host->call_guest(ctx, &c, 256) || c.r[3] != 77 ||
      host->call_guest(ctx, &c, 257) || host->call_guest(ctx, &c, 260) ||
      host->call_guest(ctx, &c, 264))
    return false;
  host->set_refresh_hz(ctx, 144);
  return host->write_mem(ctx, 17, &byte, 1) &&
         host->register_vblank_callback(ctx, tick, ctx);
}

void recomp_mod_shutdown(void) {
  if (api->title_id == 789) {
    if (api->install_hook(api->host_ctx, 256, rejected_hook, NULL))
      *(uint8_t *)(uintptr_t)api->mem_base = 255;
    return;
  }
  uint8_t byte = 99;
  api->write_mem(api->host_ctx, 19, &byte, 1);
}
#else
#include "mods.h"
#include "clock.h"
#include <cstdio>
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

static void original(PPCContext *c) { c->r[3] = 1; }
static ppc_func_t *slot = original;
static void wrapper(PPCContext *c) { slot(c); }

static void test_hooks(const fs::path &plugin) {
  const RecompHook hook{256, original, &slot};
  uint8_t step = 0;
  RecompBundle bundle{};
  bundle.title_id = 789;
  bundle.mem_base = (uintptr_t)&step;
  bundle.hooks = &hook;
  bundle.hook_count = 1;
  mods::Mod mod;
  mod.plugin_path = plugin.string();
  mods::Session session;
  // Each mod loads the same fixture with a distinct role. The middle one rejects init.
  for (unsigned count = 1; count <= 3; ++count) {
    step = 0;
    session.activate_for_bundle(bundle, &step, nullptr, 0, 0,
                                std::vector<mods::Mod>(count, mod));
    CHECK(step == count);
    session.on_vblank(1);
    CHECK(step == count);
    PPCContext c{};
    wrapper(&c);
    CHECK(c.r[3] == (count == 3 ? 123 : 12));
    session.shutdown();
    CHECK(step == count && slot == original);
    wrapper(&c);
    CHECK(c.r[3] == 1);
  }
}

static void test_session(const fs::path &plugin) {
  const RecompSection sections[] = {{"a", 0, 16, 4, 0, nullptr, 0},
                                    {"b", 0, 20, 4, 0, nullptr, 0}};
  const RecompSection top{"top", 0, UINT32_MAX, 4, 0, nullptr, 0};
  CHECK(mods::range_in_sections(&top, 1, UINT32_MAX, 1));
  CHECK(!mods::range_in_sections(&top, 1, UINT32_MAX, 4));
  const RecompLink link{"entry", 256};
  uint8_t mem[24]{};
  RecompBundle bundle{};
  bundle.sections = sections;
  bundle.section_count = 2;
  bundle.links = &link;
  bundle.link_count = 1;
  bundle.mem_base = (uintptr_t)mem;
  bundle.title_id = 123;
  mods::Mod low, high;
  low.data_patches = {{16, {1}}, {19, {2, 3}}, {UINT32_MAX, {1, 2, 3, 4}}, {16, {}}};
  high.data_patches = {{16, {42}}};
  std::vector<std::string> warnings;
  CHECK(mods::apply_data_patches({low, high}, bundle, mem, &warnings) == 2);
  CHECK(mem[16] == 42 && !mem[19] && !mem[20] && warnings.size() == 3);
  CHECK(mods::apply_data_patches({high}, bundle, nullptr, &warnings) == 0);
  CHECK(warnings.size() == 4);

  guest_clock::state().configure_refresh_hz(nullptr);
  low.data_patches.clear();
  low.refresh_hz = 90;
  high.refresh_hz = 120;
  mods::Session first, second;
  first.activate_for_bundle(bundle, mem, nullptr, 0, 0, {low, high});
  CHECK(guest_clock::refresh_hz() == 120);
  high.plugin_path = plugin.string();
  ppc_func_t *table[] = {[](PPCContext *c) { c->r[3] = 77; }, nullptr};
  mem[16] = 0;
  second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
  CHECK(mem[17] == 42 && guest_clock::refresh_hz() == 144);
  second.on_vblank(37);
  CHECK(mem[18] == 37);
  second.shutdown();
  second.on_vblank(38);
  CHECK(mem[18] == 37 && mem[19] == 99 && guest_clock::refresh_hz() == 120);
  first.shutdown();
  CHECK(guest_clock::refresh_hz() == 60);
  guest_clock::state().configure_refresh_hz("75");
  first.activate_for_bundle(bundle, mem, nullptr, 0, 0, {low});
  CHECK(guest_clock::refresh_hz() == 75);
  second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
  CHECK(guest_clock::refresh_hz() == 144);
  second.shutdown();
  CHECK(guest_clock::refresh_hz() == 75);
  bundle.title_id = 456;
  mem[18] = mem[19] = 0;
  second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
  second.on_vblank(39);
  CHECK(guest_clock::refresh_hz() == 75 && !mem[18]);
  second.shutdown();
  CHECK(!mem[19]);
  first.shutdown();
  CHECK(guest_clock::refresh_hz() == 75);
}

int main(int, char **argv) {
  test_hooks(fs::absolute(argv[0]).parent_path() / "test_mod_plugin.so");
  test_session(fs::absolute(argv[0]).parent_path() / "test_mod_plugin.so");
  auto root = fs::temp_directory_path() / "rpxrecomp-mods-test";
  std::error_code ec;
  fs::remove_all(root, ec);
  const auto moddir = root / "alpha";
  write(moddir / "mod.toml", R"([mod]
name = "Alpha #1" # inline comment
title_ids = ["0x0005000012345678", "0005000012345679"]
enabled = true
priority = -2
refresh_hz = 60
plugin = "bin/plugin.dll"
patches = ["patches.txt", "extra/more.txt"]
code_hooks = ["0x02002000", "02001000"]
[code_hooks]
0x02001000 = same
02003000 = third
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
  CHECK(m.name == "Alpha #1" && m.id == "alpha" && m.priority == -2 &&
        m.refresh_hz == 60);
  CHECK(m.title_ids.size() == 2 &&
        m.plugin_path == (moddir / "bin/plugin.dll").string());
  CHECK(m.patches == (std::vector<std::string>{
                         (moddir / "patches.txt").string(),
                         (moddir / "extra" / "more.txt").string()}));
  CHECK(m.code_hooks == (std::vector<uint32_t>{0x02001000, 0x02002000, 0x02003000}));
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
  for (const char *bad : {"patches = ../escape", "patches = /absolute",
                          "patches = [a,,b]", "patches = [a,]", "patches = \"\"",
                          "patches = C:\\escape", "patches = a\\..\\escape",
                          "code_hooks = -1", "code_hooks = 100000000",
                          "[code_hooks]\nxyz = hook", "[code_hooks]\n123 = \"\""}) {
    write(root / "bad/mod.toml", std::string("[mod]\n") + bad);
    CHECK(!mods::parse_manifest((root / "bad/mod.toml").string(),
                                (root / "bad").string(), m, error));
  }
  write(root / "invalid" / "mod.toml", "[data_patches]\nxyz = nope\n");
  CHECK(!mods::parse_manifest((root / "invalid/mod.toml").string(),
                              (root / "invalid").string(), m, error));
  write(root / "beta" / "mod.toml",
        "[mod]\npriority = -2\ntitle_ids = 0005000012345678\n");
  write(root / "gamma" / "mod.toml", "[mod]\npriority = 1\n");
  write(root / "disabled" / "mod.toml", "[mod]\nenabled = false\n");
  fs::create_directories(root / "disabled/content");
  std::vector<std::string> warnings;
  auto all = mods::discover_all_mods(root.string(), &warnings);
  CHECK(warnings.size() == 2);
  CHECK(all.size() == 4 && all[0].id == "alpha" && all[1].id == "beta" &&
        all[2].id == "disabled" && !all[2].enabled &&
        all[2].content_dir == (root / "disabled/content").string() &&
        all[3].id == "gamma");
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
#endif
