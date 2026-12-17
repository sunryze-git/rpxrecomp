#include "latte_cp.h"
#include "latte_stats.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace latte {
namespace {
std::atomic<uint64_t> next_cp_id{1};
thread_local uint64_t running_submission = 0;

uint32_t word(const uint8_t *p) {
    uint32_t value;
    memcpy(&value, p, 4);
    return __builtin_bswap32(value);
}

// The GPU is little endian. Address bit pattern 2 selects 8-in-32 for a PPC word.
uint32_t swapped(uint32_t v, uint32_t mode) {
    if (mode == 1) return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
    if (mode == 2) return __builtin_bswap32(v);
    return v;
}

bool compare(uint32_t value, uint32_t ref, uint32_t function) {
    switch (function) {
    case 0: return true;
    case 1: return value < ref;
    case 2: return value <= ref;
    case 3: return value == ref;
    case 4: return value != ref;
    case 5: return value >= ref;
    case 6: return value > ref;
    default: return false;
    }
}

// Inline the common SET packet sizes. A display list can overlap its shadow.
inline void copy_shadow(uint8_t *dst, const uint8_t *src, uint32_t words) {
    switch (words) {
    case 1: memmove(dst, src, 4); break;
    case 3: memmove(dst, src, 12); break;
    case 4: memmove(dst, src, 16); break;
    case 7: memmove(dst, src, 28); break;
    default: memmove(dst, src, words * 4u); break;
    }
}

struct Bank { uint32_t start, end; };
constexpr Bank banks[] = {
    {0x8000, 0xAC00},   {0x28000, 0x29000}, {0x30000, 0x32000}, {0x3E380, 0x40000},
    {0x3E200, 0x3E380}, {0x38000, 0x3C000}, {0x3C000, 0x3CFF0}, {0x3CFF0, 0x3E200},
};
constexpr uint32_t kRingWords = 65536;

// Nonzero state written to a configuration or context register the draw path does not consume.
constexpr bool unused_draw_register(uint32_t r) {
    if (r >= 0x38000 && r < 0x3C000) {
        unsigned slot = (r - 0x38000) / 28;
        if ((slot >= 128 && slot < 144) || (slot >= 288 && slot < 304) || (slot >= 464 && slot < 480))
            return false;
        return slot >= 16 && (slot < 160 || slot >= 176) && (slot < 320 || slot >= 352);
    }
    if (r >= 0x3C000 && r < 0x3CFF0) {
        unsigned slot = (r - 0x3C000) / 12;
        return slot >= 16 && (slot < 18 || slot >= 34) && (slot < 36 || slot >= 52);
    }
    if (r >= 0x3CFF0 && r < 0x40000)
        return r >= 0x3CFF8 && (r < 0x3E200 || r >= 0x3E300) && r != 0x3E380 && r != 0x3E384;
    if (r >= 0x8000 && r < 0xAC00)
        return r != 0x8490 && !(r >= 0x8960 && r <= 0x896C) && !(r >= 0x8C40 && r <= 0x8C4C) &&
               r != 0x8958 && r != 0x98F0 && r != 0x98F4 && r != 0x8010 &&
               !(r >= 0xA400 && r < 0xA500) && !(r >= 0xA600 && r < 0xA700) && !(r >= 0xA800 && r < 0xA900);
    if (r < 0x28000 || r >= 0x29000) return false;
    if ((r >= 0x28040 && r < 0x280C0) || (r >= 0x28380 && r < 0x28400) ||
        (r >= 0x28410 && r <= 0x28420) || (r >= 0x28430 && r <= 0x28450) ||
        (r >= 0x28614 && r < 0x28634) || (r >= 0x28644 && r < 0x286C4) ||
        (r >= 0x28780 && r < 0x287A0) || (r >= 0x28940 && r < 0x28A00) ||
        (r >= 0x28140 && r < 0x28200) || (r >= 0x28AD0 && r <= 0x28B0C) ||
        (r >= 0x28B28 && r <= 0x28B30) || (r >= 0x28B44 && r <= 0x28B50) ||
        (r >= 0x28E20 && r < 0x28E80)) return false;
    switch (r) {
    case 0x28000: case 0x28004: case 0x2800C: case 0x28010: case 0x28028: case 0x2802C:
    case 0x28238: case 0x2823C: case 0x287A0: case 0x28240: case 0x28244: case 0x282D0: case 0x282D4: case 0x28408: case 0x2840C:
    case 0x286CC: case 0x286D0: case 0x28800: case 0x28808: case 0x2880C: case 0x28810: case 0x28814: case 0x2881C:
    case 0x28818: case 0x28840: case 0x28844: case 0x28858: case 0x2885C: case 0x28894:
    case 0x28898: case 0x288E0: case 0x28A00: case 0x28A04: case 0x28A90: case 0x28A94: case 0x28AA0: case 0x28AA4: case 0x28C04: case 0x28C08:
    case 0x28C48: case 0x28D0C: case 0x28D10: case 0x28D44: case 0x28DF8: case 0x28DFC:
    case 0x28E00: case 0x28E04: case 0x28E08: case 0x28E0C: return false;
    case 0x2886C: case 0x28870: case 0x28880: case 0x28884: case 0x288A8: case 0x288AC:
    case 0x288C8: case 0x28A40: case 0x28A6C: case 0x28AB0: case 0x28B20: return false;
    default: return true;
    }
}

constexpr auto unused_draw_bits = [] {
    std::array<uint64_t, 0x10000 / 64> bits{};
    for (uint32_t i = 0; i < 0x10000; ++i)
        if (unused_draw_register(i * 4)) bits[i >> 6] |= 1ull << (i & 63);
    return bits;
}();

inline bool is_unused_draw_reg(uint32_t idx) {
    return (unused_draw_bits[idx >> 6] >> (idx & 63)) & 1ull;
}

// Bits outside these masks are stored but have no effect on a draw.
constexpr auto context_masks() {
    std::array<uint32_t, 0x400> masks;
    masks.fill(~0u);
    auto set = [&](unsigned addr, uint32_t mask, unsigned count = 1) {
        std::fill_n(masks.begin() + (addr - 0x28000)/4, count, mask);
    };
    set(0x28000, 0x3FFFFFFF); set(0x28010, 0x02078007); set(0x28028, 0xFF);
    set(0x28060, 0x3FFFFFFF, 8); set(0x28080, 0x00FFE7FF, 8);
    set(0x280A0, 0x004F7FFC, 8);
    set(0x28140, 0x1FF, 48); set(0x28240, 0x3FFF3FFF, 2);
    set(0x28380, 0xFF, 32); set(0x28410, 0xF); set(0x28430, 0xFFFFFF, 2);
    set(0x28644, 0x4FF, 32); set(0x286CC, 0x7D3F); set(0x286D0, 0x1FF00); set(0x28780, 0x3FFF1FFF, 8);
    set(0x287A0, 0xFF);
    set(0x28800, 0xFFFFFFF7); set(0x28808, 0xFFFF78); set(0x2880C, 1);
    set(0x28810, 0x0C49003F); set(0x28814, 0x81807); set(0x28818, 0x13F);
    set(0x28C04, 3); set(0x28C08, 1); set(0x28D0C, 0x76F); set(0x28D10, 0x10000); set(0x28D44, 0x1FF01);
    set(0x28004, 0xFFE7FF); set(0x28A94, 1); set(0x28AB0, 1); set(0x28B20, 15);
    return masks;
}
constexpr auto consumed_bits = context_masks();

// Diagnostic counters: relaxed load+store avoids LOCK XADD overhead on every register write.
inline void bump(std::atomic<uint64_t> &counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// Counts a nonzero write to a register or context bit the draw path does not consume.
inline void count_unused_write(uint32_t idx, uint32_t value) {
    if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_stats().registers[idx]);
    if (idx >= 0x28000 / 4 && idx < 0x29000 / 4) {
        unsigned i = idx - (0x28000 / 4);
        uint32_t bits = value & ~consumed_bits[i];
        if (__builtin_expect(bits != 0, 0)) {
            auto &row = feature_stats().context_bits[i];
            for (; bits; bits &= bits - 1)
                bump(row[std::countr_zero(bits)]);
        }
    }
}

// SQ_VTX_SEMANTIC_CLEAR resets the selected SQ_VTX_SEMANTIC entries.
inline void clear_vertex_semantics(Processor::DirtyState &dirty, uint32_t *registers, uint32_t mask) {
    bool changed = false;
    for (; mask; mask &= mask - 1) {
        auto &reg = registers[0x28380 / 4 + std::countr_zero(mask)];
        changed |= reg != 0xFF;
        reg = 0xFF;
    }
    if (changed) {
        dirty.vs_regs = true;
        ++dirty.shader_regs_gen;
    }
}
}

