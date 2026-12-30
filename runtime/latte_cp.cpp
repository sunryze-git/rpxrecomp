#include "latte_cp.h"
#include "gx2_flat_map.h"
#include "gx2_frame_arena.h"
#include "gx2_texture_tracker.h"
#include "latte_stats.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <utility>

namespace latte {
namespace {
std::atomic<uint64_t> next_cp_id{1};
thread_local uint64_t running_submission = 0;
thread_local uint64_t running_memory_wait = 0;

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

// Comparing first costs more than it saves: tiny shadow stores split 58/42 between unchanged and
// changed, which mispredicts, and the compare is an out-of-line call.
template<bool Disjoint>
inline void store_shadow(uint8_t *dst, const uint8_t *src, size_t bytes) {
    if constexpr (Disjoint) memcpy(dst, src, bytes);
    else memmove(dst, src, bytes);
}

// Inline the common SET packet sizes. The interpreter's source can overlap its shadow; a compiled
// list's source is host memory and cannot (Disjoint).
template<bool Disjoint>
inline void store_shadow_words(uint8_t *dst, const uint8_t *src, uint32_t words) {
    switch (words) {
    case 1: store_shadow<Disjoint>(dst, src, 4); break;
    case 3: store_shadow<Disjoint>(dst, src, 12); break;
    case 4: store_shadow<Disjoint>(dst, src, 16); break;
    case 7: store_shadow<Disjoint>(dst, src, 28); break;
    default: store_shadow<Disjoint>(dst, src, words * 4u); break;
    }
}

inline void copy_shadow(Processor &cp, uint32_t address, uint8_t *dst, const uint8_t *src, uint32_t words) {
    if (cp.stream_save_range().overlaps(address, words * 4)) cp.resolve_stream_save(address, words * 4);
    store_shadow_words<false>(dst, src, words);
}

struct Bank {
    uint32_t start, end;
};
constexpr Bank banks[] = {
    {0x8000, 0xAC00},   {0x28000, 0x29000}, {0x30000, 0x32000}, {0x3E380, 0x40000},
    {0x3E200, 0x3E380}, {0x38000, 0x3C000}, {0x3C000, 0x3CFF0}, {0x3CFF0, 0x3E200},
};
constexpr uint32_t kRingWords = 65536;

// Nonzero state written to a configuration or context register the draw path does not consume.
constexpr bool unused_draw_register(uint32_t r) {
    if (r >= 0x38000 && r < 0x3C000) {
        unsigned slot = (r - 0x38000) / 28;
        if ((slot >= 128 && slot < 144) || (slot >= 288 && slot < 304) || (slot >= 464 && slot < 480)) return false;
        return slot >= 16 && (slot < 160 || slot >= 176) && (slot < 320 || slot >= 352);
    }
    if (r >= 0x3C000 && r < 0x3CFF0) {
        unsigned slot = (r - 0x3C000) / 12;
        return slot >= 16 && (slot < 18 || slot >= 34) && (slot < 36 || slot >= 52);
    }
    if (r >= 0x3CFF0 && r < 0x40000)
        return r >= 0x3CFF8 && (r < 0x3E200 || r >= 0x3E300) && r != 0x3E380 && r != 0x3E384;
    if (r >= 0x8000 && r < 0xAC00)
        return r != 0x8490 && !(r >= 0x8960 && r <= 0x896C) && !(r >= 0x8C40 && r <= 0x8C4C) && r != 0x8958 &&
               r != 0x98F0 && r != 0x98F4 && r != 0x8010 && !(r >= 0xA400 && r < 0xA500) &&
               !(r >= 0xA600 && r < 0xA700) && !(r >= 0xA800 && r < 0xA900);
    if (r < 0x28000 || r >= 0x29000) return false;
    if ((r >= 0x28040 && r < 0x280C0) || (r >= 0x28380 && r < 0x28400) || (r >= 0x28410 && r <= 0x28420) ||
        (r >= 0x28430 && r <= 0x28450) || (r >= 0x28614 && r < 0x28634) || (r >= 0x28644 && r < 0x286C4) ||
        (r >= 0x28780 && r < 0x287A0) || (r >= 0x28940 && r < 0x28A00) || (r >= 0x28140 && r < 0x28200) ||
        (r >= 0x28AD0 && r <= 0x28B0C) || (r >= 0x28B28 && r <= 0x28B30) || (r >= 0x28B44 && r <= 0x28B50) ||
        (r >= 0x28E20 && r < 0x28E80))
        return false;
    switch (r) {
    case 0x28000:
    case 0x28004:
    case 0x2800C:
    case 0x28010:
    case 0x28028:
    case 0x2802C:
    case 0x28238:
    case 0x2823C:
    case 0x287A0:
    case 0x28240:
    case 0x28244:
    case 0x282D0:
    case 0x282D4:
    case 0x28408:
    case 0x2840C:
    case 0x286CC:
    case 0x286D0:
    case 0x28800:
    case 0x28808:
    case 0x2880C:
    case 0x28810:
    case 0x28814:
    case 0x2881C:
    case 0x28818:
    case 0x28840:
    case 0x28844:
    case 0x28858:
    case 0x2885C:
    case 0x28894:
    case 0x28898:
    case 0x288E0:
    case 0x28A00:
    case 0x28A04:
    case 0x28A90:
    case 0x28A94:
    case 0x28AA0:
    case 0x28AA4:
    case 0x28C04:
    case 0x28C08:
    case 0x28C48:
    case 0x28D0C:
    case 0x28D10:
    case 0x28D44:
    case 0x28DF8:
    case 0x28DFC:
    case 0x28E00:
    case 0x28E04:
    case 0x28E08:
    case 0x28E0C: return false;
    case 0x2886C:
    case 0x28870:
    case 0x28880:
    case 0x28884:
    case 0x288A8:
    case 0x288AC:
    case 0x288C8:
    case 0x28A40:
    case 0x28A6C:
    case 0x28AB0:
    case 0x28B20: return false;
    default: return true;
    }
}

constexpr auto unused_draw_bits = [] {
    std::array<uint64_t, 0x10000 / 64> bits{};
    for (uint32_t i = 0; i < 0x10000; ++i)
        if (unused_draw_register(i * 4)) bits[i >> 6] |= 1ull << (i & 63);
    return bits;
}();

inline bool is_unused_draw_reg(uint32_t idx) { return (unused_draw_bits[idx >> 6] >> (idx & 63)) & 1ull; }

// Bits outside these masks are stored but have no effect on a draw.
constexpr auto context_masks() {
    std::array<uint32_t, 0x400> masks;
    masks.fill(~0u);
    auto set = [&](unsigned addr, uint32_t mask, unsigned count = 1) {
        std::fill_n(masks.begin() + (addr - 0x28000) / 4, count, mask);
    };
    set(0x28000, 0x3FFFFFFF);
    set(0x28010, 0x02078007);
    set(0x28028, 0xFF);
    set(0x28060, 0x3FFFFFFF, 8);
    set(0x28080, 0x00FFE7FF, 8);
    set(0x280A0, 0x004F7FFC, 8);
    set(0x28140, 0x1FF, 48);
    set(0x28240, 0x3FFF3FFF, 2);
    set(0x28380, 0xFF, 32);
    set(0x28410, 0xF);
    set(0x28430, 0xFFFFFF, 2);
    set(0x28644, 0x4FF, 32);
    set(0x286CC, 0x7D3F);
    set(0x286D0, 0x1FF00);
    set(0x28780, 0x3FFF1FFF, 8);
    set(0x287A0, 0xFF);
    set(0x28800, 0xFFFFFFF7);
    set(0x28808, 0xFFFF78);
    set(0x2880C, 1);
    set(0x28810, 0x0C49003F);
    set(0x28814, 0x81807);
    set(0x28818, 0x13F);
    set(0x28C04, 3);
    set(0x28C08, 1);
    set(0x28D0C, 0x76F);
    set(0x28D10, 0x10000);
    set(0x28D44, 0x1FF01);
    set(0x28004, 0xFFE7FF);
    set(0x28A94, 1);
    set(0x28AB0, 1);
    set(0x28B20, 15);
    return masks;
}
constexpr auto consumed_bits = context_masks();

// Diagnostic counters: relaxed load+store avoids LOCK XADD overhead on every register write.
inline void bump(std::atomic<uint64_t> &counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// Counts a nonzero write to a register or context bit the draw path does not consume.
inline void count_unused_write(uint32_t idx, uint32_t value) {
    if (__builtin_expect(is_unused_draw_reg(idx), 0)) bump(feature_counters().registers[idx]);
    if (idx >= 0x28000 / 4 && idx < 0x29000 / 4) {
        unsigned i = idx - (0x28000 / 4);
        uint32_t bits = value & ~consumed_bits[i];
        if (__builtin_expect(bits != 0, 0)) {
            auto &row = feature_counters().context_bits[i];
            for (; bits; bits &= bits - 1) bump(row[std::countr_zero(bits)]);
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
uint64_t memory_wait_epoch() { return running_memory_wait; }

Processor::Processor(Map map, Clock clock, DrawSink sink, TextureInvalidate invalidate, WaitWork wait_work,
                     SampleOcclusion sample_occlusion, SubmitWork submit_work, CompletedWork completed_work,
                     TextureCacheInvalidate invalidate_texture_cache, QueueOcclusion queue_occlusion,
                     StreamCallbacks stream_callbacks)
    : map(map), clock(clock), draw_sink(sink), invalidate(invalidate), wait_work(wait_work),
      sample_occlusion(sample_occlusion), submit_work(submit_work), completed_work(completed_work),
      invalidate_texture_cache(invalidate_texture_cache), queue_occlusion(queue_occlusion),
      stream_callbacks(stream_callbacks), cp_id(next_cp_id.fetch_add(1, std::memory_order_relaxed)) {
    if (feature_stats_enabled()) feature_counters();
    for (unsigned i = 0; i < 32; i++) registers[0x28380 / 4 + i] = 0xFF;
    registers[0x98F0 / 4] = 0x00044902;
    registers[0x98F4 / 4] = 0x00FC0000;
    registers[0x28C08 / 4] = 1;
    registers[0x28C48 / 4] = ~0u;
}

void Processor::reset() {
    set_display_list_tracker(list_tracker);
    list_hits = list_compiles = list_invalidations = 0;
    {
        std::lock_guard guard(wb_lock);
        writebacks.clear();
        wb_interrupts.clear();
        interrupts.clear();
        queries.clear();
        query_samples.clear();
        unsubmitted_writes = false;
        pending_writes.store(false, std::memory_order_release);
        stream_saves.store({}, std::memory_order_release);
        pending_interrupts.store(false, std::memory_order_release);
        pending_wb_interrupts.store(false, std::memory_order_release);
    }
    mark_all_dirty();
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
    update_shadow_bounds();
    shadow_host.fill(nullptr);
    shadow_len.fill(0);
    batch_epoch.store(1, std::memory_order_relaxed);
    cp_id = next_cp_id.fetch_add(1, std::memory_order_relaxed);
}

bool Processor::idle() const { return queue.empty() && stack.empty() && !has_pending_writes() && !error; }

ProcessorState Processor::save_state() const {
    ProcessorState state{{submitted,
                          retired,
                          draws,
                          syncs,
                          events,
                          stream_needed,
                          stream_written,
                          sampled_clock,
                          read_index,
                          write_index,
                          index_type,
                          instances,
                          load_enable,
                          shadow_enable,
                          shadow_base,
                          predicate.address,
                          predicate.active,
                          predicate.draw_visible,
                          predicate.wait_hint,
                          registers},
                         {open_queries.begin(), open_queries.end()},
                         {},
                         {}};
    std::lock_guard guard(wb_lock);
    state.queries.assign(queries.begin(), queries.end());
    state.query_samples.assign(query_samples.begin(), query_samples.end());
    return state;
}

void Processor::restore_state(const ProcessorState &state) {
    const auto &s = state.fixed;
    {
        std::lock_guard guard(wb_lock);
        interrupts.clear();
        wb_interrupts.clear();
        pending_interrupts.store(false, std::memory_order_release);
        pending_wb_interrupts.store(false, std::memory_order_release);
        queries = {state.queries.begin(), state.queries.end()};
        query_samples = {state.query_samples.begin(), state.query_samples.end()};
    }
    open_queries = {state.open_queries.begin(), state.open_queries.end()};
    queue.clear();
    stack.clear();
    queued_words = 0;
    waited = false;
    submitted = s.submitted;
    retired = s.retired;
    draws = s.draws;
    syncs = s.syncs;
    events = s.events;
    stream_needed = s.stream_needed;
    stream_written = s.stream_written;
    sampled_clock = s.sampled_clock;
    read_index = s.read_index;
    write_index = s.write_index;
    index_type = s.index_type;
    instances = s.instances;
    load_enable = s.load_enable;
    shadow_enable = s.shadow_enable;
    shadow_base = s.shadow_base;
    predicate = {s.predicate_address, s.predicate_active != 0, s.predicate_draw_visible != 0,
                 s.predicate_wait_hint != 0};
    registers = s.registers;
    for (unsigned i = 0; i < 8; ++i) {
        const uint32_t bytes = banks[i].end - banks[i].start;
        shadow_host[i] = uint64_t(shadow_base[i]) + bytes <= (1ull << 32) ? map(shadow_base[i], bytes) : nullptr;
        shadow_len[i] = shadow_host[i] ? bytes : 0;
    }
    update_shadow_bounds();
    mark_all_dirty();
}

bool Processor::submit(std::span<const uint8_t> bytes, uint32_t flags, uint64_t &timestamp) {
    if (bytes.size() >= kRingWords * 4u) return false;
    std::vector<uint8_t> buffer;
    if (!recycled.empty()) {
        buffer = std::move(recycled.back());
        recycled.pop_back();
    }
    buffer.assign(bytes.begin(), bytes.end());
    return submit_owned(std::move(buffer), flags, timestamp);
}

void Processor::recycle_submissions(std::vector<std::vector<uint8_t>> &pool) {
    for (auto &buffer : recycled) pool.push_back(std::move(buffer));
    recycled.clear();
}

bool Processor::submit_owned(std::vector<uint8_t> bytes, uint32_t flags, uint64_t &timestamp) {
    bool fence = flags & 0x20000000;
    size_t words = bytes.size() / 4 + (fence ? 6 : 0);
    if (error || bytes.empty() || bytes.size() % 4 || (flags & 0x00800000) || words >= kRingWords - queued_words)
        return false;
    uint64_t stamp = fence ? submitted + 1 : 0;
    queue.push_back({std::move(bytes), stamp, fence && !(flags & 0x00200000)});
    unsynced_submissions = true;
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

const bool g_trace_packets = std::getenv("RECOMP_LATTE_PACKETS") != nullptr;

void Processor::mark_all_dirty() {
    DirtyState next;
    next.shader_regs_gen = dirty.shader_regs_gen + 1;
    for (unsigned i = 0; i < 2; ++i) {
        next.alu_gen[i] = dirty.alu_gen[i] + 1;
        next.loop_gen[i] = dirty.loop_gen[i] + 1;
        next.border_gen[i] = dirty.border_gen[i] + 1;
    }
    dirty = next;
}

namespace {
static_assert(std::is_standard_layout_v<Processor::DirtyState>);
static_assert(sizeof(Processor::DirtyState) <= 255);

enum class ChangeKind : uint8_t { None, Or32, Or16, Or8, SetBool, Inc64, VsRegs, PsRegs, Targets };

struct RegisterChange {
    ChangeKind kind{ChangeKind::None};
    uint8_t offset{};
    uint16_t words{1};
    uint32_t mask{};

    constexpr bool idempotent() const {
        return kind != ChangeKind::Inc64 && kind != ChangeKind::VsRegs && kind != ChangeKind::PsRegs;
    }
    constexpr bool same_effect(const RegisterChange &other) const {
        return kind == other.kind && offset == other.offset && mask == other.mask;
    }

    [[gnu::always_inline]] void apply(Processor::DirtyState &d) const {
        auto *base = reinterpret_cast<uint8_t *>(&d) + offset;
        switch (kind) {
        case ChangeKind::None: return;
        case ChangeKind::Or32: *reinterpret_cast<uint32_t *>(base) |= mask; return;
        case ChangeKind::Or16: *reinterpret_cast<uint16_t *>(base) |= uint16_t(mask); return;
        case ChangeKind::Or8: *base |= uint8_t(mask); return;
        case ChangeKind::SetBool: *reinterpret_cast<bool *>(base) = true; return;
        case ChangeKind::Inc64: ++(*reinterpret_cast<uint64_t *>(base)); return;
        case ChangeKind::VsRegs:
            d.vs_regs = true;
            ++d.shader_regs_gen;
            return;
        case ChangeKind::PsRegs:
            d.ps_regs = true;
            ++d.shader_regs_gen;
            return;
        case ChangeKind::Targets:
            d.cb = 0xFF;
            d.db = true;
            return;
        }
    }
};
static_assert(sizeof(RegisterChange) == 8);

constexpr RegisterChange rc_or32(size_t off, uint32_t mask) { return {ChangeKind::Or32, uint8_t(off), 1, mask}; }
constexpr RegisterChange rc_or16(size_t off, uint32_t mask) { return {ChangeKind::Or16, uint8_t(off), 1, mask}; }
constexpr RegisterChange rc_or8(size_t off, uint32_t mask) { return {ChangeKind::Or8, uint8_t(off), 1, mask}; }
constexpr RegisterChange rc_bool(size_t off) { return {ChangeKind::SetBool, uint8_t(off), 1, 0}; }
constexpr RegisterChange rc_inc64(size_t off) { return {ChangeKind::Inc64, uint8_t(off), 1, 0}; }

constexpr RegisterChange compute_context_register_change(uint32_t r) {
    using D = Processor::DirtyState;
    if (r >= 0x28000 && r < 0x28014) return rc_bool(offsetof(D, db));
    if (r >= 0x28040 && r < 0x280C0) return rc_or8(offsetof(D, cb), 1u << ((r / 4) & 7));
    if (r >= 0x28780 && r < 0x287A0) return rc_or8(offsetof(D, blend), 1u << ((r / 4) & 7));
    if ((r >= 0x28140 && r < 0x28200) || (r >= 0x28940 && r < 0x28A00)) {
        const size_t stage = ((r >> 6) & 3) - 1;
        return rc_or32(offsetof(D, ubo) + stage * sizeof(uint32_t), 1u << ((r / 4) & 15));
    }
    if ((r >= 0x28380 && r < 0x28400) || (r >= 0x28614 && r < 0x28634)) return {ChangeKind::VsRegs};
    if ((r >= 0x28644 && r < 0x286C4) || r == 0x286CC || r == 0x286D0) return {ChangeKind::PsRegs};
    if (r >= 0x28E20 && r < 0x28E80) return rc_or8(offsetof(D, ucp_mask), 1u << ((r - 0x28E20) / 16));
    if ((r >= 0x28AD0 && r < 0x28B10) || (r >= 0x28B44 && r <= 0x28B50)) return rc_bool(offsetof(D, stream_out));
    if ((r >= 0x288A4 && r <= 0x288BC) || (r >= 0x28AB4 && r <= 0x28ACC)) return rc_bool(offsetof(D, gs_rings));
    switch (r) {
    case 0x28858:
    case 0x2885C: return rc_bool(offsetof(D, vs_prog));
    case 0x28840:
    case 0x28844: return rc_bool(offsetof(D, ps_prog));
    case 0x28894:
    case 0x28898:
    case 0x288E0: return rc_bool(offsetof(D, fs_prog));
    case 0x2886C:
    case 0x28870:
    case 0x28880:
    case 0x28884: return rc_bool(offsetof(D, gs_prog));
    case 0x288C8:
    case 0x28A40:
    case 0x28A6C: return rc_bool(offsetof(D, gs_rings));
    case 0x2843C:
    case 0x28440:
    case 0x28444:
    case 0x28448:
    case 0x2844C:
    case 0x28450:
    case 0x28C08: return rc_bool(offsetof(D, viewport));
    case 0x28240:
    case 0x28244: return rc_bool(offsetof(D, scissor));
    case 0x28810: return rc_bool(offsetof(D, clip));
    case 0x28814:
    case 0x28818:
    case 0x2881C:
    case 0x28A00:
    case 0x28A04:
    case 0x28C48:
    case 0x28DF8:
    case 0x28DFC:
    case 0x28E00:
    case 0x28E04:
    case 0x28E08:
    case 0x28E0C: return rc_bool(offsetof(D, raster));
    case 0x28800:
    case 0x28430:
    case 0x28434:
    case 0x28028:
    case 0x2802C: return rc_bool(offsetof(D, depth_state));
    case 0x28808:
    case 0x28414:
    case 0x28418:
    case 0x2841C:
    case 0x28420:
    case 0x28238:
    case 0x2823C:
    case 0x287A0:
    case 0x28D0C: return rc_bool(offsetof(D, blend_common));
    case 0x28410:
    case 0x28438:
    case 0x28D44: return rc_bool(offsetof(D, alpha));
    case 0x28AB0:
    case 0x28B20: return rc_bool(offsetof(D, stream_out));
    case 0x28AA0:
    case 0x28AA4:
    case 0x28A94:
    case 0x2840C:
    case 0x28408: return rc_bool(offsetof(D, draw_params));
    case 0x28C04: return {ChangeKind::Targets};
    default: return {};
    }
}

constexpr std::array<RegisterChange, 1024> kContextRegChange = [] {
    std::array<RegisterChange, 1024> table{};
    for (uint32_t i = 0; i < 1024; ++i) table[i] = compute_context_register_change(0x28000u + i * 4u);
    return table;
}();

inline RegisterChange register_change(uint32_t r) {
    using D = Processor::DirtyState;
    if ((r & ~0xFFCu) == 0x28000u) return kContextRegChange[(r - 0x28000u) >> 2];
    if (r >= 0x38000 && r < 0x3C000) {
        const unsigned slot = (r - 0x38000) / 28;
        const uint32_t bit = 1u << (slot & 15);
        switch (slot / 16) {
        case 0: return rc_or16(offsetof(D, tex) + 0 * sizeof(uint16_t), bit);
        case 8: return rc_or32(offsetof(D, ubo) + 0 * sizeof(uint32_t), bit << 16);
        case 10: return rc_or16(offsetof(D, tex) + 1 * sizeof(uint16_t), bit);
        case 18: return rc_or32(offsetof(D, ubo) + 1 * sizeof(uint32_t), bit << 16);
        case 20: return rc_or16(offsetof(D, attrib), bit);
        case 21: return rc_or16(offsetof(D, tex) + 2 * sizeof(uint16_t), bit);
        case 29: return rc_or32(offsetof(D, ubo) + 2 * sizeof(uint32_t), bit << 16);
        }
        return {};
    }
    if (r >= 0x3C000 && r < 0x3CFF0) {
        const unsigned slot = (r - 0x3C000) / 12;
        if (slot < 52 && slot % 18 < 16)
            return rc_or16(offsetof(D, sampler) + size_t(slot / 18) * sizeof(uint16_t), 1u << (slot % 18));
        return {};
    }
    if (r >= 0x30000 && r < 0x32000) return rc_inc64(offsetof(D, alu_gen) + size_t(r < 0x31000) * sizeof(uint64_t));
    if (r >= 0x3E200 && r < 0x3E300) return rc_inc64(offsetof(D, loop_gen) + size_t(r < 0x3E280) * sizeof(uint64_t));
    if (r >= 0xA400 && r < 0xA500) return rc_inc64(offsetof(D, border_gen) + sizeof(uint64_t));
    if (r >= 0xA600 && r < 0xA700) return rc_inc64(offsetof(D, border_gen));
    if (r >= 0x8960 && r <= 0x896C) return rc_bool(offsetof(D, stream_out));
    if (r >= 0x8C40 && r <= 0x8C4C) return rc_bool(offsetof(D, gs_rings));
    if (r == 0x3CFF0 || r == 0x3CFF4 || r == 0x3E380 || r == 0x3E384) return rc_bool(offsetof(D, draw_params));
    return {};
}
}

struct Processor::CompiledDisplayList {
    enum class Kind : uint8_t { Nop, WriteSingle, WriteRange, IndexType, Instances, Draw, CallIB };
    static constexpr uint8_t kSideEffect = 1u << 0;
    static constexpr uint8_t kClearsSemantics = 1u << 0;
    static constexpr uint8_t kSingleChange = 1u << 1;
    // The target is cached after a call that resolved to a compiled list. It holds while the
    // cache's evict_epoch is unchanged and the target's validity epoch still holds.
    struct Call {
        uint32_t header, address, words;
        mutable CompiledDisplayList *target;
        mutable const uint8_t *data;
        mutable uint64_t evict_epoch;
    };
    struct Op {
        Kind kind{};
        uint8_t bank{0xFF}; // Shadow bank index for writes, PM4 opcode for Draw.
        uint8_t flags{};
        uint16_t words{};
        // Word offset in the list, and the budget this op costs: one unit for it plus one for each
        // NOP packet stripped in front of it, so a budget boundary matches the interpreter's.
        uint32_t pos{}, budget_cost{1};
        struct Single {
            uint32_t reg, value;
            RegisterChange change;
        };
        struct Range {
            uint32_t reg, values, changes;
            uint16_t count;
        };
        struct DrawArgs {
            uint32_t header, count, initiator, address;
        };
        union {
            Single single;
            Range range;
            DrawArgs draw;
            uint32_t value{};
        };
    };
    static_assert(sizeof(Op) == 32);
    gx2::TextureSpan span;
    uint32_t base_page{};
    uint64_t validated_epoch{}, last_use{}, last_use_frame{};
    // Tracks display_list_epoch() when !needs_verify, or dynamic_mark_epoch() when needs_verify.
    uint64_t checked_dl_epoch{UINT64_MAX};
    std::bitset<66> armed_mask{};
    bool changed{}, needs_verify{};
    uint8_t shadow_banks_mask{};
    uint32_t trailing_nops{};
    std::vector<Op> ops;
    std::vector<uint32_t> values;
    std::vector<RegisterChange> changes;
    std::vector<Call> calls;
    std::vector<uint8_t> source;

    // A draw can write StreamOut into later commands. Check all bytes we can
    // consume through the next draw, including folded NOPs. That draw checks
    // again, and a fresh call still validates the whole list.
    [[gnu::noinline]] bool changed_after_draw(const Cursor &cursor, uint32_t pos, uint32_t next) const {
        uint32_t end = cursor.words;
        for (; next < ops.size(); ++next) {
            const auto &op = ops[next];
            if (op.kind == Kind::Draw) {
                end = op.pos + op.words;
                break;
            }
        }
        return pos < end && memcmp(source.data() + 4 * pos, cursor.data + 4 * pos, 4 * (end - pos)) != 0;
    }

    size_t bytes() const {
        return ops.capacity() * sizeof(Op) + values.capacity() * 4 + changes.capacity() * sizeof(RegisterChange) +
               calls.capacity() * sizeof(Call) + source.capacity();
    }

    void write_range(Op &op, uint32_t reg, uint32_t count, const uint8_t *src) {
        op.kind = Kind::WriteRange;
        const uint32_t first_change = uint32_t(changes.size());
        op.range = {reg, uint32_t(values.size()), first_change, uint16_t(count)};
        op.flags = (reg <= 0x288E0 && 0x288E0 - reg < count * 4) ? kClearsSemantics : 0;
        for (uint32_t i = 0; i < count; ++i) values.push_back(word(src + 4 * i));
        // Match write_words' partial descriptors and its one generation bump per changed ALU bank,
        // while coalescing adjacent identical idempotent dirty marks (viewport, depth, clip planes, etc.).
        for (uint32_t i = 0; i < count;) {
            const auto r = reg + 4 * i;
            auto change = register_change(r);
            uint32_t n = 1;
            if (r >= 0x30000 && r < 0x32000) n = 1024 - (r / 4) % 1024;
            if (r >= 0x38000 && r < 0x3C000) n = 7 - ((r - 0x38000) / 4) % 7;
            if (r >= 0x3C000 && r < 0x3CFF0) n = 3 - ((r - 0x3C000) / 4) % 3;
            const uint32_t step = std::min(n, count - i);
            if (changes.size() > first_change && change.idempotent() && changes.back().same_effect(change) &&
                uint32_t(changes.back().words) + step <= UINT16_MAX) {
                changes.back().words = uint16_t(changes.back().words + step);
            } else {
                change.words = uint16_t(step);
                changes.push_back(change);
            }
            i += step;
        }
        if (changes.size() == first_change + 1) op.flags |= kSingleChange;
    }

    bool decode(const Cursor &cursor, uint32_t index_type) {
        span = {cursor.address, cursor.words * 4};
        source.assign(cursor.data, cursor.data + span.size);
        bool known_index_type = true;
        uint32_t nops = 0;
        for (uint32_t pos = 0; pos < cursor.words;) {
            const auto *p = source.data() + 4 * pos;
            const auto header = word(p), type = header >> 30;
            const uint32_t count = type == 2 ? 0 : ((header >> 16) & 0x3FFF) + 1;
            if (count >= cursor.words - pos) return false;
            Op op;
            op.words = count + 1;
            op.pos = pos;
            pos += op.words;
            if (!decode_op(op, header, p, type, count, index_type, known_index_type)) return false;
            // NOPs cost budget but need no replay step. They fold into the next op's cost.
            if (op.kind == Kind::Nop) {
                ++nops;
                continue;
            }
            op.budget_cost = nops + 1;
            nops = 0;
            if ((op.kind == Kind::WriteSingle || op.kind == Kind::WriteRange) && op.bank < 8)
                shadow_banks_mask |= 1u << op.bank;
            ops.push_back(op);
        }
        trailing_nops = nops;
        return true;
    }

private:
    bool decode_op(Op &op, uint32_t header, const uint8_t *p, uint32_t type, uint32_t count, uint32_t &index_type,
                   bool &known_index_type) {
        if (type == 2) return true;
        auto arg = [&](uint32_t i) { return word(p + 4 + 4 * i); };
        auto single = [&](uint32_t reg, uint32_t value) {
            op.kind = Kind::WriteSingle;
            op.single = {reg, value, register_change(reg)};
            op.flags = (reg == 0x288E0 || reg == 0x3F40 || reg == 0xC128) ? kSideEffect : 0;
        };
        if (!type) {
            const uint32_t reg = (header & 0xFFFF) * 4;
            if (count == 1) single(reg, arg(0));
            else if (reg >= 0x28000 && std::ranges::any_of(banks, [&](Bank bank) {
                         return reg >= bank.start && reg + count * 4 <= bank.end;
                     }))
                write_range(op, reg, count, p + 4);
            else return false;
            return true;
        }
        if (type != 3) return false;
        const auto code = (header >> 8) & 0xFF;
        switch (code) {
        case 0x10: break;
        case 0x68:
        case 0x69:
        case 0x6A:
        case 0x6B:
        case 0x6C:
        case 0x6D:
        case 0x6E:
        case 0x6F: {
            if (count == 1) break;
            op.bank = code - 0x68;
            const Bank bank = banks[op.bank];
            if (uint64_t(arg(0)) + count - 1 > (bank.end - bank.start) / 4) return false;
            if (count == 2) single(bank.start + 4 * arg(0), arg(1));
            else write_range(op, bank.start + 4 * arg(0), count - 1, p + 8);
            break;
        }
        case 0x74:
            if (count != 2 || arg(0) >= (banks[1].end - banks[1].start) / 4) return false;
            single(banks[1].start + 4 * arg(0), arg(1));
            break;
        case 0x2A:
        case 0x2F:
            if (count != 1) return false;
            op.kind = code == 0x2A ? Kind::IndexType : Kind::Instances;
            op.value = code == 0x2A ? arg(0) : std::max(1u, arg(0));
            if (code == 0x2A) {
                index_type = op.value;
                known_index_type = true;
            }
            break;
        case 0x27:
        case 0x2B:
        case 0x2D:
        case 0x2E:
            if (code == 0x2E) {
                const uint32_t halfwords = arg(0) / 2 + (arg(0) & 1);
                if (count < 2) return false;
                if (known_index_type) {
                    if ((index_type & 1 ? arg(0) : halfwords) != count - 2) return false;
                } else if (arg(0) != count - 2 && halfwords != count - 2) return false;
            } else if (count != (code == 0x27 ? 5u : code == 0x2B ? 4u : 2u)) return false;
            op.kind = Kind::Draw;
            op.bank = uint8_t(code);
            op.draw = {header, code == 0x2E ? arg(0) : arg(count - 2), arg(code == 0x2E ? 1 : count - 1),
                       code == 0x27   ? arg(1)
                       : code == 0x2B ? arg(0)
                                      : 0};
            break;
        case 0x32:
            if (count != 3 || arg(1) || (arg(0) & 3) || arg(2) > UINT32_MAX / 4) return false;
            op.kind = Kind::CallIB;
            op.value = uint32_t(calls.size());
            calls.push_back({header, arg(0), arg(2), nullptr, nullptr, 0});
            known_index_type = false;
            break;
        default: return false;
        }
        return true;
    }
};

struct Processor::DisplayListCache {
    struct Recent {
        uint64_t key{}, hash{};
        // 0 = sighting hash, 1 = uncompilable/unwatchable, 2 = Dynamic page (hash stores dynamic_reset_epoch).
        uint8_t reject_kind{};
    };
    // Two ways per set, filled round-robin, so a list that hashes like another still gets its second sighting.
    // 2,048 entries keep a title's ~1,200 lists from thrashing in 48 KB.
    std::array<std::array<Recent, 2>, 1024> recent{};
    uint8_t recent_rr{};
    gx2::SlabMap<uint64_t, CompiledDisplayList> entries;
    gx2::FlatMap<uint32_t, gx2::SmallVector<uint64_t, 4>> page_to_dls;
    std::vector<uint32_t> scratch_fault_pages;
    std::vector<uint64_t> scratch_keys;
    uint64_t clock{};
    // Moves whenever a list is evicted or recompiled in place, which invalidates cached CallIB targets.
    uint64_t evict_epoch{1};
    size_t bytes{};

    void add_page_ref(uint32_t page, uint64_t key) {
        auto &list = page_to_dls[page];
        if (std::find(list.begin(), list.end(), key) == list.end()) list.emplace_back(key);
    }
    void remove_page_ref(uint32_t page, uint64_t key) {
        auto it = page_to_dls.find(page);
        if (it == page_to_dls.end()) return;
        auto &list = it->second;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i] == key) {
                list.erase(list.begin() + i);
                break;
            }
        }
        if (list.empty()) page_to_dls.erase(it);
    }
    void untrack_entry(gx2::DisplayListTracker &tracker, uint64_t key, CompiledDisplayList &entry) {
        tracker.pages.remove_display_list_logical(entry.span.addr, entry.span.size);
        for (size_t i = 0; i < entry.armed_mask.size(); ++i) {
            if (!entry.armed_mask.test(i)) continue;
            const uint32_t page = entry.base_page + uint32_t(i);
            remove_page_ref(page, key);
            tracker.pages.remove_armed_dl_page(page);
            tracker.writes.untrack_page(page, gx2::WriteTracker::WatchKind::DisplayList);
        }
        entry.armed_mask.reset();
    }
};

void Processor::evict_display_list(gx2::DisplayListTracker &tracker, uint64_t key, CompiledDisplayList *old) {
    // A nested call can evict a suspended ancestor. Its word cursor remains valid.
    for (auto &frame : stack)
        if (frame.compiled == old) frame.compiled = nullptr;
    ++display_lists->evict_epoch;
    display_lists->bytes -= old->bytes();
    display_lists->untrack_entry(tracker, key, *old);
    display_lists->entries.erase(key);
}

Processor::~Processor() { set_display_list_tracker({}); }

void Processor::set_display_list_tracker(std::weak_ptr<gx2::DisplayListTracker> tracker) {
    if (display_lists) {
        for (auto &cursor : stack) cursor.compiled = nullptr;
        if (auto old = list_tracker.lock()) {
            std::lock_guard guard(old->lock);
            if (!old->detached)
                for (auto &[key, entry] : display_lists->entries) display_lists->untrack_entry(*old, key, *entry);
        }
        display_lists.reset();
    }
    list_tracker = std::move(tracker);
    if (!list_tracker.expired()) display_lists = std::make_unique<DisplayListCache>();
    lists_synced = false;
    synced_batch = 0;
}

void Processor::update_shadow_bounds() {
    shadow_lo = UINT64_MAX;
    shadow_hi = 0;
    for (uint32_t mask = shadow_enable & 0xFF; mask; mask &= mask - 1) {
        const auto i = std::countr_zero(mask);
        shadow_lo = std::min<uint64_t>(shadow_lo, shadow_base[i]);
        shadow_hi = std::max<uint64_t>(shadow_hi, uint64_t(shadow_base[i]) + banks[i].end - banks[i].start);
    }
}

bool Processor::overlaps_shadow(uint32_t address, uint32_t size) const {
    if (uint64_t(address) >= shadow_hi || uint64_t(address) + size <= shadow_lo) return false;
    for (uint32_t mask = shadow_enable & 0xFF; mask; mask &= mask - 1) {
        const auto i = std::countr_zero(mask);
        if (uint64_t(address) < uint64_t(shadow_base[i]) + banks[i].end - banks[i].start &&
            uint64_t(shadow_base[i]) < uint64_t(address) + size)
            return true;
    }
    return false;
}

void Processor::sync_display_lists() {
    lists_synced = false;
    synced_batch = 0;
    list_writes.store(false, std::memory_order_release);
    if (auto tracker = list_tracker.lock()) {
        std::lock_guard guard(tracker->lock);
        lists_synced = !tracker->detached && tracker->writes.is_available() &&
                       (display_lists->entries.empty() || tracker->writes.sync_tracked_static_pages());
        if (lists_synced && !display_lists->entries.empty()) {
            synced_batch = batch_id();
            auto &cache = *display_lists;
            tracker->writes.take_dl_fault_pages(cache.scratch_fault_pages);
            if (!cache.scratch_fault_pages.empty()) {
                const uint64_t now_frame = tracker->writes.frame();
                for (uint32_t page : cache.scratch_fault_pages) {
                    auto it = cache.page_to_dls.find(page);
                    if (it == cache.page_to_dls.end()) continue;
                    cache.scratch_keys.assign(it->second.begin(), it->second.end());
                    // Evict idle/dead DLs on the faulted page first.
                    for (uint64_t key : cache.scratch_keys) {
                        auto *entry = cache.entries.get(key);
                        if (!entry || now_frame < entry->last_use_frame + 4) continue;
                        bool active = false;
                        for (const auto &frame : stack)
                            if (frame.compiled == entry) {
                                active = true;
                                break;
                            }
                        if (!active) evict_display_list(*tracker, key, entry);
                    }
                    // On a hot page (>= 2 fault frames), convert remaining live DLs to needs_verify and disarm page.
                    if (!tracker->writes.is_hot_disarmed(page)) continue;
                    it = cache.page_to_dls.find(page);
                    if (it == cache.page_to_dls.end()) continue;
                    cache.scratch_keys.assign(it->second.begin(), it->second.end());
                    cache.page_to_dls.erase(it);
                    for (uint64_t key : cache.scratch_keys) {
                        auto *entry = cache.entries.get(key);
                        if (!entry) continue;
                        entry->needs_verify = true;
                        entry->checked_dl_epoch = UINT64_MAX;
                        for (auto &frame : stack)
                            if (frame.compiled == entry) frame.verify_run = 0;
                        const uint32_t idx = page - entry->base_page;
                        if (idx < entry->armed_mask.size() && entry->armed_mask.test(idx)) {
                            entry->armed_mask.reset(idx);
                            tracker->pages.remove_armed_dl_page(page);
                            tracker->writes.untrack_page(page, gx2::WriteTracker::WatchKind::DisplayList);
                        }
                    }
                    ++cache.evict_epoch;
                }
            }
        }
        if (!lists_synced)
            for (auto &cursor : stack) cursor.compiled = nullptr;
    } else {
        set_display_list_tracker({});
    }
}

void Processor::lookup_display_list(Cursor &cursor, gx2::DisplayListTracker *tracker) {
    // At most 65 pages, so even an unaligned IB needs at most two page-table groups. A predicate never changes
    // register writes, only draws, so a compiled list is replayed under one. A list is compiled only without one,
    // so predicated lists add no watches.
    if (!lists_synced || cursor.words > kRingWords || g_trace_packets || feature_stats_enabled() ||
        overlaps_shadow(cursor.address, cursor.words * 4))
        return;
    // A sync keeps the tracker run() locked: it only resets the processor when that tracker is gone.
    if (list_writes.load(std::memory_order_acquire)) sync_display_lists();
    if (!lists_synced) return;
    if (!tracker || tracker->detached) return;
    auto &pages = tracker->pages;
    auto &cache = *display_lists;
    const auto address = cursor.address, size = cursor.words * 4;
    const uint64_t key = (uint64_t(address) << 32) | cursor.words;
    auto &set = cache.recent[((address ^ cursor.words) * 0x9E3779B1u) >> 22];
    auto find_recent = [&]() -> DisplayListCache::Recent * {
        for (auto &way : set)
            if (way.key == key) return &way;
        return nullptr;
    };
    auto remember = [&](DisplayListCache::Recent value) {
        auto *way = find_recent();
        if (!way) way = &set[cache.recent_rr++ & 1];
        *way = value;
    };
    auto *entry = cache.entries.get(key);
    auto hit = [&](uint64_t epoch) {
        entry->last_use = ++cache.clock;
        entry->last_use_frame = tracker->writes.frame();
        cursor.compiled = entry;
        entry->checked_dl_epoch = epoch;
        if (entry->needs_verify) {
            cursor.verify_run = run_seq;
        } else {
            cursor.checked_epoch = epoch;
        }
        ++list_hits;
    };
    if (entry) {
        if (!entry->needs_verify) {
            const auto checked = pages.display_list_epoch();
            if (entry->checked_dl_epoch == checked) return hit(checked);
        } else {
            const auto dyn_ep = pages.dynamic_mark_epoch();
            if (entry->checked_dl_epoch == dyn_ep && !memcmp(entry->source.data(), cursor.data, size))
                return hit(dyn_ep);
        }
    } else {
        if (predicate.active) return;
        if (const auto *seen = find_recent()) {
            if (seen->reject_kind == 1 || (seen->reject_kind == 2 && seen->hash == pages.dynamic_reset_epoch())) return;
        }
    }
    std::lock_guard guard(tracker->lock);
    if (tracker->detached) return;
    auto evict = [&](uint64_t old_key, CompiledDisplayList *old) { evict_display_list(*tracker, old_key, old); };
    if (pages.range_has_flag(address, size, gx2::PageKind::Dynamic)) {
        if (entry) evict(key, entry);
        remember({key, pages.dynamic_reset_epoch(), 2});
        return;
    }
    if (entry) {
        const auto epoch = pages.range_max_dirty_epoch(address, size);
        if ((!entry->needs_verify && entry->validated_epoch >= epoch) ||
            !memcmp(entry->source.data(), cursor.data, size)) {
            entry->validated_epoch = epoch;
            return hit(entry->needs_verify ? pages.dynamic_mark_epoch() : pages.display_list_epoch());
        }
        if (predicate.active) return;
        ++list_invalidations;
        if (entry->changed) {
            pages.mark_dynamic(address, size);
            evict(key, entry);
            remember({key, pages.dynamic_reset_epoch(), 2});
            return;
        }
    } else {
        const auto *seen = find_recent();
        if (seen && seen->reject_kind == 1) return;
        const auto hash = gx2::hash_bytes(cursor.data, size);
        if (!seen || seen->reject_kind != 0 || seen->hash != hash) {
            remember({key, hash, 0});
            return;
        }
    }
    CompiledDisplayList next;
    if (!next.decode(cursor, index_type)) {
        remember({key, 0, 1});
        if (entry) evict(key, entry);
        return;
    }
    if (entry) {
        for (auto &frame : stack)
            if (frame.compiled == entry) frame.compiled = nullptr;
        ++cache.evict_epoch;
        cache.bytes -= entry->bytes();
        next.base_page = entry->base_page;
        next.armed_mask = entry->armed_mask;
        next.needs_verify = entry->needs_verify;
        next.changed = true;
    } else {
        const uint32_t first_p = address / gx2::kBlockBytes;
        const uint32_t last_p = uint32_t((uint64_t(address) + size + gx2::kBlockBytes - 1) / gx2::kBlockBytes);
        next.base_page = first_p;
        auto rollback_armed = [&] {
            for (size_t i = 0; i < next.armed_mask.size(); ++i)
                if (next.armed_mask.test(i))
                    tracker->writes.untrack_page(first_p + uint32_t(i), gx2::WriteTracker::WatchKind::DisplayList);
            next.armed_mask.reset();
        };
        uint64_t seen;
        for (uint32_t p = first_p; p < last_p; ++p) {
            if (tracker->writes.is_hot_disarmed(p)) {
                next.needs_verify = true;
            } else {
                if (!tracker->writes.track_page(p, gx2::WriteTracker::WatchKind::DisplayList, &seen)) {
                    rollback_armed();
                    remember({key, 0, 1});
                    return;
                }
                next.armed_mask.set(p - first_p);
            }
        }
        // A patch between decoding and arming the watch must not become the baseline.
        if (memcmp(next.source.data(), cursor.data, size)) {
            rollback_armed();
            if (auto *way = find_recent()) *way = {};
            return;
        }
        pages.add_display_list_logical(address, size);
        for (size_t i = 0; i < next.armed_mask.size(); ++i) {
            if (!next.armed_mask.test(i)) continue;
            const uint32_t page = first_p + uint32_t(i);
            pages.add_armed_dl_page(page);
            cache.add_page_ref(page, key);
        }
        entry = &cache.entries[key];
    }
    next.validated_epoch = pages.range_max_dirty_epoch(address, size);
    next.last_use = ++cache.clock;
    next.last_use_frame = tracker->writes.frame();
    cache.bytes += next.bytes();
    *entry = std::move(next);
    while (cache.entries.size() > 4096 || cache.bytes > (32u << 20)) {
        auto oldest = cache.entries.begin();
        for (auto it = oldest; it != cache.entries.end(); ++it)
            if (it->second->last_use < oldest->second->last_use) oldest = it;
        evict(oldest->first, oldest->second);
    }
    cursor.compiled = entry;
    if (entry->needs_verify) {
        entry->checked_dl_epoch = pages.dynamic_mark_epoch();
        cursor.verify_run = run_seq;
    } else {
        cursor.checked_epoch = entry->checked_dl_epoch = pages.display_list_epoch();
    }
    ++list_compiles;
}

void Processor::mark_dirty(uint32_t r) { register_change(r).apply(dirty); }

bool Processor::write(uint32_t offset, uint32_t value) {
    if (offset >= registers.size() * 4 || offset % 4) return false;
    const uint32_t idx = offset >> 2;
    if (registers[idx] != value) {
        registers[idx] = value;
        mark_dirty(offset);
    }
    if (feature_stats_enabled() && value) [[unlikely]]
        count_unused_write(idx, value);
    write_side_effects(offset, value);
    return true;
}

void Processor::write_side_effects(uint32_t offset, uint32_t value) {
    // These writes have side effects even if the register value did not change.
    if (offset == 0x288E0) clear_vertex_semantics(dirty, registers.data(), value);
    if (offset == 0x3F40 && value) sampled_clock = clock();
    if (offset == 0xC128 && (value & 0x40000000u)) push_interrupt(177);
}

// MostlyUnchanged is for LOAD packets, where 97% of the words rewrite what is already there, so
// skipping the store is a predictable branch. SET packets change often and accumulate branchlessly.
template<bool MostlyUnchanged, class MarkDirty>
inline void write_register_words(uint32_t *dst, Processor::DirtyState &dirty, uint32_t *registers, uint32_t start_reg,
                                 const uint8_t *src, uint32_t n, bool stats, MarkDirty &&mark) {
    // Compare whole descriptors and ALU banks, but only dirty the slots that changed.
    const bool alu = start_reg >= 0x30000 && start_reg < 0x32000;
    const bool resource = start_reg >= 0x38000 && start_reg < 0x3C000;
    const bool sampler = start_reg >= 0x3C000 && start_reg < 0x3CFF0;
    if (alu || resource || sampler) {
        const unsigned stride = alu ? 1024 : resource ? 7 : 3;
        const unsigned base = alu ? 0x30000 : resource ? 0x38000 : 0x3C000;
        unsigned remaining = stride - (start_reg - base) / 4 % stride;
        for (unsigned i = 0; i < n; remaining = stride) {
            const unsigned first = i, end = std::min(n, i + remaining);
            uint32_t diff = 0;
            for (; i < end; ++i) {
                const auto value = word(src + 4 * i);
                if constexpr (MostlyUnchanged) {
                    if (dst[i] != value) {
                        dst[i] = value;
                        diff = 1;
                    }
                } else {
                    diff |= std::exchange(dst[i], value) ^ value;
                }
            }
            if (diff) mark(start_reg + 4 * first);
        }
        if (stats && !alu)
            for (unsigned i = 0; i < n; ++i)
                if (dst[i]) count_unused_write(start_reg / 4 + i, dst[i]);
        return;
    }
    for (unsigned i = 0; i < n; ++i) {
        const auto value = word(src + 4 * i);
        if constexpr (MostlyUnchanged) {
            if (dst[i] != value) {
                dst[i] = value;
                mark(start_reg + 4 * i);
            }
        } else {
            if (std::exchange(dst[i], value) != value) mark(start_reg + 4 * i);
        }
        if (stats && value) [[unlikely]]
            count_unused_write(start_reg / 4 + i, value);
    }
    if (start_reg <= 0x288E0 && 0x288E0 - start_reg < n * 4)
        clear_vertex_semantics(dirty, registers, registers[0x288E0 / 4]);
}

void Processor::write_words(uint32_t start_reg, const uint8_t *src, uint32_t n) {
    write_register_words<false>(registers.data() + start_reg / 4, dirty, registers.data(), start_reg, src, n,
                                feature_stats_enabled(), [this](uint32_t offset) { mark_dirty(offset); });
}

ColorTarget Processor::color_target(unsigned slot) const {
    if (slot >= 8) return {};
    uint32_t offset = 4 * slot, size = registers[(0x28060 + offset) / 4], info = registers[(0x280A0 + offset) / 4];
    uint32_t pitch = ((size & 0x3FF) + 1) * 8;
    uint32_t pixels = (((size >> 10) & 0xFFFFF) + 1) * 64;
    return {registers[(0x28040 + offset) / 4] << 8,
            pitch,
            pixels / pitch,
            (info >> 2) & 63,
            (info >> 8) & 15,
            (info >> 12) & 7,
            (info >> 16) & 3,
            (registers[0x28238 / 4] >> (slot * 4)) & 15,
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

void Processor::advance_batch(bool preserve_sync) {
    const auto previous = batch_epoch.fetch_add(1, std::memory_order_relaxed);
    if (preserve_sync && synced_batch == previous) synced_batch = previous + 1;
}

void Processor::note_guest_write(uint32_t address, uint32_t size) {
    if (!display_lists || !size) return;
    if (auto tracker = list_tracker.lock()) {
        std::lock_guard guard(tracker->lock);
        if (!tracker->detached && (tracker->pages.range_has_flag(address, size, gx2::PageKind::DisplayList) ||
                                   tracker->pages.range_has_flag(address, size, gx2::PageKind::StaticGeom)))
            tracker->writes.publish({address, size});
    }
}

void Processor::sync_surface(uint32_t control, uint32_t units, uint32_t base) {
    const uint64_t size = uint64_t(units) << 8;
    const bool uniform = !base && size >= 0xFFFFFF00 && (control & 0x1F800000u) == 0x08800000u;
    const bool bounded = units && base < (1u << 24) && size < 0xFFFFFF00;
    const auto address = base << 8;
    if (uniform) {
        advance_batch(true);
    } else if (control & 0x18C00000u) {
        // Only the CPU writes made before the submission are ordered ahead of it. A failed
        // targeted scan falls back to a full one.
        bool ok = true, changed = false;
        if (bounded && display_lists) {
            if (auto tracker = list_tracker.lock()) {
                std::lock_guard guard(tracker->lock);
                if (!tracker->detached && (tracker->pages.range_has_flag(address, size, gx2::PageKind::StaticGeom) ||
                                           tracker->pages.range_has_flag(address, size, gx2::PageKind::DisplayList))) {
                    if (tracker->pages.range_has_armed_static(address, size))
                        changed = tracker->writes.written({address, uint32_t(size)}, nullptr, &ok) !=
                                  gx2::WriteTracker::Dirty::Clean;
                    else changed = true;
                }
            }
        }
        if (!ok || changed) advance_batch(ok);
        if (!ok) list_writes.store(true, std::memory_order_release);
        // The texture path below reports its own range.
        if (bounded && !(control & (1u << 23)) && stream_callbacks.host_range)
            stream_callbacks.host_range(address, uint32_t(size));
    }
    if (invalidate && (control & (1u << 23)) && units && base < (1u << 24)) {
        if (uniform && invalidate_texture_cache) invalidate_texture_cache();
        else invalidate(address, std::min<uint64_t>(size, UINT32_MAX));
    }
}

void Processor::writeback_memory(const Writeback &write) {
    if (!write.size) return;
    // A guest core that sees this value must also see everything written before it.
    std::atomic_thread_fence(std::memory_order_release);
    if (auto *memory = map(write.address, write.span())) {
        if (write.occlusion) {
            store_occlusion(memory, write.data, write.mode);
            return;
        }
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
    if (write.size) {
        writeback_memory(write);
        note_guest_write(write.address, write.span());
        // The invalidation names the range, so only a write nobody hears about ends the batch.
        if (invalidate) {
            if (map(write.address, write.size)) invalidate(write.address, write.size);
        } else {
            advance_batch();
        }
    }
    if (write.interrupt) push_interrupt(181);
}

void Processor::publish_completed_writes() {
    if (pending_writes.load(std::memory_order_acquire)) publish_completed_writes(completed_work());
}

void Processor::publish_completed_writes(uint64_t done) {
    if (stream_callbacks.publish) stream_callbacks.publish(done);
    if (!pending_writes.load(std::memory_order_acquire)) return;
    std::vector<Writeback> ready;
    {
        std::lock_guard guard(wb_lock);
        // Invalidation can reenter the publisher. Borrow the scratch storage only for this call.
        ready.swap(ready_writes);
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
        if (std::ranges::any_of(ready, &Writeback::stream_save)) {
            StreamSaveRange remaining;
            for (const auto &write : writebacks)
                if (write.stream_save) remaining.add(write.address);
            stream_saves.store(remaining, std::memory_order_release);
        }
        pending_writes.store(!writebacks.empty(), std::memory_order_release);
    }
    for (const auto &job : ready) {
        if (!job.size) continue;
        note_guest_write(job.address, job.span());
        auto notify = job.stream_save && stream_callbacks.saved ? stream_callbacks.saved : invalidate;
        if (!notify) advance_batch();
        else if (map(job.address, job.span())) notify(job.address, job.span());
    }
    ready.clear();
    std::lock_guard guard(wb_lock);
    if (ready.capacity() > ready_writes.capacity()) ready_writes.swap(ready);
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

bool Processor::resolve_stream_save(uint32_t address, uint32_t size) {
    {
        std::lock_guard guard(wb_lock);
        if (std::none_of(writebacks.begin(), writebacks.end(),
                         [&](const Writeback &write) { return write.stream_save && write.overlaps(address, size); }))
            return false;
    }
    // Only register loads can forward a saved word. Other users need the guest bytes in order.
    wait_for_gpu();
    publish_completed_writes();
    return true;
}

bool Processor::forward_writeback_u32(uint32_t address, uint32_t mode, uint32_t &value) {
    if (!has_pending_writes()) return false;
    std::lock_guard guard(wb_lock);
    for (auto it = writebacks.end(); it != writebacks.begin();) {
        const auto &write = *--it;
        if (!write.overlaps(address, 4)) continue;
        if (write.address != address || write.size != 4 || write.clock || write.occlusion) return false;
        value = swapped(swapped(uint32_t(write.data), write.mode), mode);
        return true;
    }
    return false;
}

uint64_t Processor::next_writeback() {
    if (!has_pending_writes()) return kNextSubmission;
    std::lock_guard guard(wb_lock);
    return writebacks.empty() ? kNextSubmission : writebacks.front().work;
}

bool Processor::wait_for_writeback(uint32_t address, uint32_t bytes) {
    if (!pending_writes.load(std::memory_order_acquire)) return false;
    auto pending = [&] {
        std::lock_guard guard(wb_lock);
        auto it = std::find_if(writebacks.begin(), writebacks.end(),
                               [=](const Writeback &write) { return write.overlaps(address, bytes); });
        return it == writebacks.end() ? std::optional<uint64_t>{} : it->work;
    };
    // Reading GPU progress is a system call, so only pay it when this range has a pending write.
    if (!pending()) return false;
    publish_completed_writes();
    auto work = pending();
    if (!work) return false;
    if (*work == kNextSubmission) {
        submit_unsubmitted();
        work = pending();
    }
    blocked_work = work.value_or(0);
    return true;
}

// A ZPASS event overwrites the counters without reading them. If their initial
// clears are queued for this submission, publish the sample behind them in FIFO
// order. Require the matching end clears too so an empty query cannot publish
// its end ahead of a deferred begin.
bool Processor::pending_query_clear(uint32_t address, bool begin) {
    if (!unsubmitted_writes) return false;
    // Let the next clear synchronize a long batch before NO_WAIT draws need its results.
    constexpr unsigned max_pending_queries = 8;
    std::lock_guard guard(wb_lock);
    unsigned cleared = 0, ends = 0;
    for (const auto &write : writebacks) {
        if (begin && write.unsubmitted_query_end() && ++ends >= max_pending_queries) return false;
        for (unsigned rb = 0; rb < kRenderBackends; ++rb) {
            const uint32_t counter = address + 16 * rb;
            if (!write.overlaps(counter, begin ? 16 : 8)) continue;
            if (write.work != kNextSubmission || write.occlusion || write.clock || write.interrupt || write.size != 8 ||
                write.data || (write.address & 7))
                return false;
            cleared |= 1u << ((write.address - address) / 8);
        }
    }
    for (unsigned rb = 0; rb < kRenderBackends; ++rb) {
        const unsigned mask = (begin ? 3u : 1u) << (2 * rb);
        if ((cleared & mask) != mask) return false;
    }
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
    if (query == query_samples.end()) return false;
    // NO_WAIT must not use the result of a previous query at a recycled address.
    if (!predicate.wait_hint && std::ranges::any_of(writebacks, [&](const Writeback &w) {
            return w.occlusion && w.occ_begin && w.address == predicate.address;
        }))
        return false;
    return (query->second != 0) != predicate.draw_visible;
}

Result Processor::fail(const char *reason) {
    uint32_t type = fault_header >> 30;
    count_feature(std::string("CP ") + reason, type == 3 ? (fault_header >> 8) & 255 : type);
    error = reason;
    return Result::Fault;
}

Result Processor::draw(uint32_t op, uint32_t count, uint32_t initiator, uint32_t address,
                       std::span<const uint8_t> immediate) {
    if (op == 0x2E) {
        const uint32_t words = index_type & 1 ? count : count / 2 + (count & 1);
        if (words != immediate.size() / 4) return fail("immediate draw length");
    }
    if (predicated_out()) return Result::Busy;
    last_draw = {op, registers[0x8958 / 4], count, instances, index_type, address};
    if (op == 0x2D && (initiator & 64)) {
        uint32_t offset = registers[0x28B28 / 4], filled = registers[0x28B2C / 4], stride = registers[0x28B30 / 4];
        last_draw.count = stride && filled > offset ? (filled - offset) / stride : 0;
    }
    static const bool trace_draws = getenv("RECOMP_LATTE_DRAWS") != nullptr;
    if (!draw_sink || trace_draws) last_draw.color = color_target(0);
    last_draw.fetch = registers[0x28894 / 4] << 8;
    last_draw.vertex = registers[0x28858 / 4] << 8;
    last_draw.pixel = registers[0x28840 / 4] << 8;
    draws++;
    if (draw_sink && op == 0x2E) {
        struct Reset {
            Draw &draw;
            ~Reset() { draw.immediate = {}; }
        } reset{last_draw};
        last_draw.immediate = immediate;
        draw_sink(*this);
    } else if (draw_sink) draw_sink(*this);
    if (trace_draws && draws <= 40) {
        const Draw &d = last_draw;
        fprintf(stderr,
                "Latte draw %llu primitive=%X count=%u target=%08X %ux%u "
                "format=%X array=%u mask=%X DB=%08X FS=%08X/%X VS=%08X/%X PS=%08X/%X\n",
                (unsigned long long)draws, d.primitive, d.count, d.color.address, d.color.pitch, d.color.height,
                d.color.format, d.color.array_mode, d.color.write_mask, read(0x28D0C), d.fetch, read(0x28898), d.vertex,
                read(0x2885C), d.pixel, read(0x28844));
    }
    return Result::Busy;
}

Result Processor::call_ib(Cursor &cursor, uint32_t address, uint32_t words, gx2::DisplayListTracker *tracker) {
    if ((address & 3) || stack.size() >= 8) return fail("indirect buffer descriptor");
    if (words > UINT32_MAX / 4) return fail("indirect buffer size");
    if (words && wait_for_writeback(address, words * 4)) return Result::Waiting;
    const auto *data = words ? map(address, words * 4) : nullptr;
    if (words && !data) return fail("unmapped indirect buffer");
    cursor.pos += 4;
    if (cursor.compiled) ++cursor.op_pos;
    if (words) {
        Cursor child{data, address, words, 0};
        lookup_display_list(child, tracker);
        stack.push_back(child);
    }
    return Result::Busy;
}

Result Processor::packet(Cursor &cursor, gx2::DisplayListTracker *tracker) {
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
    // An indirect buffer is live guest memory that other cores write. A field that is checked, or that
    // picks a size, index or destination, is read once: type-3 packets are decoded from a host copy.
    // Type-0 and SET data only fill registers and shadows, so it is used from where it is.
    if (type == 3) {
        // A variable-size memcpy call costs more than decoding a small packet, so copy 32 bytes where
        // the buffer has them.
        const bool set = (header & 0xF800) == 0x6800;
        if ((set || count <= 8) && cursor.words - cursor.pos > 8) memcpy(packet_body.data(), p + 4, 32);
        else memcpy(packet_body.data(), p + 4, size_t(count) * 4);
    }
    auto arg = [&](uint32_t n) { return word(packet_body.data() + n * 4); };
    if (__builtin_expect(g_trace_packets, 0))
        fprintf(stderr, "Latte packet %08X %08X (%u words) %08X %08X\n", fault_address, header, count, word(p + 4),
                count > 1 ? word(p + 8) : 0);
    if (type == 0) {
        uint32_t reg = (header & 0xFFFF) * 4;
        if (reg + count * 4 > registers.size() * 4) return fail("type-0 register range");
        if (count == 1) write(reg, word(p + 4));
        else if (reg >= 0x28000u && std::any_of(std::begin(banks), std::end(banks), [=](Bank bank) {
                     return reg >= bank.start && reg + count * 4 <= bank.end;
                 }))
            write_words(reg, p + 4, count);
        else
            for (uint32_t n = 0; n < count; n++, reg += 4) write(reg, word(p + 4 + n * 4));
    } else if (type == 3) {
        uint32_t op = (header >> 8) & 0xFF;
        switch (op) {
        case 0x10: break; // NOP
        case 0x20: {      // SET_PREDICATION, occlusion queries only
            if (count != 2) return fail("unsupported query predicate");
            uint32_t predicate_op = (arg(1) >> 16) & 7;
            if (predicate_op > 1 || (arg(1) >> 31)) return fail("unsupported query predicate");
            predicate = {arg(0) & ~7u, predicate_op == 1, bool(arg(1) & 0x100), bool(arg(1) & 0x1000)};
            // Start the remaining queries without waiting. Later draws can then use their results.
            if (predicate.active && !predicate.wait_hint && unsubmitted_writes) {
                bool pending;
                {
                    std::lock_guard guard(wb_lock);
                    pending = std::ranges::any_of(writebacks, &Writeback::unsubmitted_query_end);
                }
                if (pending) submit_unsubmitted();
            }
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
            if (arg(1) >> 31) {
                for (uint32_t mask = shadow_enable & ~arg(1) & 0xFF; mask; mask &= mask - 1) {
                    const auto i = std::countr_zero(mask);
                    note_guest_write(shadow_base[i], banks[i].end - banks[i].start);
                }
                shadow_enable = arg(1);
                update_shadow_bounds();
            }
            break;
        case 0x2A:
        case 0x2F:
            if (count != 1) return fail("draw setup length");
            if (op == 0x2A) index_type = arg(0);
            else instances = std::max(1u, arg(0));
            break;
        case 0x27:
        case 0x2B:
        case 0x2D:
        case 0x2E: {
            if (op == 0x2E) {
                if (count < 2) return fail("immediate draw length");
                if (draw(op, arg(0), arg(1), 0, {packet_body.data() + 8, (count - 2) * 4}) == Result::Fault)
                    return Result::Fault;
            } else {
                if (count != (op == 0x27 ? 5u : op == 0x2B ? 4u : 2u)) return fail("draw length");
                draw(op, arg(count - 2), arg(count - 1), op == 0x2D ? 0 : arg(op == 0x27 ? 1 : 0), {});
            }
            break;
        }
        case 0x32:
            if (count != 3 || arg(1)) return fail("indirect buffer descriptor");
            return call_ib(cursor, arg(0), arg(2), tracker);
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
                if (!forward_writeback_u32(arg(3) & ~3u, arg(3) & 3, offset)) {
                    if (wait_for_writeback(arg(3) & ~3u, 4)) return Result::Waiting;
                    memcpy(&offset, src, 4);
                    offset = swapped(offset, arg(3) & 3);
                }
            }
            if (dst) {
                Writeback job{0, filled, arg(1) & ~3u, 4, arg(1) & 3, false, false};
                if (submit_work && completed_work) {
                    if (stream_callbacks.request) stream_callbacks.request();
                    job.work = kNextSubmission;
                    job.stream_save = true;
                    unsubmitted_writes = true;
                    std::lock_guard guard(wb_lock);
                    writebacks.push_back(job);
                    auto range = stream_save_range();
                    range.add(job.address);
                    stream_saves.store(range, std::memory_order_release);
                    pending_writes.store(true, std::memory_order_release);
                } else {
                    wait_for_gpu();
                    publish_completed_writes();
                    writeback(job);
                }
            }
            if (source != 3) write(0x28ADC + slot * 16, offset);
            break;
        }
        case 0x3B: { // COPY_DW, memory to register
            if (count != 5 || arg(0) != 1 || arg(2) || arg(4) || arg(3) >= registers.size() || (arg(1) & 3) == 3)
                return fail("COPY_DW descriptor");
            const uint8_t *src = map(arg(1) & ~3u, 4);
            if (!src) return fail("COPY_DW source");
            uint32_t value;
            if (!forward_writeback_u32(arg(1) & ~3u, arg(1) & 3, value)) {
                if (wait_for_writeback(arg(1) & ~3u, 4)) return Result::Waiting;
                memcpy(&value, src, 4);
                value = swapped(value, arg(1) & 3);
            }
            write(arg(3) * 4, value);
            break;
        }
        case 0x3C: {
            if (count != 6 || (arg(0) & 7) == 7) return fail("WAIT_REG_MEM descriptor");
            uint32_t target = arg(1), value;
            if (arg(0) & 16) {
                uint8_t *memory = map(target & ~3u, 4);
                if (!memory || arg(2) || (target & 3) == 3) return fail("WAIT_REG_MEM address");
                if (wait_for_writeback(target & ~3u, 4)) return Result::Waiting;
                memcpy(&value, memory, 4);
                value = swapped(value, target & 3);
            } else {
                if (target >= registers.size()) return fail("WAIT_REG_MEM register");
                value = read(target * 4);
            }
            bool satisfied = compare(value & arg(4), arg(3), arg(0) & 7);
            if (wait_gate) [[unlikely]]
                satisfied = wait_gate(satisfied, waited);
            if (!satisfied) {
                wait_reason = (arg(0) & 16) ? Wait::Memory : Wait::Register;
                waited = true;
                return Result::Waiting;
            }
            // CPU writes made before a wait ended precede the rest of the submission. A wait the
            // command processor did not block on may have ended long before it got here. The guest
            // can end a register wait with TCLWriteRegister, so one that blocked also rescans.
            const bool blocked = std::exchange(waited, false);
            const bool rescan = (arg(0) & 16) || blocked;
            if (rescan) {
                running_memory_wait = cp_id << 40 | ++memory_waits;
                advance_batch(false);
                list_writes.store(true, std::memory_order_release);
            }
            if (blocked) set_current_submission(cp_id << 40 | ++started);
            break;
        }
        case 0x3D:
        case 0x47: {
            bool eop = op == 0x47;
            if (count != (eop ? 5u : 4u)) return fail("write packet length");
            // EOP has an extra event word before the target. MEM_WRITE uses DATA32.
            uint32_t address_word = eop ? 1 : 0;
            uint32_t target = arg(address_word), control = arg(address_word + 1);
            uint32_t sel = eop ? control >> 29 : ((control & 0x40000) ? 1 : 2);
            bool counter = !eop && (control & 0x10000);
            if (sel > 3 || (control & 0xFF) || (counter && (control & 0x4000))) return fail("write source or address");
            uint32_t size = sel == 0 ? 0 : sel == 1 ? 4 : 8, mode = target & 3;
            if (size && (!map(target & ~3u, size) || (mode == 3 && (size != 8 || (target & 4)))))
                return fail("unsupported write address");
            const bool interrupt = eop && (control & 0x03000000);
            if (size || interrupt) {
                const uint64_t data = (uint64_t(arg(address_word + 3)) << 32) | arg(address_word + 2);
                Writeback job{0, data, target & ~3u, size, mode, sel == 3 || counter, interrupt};
                // GX2 appends the consumed command buffer's end address after the root IB.
                const bool read_pointer =
                    !eop && control == 0x40000 && mode == 2 && stack.size() == 1 && cursor.pos == 4 &&
                    cursor.words == 9 && word(cursor.data) == 0xC0023200 &&
                    uint32_t(data) == uint64_t(word(cursor.data + 4)) + 4ull * word(cursor.data + 12);
                if (read_pointer && wait_for_writeback(job.address, job.size)) return Result::Waiting;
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
            if (eop) write(0x28A90, arg(0) & 0x3f);
            break;
        }
        case 0x42: break; // PFP_SYNC_ME, a single in-order processor
        case 0x43:
            if (count != 4) return fail("SURFACE_SYNC length");
            sync_surface(arg(0), arg(1), arg(2));
            syncs++;
            break;
        case 0x46:
            if (arg(0) == 0x115 && count == 3 && !arg(2)) {
                uint32_t address = arg(1) & ~7u, mode = arg(1) & 3;
                uint8_t *dst = map(address, kOcclusionSpan);
                if ((arg(1) & 4) || !dst) return fail("occlusion sample address");
                const bool begin = address < 8 || !open_queries.contains(address - 8);
                const bool async = queue_occlusion && completed_work && submit_work;
                const bool after_clear = async && pending_query_clear(address, begin);
                if (!after_clear) {
                    // Begin and end counters are interleaved. Only wait for the slots we overwrite.
                    for (unsigned rb = 0; rb < kRenderBackends; ++rb)
                        if (wait_for_writeback(address + 16 * rb, 8)) return Result::Waiting;
                }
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
                    note_guest_write(address, kOcclusionSpan);
                    if (invalidate) invalidate(address, kOcclusionSpan);
                };
                if (async) {
                    auto queued = queue_occlusion(begin);
                    if (!queued) return fail("precise occlusion unavailable");
                    if (after_clear && !queued->work) queued->work = kNextSubmission;
                    if (begin) open_queries.insert(address);
                    else open_queries.erase(address - 8);
                    if (queued->work) {
                        std::lock_guard guard(wb_lock);
                        writebacks.push_back({queued->work, queued->samples, address, 8, mode, false, false, true,
                                              begin, std::move(queued->state), queued->resolve});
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
                note_guest_write(address, 16);
                if (invalidate) invalidate(address, 16);
            } else if (count != 1) return fail("unimplemented event write-back");
            if ((arg(0) & 63) == 0x1F) write(0x8490, read(0x8490) | 1);
            write(0x28A90, arg(0) & 0x3F);
            events++;
            break;
        case 0x60:
        case 0x61:
        case 0x62:
        case 0x63:
        case 0x64:
        case 0x65:
        case 0x66:
        case 0x67: {
            unsigned index = op - 0x60;
            // LOAD_CONFIG_REG bit 31 requests an idle pipeline before the load. Queued draws
            // keep their own register state, so it waits only for pending writes into the loaded words.
            if (count < 4 || count % 2 || (arg(1) & 0x7FFFFFFF) || (arg(0) & 3)) return fail("LOAD descriptor");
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
                if (wait_for_writeback(base + offset * 4, n * 4)) {
                    if (!idle) return Result::Waiting;
                    wait_for_gpu();
                    if (wait_for_writeback(base + offset * 4, n * 4)) return Result::Waiting;
                }
            }
            if ((shadow_enable & (1u << index)) && shadow_base[index] != base)
                note_guest_write(shadow_base[index], bank.end - bank.start);
            shadow_base[index] = base;
            update_shadow_bounds();
            const uint32_t shadow_bytes = bank.end - bank.start;
            shadow_host[index] = uint64_t(base) + shadow_bytes <= (1ull << 32) ? map(base, shadow_bytes) : nullptr;
            shadow_len[index] = shadow_host[index] ? shadow_bytes : 0;
            for (uint32_t i = 2; i < count; i += 2) {
                const uint32_t offset = arg(i), n = arg(i + 1);
                if (!n) continue;
                const uint8_t *memory =
                    i / 2 - 1 < std::size(sources) ? sources[i / 2 - 1] : map(base + offset * 4, n * 4);
                const uint32_t start_reg = bank.start + offset * 4;
                write_register_words<true>(registers.data() + start_reg / 4, dirty, registers.data(), start_reg, memory,
                                           n, feature_stats_enabled(), [this](uint32_t offset) { mark_dirty(offset); });
            }
            break;
        }
        case 0x68:
        case 0x69:
        case 0x6A:
        case 0x6B:
        case 0x6C:
        case 0x6D:
        case 0x6E:
        case 0x6F: {
            const unsigned bank_idx = op - 0x68;
            Bank bank = banks[bank_idx];
            if (count == 1) break; // Offset only, no data words to write.
            const uint32_t first = arg(0);
            if (uint64_t(first) + count - 1 > (bank.end - bank.start) / 4) return fail("register bank range");
            uint32_t offset = first * 4;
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
                copy_shadow(*this, base + offset, dst, p + 8, count - 1);
            }
            const uint32_t start_reg = bank.start + offset;
            const uint32_t n = count - 1;
            write_words(start_reg, p + 8, n);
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
            if (count != 2 || arg(0) >= (banks[1].end - banks[1].start) / 4) return fail("context register range");
            write(banks[1].start + arg(0) * 4, arg(1));
            break;
        default: return fail("unsupported opcode");
        }
    } else return fail("unsupported packet type");
    cursor.pos += count + 1;
    return Result::Busy;
}

Result Processor::replay(Cursor &cursor, unsigned &budget, gx2::DisplayListTracker *tracker) {
    using Kind = CompiledDisplayList::Kind;
    // A child can change the shadow, predicate or guest memory before its parent resumes.
    if (list_writes.load(std::memory_order_acquire)) sync_display_lists();
    if (!cursor.compiled || !tracker || tracker->detached || feature_stats_enabled() ||
        overlaps_shadow(cursor.address, cursor.words * 4)) {
        cursor.compiled = nullptr;
        return Result::Busy;
    }
    const auto &list = *cursor.compiled;
    const auto epoch = tracker->pages.display_list_epoch();
    if (list.needs_verify) {
        if (std::exchange(cursor.verify_run, 0) != run_seq &&
            memcmp(list.source.data(), cursor.data, list.span.size) != 0) {
            cursor.compiled = nullptr;
            return Result::Busy;
        }
    } else if (cursor.checked_epoch != epoch) {
        std::lock_guard guard(tracker->lock);
        if (tracker->detached ||
            tracker->pages.range_max_dirty_epoch(cursor.address, cursor.words * 4) > list.validated_epoch) {
            cursor.compiled = nullptr;
            return Result::Busy;
        }
        cursor.checked_epoch = epoch;
    }
    // Partial shadow mappings use the interpreter's range checks and fault reporting.
    const uint32_t active_shadow = shadow_enable & list.shadow_banks_mask;
    for (uint32_t mask = active_shadow; mask; mask &= mask - 1)
        if (!shadow_host[std::countr_zero(mask)]) {
            cursor.compiled = nullptr;
            return Result::Busy;
        }
    // Stream-out saves are only added by STRMOUT packets, which a compiled list never holds, so
    // an empty set stays empty until the draws below resolve it.
    bool check_saves = stream_save_range().last != 0;
    // Hold the loop state in locals: register stores could alias the cursor and the budget.
    unsigned left = budget;
    uint32_t op_pos = cursor.op_pos, pos = cursor.pos;
    const uint32_t op_count = list.ops.size();
    auto leave = [&](Result result) {
        budget = left;
        cursor.op_pos = op_pos;
        cursor.pos = pos;
        return result;
    };
    while (op_pos < op_count && left) {
        const auto &op = list.ops[op_pos];
        // Stripped NOPs make an op cost more than one. Let the interpreter split the budget exactly.
        if (left < op.budget_cost) [[unlikely]] {
            cursor.compiled = nullptr;
            return leave(Result::Busy);
        }
        left -= op.budget_cost;
        switch (op.kind) {
        case Kind::Nop: break;
        case Kind::WriteSingle: {
            const auto &s = op.single;
            if (active_shadow & (1u << (op.bank & 31))) {
                const uint32_t offset = s.reg - banks[op.bank].start;
                if (check_saves && stream_save_range().overlaps(shadow_base[op.bank] + offset, 4) &&
                    resolve_stream_save(shadow_base[op.bank] + offset, 4)) [[unlikely]] {
                    check_saves = stream_save_range().last != 0;
                    if (tracker->pages.display_list_epoch() != epoch || list_writes.load(std::memory_order_acquire) ||
                        (list.needs_verify && memcmp(list.source.data(), cursor.data, list.span.size) != 0)) {
                        cursor.compiled = nullptr;
                        left += op.budget_cost;
                        return leave(Result::Busy);
                    }
                }
                const uint32_t big = __builtin_bswap32(s.value);
                memcpy(shadow_host[op.bank] + offset, &big, 4);
            }
            auto &dst = registers[s.reg >> 2];
            if (dst != s.value) {
                dst = s.value;
                s.change.apply(dirty);
            }
            if (op.flags & CompiledDisplayList::kSideEffect) [[unlikely]]
                write_side_effects(s.reg, s.value);
            break;
        }
        case Kind::WriteRange: {
            const auto &range = op.range;
            if (active_shadow & (1u << (op.bank & 31))) {
                const auto offset = range.reg - banks[op.bank].start;
                const auto *src = list.source.data() + size_t(op.pos) * 4 + 8;
                if (check_saves && stream_save_range().overlaps(shadow_base[op.bank] + offset, range.count * 4) &&
                    resolve_stream_save(shadow_base[op.bank] + offset, range.count * 4)) [[unlikely]] {
                    check_saves = stream_save_range().last != 0;
                    if (tracker->pages.display_list_epoch() != epoch || list_writes.load(std::memory_order_acquire) ||
                        (list.needs_verify && memcmp(list.source.data(), cursor.data, list.span.size) != 0)) {
                        cursor.compiled = nullptr;
                        left += op.budget_cost;
                        return leave(Result::Busy);
                    }
                }
                store_shadow_words<true>(shadow_host[op.bank] + offset, src, range.count);
            }
            auto *dst = registers.data() + range.reg / 4;
            const auto *src = list.values.data() + range.values;
            if (op.flags & CompiledDisplayList::kSingleChange) {
                // One descriptor or bank covers the whole run: one change test, one dirty mark.
                bool changed;
                if (range.count == 7) {
                    // A complete resource descriptor can be compared and copied in fixed-width chunks.
                    changed = memcmp(dst, src, 7 * sizeof(*src)) != 0;
                    memcpy(dst, src, 7 * sizeof(*src));
                } else if (range.count <= 16) {
                    uint32_t diff = 0;
                    for (uint32_t i = 0; i < range.count; ++i) diff |= std::exchange(dst[i], src[i]) ^ src[i];
                    changed = diff != 0;
                } else {
                    changed = memcmp(dst, src, range.count * 4u) != 0;
                    if (changed) memcpy(dst, src, range.count * 4u);
                }
                if (changed) list.changes[range.changes].apply(dirty);
            } else if (range.count <= 16 || memcmp(dst, src, range.count * 4u)) {
                const auto *change = list.changes.data() + range.changes;
                for (uint32_t i = 0; i < range.count; ++change) {
                    const uint32_t end = i + change->words;
                    uint32_t diff = 0;
                    for (; i < end; ++i) diff |= std::exchange(dst[i], src[i]) ^ src[i];
                    if (diff) change->apply(dirty);
                }
            }
            // SQ_VTX_SEMANTIC_CLEAR resets the semantics on every write, changed or not.
            if (op.flags & CompiledDisplayList::kClearsSemantics) [[unlikely]]
                clear_vertex_semantics(dirty, registers.data(), registers[0x288E0 / 4]);
            break;
        }
        case Kind::IndexType: index_type = op.value; break;
        case Kind::Instances: instances = op.value; break;
        case Kind::Draw: {
            const auto &d = op.draw;
            fault_header = d.header;
            fault_address = cursor.address + op.pos * 4;
            std::span<const uint8_t> indices;
            if (op.bank == 0x2E) indices = {list.source.data() + size_t(op.pos) * 4 + 12, size_t(op.words - 3) * 4};
            if (draw(op.bank, d.count, d.initiator, d.address, indices) == Result::Fault) return leave(Result::Fault);
            pos = op.pos + op.words;
            ++op_pos;
            if (list.needs_verify && list.changed_after_draw(cursor, pos, op_pos)) [[unlikely]] {
                cursor.compiled = nullptr;
                return leave(Result::Busy);
            }
            if (tracker->pages.display_list_epoch() != epoch || list_writes.load(std::memory_order_acquire) ||
                feature_stats_enabled()) [[unlikely]]
                return leave(Result::Busy);
            check_saves = stream_save_range().last != 0;
            continue;
        }
        case Kind::CallIB: {
            const auto &call = list.calls[op.value];
            fault_header = call.header;
            fault_address = cursor.address + op.pos * 4;
            const auto now = tracker->pages.display_list_epoch();
            auto *target = call.target;
            // A cached target skips the lookup when everything it would check still holds.
            if (target && call.evict_epoch == display_lists->evict_epoch && stack.size() < 8 && lists_synced &&
                !tracker->detached && !g_trace_packets && !feature_stats_enabled() &&
                !list_writes.load(std::memory_order_acquire) && !overlaps_shadow(call.address, call.words * 4)) {
                const uint64_t dyn_ep = target->needs_verify ? tracker->pages.dynamic_mark_epoch() : 0;
                const bool target_ok =
                    target->needs_verify ? (target->checked_dl_epoch == dyn_ep) : (target->checked_dl_epoch == now);
                if (target_ok) {
                    if (wait_for_writeback(call.address, call.words * 4)) {
                        // Retry the whole op, NOPs included.
                        left += op.budget_cost;
                        return leave(Result::Waiting);
                    }
                    const bool still_ok =
                        !list_writes.load(std::memory_order_acquire) &&
                        (target->needs_verify ? (tracker->pages.dynamic_mark_epoch() == dyn_ep &&
                                                 memcmp(target->source.data(), call.data, target->span.size) == 0)
                                              : (tracker->pages.display_list_epoch() == now));
                    if (still_ok) {
                        target->last_use = ++display_lists->clock;
                        target->last_use_frame = tracker->writes.frame();
                        ++list_hits;
                        pos = op.pos + op.words;
                        ++op_pos;
                        leave(Result::Busy);
                        stack.push_back({call.data, call.address, call.words, 0, target, 0,
                                         target->needs_verify ? 0 : now, target->needs_verify ? run_seq : 0});
                        return Result::Busy;
                    }
                }
            }
            pos = op.pos;
            leave(Result::Busy);
            const size_t depth = stack.size();
            const auto *parent = cursor.compiled;
            const auto result = call_ib(cursor, call.address, call.words, tracker);
            // The lookup can evict this very list, which also nulls its frame.
            if (result == Result::Busy && stack.size() == depth + 1 && stack[depth - 1].compiled == parent &&
                stack.back().compiled) {
                call.target = stack.back().compiled;
                call.data = stack.back().data;
                call.evict_epoch = display_lists->evict_epoch;
            }
            return result;
        }
        }
        pos = op.pos + op.words;
        ++op_pos;
    }
    if (op_pos == op_count && left >= list.trailing_nops) {
        left -= list.trailing_nops;
        pos = cursor.words;
    } else if (op_pos == op_count && left) {
        // Too little budget for the trailing NOPs: the interpreter spends it one packet at a time.
        cursor.compiled = nullptr;
    }
    return leave(Result::Busy);
}

// Standalone callers have no outer submission boundary.
Result Processor::pump(unsigned budget) {
    const Result result = run(budget);
    if (result != Result::Fault) submit_unsubmitted();
    return result;
}

Result Processor::run(unsigned budget, const std::atomic<bool> *stop) {
    ++run_seq;
    wait_reason = Wait::Writeback;
    blocked_work = 0;
    if (error) return Result::Fault;
    // A batch is what the CPU could not have written into. It only ends at a new submission or a
    // requested rescan, not at every slice of a submission that ran out of budget.
    const bool new_work = budget && !queue.empty() &&
                          (std::exchange(unsynced_submissions, false) ||
                           (display_lists && (!lists_synced || list_writes.load(std::memory_order_acquire))));
    const bool do_sync = display_lists && new_work;
    if (new_work) advance_batch(!do_sync);
    publish_completed_writes();
    if (do_sync) sync_display_lists();
    // Locked once: lookups and replays take the raw pointer instead of refcounting it per list.
    const auto tracker_ref = display_lists ? list_tracker.lock() : nullptr;
    auto *const tracker = tracker_ref.get();
    struct SubmissionScope {
        ~SubmissionScope() {
            set_current_submission(0);
            running_memory_wait = 0;
        }
    } scope;
    for (bool first = true; !queue.empty() && budget; first = false) {
        if (stack.empty()) {
            if (!first && stop && stop->load(std::memory_order_acquire)) return Result::Busy;
            const auto &submission = queue.front();
            stack.push_back({submission.bytes.data(), 0, (uint32_t)submission.bytes.size() / 4, 0});
            ++started;
        }
        set_current_submission(cp_id << 40 | started);
        running_memory_wait = cp_id << 40 | memory_waits;
        for (;;) {
            Cursor &cursor = stack.back();
            if (cursor.compiled && cursor.pos < cursor.words && budget) {
                const size_t depth = stack.size();
                const auto result = replay(cursor, budget, tracker);
                if (result != Result::Busy) return result;
                if (stack.size() != depth || (cursor.compiled && cursor.pos < cursor.words && budget)) continue;
            }
            const uint8_t *const base = cursor.data;
            uint32_t pos = cursor.pos;
            const uint32_t words = cursor.words;
            const size_t depth = stack.size();
            bool depth_changed = false;
            // Only packet() can add a stream-out save, so the register fast paths below skip the overlap test.
            bool no_saves = !stream_save_range().last;
            while (pos < words && budget) {
                const uint32_t header = word(base + size_t(pos) * 4);
                if (!g_trace_packets) {
                    if ((header & 0xFFFF0000u) == 0 && pos + 1 < words) {
                        const uint32_t idx = header;
                        const uint32_t val = word(base + size_t(pos + 1) * 4);
                        --budget;
                        pos += 2;
                        write(idx * 4, val);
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
                                        if (shadowed) {
                                            if (no_saves)
                                                store_shadow_words<false>(shadow_host[bank_idx] + byte_off, p + 8, n);
                                            else
                                                copy_shadow(*this, shadow_base[bank_idx] + byte_off,
                                                            shadow_host[bank_idx] + byte_off, p + 8, n);
                                        }
                                        const uint32_t start_reg = bank.start + byte_off;
                                        if (n == 1 && start_reg != 0x288E0) {
                                            // No banked register has another side effect.
                                            const uint32_t v = word(p + 8);
                                            auto &dst = registers[start_reg >> 2];
                                            if (dst != v) {
                                                dst = v;
                                                mark_dirty(start_reg);
                                            }
                                            if (feature_stats_enabled() && v) [[unlikely]]
                                                count_unused_write(start_reg >> 2, v);
                                        } else if (n == 1) write(start_reg, word(p + 8));
                                        else write_words(start_reg, p + 8, n);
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
                                    write(idx * 4, val);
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
                Result result = packet(cursor, tracker);
                if (result != Result::Busy) return result;
                no_saves = !stream_save_range().last;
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
            auto &submission = queue.front();
            if (submission.stamp) retired = submission.stamp;
            if (submission.interrupt) push_interrupt(181);
            uint32_t words = submission.bytes.size() / 4 + (submission.stamp ? 6 : 0);
            queued_words -= words;
            read_index = (read_index + words) % kRingWords;
            recycled.push_back(std::move(submission.bytes));
            queue.pop_front();
        }
    }
    return queue.empty() ? Result::Idle : Result::Busy;
}
}
