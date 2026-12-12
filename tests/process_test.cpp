// Recycle a guest address space with the real loader and stand-ins for guest threads and GX2.
#define main runtime_main
#include "../runtime/core.cpp"
#undef main
#include <cassert>
#include <csetjmp>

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
} // namespace

void crash_report(const char *message) { fprintf(stderr, "%s\n", message); }
const char *thread_label() { return "test"; }
void memory_init(uint32_t) {}
ppc_func_t *avm::bind_screen_flip(ppc_func_t *flip) { return flip; }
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

int main() {
    const RecompFunc function{0x02000000, entry};
    ppc_func_t **tables[2]{};
    uint32_t bases[2]{}, sizes[2]{};
    RecompBundle bundles[2]{};
    for (int i = 0; i < 2; ++i) {
        auto &bundle = bundles[i];
        bundle.funcs = &function;
        bundle.func_count = 1;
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
        assert(tls_process == &home && processes().size() == 2 && live_locals == 2);
        assert(processes().front() == &home && processes().back() == title && releases == n);
        assert(tables[n % 2][0] == entry && !tables[1 - n % 2] && !sizes[1 - n % 2]);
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