uint64_t current_submission() { return running_submission; }
void set_current_submission(uint64_t submission) { running_submission = submission; }

Processor::Processor(Map map, Clock clock, DrawSink sink, TextureInvalidate invalidate)
    : Processor(map,clock,sink,invalidate,nullptr,nullptr) {}

Processor::Processor(Map map, Clock clock, DrawSink sink, TextureInvalidate invalidate,
                     WaitWork wait_work, SampleOcclusion sample_occlusion, SubmitWork submit_work,
                     CompletedWork completed_work, TextureCacheInvalidate invalidate_texture_cache,
                     QueueOcclusion queue_occlusion)
    : map(map), clock(clock), draw_sink(sink), invalidate(invalidate), wait_work(wait_work),
      sample_occlusion(sample_occlusion), submit_work(submit_work), completed_work(completed_work),
      invalidate_texture_cache(invalidate_texture_cache), queue_occlusion(queue_occlusion),
      cp_id(next_cp_id.fetch_add(1, std::memory_order_relaxed)) {
    if (getenv("RECOMP_LATTE_STATS")) feature_stats();
    for (unsigned i = 0; i < 32; i++) registers[0x28380/4 + i] = 0xFF;
    registers[0x98F0 / 4] = 0x00044902;
    registers[0x98F4 / 4] = 0x00FC0000;
    registers[0x28C08 / 4] = 1;
    registers[0x28C48 / 4] = ~0u;
}

void Processor::reset() {
    {
        std::lock_guard guard(wb_lock);
        writebacks.clear();
        wb_interrupts.clear();
        interrupts.clear();
        queries.clear();
        query_samples.clear();
        unsubmitted_writes = false;
        pending_writes.store(false, std::memory_order_release);
        pending_interrupts.store(false, std::memory_order_release);
        pending_wb_interrupts.store(false, std::memory_order_release);
    }
    dirty = {};
    submitted = retired = draws = syncs = events = 0;
    stream_needed = stream_written = 0;
    last_draw = {};
    fault_header = fault_address = 0;
    waited = false;
    error = nullptr;
    open_queries.clear();
    predicate = {};
    registers.fill(0);
    for (unsigned i = 0; i < 32; i++) registers[0x28380 / 4 + i] = 0xFF;
    registers[0x98F0 / 4] = 0x00044902;
    registers[0x98F4 / 4] = 0x00FC0000;
    registers[0x28C08 / 4] = 1;
    registers[0x28C48 / 4] = ~0u;
    queue.clear();
    stack.clear();
    queued_words = read_index = write_index = 0;
    index_type = 0;
    instances = 1;
    sampled_clock = 0;
    load_enable = shadow_enable = 0;
    shadow_base.fill(0);
    shadow_host.fill(nullptr);
    shadow_len.fill(0);
    batch_epoch.store(1, std::memory_order_relaxed);
    cp_id = next_cp_id.fetch_add(1, std::memory_order_relaxed);
}

bool Processor::submit(std::span<const uint8_t> bytes, uint32_t flags, uint64_t &timestamp) {
    if (bytes.size() >= kRingWords * 4u) return false;
    return submit_owned({bytes.begin(), bytes.end()}, flags, timestamp);
}

bool Processor::submit_owned(std::vector<uint8_t> bytes, uint32_t flags, uint64_t &timestamp) {
    bool fence = flags & 0x20000000;
    size_t words = bytes.size() / 4 + (fence ? 6 : 0);
    if (error || bytes.empty() || bytes.size() % 4 || (flags & 0x00800000) ||
        words >= kRingWords - queued_words) return false;
    uint64_t stamp = fence ? submitted + 1 : 0;
    queue.push_back({std::move(bytes), stamp, fence && !(flags & 0x00200000)});
    if (fence) submitted = stamp;
    timestamp = submitted;
    queued_words += words;
    write_index = (write_index + words) % kRingWords;
    return true;
}

uint32_t Processor::read(uint32_t offset) const {
    if (offset == 0x8700) return read_index;
    if (offset == 0xC114) return write_index;
    if (offset == 0x8010) return 0x1F; // command FIFO available
    if (offset == 0x3F38) return (uint32_t)sampled_clock;
    if (offset == 0x3F3C) return sampled_clock >> 32;
    if (offset >= registers.size() * 4 || offset % 4) return 0;
    return registers[offset / 4];
}

inline uint32_t range_bits(uint32_t s0, uint32_t s1, uint32_t base, uint32_t count) {
    if (s1 < base || s0 >= base + count) return 0u;
    const uint32_t lo = s0 > base ? s0 - base : 0u;
    const uint32_t hi = std::min(count - 1u, s1 - base);
    const uint32_t w = hi - lo + 1u;
    return w >= 32u ? ~0u : (((1u << w) - 1u) << lo);
}

inline void mark_resource_slots(latte::Processor::DirtyState &dirty, uint32_t s0, uint32_t s1) {
    if (s0 == s1) {
        if (s0 < 16u) dirty.tex[0] |= uint16_t(1u << s0);
        else if (s0 >= 128u && s0 < 144u) dirty.ubo[0] |= (1u << (16u + (s0 - 128u)));
        else if (s0 >= 160u && s0 < 176u) dirty.tex[1] |= uint16_t(1u << (s0 - 160u));
        else if (s0 >= 288u && s0 < 304u) dirty.ubo[1] |= (1u << (16u + (s0 - 288u)));
        else if (s0 >= 320u && s0 < 336u) dirty.attrib |= uint16_t(1u << (s0 - 320u));
        else if (s0 >= 336u && s0 < 352u) dirty.tex[2] |= uint16_t(1u << (s0 - 336u));
        else if (s0 >= 464u && s0 < 480u) dirty.ubo[2] |= (1u << (16u + (s0 - 464u)));
        return;
    }
    if (s0 < 16u) dirty.tex[0] |= uint16_t(range_bits(s0, s1, 0u, 16u));
    if (s1 >= 128u && s0 < 144u) dirty.ubo[0] |= range_bits(s0, s1, 128u, 16u) << 16;
    if (s1 >= 160u && s0 < 176u) dirty.tex[1] |= uint16_t(range_bits(s0, s1, 160u, 16u));
    if (s1 >= 288u && s0 < 304u) dirty.ubo[1] |= range_bits(s0, s1, 288u, 16u) << 16;
    if (s1 >= 320u && s0 < 336u) dirty.attrib |= uint16_t(range_bits(s0, s1, 320u, 16u));
    if (s1 >= 336u && s0 < 352u) dirty.tex[2] |= uint16_t(range_bits(s0, s1, 336u, 16u));
    if (s1 >= 464u && s0 < 480u) dirty.ubo[2] |= range_bits(s0, s1, 464u, 16u) << 16;
}

