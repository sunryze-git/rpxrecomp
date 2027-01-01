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
    if (api->install_hook(user, 256, rejected_hook, NULL)) *(uint8_t *)(uintptr_t)api->mem_base = 254;
}

static bool taking(const RecompModInput *input, void *user) {
    // Releases of keys, the capture and moves are recorded, W is taken, and the right button lets the mouse go.
    uint8_t *seen = (uint8_t *)(uintptr_t)((const RecompModHost *)user)->mem_base;
    if (input->type == RECOMP_MOD_KEY && !input->down) ++seen[0];
    if (input->type == RECOMP_MOD_MOUSE_CAPTURED) seen[1] = input->down;
    if (input->type == RECOMP_MOD_MOUSE_MOVE) ++seen[2];
    if (input->type == RECOMP_MOD_MOUSE_BUTTON && input->code == 2)
        api->capture_mouse(((const RecompModHost *)user)->host_ctx, !input->down);
    if (input->type == RECOMP_MOD_KEY && input->code == 99 && input->down)
        api->register_input_callback(((const RecompModHost *)user)->host_ctx, taking, user);
    return input->type == RECOMP_MOD_KEY && input->code == 17;
}

static void tick(uint64_t frame, void *user) {
    uint8_t byte = (uint8_t)frame;
    api->write_mem(user, 18, &byte, 1);
    if (frame == 37) api->register_vblank_callback(user, tick, user);
}

bool recomp_mod_init(const RecompModHost *host) {
    api = host;
    void *ctx = host->host_ctx;
    uint8_t byte = 0;
    PPCContext c = {0};
    if (host->abi_version != RECOMP_MOD_ABI_VERSION || host->struct_size < sizeof(*host)) return false;
    if (host->title_id == 789) {
        uint8_t *step = (uint8_t *)(uintptr_t)host->mem_base;
        if (host->install_hook(ctx, 260, first_hook, NULL) || host->install_hook(ctx, 256, NULL, NULL) ||
            host->install_hook(NULL, 256, first_hook, NULL))
            return false;
        switch (*step) {
        case 0:
            if (!host->install_hook(ctx, 256, first_hook, &first_orig) ||
                !host->register_vblank_callback(ctx, post_init_hook_tick, ctx))
                return false;
            break;
        case 1:
            if (host->install_hook(ctx, 256, rejected_hook, NULL)) ++*step;
            return false;
        default:
            if (!host->install_hook(ctx, 256, second_hook, &second_orig)) return false;
        }
        ++*step;
        return true;
    }
    if (host->title_id == 654 || host->title_id == 655 || host->title_id == 657) {
        if (host->register_input_callback(ctx, NULL, NULL) || !host->register_input_callback(ctx, taking, (void *)host))
            return false;
        host->capture_mouse(ctx, true);
        return host->title_id != 655;
    }
    if (host->title_id == 656) {
        // The first only asks for the mouse, the second also lets it go, the third fails.
        uint8_t *count = (uint8_t *)(uintptr_t)host->mem_base + 3;
        host->capture_mouse(ctx, *count != 2);
        if (*count == 1) host->register_input_callback(ctx, taking, (void *)host);
        return ++*count != 3;
    }
    if (host->title_id == 456) {
        host->register_vblank_callback(ctx, tick, ctx);
        host->set_refresh_hz(ctx, 240);
        return false;
    }
    if (host->title_id != 123 || !host->mem_base || !host->read_mem(ctx, 16, &byte, 1) || byte != 42 ||
        ((uint8_t *)(uintptr_t)host->mem_base)[16] != 42 || host->read_mem(ctx, 15, &byte, 1) ||
        host->write_mem(ctx, 24, &byte, 1) || host->lookup_link(ctx, "entry") != 256 ||
        host->lookup_link(ctx, "none") || !host->call_guest(ctx, &c, 256) || c.r[3] != 77 ||
        host->call_guest(ctx, &c, 257) || host->call_guest(ctx, &c, 260) || host->call_guest(ctx, &c, 264))
        return false;
    host->set_refresh_hz(ctx, 144);
    return host->write_mem(ctx, 17, &byte, 1) && host->register_vblank_callback(ctx, tick, ctx);
}

