// Recycle a guest address space with the real loader and stand-ins for guest threads and GX2.
#include "../runtime/core.cpp"
#include <cassert>
#include <csetjmp>
#include <fstream>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>

namespace {
int live_locals, releases, resets;
jmp_buf cancelled;
bool interrupt_wait;
struct State {
    State() { ++live_locals; }
    ~State() { --live_locals; }
};
ProcessLocal<State> g_state;
void entry(PPCContext *) {}
void screen_flip(PPCContext *) {}
void wrapped_flip(PPCContext *) {}
void rendezvous(PPCContext *) {}
void wrapped_rendezvous(PPCContext *) {}
void host_copy(PPCContext *) {}
HleFunction g_host_copy("OSBlockMove", host_copy), g_host_ticks("OSGetTick", host_copy);
HleFunction g_internal("TestInternal", host_copy);
HleInternal g_internal_mark("TestInternal");
HleFunction g_late("TestLate", host_copy);
} // namespace

void crash_report(const char *message) { fprintf(stderr, "%s\n", message); }
const char *thread_label() { return "test"; }
void guest_on_pause(void (*)(bool), bool) {}
void memory_init(uint32_t) {}
ppc_func_t *avm::bind_screen_flip(ppc_func_t *flip) {
    assert(flip == screen_flip);
    return wrapped_flip;
}
ppc_func_t *kernel::bind_rendezvous(ppc_func_t *wait) {
    assert(wait == rendezvous);
    return wrapped_rendezvous;
}
std::string iosu_problem;
int iosu_starts;
std::string iosu::problem(const std::string &) { return iosu_problem; }
bool iosu::start(const std::string &path, const std::function<void(uint32_t)> &) {
    ++iosu_starts;
    return std::filesystem::exists(path);
}
void ios::start_offline_processes(uint32_t) {}
bool kernel::runs_coreinit() { return false; }
void kernel::map_coreinit_memory(uint32_t) { abort(); }
void kernel::syscall(PPCContext *, uint32_t) { abort(); }
extern "C" void ppc_interrupt(PPCContext *, uint32_t) { abort(); }
bool wait_threads_stopped(Process &process) {
    assert(process.exiting && process.mem);
    if (interrupt_wait) _longjmp(cancelled, 1);
    return true;
}
bool kernel::wait_contexts_stopped(Process &process) {
    assert(process.exiting && process.mem);
    return true;
}
void gx2::release_process(Process &process) {
    assert(process.exiting && process.mem && process.code_table);
    assert(!create_program(process.bundle));
    ++releases;
}

void kernel::end_contexts(Process &process) { assert(process.exiting); }
void wake_threads_for_exit() {
    for (auto *process : processes()) assert(process->exiting);
}
void kernel::reset_session() {
    for (auto *process : processes()) assert(process->exiting && process->mem);
}
void gx2::reset_renderer() {
    for (auto *process : processes()) {
        ProcessScope scope(process);
        assert(process->exiting && *MEM(0x03000000) == 99);
    }
    ++resets;
}
void display::set_owner(Process *owner, uint64_t title) { assert(!owner && !title); }
static std::vector<std::tuple<uint64_t, int, bool>> save_failures;
void display::save_failed(uint64_t title, int error, bool over) { save_failures.push_back({title, error, over}); }

static void check_mapped_ranges(Process &title) {
    ProcessScope scope(&title);
    constexpr uint32_t base = 0x10000000, size = 0x05000000;
    assert(!mapped_memory(base, 1));
    mem_commit(base - 8192, 4096);
    mem_commit(base, size);
    assert(mapped_memory(base - 8192, 4096) == title.mem + base - 8192);
    assert(!mapped_memory(base - 8192, 8192));
    assert(mapped_memory(base, size) == title.mem + base);
    assert(mapped_memory(base + size - 4, 4) == title.mem + base + size - 4);
    assert(!mapped_memory(base - 1, 2));
    assert(!mapped_memory(base + size - 4, 5));
    assert(!mapped_memory(base, UINT32_MAX));
    mem_commit(base + size, 4096);
    assert(mapped_memory(base + size - 4, 5) == title.mem + base + size - 4);
    assert(mapped_memory(PPC_CORE_AREA, 1) == title.mem + PPC_CORE_AREA);
    assert(!mapped_memory(uint32_t(0) - PPC_MEM_GUARD, 1));
    assert(!mapped_memory(UINT32_MAX, 1));
    assert(!mapped_memory(UINT32_MAX, 2));
}

