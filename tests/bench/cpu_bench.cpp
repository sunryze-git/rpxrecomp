// Recompiled PowerPC loops (bench_kernels.rs), one per kind of work that games spend their time on. A model of each
// loop in C++ gives the result it has to have, so work that the compilers drop or get wrong fails.
#include "../ir_host.h"
#include "bench.h"
#include <bit>
#include <cmath>
#include <cstdlib>

extern const RecompFunc bench_functions[];
extern const uint32_t bench_image_base, bench_image[512];
extern "C" {
ppc_func_t bench_int_alu, bench_paired_single, bench_branch_dispatch, bench_atomic_sync, bench_estimates;
}

namespace {
constexpr uint32_t kStack = 0x10010000, kInput = 0x10020000, kOutput = 0x10021000, kCounter = 0x10022000;
constexpr uint32_t kSeed = 0x9E3779B9;

uint32_t xorshift(uint32_t &x) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

uint64_t mix(uint64_t hash, uint32_t word) { return (hash ^ word) * 0x100000001B3ull; }

struct Kernel {
    const char *name, *operation;
    ppc_func_t *run;
    uint32_t iterations;
    void (*prepare)(PPCContext &);
    // The results in registers and memory, and the same from the model.
    uint64_t (*result)(const PPCContext &);
    uint64_t (*model)(uint32_t iterations);
};

uint64_t returned(const PPCContext &c) { return c.r[3]; }

uint64_t int_alu(uint32_t iterations) {
    uint32_t x = kSeed, sum = 0;
    while (iterations--) {
        xorshift(x);
        sum = std::rotl(sum + x * x, 7) - x;
    }
    return sum;
}

constexpr float kDecay[2] = {0.75f, -0.625f}, kGain[2] = {1.1f, 0.3f};
float pair_input(uint32_t n) { return float(int(n * 37 % 101) - 50) / 7; }

void prepare_pairs(PPCContext &c) {
    for (uint32_t n = 0; n < 128; n++) st32(kInput + 4 * n, std::bit_cast<uint32_t>(pair_input(n)));
    memset(MEM(kOutput), 0, 512);
    c.r[4] = kInput;
    c.r[5] = kOutput;
    c.f[1] = c.p1[1] = 1;
    c.f[2] = kDecay[0], c.p1[2] = kDecay[1];
    c.f[3] = kGain[0], c.p1[3] = kGain[1];
}
uint64_t stored_pairs(const PPCContext &) {
    uint64_t hash = 0;
    for (uint32_t n = 0; n < 128; n++) hash = mix(hash, ld32(kOutput + 4 * n));
    return hash;
}
uint64_t paired_single(uint32_t iterations) {
    float sum[2] = {1, 1}, output[128] = {};
    for (uint32_t n = 0; n < iterations; n++)
        for (uint32_t half = 0; half < 2; half++) {
            const uint32_t at = n % 64 * 2 + half;
            sum[half] = std::fmaf(sum[half], kDecay[half], pair_input(at));
            const float scaled = sum[half] * kGain[half];
            output[at] = scaled + output[at];
        }
    uint64_t hash = 0;
    for (float value : output) hash = mix(hash, std::bit_cast<uint32_t>(value));
    return hash;
}

float positive_input(uint32_t n) { return float(n * 37 % 101 + 1) / 7; }
void prepare_estimates(PPCContext &c) {
    for (uint32_t n = 0; n < 128; n++) st32(kInput + 4 * n, std::bit_cast<uint32_t>(positive_input(n)));
    c.r[4] = kInput;
}
uint64_t summed(const PPCContext &c) {
    uint64_t hash = 0;
    for (double sum : {c.f[1], c.p1[1], c.f[2]}) hash = mix(hash, std::bit_cast<uint32_t>(float(sum)));
    return hash;
}
uint64_t estimates(uint32_t iterations) {
    float sum[3] = {};
    for (uint32_t n = 0; n < iterations; n++) {
        for (uint32_t half = 0; half < 2; half++) {
            const double x = positive_input(n % 64 * 2 + half);
            const float root = float(1 / std::sqrt(x)), reciprocal = float(1 / x);
            sum[half] += root + reciprocal;
        }
        const double x = positive_input(n % 64 * 2);
        sum[2] += float(1 / std::sqrt(x) + float(1 / x));
    }
    uint64_t hash = 0;
    for (float value : sum) hash = mix(hash, std::bit_cast<uint32_t>(value));
    return hash;
}

uint8_t operation(uint32_t n) {
    uint32_t x = kSeed + n * 0x01000193;
    return xorshift(x) >> 13 & 7;
}
void prepare_operations(PPCContext &c) {
    for (uint32_t n = 0; n < 256; n++) st8(kInput + n, operation(n));
    c.r[4] = kInput;
}
uint64_t branch_dispatch(uint32_t iterations) {
    uint32_t x = 0;
    for (uint32_t n = 0; n < iterations; n++) switch (operation(n % 256)) {
        case 0: x += 3; break;
        case 1: x ^= 0x1234; break;
        case 2: x *= 5; break;
        case 3: x = std::rotl(x, 9); break;
        case 4: x += 17; break;
        case 5: x ^= 0x5A5A; break;
        case 6: x = -x; break;
        case 7: x ^= x >> 3; break;
        }
    return x;
}

void prepare_counter(PPCContext &c) {
    st32(kCounter, 7);
    st32(kCounter + 64, 0);
    c.r[4] = kCounter;
    c.r[5] = kCounter + 64;
}
uint64_t counted(const PPCContext &c) { return uint64_t(ld32(kCounter)) << 32 | c.r[3]; }

const Kernel kKernels[] = {
    {"int_alu", "loop of 11 instructions", bench_int_alu, 400'000, [](PPCContext &c) { c.r[4] = kSeed; }, returned,
     int_alu},
    {"paired_single", "loop of 11 instructions", bench_paired_single, 200'000, prepare_pairs, stored_pairs,
     paired_single},
    {"branch_dispatch", "dispatched operation", bench_branch_dispatch, 200'000, prepare_operations, returned,
     branch_dispatch},
    {"atomic_sync", "lwarx, stwcx. and sync", bench_atomic_sync, 100'000, prepare_counter, counted,
     [](uint32_t iterations) { return uint64_t(7 + iterations) << 32 | (7 + iterations); }},
    {"estimates", "loop with 2 scalar and 2 paired estimates", bench_estimates, 200'000, prepare_estimates, summed,
     estimates},
};
} // namespace