inline void mark_sampler_slots(latte::Processor::DirtyState &dirty, uint32_t s0, uint32_t s1) {
    if (s0 == s1) {
        if (s0 < 16u) dirty.sampler[0] |= uint16_t(1u << s0);
        else if (s0 >= 18u && s0 < 34u) dirty.sampler[1] |= uint16_t(1u << (s0 - 18u));
        else if (s0 >= 36u && s0 < 52u) dirty.sampler[2] |= uint16_t(1u << (s0 - 36u));
        return;
    }
    if (s0 < 16u) dirty.sampler[0] |= uint16_t(range_bits(s0, s1, 0u, 16u));
    if (s1 >= 18u && s0 < 34u) dirty.sampler[1] |= uint16_t(range_bits(s0, s1, 18u, 16u));
    if (s1 >= 36u && s0 < 52u) dirty.sampler[2] |= uint16_t(range_bits(s0, s1, 36u, 16u));
}

const bool g_trace_packets = std::getenv("RECOMP_LATTE_PACKETS") != nullptr;

void Processor::mark_dirty_range(uint32_t start_reg, uint32_t n) {
    if (!n) return;
    const uint32_t end_reg = start_reg + n * 4u;
    auto span_mask = [](uint32_t lo, uint32_t hi, uint32_t base, uint32_t count) -> uint32_t {
        const uint32_t range_end = base + 4u * count;
        if (hi <= base || lo >= range_end) return 0u;
        const uint32_t s0 = lo > base ? (lo - base) >> 2 : 0u;
        const uint32_t s1 = std::min(count - 1u, (std::min(hi, range_end) - 1u - base) >> 2);
        const uint32_t width = s1 - s0 + 1u;
        return width >= 32u ? ~0u : (((1u << width) - 1u) << s0);
    };
    if (start_reg < 0xAC00u) {
        if (end_reg > 0xA400u && start_reg < 0xA500u) ++dirty.border_gen[1];
        if (end_reg > 0xA600u && start_reg < 0xA700u) ++dirty.border_gen[0];
        return;
    }
    if (start_reg < 0x29000u) {
        if (end_reg <= 0x28000u) return;
        if (start_reg < 0x280C0u) {
            if (start_reg < 0x28014u) dirty.db = true;
            if (end_reg > 0x28040u) {
                dirty.cb |= uint8_t(span_mask(start_reg, end_reg, 0x28040u, 8u) |
                                    span_mask(start_reg, end_reg, 0x28060u, 8u) |
                                    span_mask(start_reg, end_reg, 0x28080u, 8u) |
                                    span_mask(start_reg, end_reg, 0x280A0u, 8u));
            }
        }
        if (end_reg > 0x28140u && start_reg < 0x28200u) {
            dirty.ubo[0] |= span_mask(start_reg, end_reg, 0x28140u, 16u);
            dirty.ubo[1] |= span_mask(start_reg, end_reg, 0x28180u, 16u);
            dirty.ubo[2] |= span_mask(start_reg, end_reg, 0x281C0u, 16u);
        }
        if (end_reg > 0x28380u && start_reg < 0x28400u) {
            dirty.vs_regs = true;
            ++dirty.shader_regs_gen;
        }
        if (end_reg > 0x28430u && start_reg < 0x28438u) dirty.db = true;
        if (end_reg > 0x28614u && start_reg < 0x28634u) {
            dirty.vs_regs = true;
            ++dirty.shader_regs_gen;
        }
        if (end_reg > 0x28644u && start_reg < 0x286D4u) {
            if (start_reg < 0x286C4u || (start_reg <= 0x286D0u && end_reg > 0x286CCu)) {
                dirty.ps_regs = true;
                ++dirty.shader_regs_gen;
            }
        }
        if (end_reg > 0x28780u && start_reg < 0x287A0u)
            dirty.blend |= uint8_t(span_mask(start_reg, end_reg, 0x28780u, 8u));
        if (start_reg <= 0x28800u && end_reg > 0x28800u) dirty.db = true;
        if (end_reg > 0x28940u && start_reg < 0x28A00u) {
            dirty.ubo[0] |= span_mask(start_reg, end_reg, 0x28940u, 16u);
            dirty.ubo[1] |= span_mask(start_reg, end_reg, 0x28980u, 16u);
            dirty.ubo[2] |= span_mask(start_reg, end_reg, 0x289C0u, 16u);
        }
        if (start_reg <= 0x28C04u && end_reg > 0x28C04u) {
            dirty.cb = 0xFFu;
            dirty.db = true;
        }
        return;
    }
    if (start_reg < 0x32000u) {
        if (end_reg > 0x30000u && start_reg < 0x31000u) ++dirty.alu_gen[1];
        if (end_reg > 0x31000u && start_reg < 0x32000u) ++dirty.alu_gen[0];
        return;
    }
    if (start_reg >= 0x38000u && start_reg < 0x3C000u) {
        const uint32_t s0 = (start_reg - 0x38000u) / 28u;
        const uint32_t s1 = n == 1u ? s0 : (std::min(end_reg, 0x3C000u) - 1u - 0x38000u) / 28u;
        mark_resource_slots(dirty, s0, s1);
        return;
    }
    if (start_reg >= 0x3C000u && start_reg < 0x3CFF0u) {
        const uint32_t s0 = (start_reg - 0x3C000u) / 12u;
        const uint32_t s1 = n == 1u ? s0 : (std::min(end_reg, 0x3CFF0u) - 1u - 0x3C000u) / 12u;
        mark_sampler_slots(dirty, s0, s1);
        return;
    }
    if (start_reg >= 0x3E200u && start_reg < 0x3E300u) {
        if (start_reg < 0x3E280u) ++dirty.loop_gen[1];
        if (end_reg > 0x3E280u) ++dirty.loop_gen[0];
    }
}

bool Processor::write(uint32_t offset, uint32_t value) {
    if (offset >= registers.size() * 4 || offset % 4) return false;
    const uint32_t idx = offset >> 2;
    const uint32_t prev = registers[idx];
    registers[idx] = value;
    if (offset >= 0x38000u && offset < 0x3C000u) {
        const uint32_t s = (offset - 0x38000u) / 28u;
        const bool consumed = (s < 16u) || (s >= 128u && s < 144u) || (s >= 160u && s < 176u) ||
                              (s >= 288u && s < 304u) || (s >= 320u && s < 352u) || (s >= 464u && s < 480u);
        if (__builtin_expect(!consumed && value != 0, 0)) count_unused_write(idx, value);
        if (prev != value) mark_resource_slots(dirty, s, s);
        return true;
    }
    if (offset >= 0x3C000u && offset < 0x3CFF0u) {
        const uint32_t s = (offset - 0x3C000u) / 12u;
        const bool consumed = (s < 16u) || (s >= 18u && s < 34u) || (s >= 36u && s < 52u);
        if (__builtin_expect(!consumed && value != 0, 0)) count_unused_write(idx, value);
        if (prev != value) mark_sampler_slots(dirty, s, s);
        return true;
    }
    if (offset >= 0x28000u && offset < 0x29000u) {
        if (value) {
            if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_stats().registers[idx]);
            const uint32_t ctx_idx = idx - 0x28000u / 4u;
            uint32_t bits = value & ~consumed_bits[ctx_idx];
            if (__builtin_expect(bits != 0, 0)) {
                auto &row = feature_stats().context_bits[ctx_idx];
                for (; bits; bits &= bits - 1) bump(row[std::countr_zero(bits)]);
            }
        }
        if (prev != value) mark_dirty_range(offset, 1);
        if (__builtin_expect(offset == 0x288E0u, 0)) clear_vertex_semantics(dirty, registers.data(), value);
        return true;
    }
    if (value) count_unused_write(idx, value);
    if (prev != value) mark_dirty_range(offset, 1);
    if (__builtin_expect(offset == 0x3F40u && value, 0)) sampled_clock = clock();
    if (__builtin_expect(offset == 0xC128u && (value & 0x40000000u), 0)) push_interrupt(177);
    return true;
}