// Code the guest writes to its code generation area runs when recompiled code calls it, and calls
// recompiled code in turn.
static void check_generated_code(Process &title) {
    ProcessScope scope(&title);
    constexpr uint32_t text = 0x0A000000, caller = text, copy = text + 0x100, twice = text + 0x200,
                       raise = text + 0x204;
    const auto write = [](uint32_t addr, std::initializer_list<uint32_t> words) {
        for (uint32_t word : words) st32(addr, word), addr += 4;
    };
    const uint32_t area = map_codegen_area(0x1000), handler = area + 0x100;
    assert(area && area != text);
    mem_commit(text, 0x1000);
    title.host_functions[twice] = [](PPCContext *c) { c->r[3] *= 2; };
    // As a JIT's runtime call that threw does: it returns to the address in r4 instead.
    title.host_functions[raise] = [](PPCContext *c) { c->lr = c->r[4]; };
    const auto call = [&](uint32_t function, uint32_t resume) {
        PPCContext c{};
        c.r[1] = text + 0x800;
        c.r[4] = resume;
        c.ctr = function;
        c.lr = caller;
        ppc_lookup(area)(&c);
        assert(c.r[1] == text + 0x800);
        return c.r[3];
    };

    // Adds 5 four times in a loop, calls ctr and adds 1.
    write(area, {0x7C0802A6,                              // mflr r0
                 0x7D6902A6,                              // mfctr r11
                 0x39200004,                              // li r9,4
                 0x38630005,                              // addi r3,r3,5
                 0x3529FFFF,                              // addic. r9,r9,-1
                 0x4082FFF8,                              // bne back to the addi
                 0x7D6903A6,                              // mtctr r11
                 0x4E800421,                              // bctrl
                 0x38630001,                              // addi r3,r3,1
                 0x7C0803A6,                              // mtlr r0
                 0x4E800020});                            // blr
    write(handler, {0x38600007, 0x7C0803A6, 0x4E800020}); // li r3,7; mtlr r0; blr
    assert(call(twice, 0) == 41);
    assert(call(raise, handler) == 7);

    // The caller's epilogue and a copy of it, which the generated code leaves through.
    for (uint32_t epilogue : {caller, copy})
        write(epilogue, {0x80010008, 0x7C0803A6, 0x38210010, 0x4E800020}); // lwz r0,8(r1); mtlr r0; addi r1,r1,16; blr
    assert(call(raise, copy) == 20);

    // A function called within the area leaves through the same epilogue, for its own frame.
    write(area, {0x7D8802A6,   // mflr r12
                 0x9421FFF0,   // stwu r1,-16(r1)
                 0x48000011,   // bl to the mflr r0
                 0x3860002A,   // li r3,42
                 0x7D8803A6,   // mtlr r12
                 0x4E800020,   // blr
                 0x7C0802A6,   // mflr r0
                 0x90010008,   // stw r0,8(r1)
                 0x4E800420}); // bctr
    assert(call(copy, 0) == 42);

    // Recompiled code called from the area calls back into it, with the LR it was called with.
    constexpr uint32_t back = text + 0x208;
    static uint32_t callback;
    callback = area + 0x200;
    title.host_functions[back] = [](PPCContext *c) { ppc_lookup(callback)(c); };
    write(callback, {0x38630005, 0x4E800020}); // addi r3,r3,5; blr
    write(area, {0x7D8802A6,                   // mflr r12
                 0x4E800421,                   // bctrl
                 0x38630001,                   // addi r3,r3,1
                 0x7D8803A6,                   // mtlr r12
                 0x4E800020});                 // blr
    assert(call(back, 0) == 6);
}

// Bundles that cannot load are skipped with a reason, from both directories unless RECOMP_BUNDLES names one.
// A name the guest gives never reaches a runtime-internal function, even once the runtime has
// given it an address.
static void check_internal_names() {
    assert(!hle_address_or_zero("TestInternal") && !hle_stub_address("TestInternal"));
    const uint32_t address = hle_address("TestInternal");
    assert(address && ppc_lookup_slow(address) == host_copy);
    assert(!hle_address_or_zero("TestInternal") && !hle_stub_address("TestInternal"));
    assert(hle_address_or_zero("OSGetTick") && hle_stub_address("TestUnknown"));
}

// A guest names the stubs, so their names and their number are bounded.
static void check_stub_limits() {
    assert(!hle_stub_address(std::string(0x401, 'n').c_str()));
    assert(hle_stub_address(std::string(0x400, 'n').c_str()));
    int given = 0;
    while (given < 20000 && hle_stub_address(("Stub" + std::to_string(given)).c_str())) given++;
    assert(given > 10000 && given < 16384);
    // What was given out stays, and host functions still get addresses.
    const uint32_t first = hle_stub_address("Stub0");
    assert(first && ppc_lookup_slow(first) == call_stub);
    assert(ppc_lookup_slow(hle_address("TestLate")) == host_copy);
}