void recomp_mod_shutdown(void) {
    if (api->title_id == 789) {
        if (api->install_hook(api->host_ctx, 256, rejected_hook, NULL)) *(uint8_t *)(uintptr_t)api->mem_base = 255;
        return;
    }
    uint8_t byte = 99;
    api->write_mem(api->host_ctx, 19, &byte, 1);
}
#else
#include "clock.h"
#include "mods.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
static int failures;
#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
            failures++;                                                  \
        }                                                                \
    } while (0)

static void write(const fs::path &p, const std::string &s) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p);
    f << s;
}

// Only a missing folder holds no mods. Any other one that cannot be read is named with the cause.
static void test_unreadable_folder(const fs::path &root) {
    const fs::path folder = root / "mods";
    std::string problem = "left from before";
    const auto found = [&] { return mods::discover_all_mods(folder.string(), problem).size(); };
    CHECK(!found() && problem.empty());
    write(folder, "");
    const auto cause = std::make_error_code(std::errc::not_a_directory).message();
    CHECK(!found() &&
          problem == "The mods folder " + folder.string() + " cannot be read because of the error \"" + cause + "\"");
    fs::remove(folder);
    write(folder / "one/mod.toml", "[mod]\n");
    write(folder / "two/mod.toml", "[mod]\n");
    CHECK(found() == 2 && problem.empty());
    if (geteuid() != 0) { // root reads them all
        // Without the first, the folder cannot be listed. Without the second, nothing in it can be opened.
        for (const int mode : {0300, 0400, 0}) {
            fs::permissions(folder, fs::perms(mode));
            CHECK(!found() && problem == "The mods folder " + folder.string() +
                                             " cannot be read because its permissions are wrong");
            CHECK(mods::discover_mods(folder.string(), 0, "", problem).empty() && !problem.empty());
        }
        fs::permissions(folder, fs::perms::owner_all);
        // One mod that cannot be reached is named, and the others stay.
        fs::permissions(folder / "one", fs::perms::none);
        std::vector<std::string> warnings;
        CHECK(mods::discover_all_mods(folder.string(), problem, &warnings).size() == 1 && problem.empty());
        CHECK(warnings == std::vector{"mods: skipping " + (folder / "one/mod.toml").string() + ": " +
                                      std::make_error_code(std::errc::permission_denied).message()});
        fs::permissions(folder / "one", fs::perms::owner_all);
    }
    fs::remove_all(folder);
}