int main(int argc, char **argv) {
    map_guest_memory();
    static ppc_func_t *functions[std::size(bench_image)];
    for (const RecompFunc *f = bench_functions; f->fn; f++) functions[(f->addr - bench_image_base) / 4] = f->fn;
    ppc_code_table = functions;
    ppc_code_base = bench_image_base;
    ppc_code_size = sizeof bench_image;
    for (uint32_t n = 0; n < std::size(bench_image); n++) st32(bench_image_base + 4 * n, bench_image[n]);
    const int count = bench::quick(argc, argv) ? 3 : 101, warm_up = 2;
    for (const Kernel &kernel : kKernels) {
        const std::string expected = bench::hex(kernel.model(kernel.iterations));
        std::string check = expected;
        std::vector<double> samples;
        for (int n = -warm_up; n < count; n++) {
            PPCContext c{};
            c.r[1] = kStack;
            c.r[3] = kernel.iterations;
            kernel.prepare(c);
            const uint64_t start = bench::now_ns();
            kernel.run(&c);
            const uint64_t took = bench::now_ns() - start;
            if (n >= 0) samples.push_back(double(took) / kernel.iterations);
            // Every pass has to be right. One that is not stays in the report.
            if (const std::string result = bench::hex(kernel.result(c)); result != expected) check = result;
        }
        bench::report(std::string("cpu.") + kernel.name, kernel.operation, samples, check, expected);
    }
    return bench::failed;
}