// Widths come from the guest and size host strings.
static void check_format_limits() {
    static uint8_t memory[0x200000];
    Process process;
    process.mem = memory;
    ProcessScope scope(&process);
    constexpr uint32_t kFormat = 0x100, kStack = 0x8000, kText = 0x10000;
    auto format = [&](const std::string &text, std::initializer_list<uint32_t> args) {
        strcpy((char *)MEM(kFormat), text.c_str());
        PPCContext c{};
        c.r[1] = kStack;
        int reg = 4;
        for (uint32_t arg : args) c.r[reg++] = arg;
        return guest_format(&c, kFormat, 4);
    };
    strcpy((char *)MEM(kText), "x");
    assert(format("%05d|%-3s|%.1s|%10.4d|", {7, kText, kText, 5}) == "00007|x  |x|      0005|");
    assert(format("%100000s", {kText}).size() == 4096);
    assert(format("%2147483648100000s", {kText}).size() == 4096);
    assert(format("%*s", {100000, kText}).size() == 4096);
    assert(format("%*s", {0x80000000, kText}) == "x" + std::string(4095, ' '));
    assert(format("%.100000d", {1}).size() < 4096);
    assert(format("%.*4096f", {4096}).size() < 4096);
    assert(format("%.*s|%-*d|%.0s|", {0xFFFFFFFF, kText, 3, 7, kText}) == "x|7  ||");
    std::string repeated;
    for (int n = 0; n < 600; n++) repeated += "%4096s";
    strcpy((char *)MEM(kFormat), repeated.c_str());
    PPCContext c{};
    c.r[1] = kStack;
    for (int reg = 4; reg <= 10; reg++) c.r[reg] = kText;
    for (uint32_t n = 0; n < 600; n++) st32(kStack + 8 + 4 * n, kText);
    assert(guest_format(&c, kFormat, 4).size() <= 0x100000 + 4096);
    // A long argument is cut at the same size.
    memset(MEM(kText), 'y', 0x180000);
    assert(format("%s", {kText}).size() == 0x100000);
}

// Another core changes the conversion while the text is read. A second read of it would let "%n" write to
// the host address in the arguments.
static void check_format_race() {
    static uint8_t memory[0x10000];
    Process process;
    process.mem = memory;
    ProcessScope scope(&process);
    constexpr uint32_t kFormat = 0x100;
    strcpy((char *)MEM(kFormat), "%llx");
    uint64_t target = 1;
    volatile uint8_t *conversion = MEM(kFormat + 3);
    std::atomic<bool> stop{false};
    std::thread core([&] {
        while (!stop) {
            *conversion = 'x';
            *conversion = 'n';
        }
    });
    for (int n = 0; n < 200000 && target == 1; n++) {
        PPCContext c{};
        c.r[1] = 0x8000;
        c.r[5] = uint32_t(uintptr_t(&target) >> 32);
        c.r[6] = uint32_t(uintptr_t(&target));
        const std::string text = guest_format(&c, kFormat, 4);
        assert(text == "%n" || text.size() > 6);
    }
    stop = true;
    core.join();
    assert(target == 1);
}