static void set_mods_dir(const char *value) {
    if (*value) setenv("RECOMP_MODS_DIR", value, 1);
    else unsetenv("RECOMP_MODS_DIR");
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
        session.activate_for_bundle(bundle, &step, nullptr, 0, 0, std::vector<mods::Mod>(count, mod));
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

static void test_input(const fs::path &plugin) {
    uint8_t seen[4]{}, other[4]{}; // releases, captured, moves, mods
    RecompBundle bundle{};
    bundle.title_id = 654;
    bundle.mem_base = (uintptr_t)seen;
    mods::Mod mod;
    mod.plugin_path = plugin.string();
    const auto key = [](uint64_t title, uint32_t code, bool down) {
        return mods::dispatch_input(title, {RECOMP_MOD_KEY, code, down, 0, 0});
    };
    const auto right = [](uint64_t title, bool down) {
        mods::dispatch_input(title, {RECOMP_MOD_MOUSE_BUTTON, 2, down, 0, 0});
    };
    const auto captured = [](uint64_t title, bool down) {
        mods::dispatch_input(title, {RECOMP_MOD_MOUSE_CAPTURED, 0, down, 0, 0});
    };
    const auto move = [](uint64_t title) { mods::dispatch_input(title, {RECOMP_MOD_MOUSE_MOVE, 0, false, 1, 1}); };
    mods::Session session;
    CHECK(!key(654, 17, true) && !mods::wants_mouse(654));
    session.activate_for_bundle(bundle, seen, nullptr, 0, 0, {mod});
    CHECK(key(654, 17, true) && !key(654, 18, true) && !key(654, 18, false));
    CHECK(seen[0] == 1);
    CHECK(mods::wants_mouse(654) && !mods::wants_mouse(1));
    right(654, true);
    CHECK(!mods::wants_mouse(654));
    right(654, false);
    CHECK(mods::wants_mouse(654));
    move(654);
    captured(654, true);
    move(654);
    CHECK(seen[1] && seen[2] == 1);

    // Another title that also asks for the mouse is shown: what the first holds goes up, and the capture moves over.
    RecompBundle next = bundle;
    next.title_id = 657;
    next.mem_base = (uintptr_t)other;
    mods::Session second;
    second.activate_for_bundle(next, other, nullptr, 0, 0, {mod});
    CHECK(!other[1]);
    mods::show_title(657);
    CHECK(seen[0] == 2 && !seen[1] && other[1]);
    // The key goes up for real: neither title hears of it again.
    key(657, 17, false);
    move(657);
    CHECK(seen[0] == 2 && !other[0] && seen[2] == 1 && other[2] == 1);
    second.shutdown();
    mods::show_title(654);
    CHECK(seen[1]);
    captured(654, false);
    CHECK(!seen[1]);

    // A callback may register another, and ask for the mouse while a session comes and goes on another thread.
    key(654, 99, true);
    key(654, 99, false);
    CHECK(seen[0] == 3);
    key(654, 18, true);
    key(654, 18, false);
    CHECK(seen[0] == 5);
    std::atomic<bool> done{false};
    std::thread window([&] {
        while (!done) {
            right(657, true);
            right(657, false);
        }
    });
    for (int i = 0; i < 200; ++i) {
        second.activate_for_bundle(next, other, nullptr, 0, 0, {mod});
        second.shutdown();
    }
    done = true;
    window.join();
    session.shutdown();
    CHECK(!key(654, 17, true) && !mods::wants_mouse(654));

    // A mod that rejects init leaves nothing behind.
    bundle.title_id = 655;
    session.activate_for_bundle(bundle, seen, nullptr, 0, 0, {mod});
    CHECK(!key(655, 17, true) && !mods::wants_mouse(655));
    // Mods ask for the mouse each for itself.
    bundle.title_id = 656;
    session.activate_for_bundle(bundle, seen, nullptr, 0, 0, {mod, mod, mod});
    CHECK(seen[3] == 3 && mods::wants_mouse(656));
    right(656, true);
    CHECK(mods::wants_mouse(656));
    session.shutdown();
    CHECK(!mods::wants_mouse(656));
}

static void test_session(const fs::path &plugin) {
    const RecompSection sections[] = {{"a", 0, 16, 4, 0, -1, 0}, {"b", 0, 20, 4, 0, -1, 0}};
    const RecompSection top{"top", 0, UINT32_MAX, 4, 0, -1, 0};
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
    CHECK(guest_clock::refresh_override_hz() == 120);
    high.plugin_path = plugin.string();
    ppc_func_t *table[] = {[](PPCContext *c) { c->r[3] = 77; }, nullptr};
    mem[16] = 0;
    second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
    CHECK(mem[17] == 42 && guest_clock::refresh_override_hz() == 144);
    second.on_vblank(37);
    CHECK(mem[18] == 37);
    second.shutdown();
    second.on_vblank(38);
    CHECK(mem[18] == 37 && mem[19] == 99 && guest_clock::refresh_override_hz() == 120);
    first.shutdown();
    CHECK(guest_clock::refresh_override_hz() == 0);
    guest_clock::state().configure_refresh_hz("75");
    first.activate_for_bundle(bundle, mem, nullptr, 0, 0, {low});
    CHECK(guest_clock::refresh_override_hz() == 75);
    second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
    CHECK(guest_clock::refresh_override_hz() == 144);
    second.shutdown();
    CHECK(guest_clock::refresh_override_hz() == 75);
    bundle.title_id = 456;
    mem[18] = mem[19] = 0;
    second.activate_for_bundle(bundle, mem, table, 256, 8, {high});
    second.on_vblank(39);
    CHECK(guest_clock::refresh_override_hz() == 75 && !mem[18]);
    second.shutdown();
    CHECK(!mem[19]);
    first.shutdown();
    CHECK(guest_clock::refresh_override_hz() == 75);
}

int main(int, char **argv) {
    test_input(fs::absolute(argv[0]).parent_path() / "test_mod_plugin.so");
    test_hooks(fs::absolute(argv[0]).parent_path() / "test_mod_plugin.so");
    test_session(fs::absolute(argv[0]).parent_path() / "test_mod_plugin.so");
    auto root = fs::temp_directory_path() / "rpxrecomp-mods-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto moddir = root / "alpha";
    write(moddir / "mod.toml", R"([mod]
name = "Alpha #1" # inline comment
id = "alpha-1"
version = "1.20.0"
programs = ["ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789"]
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
    bool parsed = mods::parse_manifest((moddir / "mod.toml").string(), moddir.string(), m, error);
    if (!parsed) std::fprintf(stderr, "parse error: %s\n", error.c_str());
    CHECK(parsed);
    const std::string program = "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
    CHECK(m.package == "alpha-1" && m.version == "1.20.0" && m.programs == std::vector{program});
    CHECK(m.name == "Alpha #1" && m.id == "alpha" && m.priority == -2 && m.refresh_hz == 60);
    CHECK(m.title_ids.size() == 2 && m.plugin_path == (moddir / "bin/plugin.dll").string());
    CHECK(m.patches ==
          (std::vector<std::string>{(moddir / "patches.txt").string(), (moddir / "extra" / "more.txt").string()}));
    CHECK(m.code_hooks == (std::vector<uint32_t>{0x02001000, 0x02002000, 0x02003000}));
    CHECK(m.data_patches.size() == 6);
    if (m.data_patches.size() == 6) {
        CHECK(m.data_patches[0].bytes == std::vector<uint8_t>{0xff});
        CHECK(m.data_patches[1].bytes == (std::vector<uint8_t>{0x12, 0x34}));
        CHECK(m.data_patches[2].bytes == (std::vector<uint8_t>{0x12, 0x34, 0x56, 0x78}));
        CHECK(m.data_patches[3].bytes == (std::vector<uint8_t>{0x3f, 0x80, 0, 0}));
        CHECK(m.data_patches[4].bytes == (std::vector<uint8_t>{0x3f, 0x80, 0, 0}));
    }
    write(root / "bad" / "mod.toml", "[mod]\nplugin = \"../escape.dll\"\n");
    CHECK(!mods::parse_manifest((root / "bad/mod.toml").string(), (root / "bad").string(), m, error));
    // Shared with the recompiler's reader.
    std::ifstream cases("manifests.txt");
    int count = 0;
    for (std::string line; std::getline(cases, line);) {
        const bool valid = line.starts_with("ok ");
        if (!valid && !line.starts_with("bad ")) continue;
        auto text = line.substr(valid ? 3 : 4);
        for (size_t at; (at = text.find("\\n")) != std::string::npos;) text.replace(at, 2, "\n");
        write(root / "bad/mod.toml", "[mod]\n" + text);
        const bool accepted = mods::parse_manifest((root / "bad/mod.toml").string(), (root / "bad").string(), m, error);
        if (accepted != valid) std::fprintf(stderr, "%s\n", line.c_str());
        CHECK(accepted == valid);
        ++count;
    }
    CHECK(count > 0);
    write(root / "invalid" / "mod.toml", "[data_patches]\nxyz = nope\n");
    CHECK(!mods::parse_manifest((root / "invalid/mod.toml").string(), (root / "invalid").string(), m, error));
    write(root / "beta" / "mod.toml", "[mod]\npriority = -2\ntitle_ids = 0005000012345678\n");
    write(root / "gamma" / "mod.toml", "[mod]\npriority = 1\n");
    write(root / "disabled" / "mod.toml", "[mod]\nenabled = false\n");
    fs::create_directories(root / "disabled/content");
    std::string problem;
    std::vector<std::string> warnings;
    auto all = mods::discover_all_mods(root.string(), problem, &warnings);
    CHECK(warnings.size() == 2);
    CHECK(all.size() == 4 && all[0].id == "alpha" && all[1].id == "beta" && all[2].id == "disabled" &&
          !all[2].enabled && all[2].content_dir == (root / "disabled/content").string() && all[3].id == "gamma");
    auto found = mods::discover_mods(root.string(), 0x0005000012345678ULL, program, problem);
    CHECK(found.size() == 2 && found[0].id == "alpha" && found[1].id == "beta");
    // Another version of the title leaves out the mod that names its program.
    for (const char *other : {"", "00"}) {
        found = mods::discover_mods(root.string(), 0x0005000012345678ULL, other, problem);
        CHECK(found.size() == 1 && found[0].id == "beta");
    }
    CHECK(mods::default_mods_dir("/nand") == "/nand/mods");
    CHECK(mods::default_mods_dir("").empty());
    set_mods_dir("/custom/mods");
    CHECK(mods::default_mods_dir("/nand") == "/custom/mods");
    set_mods_dir("");
    test_unreadable_folder(root / "unreadable");
    if (failures) return 1;
    fs::remove_all(root, ec);
    std::puts("mods_test: all checks passed");
    return 0;
}
#endif
