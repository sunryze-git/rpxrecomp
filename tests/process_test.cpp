// Recycle a guest address space with the real loader and stand-ins for guest threads and GX2.
#define main runtime_main
#include "../runtime/core.cpp"
#undef main
#include <cassert>
#include <csetjmp>
#include <sys/mman.h>

namespace {
int live_locals, releases;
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
} // namespace

void crash_report(const char *message) { fprintf(stderr, "%s\n", message); }
const char *thread_label() { return "test"; }
void guest_on_pause(void (*)(bool), bool) {}
void memory_init(uint32_t) {}
ppc_func_t *avm::bind_screen_flip(ppc_func_t *flip) {
    assert(flip == screen_flip);
    return wrapped_flip;
}
bool kernel::runs_coreinit() { return false; }
void kernel::map_coreinit_memory(uint32_t) { abort(); }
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
    assert(mapped_memory(UINT32_MAX, 1) == title.mem + UINT32_MAX);
    assert(!mapped_memory(UINT32_MAX, 2));
}

int main() {
    const RecompFunc functions[] = {{0x02000000, entry}, {0x02000004, screen_flip}};
    const RecompModule modules[] = {{"main", 0x02000000}, {"coreinit", 0}};
    const RecompExport flip{1, "OSScreenFlipBuffersEx", 0x02000004, 1};
    const RecompImport import{0, "coreinit", flip.name, 0xC0000000, 1, nullptr};
    ppc_func_t **tables[2]{};
    uint32_t bases[2]{}, sizes[2]{};
    RecompBundle bundles[2]{};
    for (int i = 0; i < 2; ++i) {
        auto &bundle = bundles[i];
        bundle.funcs = functions;
        bundle.func_count = 2;
        bundle.modules = modules;
        bundle.module_count = 2;
        bundle.exports = &flip;
        bundle.export_count = 1;
        bundle.imports = &import;
        bundle.import_count = i;
        bundle.mem_base = PPC_DEFAULT_MEM_BASE;
        bundle.code_table = &tables[i];
        bundle.code_base = &bases[i];
        bundle.code_size = &sizes[i];
    }
    Process home;
    ProcessScope scope(&home);
    uint64_t previous = 0;
    for (int n = 0; n < 64; ++n) {
        Process *title = create_program(&bundles[n % 2]);
        assert(title && title->instance != previous);
        if (n < 2) check_mapped_ranges(*title);
        assert(tls_process == &home && processes().size() == 2 && live_locals == 2);
        assert(processes().front() == &home && processes().back() == title && releases == n);
        assert(tables[n % 2][0] == entry && !tables[1 - n % 2] && !sizes[1 - n % 2]);
        assert(tables[n % 2][1] == wrapped_flip);
        if (n % 2) assert(title->imports[0].fn == wrapped_flip);
        previous = title->instance;
        title->exiting = true;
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
    puts("process_test: ok");
}