// Stores big-endian words into a register range the caller has checked against its bank,
// with the effects write() has for the registers a bank can hold.
void Processor::write_words(uint32_t start_reg, const uint8_t *src, uint32_t n) {
    uint32_t *dst = registers.data() + (start_reg >> 2);
    const uint32_t end_reg = start_reg + n * 4u;
    // Fast path for resource and sampler descriptors wholly within consumed slot ranges.
    if (start_reg >= 0x38000u && end_reg <= 0x3C000u) {
        const uint32_t s0 = (start_reg - 0x38000u) / 28u;
        const uint32_t s1 = (end_reg - 1u - 0x38000u) / 28u;
        const bool consumed = (s1 < 16u) || (s0 >= 128u && s1 < 144u) || (s0 >= 160u && s1 < 176u) ||
                              (s0 >= 288u && s1 < 304u) || (s0 >= 320u && s1 < 352u) || (s0 >= 464u && s1 < 480u);
        if (__builtin_expect(consumed, 1)) {
            uint32_t diff = 0;
            for (uint32_t j = 0; j < n; ++j) {
                const uint32_t v = word(src + j * 4);
                diff |= dst[j] ^ v;
                dst[j] = v;
            }
            if (diff) mark_resource_slots(dirty, s0, s1);
            return;
        }
        mark_resource_slots(dirty, s0, s1);
    } else if (start_reg >= 0x3C000u && end_reg <= 0x3CFF0u) {
        const uint32_t s0 = (start_reg - 0x3C000u) / 12u;
        const uint32_t s1 = (end_reg - 1u - 0x3C000u) / 12u;
        const bool consumed = (s1 < 16u) || (s0 >= 18u && s1 < 34u) || (s0 >= 36u && s1 < 52u);
        if (__builtin_expect(consumed, 1)) {
            uint32_t diff = 0;
            for (uint32_t j = 0; j < n; ++j) {
                const uint32_t v = word(src + j * 4);
                diff |= dst[j] ^ v;
                dst[j] = v;
            }
            if (diff) mark_sampler_slots(dirty, s0, s1);
            return;
        }
        mark_sampler_slots(dirty, s0, s1);
    } else if (start_reg >= 0x28000u && end_reg <= 0x29000u) {
        const uint32_t base_idx = start_reg >> 2;
        const uint32_t ctx_base = base_idx - 0x28000u / 4u;
        uint32_t diff = 0;
        for (uint32_t j = 0; j < n; ++j) {
            const uint32_t value = word(src + j * 4);
            diff |= dst[j] ^ value;
            dst[j] = value;
            if (value) {
                const uint32_t idx = base_idx + j;
                if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_stats().registers[idx]);
                uint32_t bits = value & ~consumed_bits[ctx_base + j];
                if (__builtin_expect(bits != 0, 0)) {
                    auto &row = feature_stats().context_bits[ctx_base + j];
                    for (; bits; bits &= bits - 1) bump(row[std::countr_zero(bits)]);
                }
            }
        }
        if (diff) mark_dirty_range(start_reg, n);
        if (start_reg <= 0x288E0u && 0x288E0u - start_reg < n * 4u)
            clear_vertex_semantics(dirty, registers.data(), registers[0x288E0 / 4]);
        return;
    } else {
        mark_dirty_range(start_reg, n);
    }
    for (uint32_t j = 0; j < n; j++) {
        const uint32_t value = word(src + j * 4);
        dst[j] = value;
        if (value) count_unused_write(start_reg / 4 + j, value);
    }
}

ColorTarget Processor::color_target(unsigned slot) const {
    if (slot >= 8) return {};
    uint32_t offset = 4 * slot, size = registers[(0x28060 + offset) / 4], info = registers[(0x280A0 + offset) / 4];
    uint32_t pitch = ((size & 0x3FF) + 1) * 8;
    uint32_t pixels = (((size >> 10) & 0xFFFFF) + 1) * 64;
    return {registers[(0x28040 + offset) / 4] << 8, pitch, pixels / pitch, (info >> 2) & 63,
            (info >> 8) & 15, (info >> 12) & 7, (info >> 16) & 3, (registers[0x28238 / 4] >> (slot * 4)) & 15,
            ((info >> 22) & 1) != 0};
}

void Processor::push_interrupt(uint32_t source) {
    std::lock_guard guard(wb_lock);
    interrupts.push_back(source);
    pending_interrupts.store(true, std::memory_order_release);
}

uint32_t Processor::take_interrupt() {
    if (pending_interrupts.load(std::memory_order_acquire)) {
        std::lock_guard guard(wb_lock);
        if (!interrupts.empty()) {
            uint32_t source = interrupts.front();
            interrupts.pop_front();
            pending_interrupts.store(!interrupts.empty(), std::memory_order_release);
            return source;
        }
        pending_interrupts.store(false, std::memory_order_release);
    }
    return take_writeback_interrupt();
}

uint32_t Processor::take_writeback_interrupt() {
    if (!pending_wb_interrupts.load(std::memory_order_acquire)) return 0;
    std::lock_guard guard(wb_lock);
    if (wb_interrupts.empty()) {
        pending_wb_interrupts.store(false, std::memory_order_release);
        return 0;
    }
    uint32_t source = wb_interrupts.front();
    wb_interrupts.pop_front();
    pending_wb_interrupts.store(!wb_interrupts.empty(), std::memory_order_release);
    return source;
}

// Bit 63 marks each counter valid. The first backend carries the whole count.
void Processor::store_occlusion(uint8_t *dst, uint64_t sample, uint32_t mode) {
    for (uint32_t rb = 0; rb < kRenderBackends; rb++, sample = 0) {
        uint64_t value = sample | (1ull << 63);
        if (mode == 3) value = __builtin_bswap64(value);
        else value = uint64_t(swapped(value >> 32, mode)) << 32 | swapped(value, mode);
        memcpy(dst + rb * 16, &value, 8);
    }
}

void Processor::writeback_memory(const Writeback &write) {
    if (!write.size) return;
    if (auto *memory = map(write.address, write.span())) {
        if (write.occlusion) return store_occlusion(memory, write.data, write.mode);
        uint64_t data = write.clock ? clock() : write.data;
        if (write.mode == 3) {
            data = __builtin_bswap64(data);
            memcpy(memory, &data, 8);
        } else {
            uint32_t words[]{swapped(data, write.mode), swapped(data >> 32, write.mode)};
            memcpy(memory, words, write.size);
        }
    }
}

void Processor::writeback(const Writeback &write) {
    batch_epoch.fetch_add(1, std::memory_order_relaxed);
    if (write.size) {
        writeback_memory(write);
        if (invalidate && map(write.address, write.size)) invalidate(write.address, write.size);
    }
    if (write.interrupt) push_interrupt(181);
}

void Processor::publish_completed_writes() {
    if (pending_writes.load(std::memory_order_acquire)) publish_completed_writes(completed_work());
}