static void check_bundle_scan() {
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/recomp-bundles-XXXXXX";
    assert(mkdtemp(pattern));
    const fs::path root = pattern, cached = root / "cache/rpxrecomp/programs/old/old.so",
                   listed = root / "bundles/set/set.so";
    const auto write = [](const fs::path &path, const char *text) {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text;
    };
    write(cached, "not a library");
    write(listed, "not a library");
    write(listed.string() + ".build.json", "{ \"abi_version\": 1}");
    write(root / "bundles/set/.rpxrecomp-build-1-0/set.so", "unfinished");
    fs::last_write_time(cached, fs::last_write_time(listed) + std::chrono::seconds(1));
    const std::vector<std::string> both{(root / "cache/rpxrecomp/programs").string(), (root / "bundles").string()};
    assert((bundle_files(both, ".so") == std::vector<std::string>{listed.string(), cached.string()}));
    fs::last_write_time(listed, fs::last_write_time(cached) + std::chrono::seconds(1));
    assert((bundle_files(both, ".so") == std::vector<std::string>{cached.string(), listed.string()}));

    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("RECOMP_ROOT", (root / "root").c_str(), 1);
    unsetenv("RECOMP_BUNDLES");
    unsetenv("CAFE_BUILD_ROOT");
    scan_titles();
    assert(!g_scanned.at(cached.string()).problem.empty() && !g_scanned.contains(listed.string()));
    // Source builds can choose the same output tree for setup, compilation and the runtime.
    setenv("CAFE_BUILD_ROOT", root.c_str(), 1);
    scan_titles();
    assert(g_scanned.contains(cached.string()) && g_scanned.contains(listed.string()));
    assert(iosu_library() == (root / "iosu/iosu.so").string());
    setenv("CAFE_BUILD_ROOT", "/somewhere-else", 1);
    assert(system_directory("RECOMP_ROOT", "root") == (root / "root").string());
    setenv("RECOMP_BUNDLES", (root / "bundles").c_str(), 1);
    scan_titles();
    assert(g_scanned.size() == 1 && g_titles.empty() && g_standalone.empty());
    const std::string reason = skipped_bundle();
    assert(reason.starts_with(listed.string()) && reason.find("Rebuild this bundle") != std::string::npos);
    // A package's own choice of the usual place leaves the cache in.
    setenv("CAFE_PACKAGE_ROOT", "/package", 1);
    setenv("CAFE_BUILD_ROOT", root.c_str(), 1);
    scan_titles();
    assert(g_scanned.size() == 2 && g_scanned.contains(cached.string()));
    unsetenv("CAFE_PACKAGE_ROOT");
    unsetenv("CAFE_BUILD_ROOT");
    // IOSU is named by its library or by the directory of it.
    setenv("RECOMP_IOSU", (root / "iosu").c_str(), 1);
    assert(iosu_library() == (root / "iosu/iosu.so").string());
    setenv("RECOMP_IOSU", (root / "iosu/iosu.so").c_str(), 1);
    assert(iosu_library() == (root / "iosu/iosu.so").string());
    // Keep IOSU in the fixture so bundle_states cannot find a local build beside the test.
    fs::remove_all(root / "bundles");
    scan_titles();
    assert(skipped_bundle().empty() && bundle_states().empty());
    write(root / "root/app.so", "not a library");
    const auto states = bundle_states();
    assert(states.size() == 1 && states[0].kind == display::Bundle::Kind::Root);
    assert(states[0].problem.starts_with((root / "root/app.so").string()));

    // A rebuilt bundle at the same path is loaded again, whether the old one ran or not, and a deleted
    // one is no longer offered.
    const fs::path game = root / "bundles/0005000010101d00/game.so";
    const auto compile = [&](unsigned abi, uint64_t title, const char *hash = "", const char *extra = "") {
        fs::create_directories(game.parent_path());
        const fs::path source = root / "game.cpp", built = root / "game.new";
        std::ofstream(source)
            << "#include \"" << fs::absolute("../runtime/recomp_abi.h").string() << "\"\n"
            << "static const RecompModule module = [] { RecompModule m{}; m.sha256 = \"" << hash
            << "\"; return m; }();\n"
            << "static const RecompImport import{0, \"GX2.RPL\", \"GX2Init\"};\n"
            << "static const RecompLink link{\"CoreinitEntry\", 0x02000000};\n"
            << "extern \"C\" { extern const RecompBundle recomp_bundle; const RecompBundle recomp_bundle = [] {"
            << "RecompBundle b{}; b.modules = &module; b.module_count = 1; b.links = &link; b.link_count = 1; "
            << "b.abi_version = " << abi << "; b.title_id = " << title << "ull; " << extra << "return b; }(); }\n";
        assert(system(("c++ -std=c++20 -shared -fPIC -I../runtime -o " + built.string() + " " + source.string())
                          .c_str()) == 0);
        fs::rename(built, game);
    };
    setenv("RECOMP_BUNDLES", (root / "bundles").c_str(), 1);
    // Loading a second standalone object must switch both content and saves.
    compile(RECOMP_ABI_VERSION, 0);
    setenv("RECOMP_NAND", "", 1);
    unsetenv("RECOMP_VOL");
    for (const char *name : {"one", "two", "one"}) {
        const auto dir = root / name;
        const auto file = dir / "program.so";
        write(dir / "vol/content/item", name);
        const auto slot = dir / "vol/storage_mlc01/usr/save/00000000/00000000/user/common/slot";
        write(slot, name);
        if (!fs::exists(file)) fs::copy_file(game, file);
        auto *bundle = load_program(file.string());
        assert(acquire_console_storage(bundle_file(bundle)).empty());
        assert(nand().resolve({}, "/vol/content/item", NandIntent::Read).host == dir / "vol/content/item");
        assert(nand().resolve({}, "/vol/save/common/slot", NandIntent::Write).host == slot);
    }
    unsetenv("RECOMP_NAND");
    compile(RECOMP_ABI_VERSION + 1, 1);
    scan_titles();
    assert(g_titles.empty() && g_scanned.at(game.string()).problem.find("Rebuild") != std::string::npos);
    compile(RECOMP_ABI_VERSION, 2);
    scan_titles();
    assert(g_titles.size() == 1 && g_titles.contains(2) && g_titles.at(2)->title_id == 2);
    compile(RECOMP_ABI_VERSION, 3);
    scan_titles();
    assert(g_titles.size() == 1 && g_titles.contains(3) && g_titles.at(3)->title_id == 3);
    compile(RECOMP_ABI_VERSION, 4, "", "b.link_count = 0; ");
    scan_titles();
    assert(g_titles.empty() &&
           g_scanned.at(game.string()).problem.find("without the console's coreinit.rpl") != std::string::npos);
    // A program that imports gx2 needs the module.
    compile(RECOMP_ABI_VERSION, 4, "", "b.imports = &import; b.import_count = 1; ");
    scan_titles();
    assert(g_titles.empty() &&
           g_scanned.at(game.string()).problem.find("without the console's gx2.rpl") != std::string::npos);
    // An update added after the build makes it outdated until it is built with it, also when it was loaded.
    const fs::path nand = root / "nand/mlc/usr/title";
    const char *hash = "2c26b46b68ffc68ff99b453c1d30413413422d706483bfa0f98a5e886266e7ae"; // "foo"
    setenv("RECOMP_NAND", (root / "nand").c_str(), 1);
    write(nand / "00050000/10101d00/code/game.rpx", "foo");
    compile(RECOMP_ABI_VERSION, 0x0005000010101d00, hash);
    scan_titles();
    assert(g_titles.size() == 1 && g_titles.contains(0x0005000010101d00));
    write(nand / "0005000e/10101d00/code/game.rpx", "bar");
    scan_titles();
    assert(g_titles.empty() && g_scanned.at(game.string()).problem.find("its update changed") != std::string::npos);
    write(nand / "0005000e/10101d00/code/game.rpx", "foo");
    scan_titles();
    assert(g_titles.size() == 1 && g_scanned.at(game.string()).problem.empty());
    unsetenv("RECOMP_NAND");
    fs::remove(game);
    scan_titles();
    assert(g_titles.empty() && g_scanned.empty());
    for (const char *name : {"XDG_CACHE_HOME", "RECOMP_ROOT", "RECOMP_BUNDLES", "RECOMP_IOSU"}) unsetenv(name);
    fs::remove_all(root);
}

