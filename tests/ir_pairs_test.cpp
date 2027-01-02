// Runs the single and paired-single programs that src/emit_llvm/tests.rs generates.
#include "console_singles.h"

static bool interrupt_check;
static double interrupt_seen[2];
extern "C" void ppc_interrupt(PPCContext *c, uint32_t pc) {
    c->attention = 0;
    if (interrupt_check) {
        interrupt_seen[0] = c->f[1];
        interrupt_seen[1] = c->p1[1];
        c->f[1] = 7.5;
        c->p1[1] = -3.25;
    }
}

// Integer loads would turn a NaN that may differ into a number, so their rounds start without any.
static bool numbers;
static uint32_t any_single() {
    static const uint32_t edges[] = {0,          0x80000000, 1,          0x80000001, 0x7fffff,   0x800000,
                                     0x80800000, 0x3f800000, 0xbf800000, 0x3f800001, 0x7f7fffff, 0x7f800000,
                                     0xff800000, 0x7fc00000, 0x7f800001, 0xffc01234};
    const uint32_t kind = next() % 5;
    // Few bits set and exponents far apart, so that sums fall halfway between singles or just beside that.
    if (kind == 4) return (next() & 0x80600001) | (67 + next() % 120) << 23;
    // Mostly numbers of similar size, so that results are finite and round.
    return kind == 0 ? edges[next() % 16] : kind == 1 ? next() : (next() & 0x81ffffff) | 0x3e000000;
}
static bool nan_single(uint32_t bits) { return (bits & 0x7fffffff) > 0x7f800000; }
static uint32_t single() {
    uint32_t bits;
    do bits = any_single();
    while (numbers && nan_single(bits));
    return bits;
}
// Which NaN arithmetic returns for two of them depends on the host.
static bool same_single(uint32_t a, uint32_t b) { return a == b || (nan_single(a) && nan_single(b)); }
static bool same_bits(double a, double b) { return ref_f64_bits(a) == ref_f64_bits(b); }
static bool same_double(double a, double b) { return same_bits(a, b) || (a != a && b != b); }

enum { WINDOW = 64 };

static bool run_random(const Program &program, unsigned round) {
    // Ordinary, up to and inside the gather pipe, after it, and the per-core page.
    static const uint32_t bases[] = {0x4000, 0x4002, 0xfc29ffdc, 0xfc2a0000, 0xfc300000, 0xfffffee0, 0xffffff20};
    static const uint32_t plain[] = {0x4000, 0x4002, 0xfc300000};
    static const uint32_t types[] = {0, 4, 5, 6, 7};
    PPCContext start = {};
    start.core = 1;
    start.attention = round % 3 == 0;
    start.fpscr = round % 8;
    start.r[3] = program.special ? bases[round % 7] : plain[round % 3];
    start.r[10] = 4 * (next() % 4);
    for (uint8_t &field : start.cr) field = next() % 16;
    start.gqr[2] = (next() & 0x3f003f00) | types[next() % 5] << 16;
    start.gqr[2] |= types[next() % 5];
    numbers = start.gqr[2] >> 16 & 4;
    for (unsigned i = 1; i < 6; i++) {
        const bool raw = next() % 8 == 0;
        const uint64_t high = next();
        const double any = ref_bits_f64(high << 32 | next());
        start.f[i] = raw && (any == any || !numbers) ? any : ref_single_to_double(single());
        start.p1[i] = raw ? 1.0 + 0x1p-30 : ref_single_to_double(single());
    }
    uint32_t before[WINDOW], after[SIDES][2][WINDOW];
    for (uint32_t &word : before) word = __builtin_bswap32(single());
    PPCContext end[SIDES];
    for (side = 0; side < SIDES; side++) {
        uint8_t *windows[] = {memory[side] + start.r[3] - WINDOW, memory[side] + ref_map(&start, 0xffffff00)};
        gathers[side] = 0;
        for (uint8_t *window : windows) memcpy(window, before, sizeof before);
        end[side] = start;
        run_program(program, end[side]);
        for (unsigned w = 0; w < 2; w++) memcpy(after[side][w], windows[w], sizeof before);
    }
    const PPCContext &a = end[0], &b = end[1];
    bool ok = !memcmp(a.r, b.r, sizeof a.r) && !memcmp(a.cr, b.cr, sizeof a.cr) && a.fpscr == b.fpscr &&
              a.ctr == b.ctr && a.lr == b.lr && gathers[0] == gathers[1];
    for (unsigned i = 0; i < 32; i++) ok &= same_double(a.f[i], b.f[i]) && same_double(a.p1[i], b.p1[i]);
    for (unsigned w = 0; w < 2; w++) {
        for (unsigned i = 0; i < WINDOW; i++) {
            ok &= same_single(__builtin_bswap32(after[0][w][i]), __builtin_bswap32(after[1][w][i]));
        }
    }
    for (unsigned i = 0; ok && i < gathers[0]; i++) {
        const Gathered &x = gathered[0][i], &y = gathered[1][i];
        ok &= x.ea == y.ea && x.size == y.size && same_single(x.value, y.value);
    }
    if (ok) return true;
    fprintf(stderr, "program %05x round %u differs (recompiled, then reference)\n", program.entry, round);
    fprintf(stderr, "fpscr %08x %08x, cr0 %x %x, r3 %x %x, gathers %u %u\n", a.fpscr, b.fpscr, a.cr[0], b.cr[0], a.r[3],
            b.r[3], gathers[0], gathers[1]);
    for (unsigned i = 1; i < 6; i++) {
        fprintf(stderr, "f%u %a %a, %a %a, from %a %a\n", i, a.f[i], a.p1[i], b.f[i], b.p1[i], start.f[i], start.p1[i]);
    }
    for (unsigned i = 0; i < program.count; i++) fprintf(stderr, " %08x", program.words[i]);
    return false;
}