void Processor::publish_completed_writes(uint64_t done) {
    if (!pending_writes.load(std::memory_order_acquire)) return;
    std::vector<Writeback> ready;
    {
        std::lock_guard guard(wb_lock);
        while (!writebacks.empty() && writebacks.front().work != kNextSubmission && writebacks.front().work <= done) {
            Writeback job = std::move(writebacks.front());
            writebacks.pop_front();
            if (job.occlusion) {
                const uint64_t sample = job.occ_resolve ? job.occ_resolve(job.occ_state) : job.data;
                job.data = sample;
                if (job.occ_begin) {
                    queries[job.address] = sample;
                    query_samples.erase(job.address);
                } else {
                    auto it = queries.find(job.address - 8);
                    if (it != queries.end()) {
                        query_samples[job.address - 8] = sample - it->second;
                        queries.erase(it);
                    }
                }
            }
            writeback_memory(job);
            if (job.interrupt) {
                wb_interrupts.push_back(181);
                pending_wb_interrupts.store(true, std::memory_order_release);
            }
            ready.push_back(std::move(job));
        }
        pending_writes.store(!writebacks.empty(), std::memory_order_release);
    }
    if (!ready.empty()) {
        batch_epoch.fetch_add(1, std::memory_order_relaxed);
        if (invalidate) {
            for (const auto &job : ready)
                if (job.size && map(job.address, job.span())) invalidate(job.address, job.span());
        }
    }
}

void Processor::assign_unsubmitted(uint64_t work) {
    if (!std::exchange(unsubmitted_writes, false)) return;
    {
        std::lock_guard guard(wb_lock);
        for (auto &write : writebacks)
            if (write.work == kNextSubmission) write.work = work;
    }
    if (!work) publish_completed_writes(0);
}

void Processor::submit_unsubmitted() {
    if (unsubmitted_writes) assign_unsubmitted(submit_work(false));
}

// Unsubmitted writes get the waited work, so the next publish includes them.
void Processor::wait_for_gpu() {
    submit_unsubmitted();
    if (wait_work) wait_work();
}

bool Processor::wait_for_writeback(uint32_t address, uint32_t bytes) {
    if (!pending_writes.load(std::memory_order_acquire)) return false;
    publish_completed_writes();
    bool unsubmitted = false;
    {
        std::lock_guard guard(wb_lock);
        auto it = std::find_if(writebacks.begin(), writebacks.end(), [=](const Writeback &write) {
            return write.size && uint64_t(write.address) < uint64_t(address) + bytes &&
                   uint64_t(address) < uint64_t(write.address) + write.size;
        });
        if (it == writebacks.end()) return false;
        unsubmitted = it->work == kNextSubmission;
    }
    if (unsubmitted) submit_unsubmitted();
    return true;
}

// A query without a result yet draws when the no-wait hint is set; with HINT_WAIT (bit 12), wait for it.
bool Processor::predicated_out() {
    if (!predicate.active) return false;
    if (pending_writes.load(std::memory_order_acquire)) {
        publish_completed_writes();
        if (predicate.wait_hint) {
            bool need_wait = false;
            {
                std::lock_guard guard(wb_lock);
                for (const auto &w : writebacks) {
                    if (w.occlusion && (w.address == predicate.address || w.address == predicate.address + 8)) {
                        need_wait = true;
                        break;
                    }
                }
            }
            if (need_wait) {
                wait_for_gpu();
                publish_completed_writes();
            }
        }
    }
    std::lock_guard guard(wb_lock);
    auto query = query_samples.find(predicate.address);
    return query != query_samples.end() && (query->second != 0) != predicate.draw_visible;
}

Result Processor::fail(const char *reason) {
    uint32_t type = fault_header >> 30;
    count_feature(std::string("CP ") + reason, type == 3 ? (fault_header >> 8) & 255 : type);
    error = reason;
    return Result::Fault;
}