// Homebrew can run first, without IOSU. A game later in the same session still gets it.
static void check_iosu_start() {
    namespace fs = std::filesystem;
    char folder[] = "/tmp/recomp-iosu-XXXXXX";
    assert(mkdtemp(folder));
    const fs::path library = fs::path(folder) / "iosu.so";
    setenv("RECOMP_IOSU", library.c_str(), 1);
    start_iosu(true);
    assert(iosu_starts == 1);
    std::ofstream(library) << "outdated";
    iosu_problem = "outdated";
    start_iosu(true);
    assert(iosu_starts == 1);
    // The library compiled it again before a game starts. Once it runs, it is not started twice.
    iosu_problem.clear();
    start_iosu(false);
    assert(iosu_starts == 2);
    start_iosu(true);
    start_iosu(false);
    assert(iosu_starts == 2);
    unsetenv("RECOMP_IOSU");
    fs::remove_all(folder);
}

// Synthetic swkbd exports exercise the code table used by both OSDynLoad and static imports.
static void check_keyboard() {
    constexpr uint32_t arg = 0x10000000, text = arg + 0x100, selected = arg + 0x200;
    static uint32_t state = 2, cursor, calculations;
    static bool accepted, native_ok;
    const RecompModule modules[] = {{"main", 0}, {"swkbd", 0}};
    const RecompExport exports[] = {
        {1, "SwkbdAppearInputForm__3RplFRCQ3_2nn5swkbd9AppearArg", 0x1000, 1},
        {1, "SwkbdDisappearInputForm__3RplFv", 0x1004, 1},
        {1, "SwkbdDestroy__3RplFv", 0x1008, 1},
        {1, "SwkbdCalc__3RplFRCQ3_2nn5swkbd14ControllerInfo", 0x100c, 1},
        {1, "SwkbdIsDecideOkButton__3RplFPb", 0x1010, 1},
        {1, "SwkbdIsDecideCancelButton__3RplFPb", 0x1014, 1},
        {1, "SwkbdSetEnableOkButton__3RplFb", 0x1018, 1},
        {1, "SwkbdGetInputFormString__3RplFv", 0x101c, 1},
        {1, "SwkbdSetInputFormString__3RplFPCw", 0x1020, 1},
        {1, "SwkbdSetCursorPos__3RplFi", 0x1024, 1},
        {1, "SwkbdGetStateInputForm__3RplFv", 0x1028, 1},
    };
    const RecompFunc functions[] = {
        {0x1000,
         [](PPCContext *c) {
             assert(c->r[3] == arg);
             c->r[3] = accepted;
         }},
        {0x1004, [](PPCContext *c) { c->r[3] = accepted; }},
        {0x1008, entry},
        {0x100c, [](PPCContext *) { ++calculations; }},
        {0x1010, [](PPCContext *c) { c->r[3] = native_ok; }},
        {0x1014, [](PPCContext *c) { c->r[3] = 0; }},
        {0x1018, entry},
        {0x101c, [](PPCContext *c) { c->r[3] = text; }},
        {0x1020,
         [](PPCContext *c) {
             for (uint32_t i = 0;; i += 2) {
                 assert(i < 0x100);
                 uint16_t unit = ld16(c->r[3] + i);
                 st16(text + i, unit);
                 if (!unit) break;
             }
         }},
        {0x1024, [](PPCContext *c) { cursor = c->r[3]; }},
        {0x1028, [](PPCContext *c) { c->r[3] = state; }},
    };
    const RecompImport calc{0, "swkbd", exports[3].name, 0xc0000000, 1, nullptr};
    ppc_func_t **table = nullptr;
    uint32_t base = 0, size = 0;
    GatherPipe *pipes = nullptr;
    RecompBundle bundle{};
    bundle.modules = modules;
    bundle.module_count = std::size(modules);
    bundle.funcs = functions;
    bundle.func_count = std::size(functions);
    bundle.exports = exports;
    bundle.export_count = std::size(exports);
    bundle.imports = &calc;
    bundle.import_count = 1;
    bundle.mem_base = PPC_DEFAULT_MEM_BASE;
    bundle.code_table = &table;
    bundle.code_base = &base;
    bundle.code_size = &size;
    bundle.gather_pipes = &pipes;
    std::unique_ptr<Process> process(create_program(&bundle));
    assert(pipes == process->gather);
    ProcessScope scope(process.get());
    mem_commit(arg, 4096);
    assert(process->keyboard);
    auto &input = *process->keyboard;
    PPCContext c{};
    auto call = [&](uint32_t addr, uint32_t value = 0) {
        c.r[3] = value;
        ppc_lookup(addr)(&c);
        return c.r[3];
    };
    auto type = [&](std::u32string_view keys) {
        for (auto key : keys) input.post(input.id(), key);
        process->imports[0].fn(&c);
    };
    auto expect = [&](std::u16string_view expected) {
        for (size_t i = 0; i < expected.size(); ++i) assert(ld16(text + 2 * i) == expected[i]);
        assert(!ld16(text + 2 * expected.size()));
    };

    st32(arg + 0xc0, 1);
    st32(arg + 0xc8, text);
    st32(arg + 0xd0, 4);
    st8(arg + 0xdd, 1);
    st16(text, 'A');
    assert(!call(0x1000, arg) && !input.id());
    accepted = true;
    assert(call(0x1000, arg) && input.id());
    const auto first = input.id();
    state = 1;
    type(U"é界😀X");
    expect(u"A");
    state = 2;
    type(U"");
    assert(calculations == 2 && cursor == 4);
    expect(u"é界😀");
    type(U"\bZ😀");
    expect(u"é界Z");
    assert(cursor == 3);
    st16(text, 'B'); // a touch changed the live form
    type(U"!\r");
    expect(u"B界Z!");
    assert(!call(0x1014) && call(0x1010, selected) && ld8(selected) && !call(0x1010));
    call(0x1018, 0);
    type(U"\r");
    assert(!call(0x1010));
    type(U"\x1b");
    assert(call(0x1014) && !call(0x1014));
    native_ok = true;
    assert(call(0x1010)); // the guest still sees a real button press
    native_ok = false;
    accepted = false;
    assert(!call(0x1004) && input.id() == first);
    accepted = true;
    assert(call(0x1004) && !input.id());

    st32(arg + 8, 1);
    st16(arg + 0x20, '.');
    st16(arg + 0x22, '-');
    assert(call(0x1000, arg) && input.id() != first);
    input.post(first, '9');
    type(U"a12.-");
    expect(u"12.-");
    state = 3;
    type(U"\b");
    assert(!input.id());
    state = 2;
    st32(arg + 8, 3);
    st32(arg + 0xd0, UINT32_MAX);
    call(0x1000, arg);
    type(U"猫a.1_-");
    expect(u"a1_-");
    call(0x1008);
    assert(!input.id());
    st32(arg + 8, 2);
    st16(text, 'X');
    st16(text + 2, 0);
    call(0x1000, arg);
    st16(text, 'Y'); // the initial selection has already been replaced on the GamePad
    type(U"界!");
    expect(u"Y!");
    call(0x1008);
    assert(!input.id());
    st32(arg + 0xd0, 0);
    call(0x1000, arg);
    type(U"1");
    expect(u"Y!");
    call(0x1008);
    assert(munmap(process->mem, 1ull << 32) == 0);
}