#define CHECK(condition)                               \
    if (!(condition)) {                                \
        fprintf(stderr, "not true: %s\n", #condition); \
        return 1;                                      \
    }

int main() {
    map_sides();
    for (const Program &program : programs) {
        for (unsigned round = 0; round < 140; round++) {
            if (!run_random(program, round)) return 1;
        }
    }
    uint8_t *mem = memory[RECOMPILED];
    side = RECOMPILED;
    for (side = 0; side < SIDES; side++) {
        for (unsigned op = 0; op < 16; op++) {
            for (const ConsoleSingles &row : console_singles) {
                for (uint32_t mode = 0; mode < row.modes(); mode++) {
                    PPCContext c = {};
                    c.core = 1;
                    c.fpscr = mode;
                    c.r[3] = 0x4000;
                    const uint32_t operands[] = {row.a, row.c, row.b};
                    for (unsigned i = 0; i < 6; i++) ref_w32(memory[side], 0x4000 + 4 * i, operands[i / 2]);
                    run_program(reg_console[op], c);
                    const uint32_t want = row.results[op % 8][mode];
                    for (unsigned lane = 0; lane < 1 + op / 8; lane++) {
                        const double got = lane ? c.p1[4] : c.f[4];
                        if (same_double(got, ref_single_to_double(want))) continue;
                        fprintf(stderr, "%s %08x %08x %08x in mode %u gives %a, on the console %08x\n",
                                (op / 8 ? console_pairs : console_ops)[op % 8], row.a, row.c, row.b, mode, got, want);
                        return 1;
                    }
                }
            }
        }
    }
    side = RECOMPILED;
    {
        // A pair at the end of the address space continues at its start.
        PPCContext c = {};
        c.core = 3;
        c.r[1] = 0xfffffef0u;
        c.f[1] = 1.0;
        c.p1[1] = 2.0;
        run_program(reg_wrap, c);
        CHECK(ref_r32(mem, 0xfffffffc) == 0x3f800000u && ref_r32(mem, 0) == 0x40000000u);
    }
    {
        // FPSCR.NI flushes results, not what psq_l loads.
        PPCContext c = {};
        c.core = 1;
        c.fpscr = 4;
        c.r[3] = 0x4000;
        ref_w32(mem, 0x4000, 0x00000001u);
        ref_w32(mem, 0x4004, 0x80000001u);
        run_program(reg_ni_denorm, c);
        CHECK(c.f[1] == 0x1p-149 && c.p1[1] == -0x1p-149);
    }
    {
        // Moves, sign changes, merges and stores keep the bits of a NaN.
        PPCContext start = {}, end[SIDES];
        start.core = 1;
        start.r[3] = 0x4000;
        start.f[1] = ref_single_to_double(0x7fc01234u);
        start.p1[1] = ref_single_to_double(0xffc05678u);
        for (side = 0; side < SIDES; side++) {
            end[side] = start;
            run_program(reg_nan_bits, end[side]);
        }
        side = RECOMPILED;
        for (unsigned i = 1; i <= 6; i++) {
            CHECK(same_bits(end[0].f[i], end[1].f[i]) && same_bits(end[0].p1[i], end[1].p1[i]));
        }
        CHECK(!memcmp(mem + 0x4000, memory[REFERENCE] + 0x4000, 8));
    }
    {
        // An interrupt sees and can change both lanes that a loop keeps in host registers.
        interrupt_check = true;
        PPCContext c = {};
        c.core = c.attention = 1;
        c.f[1] = 2.0;
        c.p1[1] = 4.0;
        c.f[2] = 1.5;
        c.p1[2] = 0.5;
        run_program(reg_interrupt, c);
        interrupt_check = false;
        CHECK(!c.attention && interrupt_seen[0] == 3.5 && interrupt_seen[1] == 4.5);
        CHECK(c.f[1] == 9.0 && c.p1[1] == -2.75);
    }
    {
        interrupt_check = true;
        PPCContext c = {};
        c.core = c.attention = 1;
        c.f[1] = 2.0;
        c.f[2] = 1.0;
        run_program(reg_argument, c);
        interrupt_check = false;
        CHECK(!c.attention && c.f[2] == 10.5 && c.p1[2] == 10.5);
    }
    {
        PPCContext c = {};
        c.core = c.attention = 1;
        c.f[3] = 4.0;
        run_program(reg_second_lane, c);
        CHECK(!c.attention && c.f[4] == 1.0 && c.p1[4] == 16.0);
    }
    {
        // psq_lux and psq_stux with r0 as their base write the address to it.
        PPCContext c = {};
        c.core = 1;
        c.r[0] = 0x12345678;
        c.r[3] = 0x00102000;
        c.f[2] = 3.25;
        c.p1[2] = -1.5;
        ref_w32(mem, c.r[3], 0x3fc00000u);
        ref_w32(mem, c.r[3] + 4, 0xc0200000u);
        run_program(reg_psq_r0_update, c);
        CHECK(c.r[0] == 0x00102000 && c.f[1] == 1.5 && c.p1[1] == -2.5);
        CHECK(ref_r32(mem, c.r[3]) == 0x40500000u && ref_r32(mem, c.r[3] + 4) == 0xbfc00000u);
    }
    for (double length : {0x1p-65, 0x1p-60}) {
        PPCContext c = {};
        c.fpscr = 4;
        c.f[1] = length;
        c.f[6] = 3;
        c.f[7] = 0.5;
        run_program(reg_normalize, c);
        CHECK(c.f[1] == (length == 0x1p-65 ? length : 1.0) && c.p1[1] == 0.0);
    }
}