Result Processor::packet(Cursor &cursor) {
    const uint8_t *p = cursor.data + size_t(cursor.pos) * 4;
    uint32_t header = word(p), type = header >> 30;
    fault_header = header;
    fault_address = cursor.address + cursor.pos * 4;
    if (type == 2) {
        cursor.pos++;
        return Result::Busy;
    }
    uint32_t count = ((header >> 16) & 0x3FFF) + 1;
    if (count >= cursor.words - cursor.pos) return fail("truncated packet");
    auto arg = [&](uint32_t n) { return word(p + 4 + n * 4); };
    if (__builtin_expect(g_trace_packets, 0))
        fprintf(stderr, "Latte packet %08X %08X (%u words) %08X %08X\n", fault_address,
                header, count, arg(0), count > 1 ? arg(1) : 0);
    if (type == 0) {
        uint32_t reg = (header & 0xFFFF) * 4;
        if (reg + count * 4 > registers.size() * 4) return fail("type-0 register range");
        if (count == 1) write(reg, word(p + 4));
        else if (reg >= 0x28000u && std::any_of(std::begin(banks), std::end(banks), [=](Bank bank) {
                     return reg >= bank.start && reg + count * 4 <= bank.end;
                 }))
            write_words(reg, p + 4, count);
        else for (uint32_t n = 0; n < count; n++, reg += 4) write(reg, arg(n));
    } else if (type == 3) {
        uint32_t op = (header >> 8) & 0xFF;
        switch (op) {
        case 0x10: break; // NOP
        case 0x20: { // SET_PREDICATION, occlusion queries only
            uint32_t predicate_op = (arg(1) >> 16) & 7;
            if (count != 2 || predicate_op > 1 || (arg(1) >> 31)) return fail("unsupported query predicate");
            predicate = {arg(0) & ~7u, predicate_op == 1, bool(arg(1) & 0x100), bool(arg(1) & 0x1000)};
            break;
        }
        case 0x23: { // PRED_EXEC, single GPU with device ID 0.
            if (count != 1) return fail("PRED_EXEC length");
            uint32_t words = arg(0) & 0x3FFF;
            if (words > cursor.words - cursor.pos - 2) return fail("PRED_EXEC range");
            if (!(arg(0) & 0x01000000)) cursor.pos += words;
            break;
        }
        case 0x28:
            if (count != 2) return fail("CONTEXT_CONTROL length");
            if (arg(0) >> 31) load_enable = arg(0);
            if (arg(1) >> 31) shadow_enable = arg(1);
            break;
        case 0x2A: case 0x2F:
            if (count != 1) return fail("draw setup length");
            if (op == 0x2A) index_type = arg(0);
            else instances = std::max(1u, arg(0));
            break;
        case 0x27: case 0x2B: case 0x2D: case 0x2E: {
            const bool immediate = op == 0x2E;
            if (immediate) {
                uint32_t words = index_type & 1 ? arg(0) : arg(0) / 2 + (arg(0) & 1);
                if (count < 2 || words != count - 2) return fail("immediate draw length");
            } else if (count != (op == 0x27 ? 5u : op == 0x2B ? 4u : 2u)) return fail("draw length");
            if (predicated_out()) break;
            last_draw = {op, registers[0x8958 / 4], immediate ? arg(0) : arg(count - 2), instances, index_type,
                         op == 0x2D || immediate ? 0 : arg(op == 0x27 ? 1 : 0)};
            if (op == 0x2D && (arg(1) & 64)) {
                uint32_t offset = registers[0x28B28 / 4], filled = registers[0x28B2C / 4], stride = registers[0x28B30 / 4];
                last_draw.count = stride && filled > offset ? (filled - offset) / stride : 0;
            }
            static const bool trace_draws = getenv("RECOMP_LATTE_DRAWS") != nullptr;
            if (!draw_sink || trace_draws) last_draw.color = color_target(0);
            last_draw.fetch = registers[0x28894 / 4] << 8;
            last_draw.vertex = registers[0x28858 / 4] << 8;
            last_draw.pixel = registers[0x28840 / 4] << 8;
            draws++;
            if (draw_sink && immediate) {
                struct Reset { Draw &draw; ~Reset() { draw.immediate = {}; } } reset{last_draw};
                last_draw.immediate = {p + 12, (count - 2) * 4};
                draw_sink(*this);
            } else if (draw_sink) draw_sink(*this);
            if (trace_draws && draws <= 40) {
                const Draw &d = last_draw;
                fprintf(stderr, "Latte draw %llu primitive=%X count=%u target=%08X %ux%u "
                        "format=%X array=%u mask=%X DB=%08X FS=%08X/%X VS=%08X/%X PS=%08X/%X\n",
                        (unsigned long long)draws,
                        d.primitive, d.count, d.color.address, d.color.pitch, d.color.height,
                        d.color.format, d.color.array_mode, d.color.write_mask, read(0x28D0C),
                        d.fetch, read(0x28898), d.vertex, read(0x2885C), d.pixel, read(0x28844));
            }
            break;
        }
        case 0x32: {
            if (count != 3 || arg(1) || (arg(0) & 3) || stack.size() >= 8)
                return fail("indirect buffer descriptor");
            uint32_t words = arg(2);
            if (words > UINT32_MAX / 4) return fail("indirect buffer size");
            if (!words) break;
            const uint8_t *data = map(arg(0), words * 4);
            if (!data) return fail("unmapped indirect buffer");
            if (wait_for_writeback(arg(0),words*4)) return Result::Waiting;
            cursor.pos += count + 1;
            stack.push_back({data, arg(0), words, 0});
            return Result::Busy;
        }
        case 0x34: { // STRMOUT_BUFFER_UPDATE
            if (count != 5 || (arg(0) & ~0x307u)) return fail("stream-out update descriptor");
            uint32_t control = arg(0), slot = control >> 8, source = (control >> 1) & 3;
            uint32_t filled = read(0x8960 + slot * 4), offset = arg(3);
            uint8_t *dst = nullptr;
            if (control & 1) {
                dst = map(arg(1) & ~3u, 4);
                if (!dst || arg(2) || (arg(1) & 3) == 3) return fail("stream-out save address");
            }
            if (source == 1) offset = filled;
            if (source == 2) {
                const uint8_t *src = map(arg(3) & ~3u, 4);
                if (!src || arg(4) || (arg(3) & 3) == 3) return fail("stream-out load address");
                if (wait_for_writeback(arg(3) & ~3u,4)) return Result::Waiting;
                memcpy(&offset, src, 4);
                offset = swapped(offset, arg(3) & 3);
            }
            if (dst) {
                wait_for_gpu();
                publish_completed_writes();
                uint32_t value = swapped(filled, arg(1) & 3);
                memcpy(dst, &value, 4);
                if (invalidate) invalidate(arg(1) & ~3u, 4);
            }
            if (source != 3) write(0x28ADC + slot * 16, offset);
            break;
        }
        case 0x3B: { // COPY_DW, memory to register
            if (count != 5 || arg(0) != 1 || arg(2) || arg(4) || arg(3) >= registers.size() || (arg(1) & 3) == 3)
                return fail("COPY_DW descriptor");
            const uint8_t *src = map(arg(1) & ~3u, 4);
            if (!src) return fail("COPY_DW source");
            if (wait_for_writeback(arg(1) & ~3u,4)) return Result::Waiting;
            uint32_t value;
            memcpy(&value, src, 4);
            write(arg(3) * 4, swapped(value, arg(1) & 3));
            break;
        }
        case 0x3C: {
            if (count != 6 || (arg(0) & 7) == 7) return fail("WAIT_REG_MEM descriptor");
            uint32_t target = arg(1), value;
            if (arg(0) & 16) {
                uint8_t *memory = map(target & ~3u, 4);
                if (!memory || arg(2) || (target & 3) == 3) return fail("WAIT_REG_MEM address");
                if (wait_for_writeback(target & ~3u,4)) return Result::Waiting;
                memcpy(&value, memory, 4);
                value = swapped(value, target & 3);
            } else {
                if (target >= registers.size()) return fail("WAIT_REG_MEM register");
                value = read(target * 4);
            }
            if (!compare(value & arg(4), arg(3), arg(0) & 7)) {
                waited = true;
                return Result::Waiting;
            }
            ++batch_epoch;
            // CPU writes made before a wait ended precede the rest of the submission. A wait the
            // command processor did not block on may have ended long before it got here.
            if (std::exchange(waited,false)) set_current_submission(cp_id << 40 | ++started);
            break;
        }
        case 0x3D: case 0x47: {
            bool eop = op == 0x47;
            if (count != (eop ? 5u : 4u)) return fail("write packet length");
            // EOP has an extra event word before the target. MEM_WRITE uses DATA32.
            uint32_t address_word = eop ? 1 : 0;
            uint32_t target = arg(address_word), control = arg(address_word + 1);
            uint32_t sel = eop ? control >> 29 : ((control & 0x40000) ? 1 : 2);
            bool counter = !eop && (control & 0x10000);
            if (sel > 3 || (control & 0xFF) || (counter && (control & 0x4000)))
                return fail("write source or address");
            uint32_t size = sel == 0 ? 0 : sel == 1 ? 4 : 8, mode = target & 3;
            if (size && (!map(target & ~3u,size) || (mode == 3 && (size != 8 || (target & 4)))))
                return fail("unsupported write address");
            const bool interrupt = eop && (control & 0x03000000);
            if (size || interrupt) {
                const uint64_t data = (uint64_t(arg(address_word+3)) << 32) | arg(address_word+2);
                Writeback job{0,data,target & ~3u,size,mode,sel == 3 || counter,interrupt};
                // GX2 appends the consumed command buffer's end address after the root IB.
                const bool read_pointer = !eop && control == 0x40000 && mode == 2 &&
                    stack.size() == 1 && cursor.pos == 4 && cursor.words == 9 &&
                    word(cursor.data) == 0xC0023200 &&
                    uint32_t(data) == uint64_t(word(cursor.data+4))+4ull*word(cursor.data+12);
                if (read_pointer && wait_for_writeback(job.address,job.size)) return Result::Waiting;
                if (!read_pointer && submit_work && completed_work) {
                    if (interrupt) {
                        job.work = submit_work(false);
                        assign_unsubmitted(job.work);
                    } else {
                        job.work = kNextSubmission;
                        unsubmitted_writes = true;
                    }
                }
                if (job.work) {
                    std::lock_guard guard(wb_lock);
                    writebacks.push_back(job);
                    pending_writes.store(true, std::memory_order_release);
                } else {
                    if (wait_work && !read_pointer && !(submit_work && completed_work)) wait_work();
                    publish_completed_writes();
                    writeback(job);
                }
            }
            if (eop) write(0x28A90,arg(0) & 0x3f);
            break;
        }
        case 0x42: break; // PFP_SYNC_ME, a single in-order processor
        case 0x43:
            if (count != 4) return fail("SURFACE_SYNC length");
            // Only invalidate host-side UBO/geometry caches when shader, vertex, texture or stream caches sync.
            if (arg(0) & 0x18C00000u) ++batch_epoch;
            if (invalidate && (arg(0) & (1u << 23)) && arg(1) && arg(2) < (1u << 24)) {
                uint64_t size = uint64_t(arg(1)) << 8;
                // GX2Invalidate(UniformBlock, 0, -1) flushes the shader and texture caches for
                // uniform data; render targets stay valid unless CPU/CB/DB caches are invalidated.
                constexpr uint32_t cache_actions = 0x1F800000, tc_sh = 0x08800000;
                if (invalidate_texture_cache && !arg(2) && size >= 0xFFFFFF00 &&
                    (arg(0) & cache_actions) == tc_sh)
                    invalidate_texture_cache();
                else invalidate(arg(2) << 8, std::min<uint64_t>(size, UINT32_MAX));
            }
            syncs++;
            break;
        case 0x46:
            if (arg(0) == 0x115 && count == 3 && !arg(2)) {
                uint32_t address = arg(1) & ~7u, mode = arg(1) & 3;
                uint8_t *dst = map(address,kOcclusionSpan);
                if ((arg(1) & 4) || !dst) return fail("occlusion sample address");
                if (wait_for_writeback(address, 8)) return Result::Waiting;
                const bool begin = address < 8 || !open_queries.contains(address - 8);
                auto apply_immediate = [&](uint64_t sample) {
                    publish_completed_writes();
                    {
                        std::lock_guard guard(wb_lock);
                        if (begin) {
                            queries[address] = sample;
                            query_samples.erase(address);
                        } else {
                            auto it = queries.find(address - 8);
                            if (it != queries.end()) {
                                query_samples[address - 8] = sample - it->second;
                                queries.erase(it);
                            }
                        }
                    }
                    store_occlusion(dst, sample, mode);
                    if (invalidate) invalidate(address, kOcclusionSpan);
                };
                if (queue_occlusion && completed_work && submit_work) {
                    auto queued = queue_occlusion(begin);
                    if (!queued) return fail("precise occlusion unavailable");
                    if (begin) open_queries.insert(address);
                    else open_queries.erase(address - 8);
                    if (queued->work) {
                        std::lock_guard guard(wb_lock);
                        writebacks.push_back({queued->work, 0, address, 8, mode, false, false, true, begin,
                                              std::move(queued->state), queued->resolve});
                        pending_writes.store(true, std::memory_order_release);
                        if (queued->work == kNextSubmission) unsubmitted_writes = true;
                    } else {
                        apply_immediate(queued->samples);
                    }
                } else {
                    auto result = sample_occlusion ? sample_occlusion(begin) : std::optional<uint64_t>{0};
                    if (!result) return fail("precise occlusion unavailable");
                    if (begin) open_queries.insert(address);
                    else open_queries.erase(address - 8);
                    apply_immediate(*result);
                }
            } else if (arg(0) == 0x320 && (count == 2 || (count == 3 && !arg(2)))) {
                uint32_t address = arg(1) & ~7u, mode = arg(1) & 3;
                uint8_t *dst = map(address, 16);
                if ((arg(1) & 4) || !dst) return fail("stream statistics address");
                wait_for_gpu();
                publish_completed_writes();
                uint64_t sample[] = {stream_needed | (1ull << 63), stream_written | (1ull << 63)};
                for (auto value : sample) {
                    if (mode == 3) value = __builtin_bswap64(value);
                    else value = (uint64_t(swapped(value >> 32, mode)) << 32) | swapped(uint32_t(value), mode);
                    memcpy(dst, &value, 8);
                    dst += 8;
                }
                if (invalidate) invalidate(address, 16);
            } else if (count != 1) return fail("unimplemented event write-back");
            if ((arg(0) & 63) == 0x1F) write(0x8490, read(0x8490) | 1);
            write(0x28A90, arg(0) & 0x3F);
            events++;
            break;
        case 0x60: case 0x61: case 0x62: case 0x63:
        case 0x64: case 0x65: case 0x66: case 0x67: {
            unsigned index = op - 0x60;
            // LOAD_CONFIG_REG bit 31 requests an idle pipeline before the load. Queued draws
            // keep their own register state, so it waits only for pending writes into the loaded words.
            if (count < 4 || count % 2 || (arg(1) & 0x7FFFFFFF) || (arg(0) & 3))
                return fail("LOAD descriptor");
            if (!(load_enable & (1u << index))) break;
            const bool idle = (arg(1) >> 31) && wait_work;
            if (idle) publish_completed_writes();
            uint32_t base = arg(0);
            Bank bank = banks[index];
            // The first ranges keep their mapping for the load below.
            const uint8_t *sources[16];
            for (uint32_t i = 2; i < count; i += 2) {
                uint32_t offset = arg(i), n = arg(i + 1);
                if (!n) continue;
                if (uint64_t(offset) + n > (bank.end - bank.start) / 4 ||
                    uint64_t(base) + (uint64_t(offset) + n) * 4 > (1ull << 32))
                    return fail("LOAD range");
                const uint8_t *memory = map(base + offset * 4, n * 4);
                if (!memory) return fail("unmapped register shadow");
                if (i / 2 - 1 < std::size(sources)) sources[i / 2 - 1] = memory;
                if (wait_for_writeback(base+offset*4,n*4)) {
                    if (!idle) return Result::Waiting;
                    wait_for_gpu();
                    if (wait_for_writeback(base+offset*4,n*4)) return Result::Waiting;
                }
            }
            shadow_base[index] = base;
            const uint32_t shadow_bytes = bank.end - bank.start;
            shadow_host[index] = uint64_t(base) + shadow_bytes <= (1ull << 32) ? map(base, shadow_bytes) : nullptr;
            shadow_len[index] = shadow_host[index] ? shadow_bytes : 0;
            for (uint32_t i = 2; i < count; i += 2) {
                const uint32_t offset = arg(i), n = arg(i+1);
                if (!n) continue;
                const uint8_t *memory = i / 2 - 1 < std::size(sources) ? sources[i / 2 - 1] : map(base+offset*4,n*4);
                const uint32_t start_reg = bank.start + offset * 4;
                if (index == 2) {
                    uint32_t *dst_regs = registers.data() + start_reg / 4;
                    for (uint32_t j = 0; j < n; j++) dst_regs[j] = word(memory + j * 4);
                    mark_dirty_range(start_reg, n);
                } else {
                    write_words(start_reg, memory, n);
                }
            }
            break;
        }
        case 0x68: case 0x69: case 0x6A: case 0x6B:
        case 0x6C: case 0x6D: case 0x6E: case 0x6F: {
            const unsigned bank_idx = op - 0x68;
            Bank bank = banks[bank_idx];
            if (count == 1) break; // Offset only, no data words to write.
            if (uint64_t(arg(0)) + count - 1 > (bank.end - bank.start) / 4)
                return fail("register bank range");
            uint32_t offset = arg(0) * 4;
            if (shadow_enable & (1u << bank_idx)) {
                uint32_t base = shadow_base[bank_idx];
                uint8_t *dst = nullptr;
                if (uint64_t(offset) + (count - 1) * 4 <= shadow_len[bank_idx]) {
                    dst = shadow_host[bank_idx] + offset;
                } else {
                    if (uint64_t(base) + offset + (count - 1) * 4 > (1ull << 32)) return fail("shadow range");
                    dst = map(base + offset, (count - 1) * 4);
                    if (!dst) return fail("unmapped register shadow");
                }
                copy_shadow(dst, p + 8, count - 1);
            }
            const uint32_t start_reg = bank.start + offset;
            const uint32_t n = count - 1;
            if (bank_idx == 2) {
                uint32_t *dst_regs = registers.data() + start_reg / 4;
                const uint8_t *src = p + 8;
                uint32_t diff = 0;
                for (uint32_t j = 0; j < n; ++j) {
                    const uint32_t v = word(src + j * 4);
                    diff |= dst_regs[j] ^ v;
                    dst_regs[j] = v;
                }
                if (diff) mark_dirty_range(start_reg, n);
            } else {
                write_words(start_reg, p + 8, n);
            }
            break;
        }
        case 0x72: // STRMOUT_BASE_UPDATE
            if (count != 2 || arg(0) >= 4 || arg(1) >= (1u << 24)) return fail("stream base descriptor");
            write(0x28AD8 + arg(0) * 16, arg(1));
            break;
        case 0x73: // SURFACE_BASE_UPDATE, bindings take effect immediately
            if (count != 1) return fail("SURFACE_BASE_UPDATE length");
            break;
        case 0x74: // GX2 encodes one context register offset and value.
            if (count != 2 || arg(0) >= (banks[1].end - banks[1].start) / 4)
                return fail("context register range");
            write(banks[1].start + arg(0) * 4, arg(1));
            break;
        default: return fail("unsupported opcode");
        }
    } else return fail("unsupported packet type");
    cursor.pos += count + 1;
    return Result::Busy;
}