// A title whose mods cannot be read gets no process. `running` is a title that starts one.
static void check_unreadable_mods(const RecompBundle &bundle, Process &running) {
    const std::string mods = getenv("RECOMP_MODS_DIR"), file = mods + "/file";
    std::ofstream(file) << "";
    setenv("RECOMP_MODS_DIR", file.c_str(), 1);
    const std::string cause = "The mods folder " + file + " cannot be read because of the error \"" +
                              std::make_error_code(std::errc::not_a_directory).message() + "\".";
    const auto count = processes().size();

    // What a start from the library checks first. The storage is free again for the next start.
    assert(open_session_storage(nullptr) == cause);
    // From a start on, the window hears of a save that failed, without the failures of the last run.
    NandFile save{};
    save.host = "/save";
    save.save = 0x0005000010101000;
    unsaved_files().failed(save, ENOSPC);
    assert((save_failures == std::vector{std::tuple{uint64_t(0x0005000010101000), ENOSPC, false}}));
    assert(open_session_storage(nullptr) == cause);
    assert(unsaved_files().left().empty());

    std::string error;
    const auto other = Nand::open(getenv("RECOMP_NAND"), error);
    assert(other && error.empty());

    // From a running title.
    {
        ProcessScope scope(&running);
        static std::string reason;
        static Process *ended;
        kernel::crash_process = [](const char *message, const char *) { reason = message, ended = tls_process; };
        assert(!create_program(&bundle) && reason == cause && ended == &running && processes().size() == count);
        kernel::crash_process = nullptr;
    }

    // Without the library, as from the command line, the error ends the program.
    int output[2];
    assert(!pipe(output));
    const pid_t child = fork();
    if (!child) {
        dup2(output[1], STDERR_FILENO);
        create_program(&bundle);
        _exit(0);
    }
    close(output[1]);
    char text[1024];
    const ssize_t size = read(output[0], text, sizeof text);
    close(output[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    assert(size > 0 && std::string(text, size_t(size)) == cause + "\n");

    setenv("RECOMP_MODS_DIR", mods.c_str(), 1);
    std::filesystem::remove(file);
}

int main() {
    check_internal_names();
    check_format_limits();
    check_format_race();
    check_bundle_scan();
    check_iosu_start();
    check_keyboard();
    const RecompFunc functions[] = {{0x02000000, entry}, {0x02000004, screen_flip}, {0x02000008, rendezvous}};
    const RecompModule modules[] = {{"main", 0x02000000}, {"coreinit", 0}};
    const RecompExport exports[] = {{1, "OSScreenFlipBuffersEx", 0x02000004, 1},
                                    {1, "OSWaitRendezvous", 0x02000008, 1},
                                    {1, "OSBlockMove", 0x02000000, 1},
                                    {1, "OSGetTick", 0x02000000, 1},
                                    {0, "OSBlockMove", 0x02000000, 1}};
    const RecompImport imports[] = {{0, "coreinit", "TestInternal", 0xC0000010, 1, nullptr},
                                    {0, "coreinit", "OSBlockMove", 0xC0000004, 1, nullptr},
                                    {0, "coreinit", "OSScreenFlipBuffersEx", 0xC0000000, 1, nullptr},
                                    {0, "coreinit", "OSGetTick", 0xC0000008, 1, nullptr},
                                    {1, "main", "OSBlockMove", 0xC000000C, 1, nullptr},
                                    {0, "coreinit", "OSWaitRendezvous", 0xC0000014, 1, nullptr}};
    ppc_func_t **tables[2]{};
    uint32_t bases[2]{}, sizes[2]{};
    GatherPipe *pipes[2]{};
    RecompBundle bundles[2]{};
    for (int i = 0; i < 2; ++i) {
        auto &bundle = bundles[i];
        bundle.funcs = functions;
        bundle.func_count = std::size(functions);
        bundle.modules = modules;
        bundle.module_count = 2;
        bundle.exports = exports;
        bundle.export_count = std::size(exports);
        bundle.imports = imports;
        bundle.import_count = i * std::size(imports);
        bundle.mem_base = PPC_DEFAULT_MEM_BASE;
        bundle.code_table = &tables[i];
        bundle.code_base = &bases[i];
        bundle.code_size = &sizes[i];
        bundle.gather_pipes = &pipes[i];
    }
    char root[] = "/tmp/recomp-process-XXXXXX";
    assert(mkdtemp(root));
    // No library exists. A loader error here would mean preflight ran too late.
    const auto stale = std::string(root) + "/old.so";
    std::ofstream(stale + ".build.json") << R"({"abi_version": 99999})";
    std::string reason;
    assert(!open_program(stale, reason));
    assert(reason.find("built for ABI 99999") != std::string::npos);
    setenv("RECOMP_MODS_DIR", root, 1);
    setenv("RECOMP_NAND", root, 1);
    const auto base = std::string(root) + "/mlc/usr/title/00050000/12345678/content";
    const auto overlay = std::string(root) + "/patch/content";
    std::filesystem::create_directories(base);
    std::filesystem::create_directories(overlay);
    assert(acquire_console_storage({}).empty());
    std::ofstream(base + "/item") << "base";
    std::ofstream(overlay + "/item") << "overlay";
    guest_clock::state().configure_refresh_hz(nullptr);
    std::ofstream(std::string(root) + "/patch/mod.toml")
        << "[mod]\ntitle_ids = 0005000012345678\nrefresh_hz = 120\n[data_patches]\n0x03000000 = u8:42\n";
    const RecompSection data{"data", 0, 0x03000000, 4, 0, -1, 0};
    bundles[0].title_id = 0x0005000012345678ull;
    for (auto &bundle : bundles) {
        bundle.sections = &data;
        bundle.section_count = 1;
    }
    auto item = [&] { return nand().resolve({bundles[0].title_id}, "/vol/content/item", NandIntent::Read).host; };
    // A new session reuses both memory slots, including after a guest fault.
    bundles[1].mem_base = 2 * PPC_DEFAULT_MEM_BASE;
    for (int n = 0; n < 3; ++n) {
        g_coldboot_choice = bundles[0].title_id;
        for (auto &bundle : bundles) {
            Process *title = create_program(&bundle);
            ProcessScope guest(title);
            assert(*MEM(data.addr) == (bundle.title_id ? 42 : 0));
            *MEM(data.addr) = 99;
        }
        assert(item() == overlay + "/item" && live_locals == 2);
        if (n == 1) processes().front()->exiting = true;
        reset_guest_session();
        assert(resets == n + 1 && !live_locals && processes().empty());
        assert(!tables[0] && !tables[1] && !sizes[0] && !sizes[1]);
        assert(!g_coldboot_choice && item() == base + "/item" && !guest_clock::refresh_override_hz());
    }
    bundles[1].mem_base = PPC_DEFAULT_MEM_BASE;
    Process home;
    ProcessScope scope(&home);
    uint64_t previous = 0;
    for (int n = 0; n < 64; ++n) {
        Process *title = create_program(&bundles[n % 2]);
        assert(title && title->instance != previous);
        assert(guest_clock::refresh_override_hz() == (n % 2 ? 0u : 120u));
        assert(item() == (n % 2 ? base : overlay) + "/item");
        {
            ProcessScope guest(title);
            assert(*MEM(data.addr) == (n % 2 ? 0 : 42));
            *MEM(data.addr) = 99;
            module_load_image(0);
            assert(*MEM(data.addr) == (n % 2 ? 0 : 42));
        }
        if (n < 2) {
            check_mapped_ranges(*title);
            check_generated_code(*title);
        }
        assert(tls_process == &home && processes().size() == 2 && live_locals == 2);
        assert(processes().front() == &home && processes().back() == title && releases == n);
        assert(tables[n % 2][0] == entry && !tables[1 - n % 2] && !sizes[1 - n % 2]);
        assert(tables[n % 2][1] == wrapped_flip && tables[n % 2][2] == wrapped_rendezvous);
        if (n % 2) {
            // Only coreinit's block copies and fills prefer the host over the recompiled export.
            assert(!title->imports[0].fn && title->imports[1].fn == host_copy);
            assert(title->imports[2].fn == wrapped_flip);
            assert(title->imports[3].fn == entry && title->imports[4].fn == entry);
            assert(title->imports[5].fn == wrapped_rendezvous);
        }
        previous = title->instance;
        title->exiting = true;
        assert(guest_clock::refresh_override_hz() == 0);
        assert(item() == base + "/item");
        if (!n) {
            interrupt_wait = true;
            if (!_setjmp(cancelled)) {
                create_program(&bundles[1]);
                abort();
            }
            interrupt_wait = false;
            assert(!title->reclaiming);
        }
    }
    Process *last = processes().back();
    assert(munmap(last->mem, 1ull << 32) == 0);
    delete last;
    assert(live_locals == 1 && processes().size() == 1);
    check_unreadable_mods(bundles[0], home);
    std::filesystem::remove_all(root);
    check_stub_limits();
    puts("process_test: ok");
}
