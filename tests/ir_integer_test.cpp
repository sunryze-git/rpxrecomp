// Runs the integer, CR and memory programs that src/emit_llvm/tests.rs generates.

// Only recompiled code tests for interrupts. It loads its registers again after one, which shows any it did not store.
extern "C" void ppc_interrupt(PPCContext *c, uint32_t pc) { c->attention = 0; }
static uint64_t ticks;
extern "C" uint64_t ppc_timebase(void) { return ticks += 0x123456789; }

static uint32_t word() {
    static const uint32_t edges[] = {0, 1, 15, 31, 32, 33, 63, 64, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
    return next() % 2 ? edges[next() % 12] : next();
}

struct State {
    PPCContext c;
    uint8_t near[1024], core[1024];
    Gathered gathered[256];
    unsigned gathers;
};

int main() {
    // Ordinary, up to and inside the gather pipe, after it, and up to and inside the per-core page.
    static const uint32_t bases[] = {0x4000, 0xfc29ffe0, 0xfc2a0000, 0xfc2fffe0, 0xfc300000, 0xfffffee0, 0xffffff20};
    // Up to the gather pipe and the per-core page. Programs reach less than 32 bytes past r3.
    static const uint32_t plain[] = {0x4000, 0xfc29ff00, 0xfc300000};
    map_sides();
    unsigned n = 0;
    for (const Program &program : programs) {
        for (unsigned round = 0; round < 280; round++) {
            PPCContext start = {};
            start.core = round % 4;
            start.attention = round % 3 == 0;
            start.so = next() & 1;
            start.ca = next() & 1;
            start.ov = next() & 1;
            start.xer_count = next() & 127;
            for (uint32_t &gqr : start.gqr) gqr = next();
            for (uint32_t &r : start.r) r = word();
            for (uint8_t &cr : start.cr) cr = next() & 15;
            for (unsigned i = 1; i < 6; i++) start.f[i] = ref_bits_f64((uint64_t)word() << 32 | word());
            start.ctr = word();
            start.r[3] = program.special ? bases[round % 7] : plain[round % 3];
            start.r[10] = 4 * (next() % 3);
            // Programs move r3 up, and past the end of the address space it starts again at 0.
            const uint32_t near = start.r[3] - 256;
            uint8_t before[2048];
            for (uint8_t &byte : before) byte = next();
            static State states[SIDES];
            memset(states, 0, sizeof states);
            memset(gathers, 0, sizeof gathers);
            memset(gathered, 0, sizeof gathered);
            for (side = 0; side < SIDES; side++) {
                State &state = states[side];
                uint8_t *mem = memory[side];
                state.c = start;
                for (unsigned i = 0; i < 1024; i++) mem[(uint32_t)(near + i)] = before[i];
                memcpy(mem + PPC_CORE_AREA, before + 1024, 1024);
                ticks = 0;
                run_program(program, state.c);
                state.c.attention = 0;
                for (unsigned i = 0; i < 1024; i++) state.near[i] = mem[(uint32_t)(near + i)];
                memcpy(state.core, mem + PPC_CORE_AREA, 1024);
                memcpy(state.gathered, gathered[side], sizeof state.gathered);
                state.gathers = gathers[side];
            }
            if (memcmp(&states[0], &states[1], sizeof states[0])) {
                fprintf(stderr, "program %u round %u differs\n", n, round);
                for (unsigned i = 0; i < sizeof states[0] / 4; i++) {
                    uint32_t a, b;
                    memcpy(&a, (const uint8_t *)&states[0] + 4 * i, 4);
                    memcpy(&b, (const uint8_t *)&states[1] + 4 * i, 4);
                    if (a != b) fprintf(stderr, "offset %u recompiled %08x reference %08x\n", 4 * i, a, b);
                }
                for (unsigned i = 0; i < program.count; i++) fprintf(stderr, " %08x", program.words[i]);
                return 1;
            }
        }
        n++;
    }
}