// Standalone callers have no outer submission boundary.
Result Processor::pump(unsigned budget) {
    const Result result = run(budget);
    if (result != Result::Fault) submit_unsubmitted();
    return result;
}

Result Processor::run(unsigned budget) {
    if (error) return Result::Fault;
    ++batch_epoch;
    publish_completed_writes();
    uint32_t *const regs = registers.data();
    struct SubmissionScope {
        ~SubmissionScope() { set_current_submission(0); }
    } scope;
    while (!queue.empty() && budget) {
        const Submission &submission = queue.front();
        if (stack.empty()) {
            stack.push_back({submission.bytes.data(), 0, (uint32_t)submission.bytes.size() / 4, 0});
            ++started;
        }
        set_current_submission(cp_id << 40 | started);
        for (;;) {
            Cursor &cursor = stack.back();
            const uint8_t *const base = cursor.data;
            uint32_t pos = cursor.pos;
            const uint32_t words = cursor.words;
            const size_t depth = stack.size();
            bool depth_changed = false;
            while (pos < words && budget) {
                const uint32_t header = word(base + size_t(pos) * 4);
                if (!g_trace_packets) {
                    if ((header & 0xFFFF0000u) == 0 && pos + 1 < words) {
                        const uint32_t idx = header;
                        const uint32_t val = word(base + size_t(pos + 1) * 4);
                        --budget;
                        pos += 2;
                        const uint32_t prev = regs[idx];
                        regs[idx] = val;
                        if (idx >= 0x38000u / 4u && idx < 0x3C000u / 4u) {
                            const uint32_t s = ((idx << 2) - 0x38000u) / 28u;
                            const bool consumed = (s < 16u) || (s >= 128u && s < 144u) || (s >= 160u && s < 176u) ||
                                                  (s >= 288u && s < 304u) || (s >= 320u && s < 352u) || (s >= 464u && s < 480u);
                            if (__builtin_expect(!consumed && val != 0, 0)) count_unused_write(idx, val);
                            if (prev != val) mark_resource_slots(dirty, s, s);
                            continue;
                        }
                        if (idx >= 0x30000u / 4u && idx < 0x32000u / 4u) {
                            if (prev != val) ++dirty.alu_gen[idx < 0x31000u / 4u ? 1 : 0];
                            continue;
                        }
                        if (idx >= 0x3C000u / 4u && idx < 0x3CFF0u / 4u) {
                            const uint32_t s = ((idx << 2) - 0x3C000u) / 12u;
                            const bool consumed = (s < 16u) || (s >= 18u && s < 34u) || (s >= 36u && s < 52u);
                            if (__builtin_expect(!consumed && val != 0, 0)) count_unused_write(idx, val);
                            if (prev != val) mark_sampler_slots(dirty, s, s);
                            continue;
                        }
                        if (idx >= 0x28000u / 4u && idx < 0x29000u / 4u) {
                            if (val) {
                                if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_stats().registers[idx]);
                                const uint32_t ctx_idx = idx - 0x28000u / 4u;
                                uint32_t bits = val & ~consumed_bits[ctx_idx];
                                if (__builtin_expect(bits != 0, 0)) {
                                    auto &row = feature_stats().context_bits[ctx_idx];
                                    for (; bits; bits &= bits - 1) bump(row[std::countr_zero(bits)]);
                                }
                            }
                            if (prev != val) mark_dirty_range(idx << 2, 1);
                            if (__builtin_expect(idx == 0x288E0u / 4u, 0)) clear_vertex_semantics(dirty, regs, val);
                            continue;
                        }
                        if (val) count_unused_write(idx, val);
                        if (prev != val) mark_dirty_range(idx << 2, 1);
                        if (__builtin_expect(idx == 0x3F40u / 4u && val, 0)) sampled_clock = clock();
                        if (__builtin_expect(idx == 0xC128u / 4u && (val & 0x40000000u), 0)) push_interrupt(177);
                        continue;
                    }
                    if ((header >> 30) == 2u) {
                        --budget;
                        ++pos;
                        continue;
                    }
                    if ((header >> 30) == 3u) {
                        const uint32_t op = (header >> 8) & 0xFFu;
                        const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u;
                        if (op >= 0x68u && op <= 0x6Fu && pos + count < words) {
                            const unsigned bank_idx = op - 0x68u;
                            const Bank bank = banks[bank_idx];
                            const uint8_t *p = base + size_t(pos) * 4u;
                            if (count > 1u) {
                                const uint32_t reg_off = word(p + 4);
                                const uint32_t n = count - 1u;
                                if (uint64_t(reg_off) + n <= (bank.end - bank.start) / 4u) {
                                    const uint32_t byte_off = reg_off * 4u;
                                    const bool shadowed = (shadow_enable & (1u << bank_idx)) != 0;
                                    if (!shadowed || uint64_t(byte_off) + n * 4u <= shadow_len[bank_idx]) {
                                        if (shadowed) copy_shadow(shadow_host[bank_idx] + byte_off, p + 8, n);
                                        const uint32_t start_reg = bank.start + byte_off;
                                        if (bank_idx == 1u && n == 1u) {
                                            write(start_reg, word(p + 8));
                                        } else if (bank_idx == 2u) {
                                            uint32_t *dst_regs = regs + (start_reg >> 2);
                                            const uint8_t *src = p + 8;
                                            uint32_t diff = 0;
                                            for (uint32_t j = 0; j < n; ++j) {
                                                const uint32_t v = word(src + j * 4u);
                                                diff |= dst_regs[j] ^ v;
                                                dst_regs[j] = v;
                                            }
                                            if (diff) mark_dirty_range(start_reg, n);
                                        } else {
                                            write_words(start_reg, p + 8, n);
                                        }
                                        --budget;
                                        pos += count + 1u;
                                        continue;
                                    }
                                }
                            } else {
                                --budget;
                                pos += 2u;
                                continue;
                            }
                        }
                        if (pos + count < words) {
                            if (op == 0x10u) {
                                --budget;
                                pos += count + 1u;
                                continue;
                            }
                            if (op == 0x74u && count == 2u) {
                                const uint32_t off = word(base + size_t(pos + 1) * 4);
                                if (off < (banks[1].end - banks[1].start) / 4) {
                                    const uint32_t val = word(base + size_t(pos + 2) * 4);
                                    const uint32_t idx = (banks[1].start >> 2) + off;
                                    const uint32_t prev = regs[idx];
                                    regs[idx] = val;
                                    if (val) {
                                        if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_stats().registers[idx]);
                                        uint32_t bits = val & ~consumed_bits[off];
                                        if (__builtin_expect(bits != 0, 0)) {
                                            auto &row = feature_stats().context_bits[off];
                                            for (; bits; bits &= bits - 1) bump(row[std::countr_zero(bits)]);
                                        }
                                    }
                                    if (prev != val) mark_dirty_range(idx << 2, 1);
                                    if (__builtin_expect(idx == 0x288E0u / 4u, 0)) clear_vertex_semantics(dirty, regs, val);
                                    --budget;
                                    pos += 3u;
                                    continue;
                                }
                            }
                        }
                    }
                }
                cursor.pos = pos;
                --budget;
                Result result = packet(cursor);
                if (result != Result::Busy) return result;
                if (stack.size() != depth) {
                    depth_changed = true;
                    break;
                }
                pos = cursor.pos;
            }
            if (depth_changed) continue;
            cursor.pos = pos;
            if (pos < words) return Result::Busy;
            break;
        }
        if (!budget) return Result::Busy;
        --budget;
        stack.pop_back();
        if (stack.empty()) {
            if (submission.stamp) retired = submission.stamp;
            if (submission.interrupt) push_interrupt(181);
            uint32_t words = submission.bytes.size() / 4 + (submission.stamp ? 6 : 0);
            queued_words -= words;
            read_index = (read_index + words) % kRingWords;
            queue.pop_front();
            ++batch_epoch;
        }
    }
    return queue.empty() ? Result::Idle : Result::Busy;
}
}
